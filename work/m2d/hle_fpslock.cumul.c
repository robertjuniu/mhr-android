// Engine frame limits kept in game memory (FPSLocker's evaluate_write entries): some engines cap their own frame rate with a value the host can raise. The target is the profile's
// fps_target (DM_FPS_TARGET overrides; 0 = leave the game's own limit), the same key that drives Tears of the Kingdom's frame step (loader.c install_fps_state). Called on every present
// (hle_nvn.c); the game sets the values after boot and may set them again, so each is written whenever it differs. Fixed addresses: each row runs only on the main build it was found in (AGENTS.md).
// A port can also bring rows of its own from a FPSLocker config of its main build (DM_FPS_LOCKS, "Imported rows" below)
#include "hle.h"
#include <mach/mach.h>
#include <sys/mman.h>

// What a field holds: the frame rate as a float, vsyncs per frame (60 / frame rate) as an int32, or the frame time in milliseconds or seconds as a float. Copies: consecutive copies of the value
// (Unreal keeps one for the game thread, one for the render thread). A row with no pointer (ptr_off 0) has its field at main + field: a constant in main's read-only data, which the loader
// leaves writable (the image's data block on iOS too, loader.c map_image).
// At 60 a frame time gets MS_MARGIN less than the vsync: such a limiter counts from the frame's start, and the work after it (the GPU fence wait, the next frame's start) adds to the
// period, so frames at exactly 16.667 ms came 0.11 ms late each on the Mac (59.6 fps, every 150th frame shown two vsyncs). Slightly shorter, the host's present pacing sets the pace
// (the acquire waits): Luigi's Mansion 3's display interval p99 18.69 → 16.67 ms, 60.0 fps. Not at 30: with present_interval display the presents follow every vsync and hold no
// frame for two, so a shorter time showed some frames for one (30.4 fps); 30 writes the game's own 33.333 ms
enum { FPS_F32, VSYNCS_I32, MS_F32, SEC_F32 };
#define MS_MARGIN 0.5f
static float ms_want(int fps) { return 1000.0f / (float)fps - (fps == 60 ? MS_MARGIN : 0); }
static const struct { const char *build, *what; uint64_t ptr_off; uint32_t field; uint8_t kind, copies; uint32_t ptr2; } k_locks[] = {   // ptr2: a second pointer at that object + ptr2 (an IL2CPP class's static fields), 0 = none
    // Monster Hunter Rise 16.0.2: RE Engine's frame limit, a float at [main+0x1295b3f0]+0x434 (the pointer is a global in main's bss). The frame loop (main+0x6b106c8) sleeps until
    // [+0x430] / [+0x434] sixtieths of a second have passed ([+0x430] = 60) and steps the game by the time that really passed (+0x41c), so a higher limit runs the game faster in frames
    // at the same speed. The game sets 30 after boot; it also asks for present interval 2, which the profile's present_interval display ignores.
    // From masagrator's FPSLocker config for this build (FPSLocker-Warehouse, patches/0100B04011742000/C9A3DD7702075ECD.yaml)
    { "c9a3dd7702075ecd90101f4555389582", "RE Engine frame limit", 0x1295b3f0, 0x434, FPS_F32, 1 },
    // Octopath Traveler 0 1.0.5: Unreal Engine 5's console variables t.MaxFPS (the game thread's frame limit: it sleeps until 1 / t.MaxFPS has passed and steps the game by the time that
    // really passed) and rhi.SyncInterval (vsyncs per present: the RHI's present interval). Each is a TAutoConsoleVariable in main's bss (vtable, the console object, then at +0x10 the pointer to
    // its value: the game thread's copy, then the render thread's). The game's config sets t.MaxFPS 30 ([ConsoleVariables] of DefaultEngine.ini; FrameRateLimit=30 of SwitchGameUserSettings.ini
    // sets it again) and rhi.SyncInterval 2 (SwitchDeviceProfiles.ini), so the game asks for present interval 2. Found from the names' references in the static constructors that register them
    // (main+0x2ca6524, main+0x1026e54; RegisterConsoleVariable, then AsVariableFloat / AsVariableInt stored at +0x10)
    { "9fe60a212cff9b9a3656ab63d4f882e5", "Unreal t.MaxFPS", 0x7c738d0 + 0x10, 0, FPS_F32, 2 },
    { "9fe60a212cff9b9a3656ab63d4f882e5", "Unreal rhi.SyncInterval", 0x7b32690 + 0x10, 0, VSYNCS_I32, 2 },
    // DRAGON QUEST XI S 1.0.4: Unreal Engine 4.18's t.MaxFPS and nvn.SyncInterval (the Switch RHI's present interval), the same TAutoConsoleVariable layout. The game's config sets
    // FrameRateLimit=30 (DefaultGameUserSettings.ini) and nvn.SyncInterval=2 (JackGame/Config/Switch/SwitchEngine.ini). Found from the names' references (UTF-32, as the engine's TCHAR on
    // the Switch) in the static constructors: main+0x1e7f98 (TAutoConsoleVariable<float> constructor main+0x6ee0e0, AsVariableFloat stored at +0x10) and main+0x21c00c
    { "1719aabfa5eae42b132b65770b871288", "Unreal t.MaxFPS", 0x8501c38 + 0x10, 0, FPS_F32, 2 },
    { "1719aabfa5eae42b132b65770b871288", "Unreal nvn.SyncInterval", 0x85270b8 + 0x10, 0, VSYNCS_I32, 2 },
    // DRAGON QUEST VII Reimagined 1.2.0: Unreal Engine 4.27's t.MaxFPS and rhi.SyncInterval, the same layout (names in UTF-16, the engine's TCHAR in this build). The game's config sets
    // FrameRateLimit=30 (DefaultGameUserSettings.ini, SwitchGameUserSettings.ini) and rhi.syncinterval=2 (SwitchDeviceProfiles.ini). Registered at main+0x4a61b40 (float, AsVariableFloat
    // stored at +0x10) and main+0x36164f4 (int, AsVariableInt at +0x10)
    { "f7ec03e4cb9de3bd8319d4e899d2e9cc", "Unreal t.MaxFPS", 0x7f41908 + 0x10, 0, FPS_F32, 2 },
    { "f7ec03e4cb9de3bd8319d4e899d2e9cc", "Unreal rhi.SyncInterval", 0x7dedf38 + 0x10, 0, VSYNCS_I32, 2 },
    // FINAL FANTASY RESONANCE 1.0.1: Unreal Engine 5.6.1's t.MaxFPS and rhi.SyncInterval, the same layout (names in UTF-16). The engine's Switch device profile sets rhi.syncinterval=2
    // (BaseSwitchDeviceProfiles.ini). Registered at main+0x33a4dec (float, IConsoleManager slot 2; AsVariableFloat stored at +0x10) and main+0x149e0bc (int, slot 1; AsVariableInt at +0x10)
    { "84e182f72ee1da4f477804bd05b54c15", "Unreal t.MaxFPS", 0x8c29af0 + 0x10, 0, FPS_F32, 2 },
    { "84e182f72ee1da4f477804bd05b54c15", "Unreal rhi.SyncInterval", 0x8adca10 + 0x10, 0, VSYNCS_I32, 2 },
    // Luigi's Mansion 3 1.4.0: Next Level Games' frame limiter. At the end of each frame the main thread calls the frame callbacks (main+0xb7c308) with the milliseconds since the frame
    // started; the limiter (main+0x7a3e70) runs jobs or sleeps until 33.333 ms have passed, the float at main+0x13c94dc (read only there, at main+0x7a3ea8 and main+0x7a3f18), and the game
    // steps by the time that really passed. The game asks for present interval 2 too, which the profile's present_interval display ignores; both are needed
    { "79e5950ffa85acf63e28c9aec051eac2", "NLG frame limiter target", 0, 0x13c94dc, MS_F32, 1 },
    // Graveyard Keeper 2 1.0.4: Unity 6's vsync count and frame time, globals in main's data. Its vsync-count setter (main+0xd47310) stores the count (at least 1) at main+0x7d869d8 and
    // count / 60 seconds at main+0x7d869e4, which the frame pacing (main+0xd587f4) waits for 0.9 of after the last vsync; the game sets 2. Found from masagrator's FPSLocker config for
    // 1.0.2 (FPSLocker-Warehouse, patches/0100005027A18000/D8AEEEB4E7F1AB63.yaml: the same two fields, 1 / 62 s at 60), whose reference bytes occur once in this build's data
    { "1d69f09fc684a7d1cbd778b90a5df1e5", "Unity vsync count", 0, 0x7d869d8, VSYNCS_I32, 1 },
    { "1d69f09fc684a7d1cbd778b90a5df1e5", "Unity frame time", 0, 0x7d869e4, SEC_F32, 1 },
    // Advance Wars 1+2: Re-Boot Camp 1.0.0: Unity 2020.2's OnDemandRendering.renderFrameInterval, an IL2CPP static int: main+0x481b2f8 holds the class (Il2CppClass), whose +0xb8 points to its
    // static fields, the interval first. The game sets 1 in the menus and 2 in battle (Unity then renders every second frame: 30 fps, the frame's work 33 ms with the CPU and GPU idle).
    // From masagrator's FPSLocker config for this build (FPSLocker-Warehouse, patches/0100300012F2A000/320A17744AEFD67F.yaml, which writes -1); 1 renders every frame as well.
    // The host's log of that config on the Y700 read 1 at the title and 2 in the first training battle
    { "320a17744aefd67fec5738ca0c629795", "Unity render frame interval", 0x481b2f8, 0, VSYNCS_I32, 1, 0xb8 },
};
#define NLOCKS ((int)(sizeof k_locks / sizeof k_locks[0]))

