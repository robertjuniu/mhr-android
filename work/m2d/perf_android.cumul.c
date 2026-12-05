// Android port: display rate and CPU performance hints for the presents (gfx_vk_present.c calls dm_perf_frame before each present).
// - Display rate: Android's FIFO swapchain follows the display, which on many devices runs at 90, 120 or 144 Hz; the NVN layer paces
//   presents to the game's period (hle_nvn.c acquire), and the window asks the display for a rate that period divides (dm_perf_window).
// - ADPF (APerformanceHint, Android 13): the presenting thread reports how long each frame's work took against the frame period, so the
//   CPU governor raises clocks before a frame runs late instead of after (the hint is ignored where the API is missing).
#include <android/native_window.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/syscall.h>
#include <sched.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include "dm.h"

typedef struct APerformanceHintManager APerformanceHintManager;
typedef struct APerformanceHintSession APerformanceHintSession;
typedef struct AWorkDuration AWorkDuration;
static struct {
    APerformanceHintManager *(*get)(void);
    APerformanceHintSession *(*create)(APerformanceHintManager *, const int32_t *, size_t, int64_t);
    int (*update)(APerformanceHintSession *, int64_t);
    int (*report)(APerformanceHintSession *, int64_t);
    int (*prefer_efficiency)(APerformanceHintSession *, bool);
    int (*set_threads)(APerformanceHintSession *, const int32_t *, size_t);
    // Android 15: the frame's GPU time beside its CPU time (the GPU's clock follows it too)
    int (*report2)(APerformanceHintSession *, AWorkDuration *);
    AWorkDuration *(*wd_create)(void);
    void (*wd_start)(AWorkDuration *, int64_t); void (*wd_total)(AWorkDuration *, int64_t); void (*wd_cpu)(AWorkDuration *, int64_t); void (*wd_gpu)(AWorkDuration *, int64_t);
    // Android 16: a load that rises now, for the clocks to follow at once rather than over the next frames
    int (*increase)(APerformanceHintSession *, bool cpu, bool gpu, const char *name);
} H;
static APerformanceHintSession *g_hint; static int64_t g_hint_target; static int32_t g_hint_tids[8]; static int g_hint_n;
static AWorkDuration *g_wd;   // made once, its fields set for each frame's report

static void hint_efficiency(bool want) {
    static bool requested;
    if (!g_hint || !H.prefer_efficiency || requested == want) return;
    requested = want;
    int result = H.prefer_efficiency(g_hint, want);
    LOG("[perf] ADPF efficiency request %d returned %d", want, result);
}

static int64_t perf_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec; }

// DM_GPU_TURBO=1 (live, read every 60 presents): Adreno's GPU at its highest clock (thermal limits still apply) through the KGSL property libadrenotools'
// adrenotools_set_turbo sets: power control off on /dev/kgsl-3d0; 0 gives it back. A frame held at 30 fps lets the GPU governor lower the clock until the work
// fills the frame, so its GPU time says little about what 60 would need. Any Vulkan driver on KGSL (Qualcomm's, Turnip)
static void gpu_turbo(void) {
    static int on;   // what was last set
    const char *e = getenv("DM_GPU_TURBO"); int want = e && atoi(e) > 0;
    if (want == on) return;
    struct { unsigned type; void *value; size_t size; } prop; uint32_t enable = !want;   // (kgsl.h kgsl_device_getproperty; KGSL_PROP_PWRCTRL 0xE: 0 = power control off)
    prop.type = 0xE; prop.value = &enable; prop.size = sizeof enable;
    int fd = open("/dev/kgsl-3d0", O_RDWR); int r = fd < 0 ? -1 : ioctl(fd, _IOW(0x09, 0x32, prop), &prop);   // IOCTL_KGSL_SETPROPERTY
    if (fd >= 0) close(fd);
    if (r) { LOG("[RED] [perf] DM_GPU_TURBO=%d: the GPU's power control could not be set (%s)", want, strerror(errno)); return; }
    on = want; LOG("[perf] DM_GPU_TURBO=%d: %s", want, want ? "the GPU at its highest clock (power control off)" : "the GPU's own clock control again");
}