static int rd(uint64_t a, void *out, size_t n) { vm_size_t got = 0; return a >= 0x1000 && vm_read_overwrite(mach_task_self(), (vm_address_t)a, n, (vm_address_t)out, &got) == KERN_SUCCESS && got == n; }
// the same, for the debug reads (peek, memdump): pages mapped but not readable that way, a GPU memory pool shared with the device (Android's zero-copy pools are
// dma-buf mappings, which process_vm_readv refuses: Pokémon Legends: Z-A's culling counters), are copied directly once msync says they are mapped
static int rd_dbg(uint64_t a, void *out, size_t n) {
    if (rd(a, out, n)) return 1;
    uint64_t pg = a & ~0xfffull; if (a < 0x1000 || msync((void *)(uintptr_t)pg, (a + n - pg + 0xfff) & ~0xfffull, MS_ASYNC)) return 0;
    memcpy(out, (const void *)(uintptr_t)a, n); return 1;
}

// Imported rows (DM_FPS_LOCKS: fpslock.tsv in an Android port's data pack, written by porter/fpslocker.py): the memory writes of the community's FPSLocker config of this main
// build (masagrator's FPSLocker-Warehouse, its ALL_FPS entries), whose expressions the porter evaluated for 30 and 60. A row: the value type, main offsets (all but the last name
// a pointer), the values at 30 and at 60 (consecutive copies), and a compare that must hold for the write (type, offsets, operator, value; "-" = always). As FPSLocker does, every
// row is written on every present whatever the field holds (when it differs: no plausibility window, the configs are made for that); a pointer that is 0 or unreadable skips the
// row this time. The rows above win for their builds
enum { T_I8, T_I16, T_I32, T_I64, T_U8, T_U16, T_U32, T_U64, T_F32, T_F64, T_N };
static const char *const k_tname[T_N] = {"int8", "int16", "int32", "int64", "uint8", "uint16", "uint32", "uint64", "float", "double"};
static const uint8_t k_tsize[T_N] = {1, 2, 4, 8, 1, 2, 4, 8, 4, 8};
enum { IMP_MAX = 64, IMP_CHAIN = 8, IMP_COPIES = 16 };
typedef struct { int n; int64_t off[IMP_CHAIN]; } imp_chain;
static struct { char what[32]; uint8_t type, ncopy, ctype, cop; imp_chain a, c; uint64_t v[2][IMP_COPIES], cv; } g_imp[IMP_MAX];   // v[0]: at 30 fps, v[1]: at 60; cop 0 = no compare
static int g_nimp;
static int imp_type(const char *s) { for (int t = 0; t < T_N; t++) if (!strcmp(s, k_tname[t])) return t; return -1; }
static int imp_chain_parse(char *s, imp_chain *c) {   // "0x7a642d8" or "0x1ba1a90,0x80,-0x4"
    c->n = 0;
    for (char *tok; c->n < IMP_CHAIN && (tok = strsep(&s, ",")); ) { char *end; c->off[c->n++] = strtoll(tok, &end, 0); if (end == tok || *end) return 0; }
    return c->n > 0 && !s;
}
static int imp_value(const char *s, int t, uint64_t *bits) {   // one number of type t as its bits, zero-extended
    char *end; *bits = 0;
    if (t == T_F32) { float f = strtof(s, &end); memcpy(bits, &f, 4); }
    else if (t == T_F64) { double d = strtod(s, &end); memcpy(bits, &d, 8); }
    else { uint64_t v = t >= T_U8 ? strtoull(s, &end, 0) : (uint64_t)strtoll(s, &end, 0); *bits = k_tsize[t] == 8 ? v : v & ((1ull << 8 * k_tsize[t]) - 1); }
    return end != s && !*end;
}
static int imp_values(char *s, int t, uint64_t *out) {   // "1,1": the copies; their count, 0 when malformed
    int n = 0;
    for (char *tok; (tok = strsep(&s, ",")); ) { if (n == IMP_COPIES || !imp_value(tok, t, &out[n])) return 0; n++; }
    return n;
}
static void imp_load(const char *build) {
    const char *path = getenv("DM_FPS_LOCKS"); if (!path || !*path) return;
    FILE *f = fopen(path, "r"); if (!f) { LOG("[RED] DM_FPS_LOCKS=%s: cannot open it; the game keeps its frame limit", path); return; }
    char line[1024]; int ln = 0, ok = 0;
    while (fgets(line, sizeof line, f)) {
        ln++; line[strcspn(line, "\r\n")] = 0;
        if (!line[0] || line[0] == '#') continue;
        if (!strncmp(line, "build\t", 6)) { if (!(ok = !strcmp(line + 6, build))) { LOG("[RED] %s: rows for main build %s, the game's is %s; not used", path, line + 6, build); break; } continue; }
        if (!ok) { LOG("[RED] %s:%d: a row before the build line; not used", path, ln); break; }
        if (g_nimp == IMP_MAX) { LOG("[RED] %s: more than %d rows; the rest left out", path, IMP_MAX); break; }
        char *s = line, *fld[6]; int nf = 0;
        while (nf < 6 && (fld[nf] = strsep(&s, "\t"))) nf++;
        typeof(g_imp[0]) *r = &g_imp[g_nimp]; memset(r, 0, sizeof *r);
        int t = nf == 6 && !s ? imp_type(fld[1]) : -1, n30 = 0, n60 = 0;
        if (t >= 0) { r->type = (uint8_t)t; n30 = imp_values(fld[3], t, r->v[0]); n60 = imp_values(fld[4], t, r->v[1]); }
        int good = t >= 0 && imp_chain_parse(fld[2], &r->a) && n30 && n30 == n60;
        if (good && strcmp(fld[5], "-")) {   // "<type> <offsets> <operator> <value>"
            static const char *const ops[] = {"<", "<=", ">", ">=", "==", "!="}; char *c = fld[5], *ct = strsep(&c, " "), *co = strsep(&c, " "), *op = strsep(&c, " "), *cv = c;
            int ctp = ct ? imp_type(ct) : -1; good = ctp >= 0 && co && op && cv && imp_chain_parse(co, &r->c) && imp_value(cv, ctp, &r->cv);
            if (good) { r->ctype = (uint8_t)ctp; for (int k = 0; k < 6; k++) if (!strcmp(op, ops[k])) r->cop = (uint8_t)(k + 1); good = r->cop != 0; }
        }
        if (!good) { LOG("[RED] %s:%d: not a row of type, offsets, values at 30 and 60, compare; left out", path, ln); continue; }
        r->ncopy = (uint8_t)n30; snprintf(r->what, sizeof r->what, "%s", fld[0]); g_nimp++;
    }
    fclose(f);
    if (g_nimp) LOG("main: %d frame limit write(s) from %s (FPSLocker-Warehouse config)", g_nimp, path);
}
static uint64_t imp_addr(uint8_t *base, const imp_chain *c) {   // main + off[0], then through each pointer; 0 = a pointer not there yet
    uint64_t a = (uint64_t)(uintptr_t)base + (uint64_t)c->off[0];
    for (int k = 1; k < c->n; k++) { uint64_t p; if (!rd(a, &p, sizeof p) || !p) return 0; a = p + (uint64_t)c->off[k]; }
    return a;
}
static int imp_holds(uint8_t *base, int i) {
    typeof(g_imp[0]) *r = &g_imp[i]; if (!r->cop) return 1;
    uint64_t a = imp_addr(base, &r->c), bits = 0; int t = r->ctype;
    if (!a || !rd(a, &bits, k_tsize[t])) return 0;
    int cmp;   // the field against the value, by the type's order
    if (t == T_F32 || t == T_F64) { double x, y; if (t == T_F32) { float fx, fy; memcpy(&fx, &bits, 4); memcpy(&fy, &r->cv, 4); x = fx; y = fy; } else { memcpy(&x, &bits, 8); memcpy(&y, &r->cv, 8); } cmp = x < y ? -1 : x > y; }
    else if (t >= T_U8) cmp = bits < r->cv ? -1 : bits > r->cv;
    else { int sh = 64 - 8 * k_tsize[t]; int64_t x = (int64_t)(bits << sh) >> sh, y = (int64_t)(r->cv << sh) >> sh; cmp = x < y ? -1 : x > y; }
    switch (r->cop) { case 1: return cmp < 0; case 2: return cmp <= 0; case 3: return cmp > 0; case 4: return cmp >= 0; case 5: return cmp == 0; default: return cmp != 0; }
}
static void imp_tick(uint8_t *base, int target) {
    static int nlog[IMP_MAX];
    for (int i = 0; i < g_nimp; i++) {
        typeof(g_imp[0]) *r = &g_imp[i]; int sz = k_tsize[r->type];
        if (!imp_holds(base, i)) continue;
        uint64_t a = imp_addr(base, &r->a); if (!a) continue;
        for (int c = 0; c < r->ncopy; c++) {
            uint64_t cur = 0, want = r->v[target == 60][c]; uint8_t *p = (uint8_t *)(uintptr_t)(a + (uint64_t)c * (uint64_t)sz);
            if (!rd((uint64_t)(uintptr_t)p, &cur, (size_t)sz)) break;
            if (cur == want) continue;
            dm_guest_write_prepare(p, (size_t)sz); memcpy(p, &want, (size_t)sz);
            if (nlog[i] < 8) { nlog[i]++; LOG("main: %s (%s at %#llx%s) %#llx → %#llx (%d fps)", r->what, k_tname[r->type], (unsigned long long)(a - (uint64_t)(uintptr_t)base),
                                              r->a.n > 1 ? " through pointers" : "", (unsigned long long)cur, (unsigned long long)want, target); }
        }
    }
}

// The game's frame limit follows the presentation step (perf_android.c's adaptive rate: 60, 40 or 30) where the limit is a frame rate (RE Engine's): at 40 fps on screen
// with the limit left at 60, Monster Hunter Rise ran ahead until the swapchain was full and was then held by it at uneven times; it steps its world by the time it
// measured between frames, which went 19, 30, 21, 28, 20, 47 ms while every frame stayed 25.0 ms on screen (35% of frames over 2 ms off): the character moved in uneven
// steps, a stutter at a steady 40 fps. With the limit at 40 the game sleeps to 25 ms itself. DM_FPS_FOLLOW_STEP=0 (start-up): the fixed target, as before
// Monster Hunter Rise 16.0.2: the frame loop's wait (main+0x6b10774..0x6b107d4) sleeps 1 ms while 2 ms or more are left until [+0x430] / [+0x434] sixtieths of a second
// have passed, then spins on GetSystemTick (dsb ish, isb, cntpct) for the last 1-2 ms: ~1 million clock reads a second and 7% of a performance core at 2.7 GHz
// (17% of the main thread's samples, hunt capture 2026-11-14 20h). DM_RE_WAIT_SLEEP=<us> (live, default 200; 0 = off): when the clock is read from that spin
// (the caller's return point main+0x6b10778, entry.cumul.S sends it to the full path) the gate first sleeps until <us> before the deadline, which it computes the
// way the loop does from the loop's callee-saved registers: x20 the last tick, x21 and x22 the elapsed and the frame start in ticks x 60 (d15 = [+0x430] = 60),
// d13 = 1 / the tick rate, s11 = the target (60 / limit), d12 = 1 / d15. The game still decides when the wait ends, on the next clock reads, so it is never later.
// With 2 ms or more left the loop first sleeps 1 ms itself, and its next clock read sleeps the rest at once: one wake-up instead of ~4 a millisecond (sleep_precise)
// The same build's job system: the main thread's wait for a job group (main+0x6b77fa8) and a worker's wait for a job (main+0x6b77c18) poll the job queues up to
// [scheduler + 0x970] times; then the main thread sleeps [main+0x12620630] us (40 in the image; nn::os::SleepThread) and polls again, a worker blocks on its light
// event until a job is pushed (nn::os::SignalLightEvent from main+0x6b779f0, ~113 futex wake-ups a frame at ~5 us each on the main thread). The scheduler is
// [main+0x1295b3d8]. Both values are logged when they change; DM_RE_JOB_SPIN=<n> (live; unset or -1: the game's own value again) writes the poll limit, to weigh
// the polling (5-7% of the main thread, 2026-11-14 captures) against the wake-ups in mW
static const struct { const char *build; uint32_t lr, sched, spin, sleep; } k_rewait[] = {{"c9a3dd7702075ecd90101f4555389582", 0x6b10778, 0x1295b3d8, 0x970, 0x12620630}};
extern uint64_t g_clk_spin_lr; void dm_guest_sleep_ns(int64_t ns);
static int64_t g_rw_margin = 200000; static uint64_t g_rw_lr, g_rw_reads, g_rw_sleeps, g_rw_ns, g_rw_after, g_rw_past, g_rw_past_max;
static uint64_t g_rw_frame_ns;
uint64_t dm_re_sleep_take_ns(void) { return __atomic_exchange_n(&g_rw_frame_ns, 0, __ATOMIC_RELAXED); }
static int64_t rw_remaining(const uint64_t *regs, uint64_t t) {   // ns left in the wait at guest tick t, or -1 when the registers do not look like the loop's
    double d12, d13, d15; float s11; memcpy(&d12, &regs[32 + 2 * 12], 8); memcpy(&d13, &regs[32 + 2 * 13], 8); memcpy(&d15, &regs[32 + 2 * 15], 8); memcpy(&s11, &regs[32 + 2 * 11], 4);
    if (!(d15 >= 1 && d15 <= 1000 && d13 > 0 && d13 < 1e-3 && d12 > 0 && d12 <= 1 && s11 > 0 && s11 <= 100)) return -1;
    int64_t x21 = (int64_t)regs[21] + (int64_t)(d15 * (double)(int64_t)(t - regs[20]));   // as main+0x6b10778..0x6b10790
    float el = (float)((double)(x21 - (int64_t)regs[22]) * d13); double ms = (double)(s11 - el) * 1000.0 * d12;   // as main+0x6b10798..0x6b107c0
    return ms < 40.0 ? (int64_t)(ms * 1e6) : -1;   // (also after the loop's own 1 ms sleep: the rest in one sleep, not 1 ms slices of ~4 nanosleeps each; 40 ms and more: left alone)
}
void dm_re_wait(uint64_t *regs) {
    int64_t m = g_rw_margin; if (m <= 0) return;
    g_rw_reads++;
    int64_t left = rw_remaining(regs, guest_ns() * 12 / 625);
    if (left > m + 20000) { dm_guest_sleep_ns(left - m); g_rw_sleeps++; g_rw_ns += (uint64_t)(left - m); g_rw_after++; __atomic_fetch_add(&g_rw_frame_ns, (uint64_t)(left - m), __ATOMIC_RELAXED);
        int64_t l2 = rw_remaining(regs, guest_ns() * 12 / 625);   // right after the sleep: past the deadline means this frame waits longer than the game asked
        if (l2 < 0 && l2 != -1) { g_rw_past++; if ((uint64_t)-l2 > g_rw_past_max) g_rw_past_max = (uint64_t)-l2; } }
}
static void re_wait_tick(void) {   // every present: the caller to watch for this build, the live switch every 60 presents, the report every 600
    static int init, n, row; static uint64_t lr; static uint8_t *mb;
    if (!init) { init = 1; for (int i = 0; i < g_nmod; i++) if (!strcmp(g_mod[i].name, "main")) for (size_t k = 0; k < sizeof k_rewait / sizeof *k_rewait; k++)
        if (!strcmp(g_mod[i].build_id, k_rewait[k].build)) { mb = g_mod[i].base; row = (int)k; lr = (uint64_t)(uintptr_t)mb + k_rewait[k].lr; } }
    if (!lr || n++ % 60) return;
    { uint64_t sp = 0; uint32_t spin = 0, sl = 0; static uint32_t orig = ~0u, ls = ~0u, ll = ~0u; static int over;
      if (rd((uint64_t)(uintptr_t)(mb + k_rewait[row].sched), &sp, sizeof sp) && sp && rd(sp + k_rewait[row].spin, &spin, sizeof spin) && rd((uint64_t)(uintptr_t)(mb + k_rewait[row].sleep), &sl, sizeof sl)) {
        if (!over) orig = spin;
        const char *j = getenv("DM_RE_JOB_SPIN"); long want = j && *j ? atol(j) : -1; if (want < 0 && over) want = (long)orig;
        if (want >= 0 && want < 10000000 && (uint32_t)want != spin) { uint32_t *q = (uint32_t *)(uintptr_t)(sp + k_rewait[row].spin); dm_guest_write_prepare(q, sizeof *q); __atomic_store_n(q, (uint32_t)want, __ATOMIC_RELAXED);
            over = (uint32_t)want != orig; LOG("[fps] RE job system: poll limit %u → %ld (%s)", spin, want, over ? "DM_RE_JOB_SPIN" : "the game's own"); spin = (uint32_t)want; }
        if (spin != ls || sl != ll) { ls = spin; ll = sl; LOG("[fps] RE job system: the job waits poll the queues up to %u times, then the main thread sleeps %u us and a worker blocks", spin, sl); } } }
    const char *e = getenv("DM_RE_WAIT_SLEEP"); int64_t m = e ? (int64_t)atoi(e) * 1000 : 200000;
    if (m != g_rw_margin || !g_rw_lr) { g_rw_margin = m; g_rw_lr = lr; __atomic_store_n(&g_clk_spin_lr, m > 0 ? lr : 0, __ATOMIC_RELAXED);
        LOG("[fps] RE limiter wait: %s (DM_RE_WAIT_SLEEP=%lld us)", m > 0 ? "the gate sleeps the spin out until that much before the deadline" : "the game's own spin", (long long)(m / 1000)); }
    if (n % 600 == 1 && n > 1) { LOG("[fps] RE limiter wait, last 600 presents: %.1f clock reads in it a frame, %.2f sleeps, %.2f ms slept a frame; woke past the deadline %llu of %llu (max %.0f us)",
        g_rw_reads / 600.0, g_rw_sleeps / 600.0, g_rw_ns / 600.0 / 1e6, (unsigned long long)g_rw_past, (unsigned long long)g_rw_after, g_rw_past_max / 1e3);
        { static int red; if (!red && g_rw_after >= 100 && g_rw_past * 20 > g_rw_after) { red = 1; LOG("[RED] RE limiter wait: woke past the deadline after %llu of %llu sleeps: the computed deadline or DM_RE_WAIT_SLEEP's margin is off (DM_RE_WAIT_SLEEP=0: off)", (unsigned long long)g_rw_past, (unsigned long long)g_rw_after); } }
        g_rw_reads = g_rw_sleeps = g_rw_ns = g_rw_past = g_rw_after = g_rw_past_max = 0; }
}
__attribute__((weak)) int dm_perf_step_fps(void) { return 0; }
static int follow_step(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_FPS_FOLLOW_STEP"); v = !(e && !atoi(e)); } return v; }
int dm_fps_lock_target;   // Published after matching the game's build and validating its configured limit.
// RE Engine's render scale (DM_DYNRES, perf_android.c dm_perf_dynres_rate), Monster Hunter Rise 16.0.2 (the same code klark231's mhrise-recomp writes in 16.0.1):
// via.render.Renderer* at main+0x1295b5e0, its ImageQualityRate a float at +0x1a78 (set_ImageQualityRate at main+0x78acec0: adrp x8; ldr x8, [x8, #0x5e0];
// str s0, [x8, #0x1a78]; RenderOutput's update reads it at main+0x7942e90). The game writes 0.1 while loading and 1.0 after; nothing else of the game changes it
float dm_perf_dynres_rate(int loading, unsigned *changes);
static void re_scale_tick(uint8_t *base) {
    static int ok = -1, written; static unsigned np;
    if (ok < 0) { static const uint32_t code[3] = {0xf0058568, 0xf942f108, 0xbd1a7900}; uint32_t w[3];
        ok = rd((uint64_t)(uintptr_t)(base + 0x78acec0), w, sizeof w) && !memcmp(w, code, sizeof w);
        if (getenv("DM_DYNRES")) LOG("main: RE Engine render scale %s", ok ? "found (Renderer at main+0x1295b5e0, ImageQualityRate at +0x1a78)" : "not at the known place: left alone"); }
    if (!ok) return;
    uint64_t r; float cur; if (!rd((uint64_t)(uintptr_t)(base + 0x1295b5e0), &r, sizeof r) || !r || !rd(r + 0x1a78, &cur, sizeof cur)) return;
    unsigned changes; float want = dm_perf_dynres_rate(cur < 0.2f, &changes);
    if (want < 0) { if (!written || cur < 0.2f) return; want = 1.0f; written = 0; }   // switched off: the game's 1.0 back once
    else written = want != 1.0f;
    if (cur != want && cur >= 0.2f) { uint32_t b; memcpy(&b, &want, sizeof b); uint32_t *p = (uint32_t *)(uintptr_t)(r + 0x1a78);
        dm_guest_write_prepare(p, sizeof *p); __atomic_store_n(p, b, __ATOMIC_RELAXED); }
    if (++np % 600 == 0 && getenv("DM_DYNRES")) LOG("[perf] render scale x%.3f (scene ~%dx%d), %u changes so far (DM_DYNRES=%s)", cur, (int)(1344 * cur), (int)(756 * cur), changes, getenv("DM_DYNRES"));
}
// RE Engine's own graphics settings (DM_RE_*, live, read every 60 presents), Monster Hunter Rise 16.0.2 only: the Renderer's fields and setters klark231's
// mhrise-recomp found in 16.0.1 (runtime/src/nnsdk/nvn/game_tweaks.cpp), at the 16.0.2 addresses of stiben7's fork (the code 0xc020 / 0xc070 on, the data
// 0xb0a8 on), each instruction below checked against this main before anything is touched. The PC version's options menu changes these; the Switch build has
// the same code and never does. Each value is read as the game's own, changed while its key asks for it and put back when it does not; a value the game writes
// itself (a new area) is the new default. Run on the game's render thread (nvnQueuePresentTexture), where the game itself could call these setters.
//   DM_RE_DRAWDIST=<share>  SmallObjectCullingRatio (Renderer +0x1a30, float) divided by it: the culling pass keeps an object only if its projected size is
//                           over the ratio times the camera's factor, so 0.75 draws small things to 75% of the game's distance (the game sets 12 in the village,
//                           11.2 in hunts). 1 or unset: the game's
//   DM_RE_AO=0              GeometryAOQuality (+0x1a8c, the Switch game's 1): no geometry ambient occlusion. Unset: the game's
//   DM_RE_SHADOW=<divisor>  the shadow maps' size (the shadow system's +348) divided, never below 256, through the game's setter (main+0x7570f3c).
//                           Do not use: on 2026-12-01 (own43, 2) shadows followed the camera (the boat's at the dock) and stayed so after setting the
//                           size back live, until the game was reopened; the other four settings live, without it, left shadows right
//   DM_RE_DYNSHADOW=0       DynamicShadowEnable (+0x1a55) off through set_DynamicShadowEnable (main+0x793ca88): no shadows of moving things
//   DM_RE_SWAY=0            SwingEnable, SwingOnShadowEnable (+0x1a59, +0x1a56): no foliage sway
//   DM_RE_LOD=<scale>       the mesh LOD rates (the LOD state's +60 and +64) times it: lower-detail models nearer (klark's model_detail_low is 0.75)
//   DM_RE_EFFECTS=<steps>   ReducedTransparentBuffer (+0x1a68, the game's 2) that many steps up, to 4: a smaller buffer for particles and transparent effects
static const uint32_t k_re_gfx_code[][2] = {
    {0x7570f3c, 0xf81e0ff3}, {0x7570f48, 0xb9415c08}, {0x7570f60, 0xb9015c01},   // the shadow size setter: str x19, [sp, #-32]!; ldr w8, [x0, #348]; str w1, [x0, #348]
    {0x78acc88, 0xf9431513},   // set_ShadowQuality: ldr x19, [x8, #0x628] (the shadow system)
    {0x7473ae8, 0xbd003c00}, {0x7473af0, 0xbd004000},   // the LOD rates: str s0, [x0, #60] / [x0, #64]
    {0x78acdb0, 0xf9430908},   // set_MeshQuality: ldr x8, [x8, #0x610] (the LOD state)
    {0x78ad0fc, 0xf942f108},   // set_TextureLoadLevelBias: ldr x8, [x8, #0x5e0] (the Renderer)
    {0x5a750, 0x52834b2a}, {0x5a778, 0x52834aca},   // set_SwingEnable: mov w10, #0x1a59; set_SwingOnShadowEnable: mov w10, #0x1a56
    {0x793ca88, 0x52834aa8},   // set_DynamicShadowEnable: mov w8, #0x1a55
    {0x5a5d0, 0xb91a6928}, {0x5a2b8, 0xb91a8d28}, {0x5a6e8, 0xbd1a3100},   // str w8, [x9, #0x1a68] / [x9, #0x1a8c]; str s0, [x8, #0x1a30]
};
enum { RE_RENDERER = 0x1295b5e0, RE_SHADOWS = 0x1295b628, RE_LOD = 0x1295b610 };
typedef struct { uint32_t game, last; int seen, ours; } re_sw;   // a setting: the game's value, the last one written, ours in effect
static uint32_t re_track(re_sw *w, const void *p, size_t n) {   // the game's value now (a change the game made becomes the new default)
    uint32_t cur = 0; memcpy(&cur, p, n);
    if (!w->seen || !w->ours || cur != w->last) w->game = cur;
    w->seen = 1; return w->game;
}
static void re_put(re_sw *w, void *p, size_t n, int fl, int on, uint32_t target, const char *what) {   // target: ours while on, else the game's (fl: a float)
    uint32_t cur = 0, t = on ? target : w->game; memcpy(&cur, p, n);
    if (cur != t) { dm_guest_write_prepare(p, n); if (n == 1) __atomic_store_n((uint8_t *)p, (uint8_t)t, __ATOMIC_RELAXED); else __atomic_store_n((uint32_t *)p, t, __ATOMIC_RELAXED);
        float f, g; memcpy(&f, &t, 4); memcpy(&g, &w->game, 4);
        if (fl) LOG("[re] %s %g (the game's %g)", what, f, g); else LOG("[re] %s %u (the game's %u)", what, t, w->game); }
    w->last = t; w->ours = on;
}
static double re_env(const char *k, double dflt) { const char *e = getenv(k); return e && *e ? atof(e) : dflt; }
// Live lock-free overrides from the in-game menu (-1 = fall back to env.txt / game default).
// idx: 0=AO (0|1), 1=DYNSHADOW (0|1), 2=SWAY (0|1), 3=DRAWDIST (pct 50..100), 4=LOD (pct 50..100), 5=EFFECTS (0..2)
static int g_re_live[6] = {-1, -1, -1, -1, -1, -1};
static unsigned g_re_live_gen = 0;
void dm_re_gfx_set_live(int idx, int val) {
    if (idx < 0 || idx >= 6) return;
    __atomic_store_n(&g_re_live[idx], val, __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_re_live_gen, 1, __ATOMIC_RELEASE);
}
int dm_re_gfx_get_live(int idx) {
    if (idx < 0 || idx >= 6) return -1;
    int ov = __atomic_load_n(&g_re_live[idx], __ATOMIC_ACQUIRE);
    if (ov >= 0) return ov;
    switch (idx) {
        case 0: { int v = (int)re_env("DM_RE_AO", 1); return v != 0 ? 1 : 0; }
        case 1: return (int)re_env("DM_RE_DYNSHADOW", 1) != 0 ? 1 : 0;
        case 2: return (int)re_env("DM_RE_SWAY", 1) != 0 ? 1 : 0;
        case 3: { double v = re_env("DM_RE_DRAWDIST", 1); return (int)(v * 100.0 + 0.5); }
        case 4: { double v = re_env("DM_RE_LOD", 1); return (int)(v * 100.0 + 0.5); }
        case 5: { int v = (int)re_env("DM_RE_EFFECTS", 0); return v < 0 ? 0 : v > 2 ? 2 : v; }
        default: return 0;
    }
}
static void re_gfx_tick(uint8_t *base) {
    static int ok = -1; static unsigned n, seen_gen; static double dist = 1, lod = 1; static int ao = -1, sdiv = 1, dyn = 1, sway = 1, fx = 0;
    if (ok < 0) { ok = 1; for (size_t i = 0; i < sizeof k_re_gfx_code / sizeof *k_re_gfx_code; i++) { uint32_t w; if (!rd((uint64_t)(uintptr_t)(base + k_re_gfx_code[i][0]), &w, 4) || w != k_re_gfx_code[i][1]) ok = 0; }
        LOG("main: RE Engine graphics settings %s", ok ? "found (16.0.2: draw distance, ambient occlusion, shadows, foliage sway, model detail, effects buffer; DM_RE_*)" : "not at the known places: left alone"); }
    if (!ok) return;
    unsigned gen = __atomic_load_n(&g_re_live_gen, __ATOMIC_ACQUIRE);
    if (!(n++ % 60) || gen != seen_gen) {
        seen_gen = gen;
        dist = re_env("DM_RE_DRAWDIST", 1); ao = (int)re_env("DM_RE_AO", -1); sdiv = (int)re_env("DM_RE_SHADOW", 1); dyn = (int)re_env("DM_RE_DYNSHADOW", 1);
        sway = (int)re_env("DM_RE_SWAY", 1); lod = re_env("DM_RE_LOD", 1); fx = (int)re_env("DM_RE_EFFECTS", 0);
        int ov;
        if ((ov = __atomic_load_n(&g_re_live[0], __ATOMIC_ACQUIRE)) >= 0) ao = ov;
        if ((ov = __atomic_load_n(&g_re_live[1], __ATOMIC_ACQUIRE)) >= 0) dyn = ov;
        if ((ov = __atomic_load_n(&g_re_live[2], __ATOMIC_ACQUIRE)) >= 0) sway = ov;
        if ((ov = __atomic_load_n(&g_re_live[3], __ATOMIC_ACQUIRE)) >= 0) dist = ov / 100.0;
        if ((ov = __atomic_load_n(&g_re_live[4], __ATOMIC_ACQUIRE)) >= 0) lod = ov / 100.0;
        if ((ov = __atomic_load_n(&g_re_live[5], __ATOMIC_ACQUIRE)) >= 0) fx = ov;
        if (!(dist > 0.05 && dist <= 1)) dist = 1; if (!(lod > 0.1 && lod <= 2)) lod = 1; if (sdiv < 1 || sdiv > 8) sdiv = 1; if (fx < 0 || fx > 2) fx = 0; }
    uint64_t r = 0, sh = 0, lo = 0;
    if (!rd((uint64_t)(uintptr_t)(base + RE_RENDERER), &r, 8) || !r) return;
    uint8_t *R = (uint8_t *)(uintptr_t)r;
    { static re_sw w; float g; uint32_t gb = re_track(&w, R + 0x1a30, 4); memcpy(&g, &gb, 4);
      float t = g > 0 && dist < 1 ? (float)(g / dist) : g; uint32_t tb; memcpy(&tb, &t, 4); re_put(&w, R + 0x1a30, 4, 1, dist < 1 && g > 0, tb, "small object culling ratio (DM_RE_DRAWDIST)"); }
    { static re_sw w; re_track(&w, R + 0x1a8c, 4); re_put(&w, R + 0x1a8c, 4, 0, ao >= 0, (uint32_t)(ao < 0 ? 0 : ao), "geometry ambient occlusion quality (DM_RE_AO)"); }
    { static re_sw w; uint32_t g = re_track(&w, R + 0x1a68, 4); uint32_t t = g + (uint32_t)fx > 4 ? 4 : g + (uint32_t)fx; re_put(&w, R + 0x1a68, 4, 0, fx > 0, t, "reduced transparent buffer (DM_RE_EFFECTS)"); }
    { static re_sw a, b; re_track(&a, R + 0x1a59, 1); re_track(&b, R + 0x1a56, 1);
      re_put(&a, R + 0x1a59, 1, 0, !sway, 0, "foliage sway (DM_RE_SWAY)"); re_put(&b, R + 0x1a56, 1, 0, !sway, 0, "foliage sway in shadows (DM_RE_SWAY)"); }
    {   // dynamic shadows: through the game's setter, which tells the shadow system too
        static uint8_t game = 1; static int seen, ours; uint8_t cur = R[0x1a55];
        if (!seen || !ours || cur != 0) game = cur; seen = 1;
        uint8_t t = !dyn ? 0 : game;
        if (cur != t) { ((void (*)(void *, int))(uintptr_t)(base + 0x793ca88))(R, t != 0); LOG("[re] dynamic shadows %u (the game's %u; DM_RE_DYNSHADOW)", t, game); }
        ours = !dyn; }
    if (rd((uint64_t)(uintptr_t)(base + RE_SHADOWS), &sh, 8) && sh) {   // the shadow maps' size, through the game's setter (it stores the size and the engine rebuilds the maps)
        uint32_t *sz = (uint32_t *)(uintptr_t)(sh + 348); static uint32_t game, ours;
        if (*sz) { if (!ours || *sz != ours) game = *sz;
            uint32_t t = sdiv > 1 ? (game / (uint32_t)sdiv > 256 ? game / (uint32_t)sdiv : 256) : game;
            if (*sz != t) { ((void (*)(void *, uint32_t))(uintptr_t)(base + 0x7570f3c))((void *)(uintptr_t)sh, t); LOG("[re] shadow maps %u (the game's %u; DM_RE_SHADOW=%d)", t, game, sdiv); }
            ours = sdiv > 1 ? t : 0; } }
    if (rd((uint64_t)(uintptr_t)(base + RE_LOD), &lo, 8) && lo) {   // the two LOD rates (one per LOD mode)
        static float game[2], ours[2]; static double logged = 1;
        for (int k = 0; k < 2; k++) { float *q = (float *)(uintptr_t)(lo + (k ? 64 : 60)); if (ours[k] == 0 || *q != ours[k]) game[k] = *q;
            float t = (float)(game[k] * lod); if (*q != t) { dm_guest_write_prepare(q, 4); *(volatile float *)q = t; } ours[k] = lod != 1 ? t : 0; }
        if (lod != logged) { logged = lod; LOG("[re] model detail x%.2f (LOD rates %g / %g, the game's %g / %g; DM_RE_LOD)", lod, game[0] * lod, game[1] * lod, game[0], game[1]); } }
}
void dm_fps_lock_tick(void) {
    static int state = -2, rows[NLOCKS], nrow, nlog[NLOCKS]; static uint8_t *base; static const char *src;
    re_wait_tick();
    if (state == -1) return;
    if (state == -2) {
        state = -1;
        for (int i = 0; i < g_nmod; i++) if (!strcmp(g_mod[i].name, "main")) {
            for (int k = 0; k < NLOCKS; k++) if (!strcmp(g_mod[i].build_id, k_locks[k].build)) { rows[nrow++] = k; base = g_mod[i].base; }
            if (nrow && getenv("DM_FPS_LOCKS")) LOG("main: the host's own frame limit rows for this build; %s not used", getenv("DM_FPS_LOCKS"));
            else if (!nrow) { imp_load(g_mod[i].build_id); if (g_nimp) base = g_mod[i].base; }
        }
        if (!nrow && !g_nimp) return;
        const char *e = getenv("DM_FPS_TARGET"); int t = e ? atoi(e) : DM_GAME_FPS_TARGET; src = e ? "DM_FPS_TARGET" : "game profile fps_target";
        if (t != 0 && t != 30 && t != 60) { LOG("[RED] DM_FPS_TARGET=%s: must be 0, 30 or 60; leaving the game's frame limit", e); t = 0; }
        if (!t) { for (int r = 0; r < nrow; r++) LOG("main: %s left as the game sets it (%s)", k_locks[rows[r]].what, src);
                  if (g_nimp) LOG("main: %d FPSLocker write(s) left out (%s 0)", g_nimp, src); return; }
        __atomic_store_n(&dm_fps_lock_target, t, __ATOMIC_RELAXED); state = 0;
        LOG("[fps] display timing target %d fps (%s)", t, src);
    }
    int target = __atomic_load_n(&dm_fps_lock_target, __ATOMIC_RELAXED);
    if (nrow) { re_scale_tick(base); re_gfx_tick(base); }
    if (g_nimp) { imp_tick(base, target); return; }
    int frate = target; { int st = follow_step() ? dm_perf_step_fps() : 0; if (st && st < target) frate = st; }   // the rate written where the limit is in frames per second
    // DM_RE_STEP_LOG=1: RE Engine's own frame step (the float at the limit's object + 0x41c, the time the game measured between its frames and steps its world by),
    // read each present; every 400 presents its spread is logged with the last 32 values: what the player sees as even or uneven motion
    { static int on = -1; if (on < 0) { const char *e = getenv("DM_RE_STEP_LOG"); on = e && atoi(e); }
      if (on) for (int r = 0; r < nrow; r++) { int k = rows[r]; if (k_locks[k].kind != FPS_F32 || k_locks[k].field != 0x434) continue;
        uint64_t obj; float v[16]; if (!rd((uint64_t)(uintptr_t)(base + k_locks[k].ptr_off), &obj, sizeof obj) || !obj || !rd(obj + 0x400, v, sizeof v)) break;
        static float h1[400], h2[400]; static int n; h1[n % 400] = v[7]; h2[n % 400] = v[8]; n++;   // +0x41c, +0x420
        if (n == 1) { char l[400]; int o = 0; for (int i = 0; i < 16; i++) o += snprintf(l + o, sizeof l - o, " %#x:%.4g", 0x400 + 4 * i, v[i]); LOG("[fps] RE limiter object +0x400..0x43c:%s", l); }
        if (n % 400 == 0) for (int w = 0; w < 2; w++) { float *hs = w ? h2 : h1, s2[400]; memcpy(s2, hs, sizeof s2);
            for (int i = 1; i < 400; i++) { float x = s2[i]; int j = i - 1; while (j >= 0 && s2[j] > x) { s2[j + 1] = s2[j]; j--; } s2[j + 1] = x; }
            char l[400]; int o = 0; for (int i = 368; i < 400 && o < (int)sizeof l - 12; i++) o += snprintf(l + o, sizeof l - o, " %.4g", hs[i]);
            LOG("[fps] RE limiter +%#x: min %.4g p5 %.4g p50 %.4g p95 %.4g max %.4g; last:%s", w ? 0x420 : 0x41c, s2[0], s2[20], s2[200], s2[380], s2[399], l); }
        break; } }
    for (int r = 0; r < nrow; r++) {
        int k = rows[r]; uint64_t obj = (uint64_t)(uintptr_t)base;
        if (k_locks[k].ptr_off && (!rd((uint64_t)(uintptr_t)(base + k_locks[k].ptr_off), &obj, sizeof obj) || !obj)) continue;   // not created yet
        if (k_locks[k].ptr2 && (!rd(obj + k_locks[k].ptr2, &obj, sizeof obj) || !obj)) continue;   // the class's static fields not allocated yet
        for (int c = 0; c < k_locks[k].copies; c++) {
            uint64_t a = obj + k_locks[k].field + 4 * (uint64_t)c; uint32_t cur, want; char was[16];
            if (!rd(a, &cur, sizeof cur)) break;
            if (k_locks[k].kind != VSYNCS_I32) {
                int ms = k_locks[k].kind == MS_F32 ? 1 : k_locks[k].kind == SEC_F32 ? 1000 : 0; float f, w = ms ? ms_want(target) / (float)ms : (float)frate; memcpy(&f, &cur, sizeof f); memcpy(&want, &w, sizeof want);
                if (cur == want || !(ms ? f * (float)ms >= 8 && f * (float)ms <= 100 : f >= 10 && f <= 120)) continue;   // already set, or not set yet (RE Engine: 6000 at boot; Unreal: 0 = no limit until the config sets it)
                snprintf(was, sizeof was, ms ? "%.3f ms" : "%g", ms ? f * (float)ms : f);
            } else {
                want = 60 / (uint32_t)target;
                if (cur == want || cur < 1 || cur > 4) continue;
                snprintf(was, sizeof was, "%u", cur);
            }
            uint32_t *p = (uint32_t *)(uintptr_t)a;
            dm_guest_write_prepare(p, sizeof *p); __atomic_store_n(p, want, __ATOMIC_RELAXED);
            if (nlog[k] < 24) { nlog[k]++; char now[24];
                if (k_locks[k].kind == MS_F32 || k_locks[k].kind == SEC_F32) snprintf(now, sizeof now, "%.3f ms (%d fps)", ms_want(target), target);
                else snprintf(now, sizeof now, "%u%s", k_locks[k].kind == FPS_F32 ? (unsigned)frate : want, k_locks[k].kind == FPS_F32 ? " fps" : " vsyncs");
                LOG("main: %s%s %s → %s (%s)", k_locks[k].what, k_locks[k].copies > 1 ? (c ? " (render thread)" : " (game thread)") : "", was, now, src); }
        }
    }
}

// The Mac's DM_CTL "cvarf <main offset> <value>" (hle_hid.c), for trying an Unreal console variable while the game runs: the TAutoConsoleVariable at main+offset holds at +0x10
// the pointer to its value, the game thread's copy then the render thread's; both are set to the float
void dm_ctl_cvar_f32(uint64_t off, float v) {
    for (int i = 0; i < g_nmod; i++) if (!strcmp(g_mod[i].name, "main")) {
        uint64_t obj; if (!rd((uint64_t)(uintptr_t)(g_mod[i].base + off + 0x10), &obj, sizeof obj) || !obj) { LOG("DM_CTL: cvarf main+%#llx: no value pointer yet", (unsigned long long)off); return; }
        for (int c = 0; c < 2; c++) { float *p = (float *)(uintptr_t)(obj + 4 * (uint64_t)c); dm_guest_write_prepare(p, sizeof *p); *p = v; }
        LOG("DM_CTL: cvarf main+%#llx = %g (both copies at %#llx)", (unsigned long long)off, v, (unsigned long long)obj);
    }
}
// "peek <guest address> <count>": count floats (and their bits) from guest memory, read safely, to the log
void dm_ctl_peek(uint64_t a, int n) {
    for (int i = 0; i < n && i < 64; i += 4) {
        uint32_t w[4] = {0}; int k = n - i < 4 ? n - i : 4;
        if (!rd_dbg(a + 4 * (uint64_t)i, w, 4 * (size_t)k)) { LOG("DM_CTL: peek %#llx: not readable", (unsigned long long)(a + 4 * (uint64_t)i)); return; }
        float f[4]; memcpy(f, w, sizeof f);
        LOG("DM_CTL: peek %#llx: %g %g %g %g (%08x %08x %08x %08x)", (unsigned long long)(a + 4 * (uint64_t)i), f[0], f[1], f[2], f[3], w[0], w[1], w[2], w[3]);
    }
}
// "pokei <guest address> <value>": one 32-bit int written to guest memory (an engine's switch tried while the game runs, its address found from its registration)
void dm_ctl_poke_i32(uint64_t a, int32_t v) {
    uint32_t was; if (!rd_dbg(a, &was, 4)) { LOG("DM_CTL: pokei %#llx: not readable", (unsigned long long)a); return; }
    int32_t *p = (int32_t *)(uintptr_t)a; dm_guest_write_prepare(p, sizeof *p); *p = v;
    LOG("DM_CTL: pokei %#llx: %d → %d", (unsigned long long)a, (int32_t)was, v);
}
// "memdump <guest address> <bytes> <path>": guest memory to a file, read safely (stops at the first unreadable page)
void dm_ctl_memdump(uint64_t a, uint64_t n, const char *path) {
    FILE *f = fopen(path, "wb"); if (!f) { LOG("[RED] DM_CTL: memdump: cannot open %s", path); return; }
    static uint8_t buf[1 << 16]; uint64_t done = 0;
    while (done < n) { size_t k = n - done < sizeof buf ? (size_t)(n - done) : sizeof buf; if (!rd_dbg(a + done, buf, k)) break; fwrite(buf, 1, k, f); done += k; }
    fclose(f); LOG("DM_CTL: memdump %#llx: %llu of %llu bytes → %s", (unsigned long long)a, (unsigned long long)done, (unsigned long long)n, path);
}
// "cvari <main offset> <value>": the same for an int console variable
void dm_ctl_cvar_i32(uint64_t off, int32_t v) {
    for (int i = 0; i < g_nmod; i++) if (!strcmp(g_mod[i].name, "main")) {
        uint64_t obj; if (!rd((uint64_t)(uintptr_t)(g_mod[i].base + off + 0x10), &obj, sizeof obj) || !obj) { LOG("DM_CTL: cvari main+%#llx: no value pointer yet", (unsigned long long)off); return; }
        for (int c = 0; c < 2; c++) { int32_t *p = (int32_t *)(uintptr_t)(obj + 4 * (uint64_t)c); dm_guest_write_prepare(p, sizeof *p); *p = v; }
        LOG("DM_CTL: cvari main+%#llx = %d (both copies at %#llx)", (unsigned long long)off, v, (unsigned long long)obj);
    }
}