static int g_adpf_margin_pct = 100, g_adpf_fg_on, g_adpf_follow_fg, g_adpf_sub_resleep = 1, g_adpf_gpu_pct = 105;
static void adpf_env_read(void) {
    const char *e = getenv("DM_ADPF_MARGIN"); int pct = e ? atoi(e) : 100; g_adpf_margin_pct = (pct >= 50 && pct <= 100) ? pct : 100;
    const char *fp = getenv("DM_ADPF_FOLLOW_PIN"), *fg = getenv("DM_FG"), *ffg = getenv("DM_ADPF_FOLLOW_FG");
    g_adpf_fg_on = fg && atoi(fg) > 0;
    g_adpf_follow_fg = (fp && atoi(fp)) || (g_adpf_fg_on && !(ffg && *ffg && !atoi(ffg)));
    // DM_ADPF_SUB_RESLEEP=0 (live): report raw frame interval including RE Engine 30 fps limiter sleep (~24 ms), as through own53
    const char *sr = getenv("DM_ADPF_SUB_RESLEEP"); g_adpf_sub_resleep = !(sr && *sr && !atoi(sr));
    // DM_ADPF_GPU_PCT=<pct> (live): GPU workload-increase threshold (% of target; default 95 under FG = 31.7 ms to wake GPU fast after loading screens, 105 otherwise)
    const char *gp = getenv("DM_ADPF_GPU_PCT"); int gpct = gp && *gp ? atoi(gp) : (g_adpf_fg_on ? 95 : 105);
    g_adpf_gpu_pct = (gpct >= 70 && gpct <= 120) ? gpct : (g_adpf_fg_on ? 95 : 105);
}
static int64_t adpf_target(int64_t period) { return period * g_adpf_margin_pct / 100; }
static void hint_init(int64_t target) {
    static int tried; if (tried) return; tried = 1;
    gpu_turbo();
    if (getenv("DM_NO_ADPF")) return;
    void *lib = dlopen("libandroid.so", RTLD_NOW); if (!lib) return;
    H.get = dlsym(lib, "APerformanceHint_getManager"); H.create = dlsym(lib, "APerformanceHint_createSession");
    H.update = dlsym(lib, "APerformanceHint_updateTargetWorkDuration"); H.report = dlsym(lib, "APerformanceHint_reportActualWorkDuration");
    H.prefer_efficiency = dlsym(lib, "APerformanceHint_setPreferPowerEfficiency");
    H.set_threads = dlsym(lib, "APerformanceHint_setThreads");   // Android 14
    H.report2 = dlsym(lib, "APerformanceHint_reportActualWorkDuration2");   // Android 15
    H.wd_create = dlsym(lib, "AWorkDuration_create");
    H.wd_start = dlsym(lib, "AWorkDuration_setWorkPeriodStartTimestampNanos"); H.wd_total = dlsym(lib, "AWorkDuration_setActualTotalDurationNanos");
    H.wd_cpu = dlsym(lib, "AWorkDuration_setActualCpuDurationNanos"); H.wd_gpu = dlsym(lib, "AWorkDuration_setActualGpuDurationNanos");
    if (!H.wd_create || !H.wd_start || !H.wd_total || !H.wd_cpu || !H.wd_gpu || !(H.report2 && (g_wd = H.wd_create()))) H.report2 = NULL;
    H.increase = dlsym(lib, "APerformanceHint_notifyWorkloadIncrease");   // Android 16
    if (!H.get || !H.create || !H.report) { LOG("[perf] no APerformanceHint on this Android: CPU hints off"); return; }
    APerformanceHintManager *m = H.get(); if (!m) return;
    g_hint_tids[0] = (int32_t)gettid(); g_hint_n = 1;
    g_hint = H.create(m, g_hint_tids, (size_t)g_hint_n, target); g_hint_target = target;
    LOG("[perf] ADPF session %s (target %.2f ms, thread %d; GPU time %s, load increases %s)", g_hint ? "open" : "refused", target / 1e6, g_hint_tids[0],
        H.report2 ? "reported" : "not reported", H.increase ? "signalled" : "not signalled");
}
// The other threads that do frame work: the presenting thread is the game's render thread, and its main thread (the simulation) and job workers set
// the pace as much. Every 300 frames the threads that used at least 15% of a core since the last look join the session (up to 5 besides the
// presenting one), the ones that went idle leave it. Without them NEO's main thread ran on mid cores at 1.9 of 3.5 GHz and its bursts made
// 45 to 80 ms frames. Needs APerformanceHint_setThreads (Android 14)
static uint64_t task_ticks(int tid) {
    char p[64], b[512]; snprintf(p, sizeof p, "/proc/self/task/%d/stat", tid);
    FILE *f = fopen(p, "r"); if (!f) return 0;
    size_t n = fread(b, 1, sizeof b - 1, f); fclose(f); b[n] = 0;
    char *c = strrchr(b, ')'); if (!c) return 0;
    unsigned long long ut = 0, st = 0; int field = 2;
    for (char *t = c + 1; *t && field < 15; t++) if (*t == ' ') { field++; if (field == 14) ut = strtoull(t + 1, NULL, 10); else if (field == 15) st = strtoull(t + 1, NULL, 10); }
    return ut + st;
}
static void hint_threads_scan(int32_t self) {
    static struct { int tid; uint64_t ticks; } prev[512]; static int np; static int64_t last;
    int64_t now = perf_now(); double secs = last ? (now - last) / 1e9 : 0; last = now;
    DIR *d = opendir("/proc/self/task"); if (!d) return;
    struct { int tid; uint64_t used; } cur[512]; int nc = 0; struct dirent *e;
    while ((e = readdir(d)) && nc < 512) { int tid = atoi(e->d_name); if (tid <= 0) continue; cur[nc].tid = tid; cur[nc].used = task_ticks(tid); nc++; }
    closedir(d);
    int32_t pick[8]; int npick = 0; pick[npick++] = self;
    if (secs > 0) {
        long hz = sysconf(_SC_CLK_TCK); double need = 0.15 * secs * (double)(hz > 0 ? hz : 100);
        for (int k = 0; k < 5; k++) {   // the busiest first
            int best = -1; uint64_t bu = 0;
            for (int i = 0; i < nc; i++) {
                if (cur[i].tid == self) continue;
                int taken = 0; for (int j = 0; j < npick; j++) taken |= pick[j] == cur[i].tid; if (taken) continue;
                uint64_t was = 0; for (int j = 0; j < np; j++) if (prev[j].tid == cur[i].tid) { was = prev[j].ticks; break; }
                uint64_t u = cur[i].used > was ? cur[i].used - was : 0;
                if (was && u >= need && u > bu) { bu = u; best = i; }
            }
            if (best < 0) break;
            pick[npick++] = cur[best].tid;
        }
    }
    np = 0; for (int i = 0; i < nc; i++) { prev[np].tid = cur[i].tid; prev[np].ticks = cur[i].used; np++; }
    if (!g_hint || !H.set_threads) return;
    int same = npick == g_hint_n; for (int i = 0; same && i < npick; i++) { int in = 0; for (int j = 0; j < g_hint_n; j++) in |= g_hint_tids[j] == pick[i]; same = in; }
    if (same) return;
    if (H.set_threads(g_hint, pick, (size_t)npick)) { LOG("[perf] ADPF: the session refused threads"); return; }
    memcpy(g_hint_tids, pick, sizeof(int32_t) * (size_t)npick); g_hint_n = npick;
    char l[160]; size_t o = 0; for (int i = 0; i < npick; i++) o += snprintf(l + o, sizeof l - o, " %d", pick[i]);
    LOG("[perf] ADPF session threads:%s", l);
}

// DM_PIN_REPLAY (start-up): the replay thread (DM_NVN_ASYNC, hle_nvn.c replay_main) kept to the fastest cores. prime: the cores of the highest maximum clock
// (a Snapdragon 8+ Gen 1's Cortex-X2), big: every core above the lowest maximum clock. Left to the scheduler, Unicorn Overlord's battle map replay took
// 13 to 20 ms a frame from run to run with the same ~3,500 draws
static long core_mhzs(long *mhz, long *hi, long *lo) {   // each core's highest clock; returns the core count (up to 32)
    long n = sysconf(_SC_NPROCESSORS_CONF); if (n > 32) n = 32; *hi = *lo = 0;
    for (long c = 0; c < n; c++) { char p[96]; snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%ld/cpufreq/cpuinfo_max_freq", c); FILE *f = fopen(p, "r"); mhz[c] = 0;
        if (f) { if (fscanf(f, "%ld", &mhz[c]) != 1) mhz[c] = 0; fclose(f); } mhz[c] /= 1000; if (mhz[c] > *hi) *hi = mhz[c]; if (mhz[c] && (!*lo || mhz[c] < *lo)) *lo = mhz[c]; }
    return n;
}
// DM_GAME_CORES=perf (live, read every 60 presents): the presenting thread (the replay) kept off the cores of the highest clock; 0 or unset: any core.
// Rise, Galaxy S25: on the prime cores the replay heated the AP, and SDHMS capped prime and performance cores alike (1.7 / 1.8 GHz); with the ceilings up
// it ran on the performance cores at 2.7 GHz, 57% busy, the prime cores idle
static void game_cores(void) {
    static int cur; const char *e = getenv("DM_GAME_CORES"); int want = e && !strcmp(e, "perf");
    if (want == cur) return;
    long mhz[32], hi, lo, n = core_mhzs(mhz, &hi, &lo); cpu_set_t set; CPU_ZERO(&set);
    for (long c = 0; c < n; c++) if (!want || (mhz[c] && mhz[c] < hi)) CPU_SET(c, &set);
    cur = want;   // (once per change, refused or not: no retry every 60 presents)
    if (!CPU_COUNT(&set) || sched_setaffinity(0, sizeof set, &set)) { LOG("[perf] DM_GAME_CORES=%s: not applied (%s)", e ? e : "", CPU_COUNT(&set) ? strerror(errno) : "no core below the highest clock"); return; }
    LOG("[perf] presenting thread on %s (%d cores)", want ? "the cores below the highest clock" : "any core", CPU_COUNT(&set));
}
void dm_perf_replay_thread(void) {
    const char *e = getenv("DM_PIN_REPLAY"); if (!e || !*e || !strcmp(e, "0")) return;
    int prime = !strcmp(e, "prime"); long mhz[32], hi, lo, n = core_mhzs(mhz, &hi, &lo);
    if (!hi || hi == lo) { LOG("[perf] DM_PIN_REPLAY: the cores' clocks are unknown or all alike, not pinned"); return; }
    cpu_set_t set; CPU_ZERO(&set); char l[96]; size_t o = 0;
    for (long c = 0; c < n; c++) if (prime ? mhz[c] == hi : mhz[c] > lo) { CPU_SET(c, &set); o += snprintf(l + o, sizeof l - o, " %ld", c); }
    if (sched_setaffinity(0, sizeof set, &set)) { LOG("[perf] DM_PIN_REPLAY: sched_setaffinity refused"); return; }
    LOG("[perf] replay thread on CPUs%s (%s, up to %ld MHz)", l, prime ? "prime" : "big", hi);
}

static int64_t g_work_start;
static _Atomic int g_therm_hot;   // (therm_step, below: the thermal step holds a pinned 60 fps at 48 and a pinned 40 at 30)
// ---- adaptive frame rate: when the frames do not fit the period the game asks for, presentation steps to a longer one the display divides evenly
// (60 → 40 → 30 fps; 40 asks the display for 120 Hz), and back when they fit the shorter one with room; a steady rate instead of alternating
// one-vsync and two-vsync frames. DM_ADAPTIVE_FPS=0 keeps the game's own period.
static const int64_t STEPS[] = {16666667, 25000000, 33333333, 20833333};   // 60, 40, 30 fps: the ladder (NLADDER); 48 fps only pinned (DM_FPS_PIN=48)
enum { NLADDER = 3 };
static int g_step = 0, g_adapt = -1; static int64_t g_work_hist[64]; static int g_nwork;
static int64_t g_last_change, g_last_up, g_up_hold = 2000000000; static int g_ok_frames; static uint64_t g_game_period;   // the period the game asks for, before the adaptive step
static int64_t work_pct(int q) {   // the q-th percentile of the last 64 frames' work
    int n = g_nwork < 64 ? g_nwork : 64; if (n < 16) return 0;
    int64_t v[64]; memcpy(v, g_work_hist, sizeof(int64_t) * (size_t)n);
    for (int i = 1; i < n; i++) { int64_t x = v[i]; int j = i - 1; while (j >= 0 && v[j] > x) { v[j + 1] = v[j]; j--; } v[j + 1] = x; }
    return v[(n * q) / 100];
}
static int64_t work_p95(void) { return work_pct(95); }
uint64_t dm_present_period_adapt(uint64_t period) {
    if (g_adapt < 0) { const char *e = getenv("DM_ADAPTIVE_FPS"); g_adapt = !(e && !atoi(e)); }
    if (!g_adapt || !period) return period;
    g_game_period = period;
    int64_t want = STEPS[g_step];
    return (uint64_t)want > period ? (uint64_t)want : period;   // never faster than the game asks
}
// The presentation step as a frame rate (60, 40, 30), for the game's own frame limit (hle_fpslock.cumul.c): 0 without the adaptive rate
int dm_perf_fg_suspended(void) { return atomic_load_explicit(&g_therm_hot, memory_order_relaxed); }
int dm_perf_step_fps(void) { if (g_adapt <= 0) return 0; return g_step == 0 ? 60 : g_step == 1 ? 40 : g_step == 2 ? 30 : 48; }
static int fps_pin(void) {   // a DM_CTL "env DM_FPS_PIN=40" line holds that step (60, 40 or 30; anything else lets the rate adapt again): tests
    static unsigned k; static int pin = -1; if (k++ % 30) return pin;
    // DM_FG (live, gfx_vk_present.c fg.h): frame generation holds the game at DM_FG_FPS (30, or 40 with the window at 120 Hz) whatever DM_FPS_PIN says, and predicts the frames between
    const char *g = getenv("DM_FG"); int fg = g && atoi(g) > 0;
    const char *e = getenv(fg ? "DM_FG_FPS" : "DM_FPS_PIN"); int v = e ? atoi(e) : 0; if (fg && v != 40) v = 30;
    int st = v == 60 ? 0 : v == 40 ? 1 : v == 30 ? 2 : v == 48 ? 3 : -1;
    static int was_fg; if (st != pin || fg != was_fg) { pin = st; was_fg = fg; LOG("[perf] adaptive frame rate %s at %d fps%s", st < 0 ? "free again" : "pinned", v, fg ? " (frame generation)" : ""); }
    return pin;
}
// The frame's replay and GPU time (gfx_vk_present.c, before dm_perf_frame): the rate is judged on the largest of them and the presenting thread's work. With the
// replay on a thread of its own (DM_NVN_ASYNC) Xenoblade Chronicles 3's presenting thread worked ~8 ms a frame, the rate stepped up to 40 fps for frames
// of ~24 ms GPU time, and the display's switch to 120 Hz and the missed frames made 80-550 ms frames
static int64_t g_frame_cost, g_frame_gpu, g_frame_replay;
static int64_t g_gpu_hist[64]; static unsigned g_ngpu;   // (therm_step: the GPU's time of the last 64 frames)
// gpu_ns: the GPU work done (ADPF, the rate); gpu_control_ns: that plus the frame generation's cost while the T4 holds it off (the dynamic resolution and the T4's way back)
void dm_perf_frame_cost(int64_t replay_ns, int64_t gpu_ns, int64_t gpu_control_ns) { g_frame_replay = replay_ns; g_frame_cost = replay_ns > gpu_ns ? replay_ns : gpu_ns; g_frame_gpu = gpu_ns; g_gpu_hist[g_ngpu++ % 64] = gpu_control_ns; }
// DM_DYNRES (live, read every 60 presents): RE Engine's own render scale (via.render.Renderer ImageQualityRate, written by hle_fpslock.c re_scale_tick). The game renders
// its scene (1344x756 docked) at that scale and scales it to its output itself, after its TAA. It makes its scene targets again at the scaled size (gfx_vk_exec.c rise_scene). 0 or unset: never touched (the
// game's 1.0). 1: automatic, one step (1.0, 0.8) at a time, on the frames' GPU time at the ceiling clock (the time times the clock over
// its ceiling, read every 60 presents: at 48 fps or with the GPU not the limit the governor lowers the clock and the time grows). Down when the median of the last 16
// passes 96% of the pinned period (60 fps whatever the thermal step holds) for 30 readings and 4 of the last 64 frames missed the display, both for 120 readings in a row (2 s); up after 300 frames when the 90th percentile of the last 64, grown by the share of the
// frame that follows the pixels, fits in 92%. Nothing is judged in the first 45 frames after a change or a load (the GPU time arrives 2-7 frames late, the targets
// are made again), and a load keeps the level (the game writes 0.1 while loading and 1.0 after; the level is written again). 2026-11-25, own6, hot village: 0.8
// cut 6% of the GPU cycles for 36% fewer pixels (a pixel share of ~0.17; DYN_FPIX takes 0.35, on the safe side); the first version (klark231's mhrise-recomp rule,
// a mean of 8 over 91%, 30 frames apart, up on the worst of 64 times the pixel ratio) went 1.0 -> 0.733 in 2 s on the frames a load or the 48 fps clock made
// slow, and never back up at 832 MHz. While automatic and not at its last step, a thermal step for late frames waits only while the GPU is over (therm_step):
// late frames with the GPU fitting (the game's threads, a hunt on the CPU) step to 48 as without the scale. 0.5-0.99: that fixed scale (ABBA).
// 2026-11-25 22h, own7, village at 967 MHz: the scene grew heavier for ~5 s, and the median over (17.2 ms "of GPU", which counts submits that overlap, with 60 fps on
// screen) took it 1.0 -> 0.733 -> 1.0 in 8 changes over 30 s, each a 50-120 ms frame (the targets made again) and no frame missed before the first; a step of
// 0.933 cut ~1.5%. Hence the frames missed on screen as well, and fewer, larger steps. DYN_FPIX 0.25: 0.35 held 0.8 at 832 MHz where 1.0 fits (dyn-sim.py)
// 2026-11-26 21h, own9, village at 734 MHz: 8 downs in 38 min, every one on a spike under a second (4 of 64 missed, the median at 16.2-20.3 ms), each an 80-99 ms frame and
// most followed by an up: the change cost more frames than the spike. Replayed on the session's frames, a hold of 1 s or more steps down on none of them; own8
// session (state 4) went on missing 10-14 of 64 after its first steps, which a hold of 2 s still follows. DYN_HELD
// 2026-12-01 own43 morning (village, thermal 1-2, the ceiling falling): 8 changes in 2.5 min, 1.0 -> 0.8 -> 0.733 and back up 5 s after each step down
// as the player crossed a lighter stretch (GPU median 11-14 ms), down again on the heavy one; 0.733 still took ~18 ms. Each change is a hitch. Since: two
// levels (0.733 gave ~3% more than 0.8 for one more change), up only after DYN_UP_AFTER frames (10 s), and a step down within DYN_BOUNCE of the last step
// up doubles that wait, to DYN_UP_MAX; DYN_UP_MAX frames at one level bring it back to DYN_UP_AFTER
// 3 levels with a gentle preventive intermediate step (0.90: -19% pixels, virtually indistinguishable on 6.2" while relieving GPU/heat before throttling)
static const float DYN_RATE[] = {1.0f, 0.90001f, 0.80001f}; enum { DYN_N = 3 };
static float g_dyn_mode;   // 0 off, 1 automatic, else the fixed scale
static int g_dyn_level, g_dyn_logged, g_dyn_over; static unsigned g_dyn_seen, g_dyn_since = 1000, g_dyn_changes;
static _Atomic int g_dyn_force;   // therm_step: frames late with frame generation, one level down before the generation is suspended
static _Atomic int g_dyn_floor;   // therm_step: the lowest level allowed while hot (DM_DYN_HOT)
static _Atomic int g_therm_last_st = -1;
static double g_dyn_clk = 1;   // the GPU clock over its ceiling (dyn_read_env)
enum { DYN_SETTLE = 45, DYN_UP_AFTER = 600, DYN_BOUNCE = 3600, DYN_UP_MAX = 7200, DYN_OVER_N = 30, DYN_MISSED = 4, DYN_HELD = 90 };
static const double DYN_FPIX = 0.25;
static unsigned g_dyn_up_wait = DYN_UP_AFTER;   // frames at a level before a step up (see DYN_RATE)
static int shown_missed(void);
static int dyn_auto(void) { return g_dyn_mode == 1.0f; }
static void dyn_read_env(void) { const char *e = getenv("DM_DYNRES"); float v = e ? (float)atof(e) : 0; g_dyn_mode = v == 1.0f || (v >= 0.5f && v < 1.0f) ? v : 0;
    if (!dyn_auto()) return;
    double cur = 0, max = 0; FILE *f;
    if ((f = fopen("/sys/class/kgsl/kgsl-3d0/devfreq/cur_freq", "r"))) { if (fscanf(f, "%lf", &cur) != 1) cur = 0; fclose(f); }
    if ((f = fopen("/sys/class/kgsl/kgsl-3d0/devfreq/max_freq", "r"))) { if (fscanf(f, "%lf", &max) != 1) max = 0; fclose(f); }
    g_dyn_clk = cur > 0 && max > 0 && cur < max ? cur / max : 1; }
static int cmp_i64(const void *a, const void *b) { int64_t x = *(const int64_t *)a, y = *(const int64_t *)b; return (x > y) - (x < y); }
// the controller's rule on the GPU times at the ceiling clock, newest first (v[0..63]), the frames since the last change and the level: the next level
// (over_n: the evaluations in a row with the median over, so that the noise of a GPU that fits does not step down; dyn-sim.py checks the rule on the 2026-11-25 numbers)
static int dyn_next(const int64_t *v, const int64_t *vraw, unsigned since, int level, int64_t per, int missed, int64_t *med_out, int64_t *raw_med_out, int *over_n, int *held) {
    int64_t a[64], ar[64];
    memcpy(a, v, 16 * sizeof *a); qsort(a, 16, sizeof *a, cmp_i64); int64_t med = (a[7] + a[8]) / 2; if (med_out) *med_out = med;
    memcpy(ar, vraw, 16 * sizeof *ar); qsort(ar, 16, sizeof *ar, cmp_i64); int64_t rmed = (ar[7] + ar[8]) / 2; if (raw_med_out) *raw_med_out = rmed;
    if (since < DYN_SETTLE) { *over_n = *held = 0; return level; }
    int warm = atomic_load(&g_therm_last_st) >= 1;
    // Step down if ceiling-scaled GPU > 96% OR actual GPU > 88% (catches FG/throttled GPU before p95 crosses 33.3 ms and drops frames)
    int hot_over = rmed > per * 88 / 100 && (missed >= DYN_MISSED || warm);
    int over = med > per * 96 / 100 || hot_over;
    *over_n = over ? *over_n + 1 : 0;
    *held = *over_n >= DYN_OVER_N && (missed >= DYN_MISSED || (hot_over && warm)) ? *held + 1 : 0;
    if (*held >= DYN_HELD) { *over_n = *held = 0; return level + 1 < DYN_N ? level + 1 : level; }
    if (over) return level;
    if (level > 0 && since >= g_dyn_up_wait) {
        memcpy(a, v, 64 * sizeof *a); qsort(a, 64, sizeof *a, cmp_i64);
        memcpy(ar, vraw, 64 * sizeof *ar); qsort(ar, 64, sizeof *ar, cmp_i64);
        double r = (double)DYN_RATE[level - 1] / DYN_RATE[level], grow = 1.0 + DYN_FPIX * (r * r - 1.0);
        if ((double)a[57] * grow < (double)per * 0.90 && (double)ar[57] * grow < (double)per * 0.88) return level - 1;
    }
    return level;
}
float dm_perf_dynres_rate(int loading, unsigned *changes) {   // the scale to write this present, or -1: leave the game's
    if (changes) *changes = g_dyn_changes;
    if (!dyn_auto()) { g_dyn_seen = g_ngpu; g_dyn_since = 0; g_dyn_over = 0; }   // back to automatic from off or a fixed scale: a change, settled first (2026-11-25: the fixed time counted as settled)
    if (g_dyn_mode == 0) { g_dyn_level = 0; return -1.0f; }
    if (!dyn_auto()) return g_dyn_mode;
    if (loading) { g_dyn_since = 0; g_dyn_over = 0; g_dyn_seen = g_ngpu; return -1.0f; }   // (0.1 while loading is the game's; it writes 1.0 after, and the level goes back)
    unsigned n = g_ngpu; if (n == g_dyn_seen) return DYN_RATE[g_dyn_level];
    g_dyn_since += n - g_dyn_seen; g_dyn_seen = n;
    if (n < 64) return DYN_RATE[g_dyn_level];
    int pp = fps_pin(); int64_t per = STEPS[pp > 0 && pp < 4 ? pp : 0];
    int64_t v[64], vraw[64];
    for (unsigned k = 0; k < 64; k++) { int64_t raw = g_gpu_hist[(n - 1 - k) % 64]; vraw[k] = raw; v[k] = (int64_t)(raw * g_dyn_clk); }
    if (g_dyn_since >= DYN_UP_MAX) g_dyn_up_wait = DYN_UP_AFTER;   // long at one level: the bounce is over
    static int over_n, held; int64_t med, rmed; int missed = shown_missed(), level = dyn_next(v, vraw, g_dyn_since, g_dyn_level, per, missed, &med, &rmed, &over_n, &held);
    if (atomic_exchange(&g_dyn_force, 0) && g_dyn_level + 1 < DYN_N) { level = g_dyn_level + 1; over_n = held = 0; }
    int fl = atomic_load(&g_dyn_floor);
    if (level < fl) { level = fl; over_n = held = 0; }
    g_dyn_over = g_dyn_since >= DYN_SETTLE && (med > per * 96 / 100 || rmed > per * 88 / 100);
    if (level != g_dyn_level) {
        uint64_t vk_replay_frame_id(void);
        if (g_dyn_logged++ < 200) LOG("[perf] dynamic resolution: x%.3f -> x%.3f (scene ~%dx%d), GPU median %.1f ms (raw %.1f ms, clock %.0f%%) against %.1f, %d of 64 frames missed the display, floor %d; replay frame %llu",
                                      DYN_RATE[g_dyn_level], DYN_RATE[level], (int)(1344 * DYN_RATE[level]), (int)(756 * DYN_RATE[level]), med / 1e6, rmed / 1e6, g_dyn_clk * 100, per / 1e6, missed, fl, (unsigned long long)vk_replay_frame_id());
        static unsigned last_up;   // g_ngpu at the last step up
        if (level > g_dyn_level && last_up && n - last_up < DYN_BOUNCE) { g_dyn_up_wait = g_dyn_up_wait * 2 > DYN_UP_MAX ? DYN_UP_MAX : g_dyn_up_wait * 2;
            LOG("[perf] dynamic resolution: down again %u frames after going up; the next step up waits %u frames", n - last_up, g_dyn_up_wait); }
        if (level < g_dyn_level) last_up = n;
        g_dyn_level = level; g_dyn_since = 0; g_dyn_changes++;
    }
    return DYN_RATE[g_dyn_level];
}
// The frame's work to the CPU hint: with the GPU's time where Android 15 takes it, and a load increase signalled (Android 16) when 3 frames in a row run over
// the period, at most every 0.5 s: the clocks then follow the whole frame and not only its CPU half. (Super Mario Odyssey on the Red Magic Astra fell from 60
// to 30-45 fps with the GPU at 222-443 MHz in the same scene; that device's GPU clock moved only with its FULL performance mode or its game menu, hints or not)
// pq: the wait for the present thread, left out of the CPU time where the GPU's time goes beside it (blocked, not CPU work); pace: the part of it that is a
// longer step's pacing, left out of the work judged over the period (counted, every frame at 40 or 30 fps was over the game's period and signalled)
__attribute__((weak)) uint64_t dm_re_sleep_take_ns(void) { return 0; }
static void hint_report(int64_t w, int64_t pq, int64_t re_sleep, int64_t now, int64_t target) {
    int64_t cpu_ns = w > pq ? w - pq : 0;
    int64_t gpu_ns = g_frame_gpu > 0 ? g_frame_gpu : 0;
    int64_t tot_ns = w;
    // Under RE Engine's internal 30 fps limiter, the game sleeps ~24 ms inside the frame (not in g_pace). Subtracting that sleep keeps ADPF from
    // thinking CPU is 100% loaded every frame and firing false CPU boosts (own53: 86-91 CPU hints in 10 min); keep at least replay_ns for the async replay thread.
    if (g_adpf_sub_resleep && re_sleep > 0) {
        cpu_ns = cpu_ns > re_sleep ? cpu_ns - re_sleep : 0;
        if (g_frame_replay > cpu_ns) cpu_ns = g_frame_replay;
        tot_ns = cpu_ns > gpu_ns ? cpu_ns : gpu_ns;
        if (tot_ns < 1000000) tot_ns = 1000000;
    }
    static unsigned reports, rejected, cpu_hints, gpu_hints;
    static int64_t last_hint;
    static bool cpu_high, gpu_high;
    static unsigned cpu_over, gpu_over;
    if (H.report2) {
        AWorkDuration *d = g_wd;
        H.wd_start(d, now - tot_ns);
        H.wd_total(d, tot_ns);
        H.wd_cpu(d, cpu_ns);
        H.wd_gpu(d, gpu_ns);
        int result = H.report2(g_hint, d);
        reports++;
        if (result) {
            if (++rejected <= 5) LOG("[perf] ADPF detailed report rejected (%d)", result);
            H.report(g_hint, tot_ns);
        }
        if (reports % 600 == 0)
            LOG("[perf] ADPF detailed reports %u rejected %u; workload hints CPU %u GPU %u",
                reports, rejected, cpu_hints, gpu_hints);
    } else H.report(g_hint, tot_ns);

    int gpct = g_adpf_gpu_pct, glow = gpct > 10 ? gpct - 10 : gpct;
    if (cpu_ns < target * 95 / 100) cpu_high = false;
    if (gpu_ns && gpu_ns < target * glow / 100) gpu_high = false;
    cpu_over = cpu_ns > target * 105 / 100 ? cpu_over + (cpu_over < 3) : 0;
    gpu_over = gpu_ns > target * gpct / 100 ? gpu_over + (gpu_over < 3) : 0;
    bool cpu = !cpu_high && cpu_over == 3;
    bool gpu = !gpu_high && gpu_over == 3;
    if (!H.increase || !(cpu || gpu) || now - last_hint <= 500000000ll) return;

    // Sustained work is handled by duration reports. Notify only when demand rises.
    last_hint = now;
    int result = H.increase(g_hint, cpu, gpu, "work crossed its frame budget");
    if (!result) {
        cpu_high |= cpu;
        gpu_high |= gpu;
        cpu_hints += cpu;
        gpu_hints += gpu;
    }
}
// The frames' time on screen (hle_nvn.c, 8 presents late; ms, -1 = discarded by the system, 0 = no reading): a frame shown longer than 1.5 periods of the step,
// or discarded, missed the display. Work over the period alone does not mean that: the swapchain holds a frame or two, so a frame a little over the period
// still reaches its vsync. Viractal at 60 fps (FPSLocker's unlock) stepped down to 40 on p90 work of 17.5-17.7 ms while it dropped 0-10 of 300 frames on
// screen at 60 with the rate held (DM_ADAPTIVE_FPS=0; work p50 6 ms, GPU 5-11 ms), and the player saw the counter fall into the 30s whenever the pieces moved
static uint8_t g_late[64], g_miss[64]; static int g_nshown; static unsigned g_held_back;   // miss: shown a vsync or more after its time (therm_step)
// With display times (vk_refresh_ms) the intervals are whole vsyncs, and 1.5 periods sat on a vsync boundary at 60 fps on 120 Hz (25.0 ms against 25.0): the limit
// moves a quarter refresh past it, so the same frames count as with the hand-over times before. A stricter period + half a refresh counted every one-vsync miss:
// Unicorn Overlord's opening then showed 70-157 of 300 frames at 25 ms and stepped to 40 fps, where it had held 60 (about 50-54 fps on screen)
__attribute__((weak)) double vk_refresh_ms(void) { return 0; }
__attribute__((weak)) void dm_ksync_report(void) {}   // (hle_thread.cumul.c)
__attribute__((weak)) void dm_gate_report(void) {}   // (hle.cumul.c)
// A frame the game itself asked to hold longer (its present interval) is judged against that hold. Super Mario Bros. Wonder sets interval 2 for the frame after one
// that ran long (its own controller, main+0xcfd24) and 1 again: 133 times in 50 s of its first level, and those 33.3 ms frames counted as late (29-36 of 64) stepped
// the rate down to 40 fps, where the paced frames ran longer still in the game's own measure and it asked for interval 2 more often
__attribute__((weak)) double dm_nvn_present_hold_ms(void) { return 0; }
// The frames generated in between (gfx_vk_present.c, Vulkan's confirmations): late = a vsync or more past their desired time. The real frames' intervals above stay
// regular at 30 when only the generated ones slip (60 -> 45 on screen), so with frame generation shown_missed takes the larger. Forgotten after 16 real frames
// without a generated one (calibration, a menu, the T4's suspension): an old count would stand for frames no longer made
static uint8_t g_fgmiss[64]; static int g_nfg, g_fg_quiet;
void dm_perf_fg_shown(int late) { g_fgmiss[g_nfg++ % 64] = late != 0; g_fg_quiet = 0; }
static int fg_missed(void) {   // of the last 64 generated frames, how many came a vsync or more late; -1 without readings
    int n = g_nfg < 64 ? g_nfg : 64, m = 0; if (n < 32) return -1;
    for (int i = 0; i < n; i++) m += g_fgmiss[i];
    return m * 64 / n;
}
void dm_perf_present(double iv_ms) {
    if (++g_fg_quiet > 16) g_nfg = 0;
    if (iv_ms == 0) return;
    double r = vk_refresh_ms(), hold = dm_nvn_present_hold_ms(), per = STEPS[g_step] / 1e6, lim = (hold > per ? hold : per) * 1.5 + r / 4;
    int i = g_nshown++ % 64; g_late[i] = iv_ms < 0 || iv_ms > lim; g_miss[i] = iv_ms < 0 || iv_ms > (hold > per ? hold : per) + (r > 0 ? r / 2 : per / 4);
}
static int shown_late(void) {   // of the last 64 frames on screen, how many missed the display; -1 without readings (a device that gives no present times)
    int n = g_nshown < 64 ? g_nshown : 64, m = 0; if (n < 32) return -1;
    for (int i = 0; i < n; i++) m += g_late[i];
    return m * 64 / n;
}
static int shown_missed(void) {   // of the last 64 frames on screen, how many came a vsync or more late (at 60 fps on 120 Hz: shown 25 ms); -1 without readings
    int n = g_nshown < 64 ? g_nshown : 64, m = 0, f = fg_missed();   // (and the generated frames', the larger)
    if (n < 32) return f;
    for (int i = 0; i < n; i++) m += g_miss[i];
    m = m * 64 / n; return f > m ? f : m;
}
static void adapt_frame(int64_t work, int64_t now) {
    // A long frame in which the replay and the GPU did next to nothing is a load (a loading screen, the game reading files on its main thread), not a frame the
    // rate could fit: it is not judged. Hades II's room changes gave ~10 frames of 28-680 ms with 0.3-0.4 ms of GPU work, the rate stepped down to 40 fps,
    // and each fight began at 40 until it climbed back 4 s later
    if (g_frame_cost > 0 && g_frame_cost < 1500000 && work > STEPS[g_step]) return;
    if (g_frame_cost > work) work = g_frame_cost;
    if (!g_adapt) return;
    g_work_hist[g_nwork++ % 64] = work;
    { static unsigned k; if (++k % 600 == 0) LOG("[perf] adaptive frame rate: %.0f fps, frame work p50 %.1f / p90 %.1f / p95 %.1f ms (last %.1f ms); late on screen %d of 64, step-downs held back %u", 1e9 / STEPS[g_step], work_pct(50) / 1e6, work_pct(90) / 1e6, work_p95() / 1e6, work / 1e6, shown_late(), g_held_back); }
    int pin = fps_pin(); if (g_therm_hot) pin = pin == 0 ? 3 : pin == 1 ? 2 : pin;   // (T4, therm_step: 60 → 48 (the S25's 48 Hz mode), 40 → 30)
    if (pin >= 0) { if (g_step != pin) { g_step = pin; g_last_change = now; g_nshown = 0; } return; }
    // Judged on the 90th percentile of the last 64 frames' work, from 4 s after a change: the GPU and CPU clocks take a few seconds to rise for a shorter
    // period, and with the 95th percentile against 95% of the period NEO's crowd fell back from 40 to 30 fps within 2 s every time, though pinned at
    // 40 it held 24.4 ms frames (p90 work 24.9 ms, p95 frame time 34-36 ms: no worse than its 30 fps p95 of 35-37 ms)
    if (g_step >= NLADDER) { g_step = 1; g_last_change = now; g_nwork = 0; g_nshown = 0; return; }   // unpinned from 48: back on the ladder at 40
    if (now - g_last_change < 4000000000ll) return;
    int64_t p90 = work_pct(90); if (!p90) return;
    int nsteps = NLADDER;
    if (g_step + 1 < nsteps && p90 > STEPS[g_step] * 105 / 100) {
        // only when the frames miss the display too: at least 1 in 10 of the last 64 on screen (as the 90th percentile), or no readings to tell
        int late = shown_late(); if (late >= 0 && late < 7) g_held_back++;   // veto only the downshift: the chosen upshift percentile may still fit
        else {
            // back down soon after a step up: the next try waits twice as long (up to a minute), so the rate does not swing between two steps
            if (g_last_up && now - g_last_up < 10000000000ll) { g_up_hold = g_up_hold * 2 > 60000000000ll ? 60000000000ll : g_up_hold * 2; }
            g_step++; g_last_change = now; g_nwork = 0; g_nshown = 0; g_ok_frames = 0; LOG("[perf] adaptive frame rate: %.0f fps (frames p90 %.1f ms, late on screen %d of 64)", 1e9 / STEPS[g_step], p90 / 1e6, late); return; }
    }
    // Back up when the frames would fit the shorter period even at the clocks they get now: those clocks drop with the slack of the longer one (Viractal's board
    // took 14-16 ms a frame at 40 fps, p90 15.6, and 10-11 ms with 0 frames late at 60). A step up that does not fit shows on screen and steps back down (above)
    // DM_ADAPT_UP_PCT (start-up, default 90): the percentile of frame work judged for a step up. At the longer period the clocks drop and the work grows:
    // Unicorn Overlord's opening held 60 fps with 1-2 of 64 frames late, but once a load stepped it down to 40 its p90 stayed at 21-25 ms and it never went back
    // up (p50 14-15 ms). With 50 it tries the shorter period again; a try that does not fit misses the display and steps back down, and the next waits twice as long
    static int up_pct = -1; if (up_pct < 0) { const char *e = getenv("DM_ADAPT_UP_PCT"); up_pct = e && atoi(e) > 0 && atoi(e) < 100 ? atoi(e) : 90; }
    if (g_step > 0 && (up_pct == 90 ? p90 : work_pct(up_pct)) < STEPS[g_step - 1]) { if (++g_ok_frames > 120 && now - g_last_change >= g_up_hold) { g_step--; g_last_change = g_last_up = now; g_nwork = 0; g_nshown = 0; g_ok_frames = 0; LOG("[perf] adaptive frame rate: %.0f fps (frames p90 %.1f ms)", 1e9 / STEPS[g_step], p90 / 1e6); } }
    else g_ok_frames = 0;
}
// hle_nvn.c, the first acquire after a present, right after its pacing wait. A frame's work is the time between two presents less that wait: what the
// render thread waited for besides the pacing (the game's main thread, its own syncs) is the frame's work too, or the hint would never ask for
// the clock a slow main thread needs
// pq_ns: the wait for the present thread (hle_nvn.c), left out of the work the adaptive rate judges (at 40 or 30 fps it is the longer period's pace, and counted
// it held the rate down for good) but kept in the work the CPU hint gets (with the replay on its own thread it is the replay's and the GPU's time as well:
// left out, Super Mario Odyssey's hint saw light frames and the clocks stayed at 1-2 GHz). At 60 fps it is not a pace but the display or the swapchain
// holding the frames back, and it stays in the work, or the rate could not step down for it
static int64_t g_prev_present, g_pace, g_pq;
void dm_perf_frame_start(uint64_t pace_ns, uint64_t pq_ns) { g_work_start = perf_now(); g_pace = (int64_t)pace_ns; g_pq = (int64_t)pq_ns; }
// Android's thermal headroom (AThermal_getThermalHeadroom, API 31): 1.0 is where the device starts to throttle (SEVERE). Read every 60 presents as the 10 s
// forecast (the call is allowed about once a second), logged every 300 with the thermal status: to see Samsung's SDHMS coming before it cuts.
// Thermal step (T4): pinned at 60 fps the rate goes to 48, pinned at 40 to 30, when the status reaches SEVERE (3), or when the pinned rate no longer holds at
// status 2: 16 or more of the last 64 frames a vsync or more late on screen, 5 readings running (one every 60 presents). Back 30 s after the status fell to 2
// or less (a SEVERE step); a status-2 step goes back 20 s after the status fell to 1 or less, or once the GPU fits the pinned rate again for 10 s (its time
// over the last 64 frames, p90, scaled to the GPU's ceiling clock, under 85% of the pinned period), after at least 30 s stepped down, doubled (up to 4 min)
// each time it steps down again within a minute of going back. The forecast only goes to the log: a step on a 10 s forecast of 0.95 held a cooled 60 fps hunt
// at 48 for 10 minutes at status 2 (2026-11-13 19h15). Counting only frames 1.5 periods late (27 ms) never stepped: on 2026-11-14 07h30, at status 2 with the
// GPU held at 443 MHz (17.4 ms a frame), 32% of the frames were shown at 25 ms and none later, 54-55 fps with an uneven cadence where 48 is an even one
static int64_t gpu_fit_ns(void) {   // the last 64 frames' GPU time, p90, at the GPU's ceiling clock; 0 without readings
    int n = g_ngpu < 64 ? (int)g_ngpu : 64; if (n < 32) return 0;
    int64_t v[64]; memcpy(v, g_gpu_hist, sizeof v);
    for (int a = 1; a < n; a++) for (int b = a; b > 0 && v[b - 1] > v[b]; b--) { int64_t x = v[b]; v[b] = v[b - 1]; v[b - 1] = x; }
    double cur = 0, max = 0; FILE *f;
    if ((f = fopen("/sys/class/kgsl/kgsl-3d0/devfreq/cur_freq", "r"))) { if (fscanf(f, "%lf", &cur) != 1) cur = 0; fclose(f); }
    if ((f = fopen("/sys/class/kgsl/kgsl-3d0/devfreq/max_freq", "r"))) { if (fscanf(f, "%lf", &max) != 1) max = 0; fclose(f); }
    int64_t p90 = v[n * 9 / 10]; return cur > 0 && max > 0 ? (int64_t)(p90 * cur / max) : p90;
}
// 2026-11-15: SEVERE (3) alone no longer steps. In a hunt the status sat at 3 for 14 minutes with the ceilings high (GPU 915-1,200 MHz, the prime core 4.47 GHz, skin
// 43 C) and 60 fitting, and the rate stayed at 48 the whole time (back only when the status fell to 2). Now: CRITICAL (4) or more steps; otherwise the pinned rate not
// holding (16 of 64 late, 5 readings running) at any status, which also covers a GPU held low at status 0-1 by SDHMS (the late count only ran from status 2). A step for
// lateness taken at status 0-1 goes back only when the GPU fits (cooling cannot be what frees it). DM_THERMAL_STEP3=1 (start-up): SEVERE steps again, as before
static int g_therm_on = -1, g_therm_why, g_therm_late_n, g_therm_st0, g_therm_step3 = -1; static int64_t g_therm_since, g_therm_cool_since, g_therm_fit_since, g_therm_back, g_therm_hold = 30000000000ll;   // why: 3 SEVERE, 2 frames late
static void therm_step(int log) {
    static void *m; static float (*head)(void *, int); static int (*status)(void *); static int tried;
    if (!tried) { tried = 1; void *lib = dlopen("libandroid.so", RTLD_NOW); void *(*acq)(void) = lib ? (void *(*)(void))dlsym(lib, "AThermal_acquireManager") : NULL;
        head = lib ? (float (*)(void *, int))dlsym(lib, "AThermal_getThermalHeadroom") : NULL; status = lib ? (int (*)(void *))dlsym(lib, "AThermal_getCurrentThermalStatus") : NULL;
        m = acq && head ? acq() : NULL; if (!m) LOG("[perf] no thermal headroom on this Android"); }
    if (!m) return;
    if (g_therm_on < 0) { const char *e = getenv("DM_THERMAL_STEP"); g_therm_on = !(e && !atoi(e)); LOG("[perf] thermal step to 30 fps: %s", g_therm_on ? "on (DM_THERMAL_STEP=0: off)" : "off"); }
    float h = head(m, 10); int st = status ? status(m) : -1; int64_t now = perf_now();
    static float last_h = -1.0f;
    if (h == h && h >= 0.0f) last_h = h;
    float hh = last_h;
    atomic_store(&g_therm_last_st, st);
    if (log) LOG("[perf] thermal headroom %.3f in 10 s (status %d; 1.0 = throttling begins)%s", h, st, g_therm_hot ? "; stepped down (60 to 48, 40 to 30)" : "");
    // Preventive render scale floor while warming/hot (DM_DYN_HOT, live; on unless 0, with DM_DYNRES=1):
    // Step gently to x0.90 (level 1, -19% pixels) at MODERATE (2) or sustained LIGHT (1) + headroom >= 0.86 (~6 s),
    // and to x0.80 (level 2, -36% pixels) at SEVERE (3) or sustained MODERATE (2) + headroom >= 0.94 (~6 s).
    // Wide hysteresis (~10 s cooled) prevents bouncing back and forth.
    { const char *e = getenv("DM_DYN_HOT"); int on = !(e && !atoi(e)) && dyn_auto();
      static int hot1_n, hot2_n, cool1_n, cool2_n;
      int cur = atomic_load(&g_dyn_floor), f = cur;
      if (!on || st < 0) {
          f = 0; hot1_n = hot2_n = cool1_n = cool2_n = 0;
      } else {
          int want2 = st >= 3 || (st >= 2 && hh >= 0.94f);
          int want1 = st >= 2 || (st >= 1 && hh >= 0.86f);
          hot2_n = want2 ? (hot2_n < 10 ? hot2_n + 1 : 10) : 0;
          hot1_n = want1 ? (hot1_n < 10 ? hot1_n + 1 : 10) : 0;
          cool2_n = (st <= 2 && (hh < 0.0f || hh < 0.88f)) ? (cool2_n < 10 ? cool2_n + 1 : 10) : 0;
          cool1_n = (st <= 1 && (hh < 0.0f || hh < 0.80f)) ? (cool1_n < 10 ? cool1_n + 1 : 10) : 0;
          if (st >= 3 || hot2_n >= 3) f = 2;
          else if (cur == 2) { if (cool2_n >= 5) f = 1; }
          else if (cur == 0 && (st >= 2 || hot1_n >= 3)) f = 1;
          else if (cur == 1 && cool1_n >= 5) f = 0;
      }
      if (f != cur) { atomic_store(&g_dyn_floor, f); LOG("[perf] render scale floor x%.3f (thermal status %d, headroom %.3f; DM_DYN_HOT=0: off)", DYN_RATE[f], st, hh); } }
    if (!g_therm_on) return;
    if (!g_therm_hot) {
        if (g_therm_step3 < 0) { const char *e = getenv("DM_THERMAL_STEP3"); g_therm_step3 = e && atoi(e) > 0; }
        int late = shown_late(), miss = shown_missed(); g_therm_late_n = st >= 0 && (late >= 16 || miss >= 16) && !(dyn_auto() && g_dyn_level + 1 < DYN_N && g_dyn_over) ? g_therm_late_n + 1 : 0;   // (DM_DYNRES=1: the scale goes first while the GPU is over)
        int sev = st >= (g_therm_step3 ? 3 : 4);
        // With frame generation, suspending it halves the frames on screen (60 -> 30): frames late step the render scale down first, the generation only at the lowest
        // (2026-11-27 hot, own25: the scale stayed at x1.000 while the T4 suspended the generation twice)
        { const char *fe = getenv("DM_FG");
          if (!sev && g_therm_late_n >= 5 && fe && atoi(fe) > 0 && dyn_auto() && g_dyn_level + 1 < DYN_N) {
              g_therm_late_n = 0; g_dyn_force = 1;
              LOG("[perf] frames late with frame generation (%d of 64 a vsync late, the generated ones %d of 64, %d 1.5 periods late, status %d): the render scale steps down first, x%.3f -> x%.3f",
                  miss, fg_missed(), late, st, DYN_RATE[g_dyn_level], DYN_RATE[g_dyn_level + 1]);
              return; } }
        if (sev || g_therm_late_n >= 5) {
            g_therm_hot = 1; g_therm_why = sev ? 3 : 2; g_therm_st0 = st; g_therm_cool_since = g_therm_fit_since = 0; g_therm_late_n = 0;
            g_therm_hold = g_therm_back && now - g_therm_back < 60000000000ll ? (g_therm_hold * 2 < 240000000000ll ? g_therm_hold * 2 : 240000000000ll) : 30000000000ll; g_therm_since = now;
            LOG("[perf] thermal step down: %s (status %d, %s, %d of 64 frames a vsync late (the larger of the real and the generated), %d 1.5 periods late; headroom in 10 s %.3f; at least %.0f s)",
                fps_pin() == 2 && getenv("DM_FG") && atoi(getenv("DM_FG")) > 0 ? "suspend frame generation" : "60 to 48 / 40 to 30 fps", st, g_therm_why == 3 ? (g_therm_step3 ? "SEVERE" : "CRITICAL") : "the pinned rate not holding", miss, late, h, g_therm_hold / 1e9); }
        return;
    }
    // cooled: a status step when the status is back under its threshold; a lateness step only when it was taken at status 2 or more and the status is back to 1 or less
    int cool_st = g_therm_why == 3 ? st >= 0 && st <= (g_therm_step3 ? 2 : 3) : g_therm_st0 >= 2 && st >= 0 && st <= 1;
    if (cool_st) { if (!g_therm_cool_since) g_therm_cool_since = now; } else g_therm_cool_since = 0;
    int pp = fps_pin(); int64_t fit = g_therm_why == 2 ? gpu_fit_ns() : 0, per = STEPS[pp > 0 && pp < 4 ? pp : 0];   // (the pinned period)
    if (fit > 0 && fit < per * 85 / 100) { if (!g_therm_fit_since) g_therm_fit_since = now; } else g_therm_fit_since = 0;
    int cool = g_therm_cool_since && now - g_therm_cool_since >= (g_therm_why == 3 ? 30000000000ll : 20000000000ll);
    int fits = g_therm_fit_since && now - g_therm_fit_since >= 10000000000ll && now - g_therm_since >= g_therm_hold;
    if (cool || fits) { g_therm_hot = 0; g_therm_back = now; g_therm_cool_since = g_therm_fit_since = 0; g_nshown = 0;
        LOG("[perf] thermal step: back to the pinned rate (status %d, %s; GPU p90 at the ceiling clock %.1f ms; headroom in 10 s %.3f)", st, cool ? "cooled" : "the GPU fits", fit / 1e6, h); }
}
// Called on the presenting thread right before a present; period in seconds (1/60, 1/30, ...).
void dm_perf_frame(double period) {
    int64_t p = period > 0 && period < 1 ? (int64_t)(period * 1e9) : 16666667, t = perf_now();
    // the CPU hint's target is the game's own period, not the adaptive one: with the longer target the CPU clocks drop until the work fills it,
    // and the work then never shows the room to step back up (NEO stayed at 30 fps with frames of 31 to 48 ms)
    if (g_game_period && (int64_t)g_game_period < p) p = (int64_t)g_game_period;
    static unsigned n;
    if (++n == 1 || n % 60 == 0) adpf_env_read();
    hint_init(adpf_target(p));
    if (n % 60 == 0) {
        const char *e = getenv("DM_ADPF_EFFICIENCY");
        hint_efficiency(e && atoi(e));
        dyn_read_env(); gpu_turbo(); game_cores(); therm_step(n % 300 == 0);
        if (n % 600 == 0) dm_ksync_report();   // (hle_thread.cumul.c: the guest's waits and wake-ups)
        if (n % 600 == 0) dm_gate_report();   // (hle.cumul.c: gate calls by kind)
    }
    uint64_t re_sleep = dm_re_sleep_take_ns();
    if (g_work_start) {   // (a longer span: the game was held, by the pause menu or the background)
        int64_t w = g_prev_present ? t - g_prev_present - g_pace : t - g_work_start;
        int64_t pq = g_prev_present ? g_pq : 0, pace = g_step > 0 ? pq : 0;   // (t - g_work_start starts after the wait already)
        if (w > 0 && w < 250000000) { adapt_frame(w - pace > 0 ? w - pace : 0, t); if (g_hint) hint_report(w, pq, (int64_t)re_sleep, t, g_hint_target); }
        g_work_start = 0;
    }
    g_prev_present = t;
    static unsigned frames; if (frames++ % 300 == 0) hint_threads_scan((int32_t)gettid());
    if (!g_hint) return;
    // DM_ADPF_FOLLOW_PIN=1 / DM_ADPF_FOLLOW_FG=0 (live, read every 60 presents in adpf_env_read)
    { int pin = g_adpf_follow_fg ? fps_pin() : -1; if (pin >= 0) p = STEPS[pin]; }
    { int64_t want = adpf_target(p); if (want != g_hint_target && H.update) { H.update(g_hint, want); g_hint_target = want; LOG("[perf] ADPF target %.2f ms (period %.2f ms)", want / 1e6, p / 1e6); } }
}

// The window's frame rate: the game's rate, so the display can pick a mode it divides (60 / 120 Hz rather than 144 Hz for a 60 fps game).
void dm_perf_window(ANativeWindow *w, double fps) {
    if (!w || fps <= 0) return;
    // DM_WINDOW_FPS=<Hz> (start-up): the rate asked for instead of the game's, a multiple of it that holds one display mode. At 40 fps the S25 picked 80 Hz and went
    // to 120 Hz and back by itself during play (touch, system), each switch moving the vsync grid under the paced frames; 120 holds 40 (3 vsyncs) and 60 alike
    { const char *e = getenv("DM_WINDOW_FPS"); double v = e ? atof(e) : 0, k = v / fps; if (v >= fps && v <= 240 && k - (int)(k + 0.5) < 0.02 && (int)(k + 0.5) - k < 0.02) fps = v; }   // (only a whole multiple: 120 for 48 fps would alternate 2 and 3 vsyncs; the S25 has a 48 Hz mode)
    // DM_WINDOW_COMPAT (live, gfx_vk_present re-asks): 1 (unset) votes as a fixed-rate source (video), 0 as an interactive app. In AOSP a "default" vote holds off
    // SurfaceFlinger's touch boost; on the S25 (Android 17) Samsung's own (touchControlTimer, boostTimer) took the panel to 120 Hz on every touch of the on-screen
    // controls with either vote: 43 s of 60 with default, 37 with a fixed source (own31, 2026-11-28). Fixed source stays, as it was measured
    const char *ce = getenv("DM_WINDOW_COMPAT"); int fixed = !(ce && *ce && !atoi(ce));
    int r = ANativeWindow_setFrameRate(w, (float)fps, fixed ? ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_FIXED_SOURCE : ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT);
    LOG("[perf] window frame rate %.0f fps, %s%s", fps, fixed ? "a fixed source (DM_WINDOW_COMPAT=0: default)" : "default (DM_WINDOW_COMPAT=0)", r ? " refused" : "");
}

