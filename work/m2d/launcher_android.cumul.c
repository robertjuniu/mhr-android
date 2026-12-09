// Android port, the launcher's native side (org.nx2a.rise.LauncherActivity, work/m2d/launcher/): the game's own files read by path from the player's RomFS.
// Capcom's RE Engine keeps every file of Monster Hunter Rise in KPKA archives (RomFS/re_chunk_000.pak and its 16 .patch_NNN.pak, 19.6 GB): 'KPKA', u8 version 4,
// u8 0, u16 features (0: a plain table), u32 count, u32 fingerprint, then count 0x30-byte entries {u32 murmur3 of the lower-case path, u32 of the upper-case one,
// u64 offset, u64 stored length, u64 length, u64 attributes (bits 0-3: 0 stored, 1 raw deflate, 2 zstd), u64 checksum}; a later patch replaces the same path
// (shader_split.py kpka_entries / kpka_jobs, the same reading). The path hash is murmur3_x86_32 of the path in UTF-16LE with seed 0xffffffff. Nothing of the game
// is in the APK: the launcher reads these files at run time and keeps what it makes from them (fonts, textures as PNG) in the app's own files folder
#include "dm.h"
#include <jni.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/wait.h>
#include <zlib.h>
#include "zstd.h"
#include "romfs_vmap.h"

typedef struct { uint64_t hash, off, csz, usz; uint32_t attr, pak; } pak_ent;
static pak_ent *g_ents; static size_t g_nents; static char g_paks[17][600]; static int g_pak_vidx[17]; static int g_npaks;
static pthread_mutex_t g_pak_mu = PTHREAD_MUTEX_INITIALIZER;

static uint32_t mm3(const uint8_t *d, size_t n) {   // murmur3_x86_32, seed 0xffffffff
    uint32_t h = 0xffffffffu, k; const uint32_t c1 = 0xcc9e2d51u, c2 = 0x1b873593u; size_t i = 0;
    for (; i + 4 <= n; i += 4) { memcpy(&k, d + i, 4); k *= c1; k = k << 15 | k >> 17; k *= c2; h ^= k; h = h << 13 | h >> 19; h = h * 5 + 0xe6546b64u; }
    k = 0; switch (n & 3) { case 3: k ^= (uint32_t)d[i + 2] << 16; /* fallthrough */ case 2: k ^= (uint32_t)d[i + 1] << 8; /* fallthrough */ case 1: k ^= d[i]; k *= c1; k = k << 15 | k >> 17; k *= c2; h ^= k; }
    h ^= (uint32_t)n; h ^= h >> 16; h *= 0x85ebca6bu; h ^= h >> 13; h *= 0xc2b2ae35u; h ^= h >> 16; return h;
}
static uint64_t path_hash(const char *p) {   // (the game's paths are ASCII)
    size_t n = strlen(p); uint8_t lo[1024], up[1024]; if (n > 512) return 0;
    for (size_t i = 0; i < n; i++) { char c = p[i]; lo[2 * i] = c >= 'A' && c <= 'Z' ? c + 32 : c; up[2 * i] = c >= 'a' && c <= 'z' ? c - 32 : c; lo[2 * i + 1] = up[2 * i + 1] = 0; }
    return mm3(lo, 2 * n) | (uint64_t)mm3(up, 2 * n) << 32;
}
static int ent_cmp(const void *a, const void *b) { const pak_ent *x = a, *y = b; return x->hash < y->hash ? -1 : x->hash > y->hash ? 1 : x->pak < y->pak ? -1 : x->pak > y->pak; }
static int pak_index(void) {   // once: every archive's table, a later archive winning a path (sorted by hash, then archive: the last of a run wins)
    if (g_ents) return 1;
    const char *rom = getenv("DM_ROMFS");
    size_t cap = 0;
    if (rom) {
        for (int i = 0; i < 17; i++) {
            char *p = g_paks[g_npaks];
            if (i) snprintf(p, sizeof g_paks[0], "%s/re_chunk_000.pak.patch_%03d.pak", rom, i); else snprintf(p, sizeof g_paks[0], "%s/re_chunk_000.pak", rom);
            FILE *f = fopen(p, "rb"); uint8_t h[16]; if (!f) continue;
            if (fread(h, 1, 16, f) != 16 || memcmp(h, "KPKA", 4) || h[4] != 4 || h[6] || h[7]) { fclose(f); LOG("[RED] [launcher] %s: not a plain KPKA 4 archive", p); continue; }
            uint32_t n; memcpy(&n, h + 8, 4); uint8_t *t = malloc((size_t)n * 0x30);
            if (!t || fread(t, 0x30, n, f) != n) { free(t); fclose(f); continue; }
            fclose(f);
            if (g_nents + n > cap) { cap = (g_nents + n) * 2; pak_ent *e = realloc(g_ents, cap * sizeof *e); if (!e) { free(t); return 0; } g_ents = e; }
            for (uint32_t j = 0; j < n; j++) { const uint8_t *r = t + 0x30 * j; pak_ent *e = &g_ents[g_nents++]; uint32_t lo, hi;
                memcpy(&lo, r, 4); memcpy(&hi, r + 4, 4); e->hash = lo | (uint64_t)hi << 32; memcpy(&e->off, r + 8, 8); memcpy(&e->csz, r + 16, 8); memcpy(&e->usz, r + 24, 8);
                uint64_t a; memcpy(&a, r + 32, 8); e->attr = (uint32_t)a; e->pak = (uint32_t)g_npaks; }
            free(t); g_pak_vidx[g_npaks] = -1; g_npaks++;
        }
    }
    if (!g_nents && dm_vmap_active()) {
        for (int i = 0; i < 17; i++) {
            char rel[128];
            if (i) snprintf(rel, sizeof rel, "re_chunk_000.pak.patch_%03d.pak", i); else snprintf(rel, sizeof rel, "re_chunk_000.pak");
            int vidx = dm_vmap_lookup_file(rel);
            if (vidx < 0) continue;
            uint8_t h[16];
            if (dm_vmap_read(vidx, 0, h, 16) != 16 || memcmp(h, "KPKA", 4) || h[4] != 4 || h[6] || h[7]) continue;
            uint32_t n; memcpy(&n, h + 8, 4); uint8_t *t = malloc((size_t)n * 0x30);
            if (!t || dm_vmap_read(vidx, 16, t, (size_t)n * 0x30) != (int64_t)((size_t)n * 0x30)) { free(t); continue; }
            if (g_nents + n > cap) { cap = (g_nents + n) * 2; pak_ent *e = realloc(g_ents, cap * sizeof *e); if (!e) { free(t); return 0; } g_ents = e; }
            for (uint32_t j = 0; j < n; j++) { const uint8_t *r = t + 0x30 * j; pak_ent *e = &g_ents[g_nents++]; uint32_t lo, hi;
                memcpy(&lo, r, 4); memcpy(&hi, r + 4, 4); e->hash = lo | (uint64_t)hi << 32; memcpy(&e->off, r + 8, 8); memcpy(&e->csz, r + 16, 8); memcpy(&e->usz, r + 24, 8);
                uint64_t a; memcpy(&a, r + 32, 8); e->attr = (uint32_t)a; e->pak = (uint32_t)g_npaks; }
            free(t); snprintf(g_paks[g_npaks], sizeof g_paks[0], "vmap:%s", rel); g_pak_vidx[g_npaks] = vidx; g_npaks++;
        }
    }
    if (!g_nents) return 0;
    qsort(g_ents, g_nents, sizeof *g_ents, ent_cmp);
    LOG("[launcher] the game's archives: %d, %zu entries%s", g_npaks, g_nents, g_npaks && g_pak_vidx[0] >= 0 ? " (direct XCI/NSP vmap)" : "");
    return 1;
}
static const pak_ent *pak_find(uint64_t h) {
    size_t lo = 0, hi = g_nents;
    while (lo < hi) { size_t m = (lo + hi) / 2; if (g_ents[m].hash < h) lo = m + 1; else hi = m; }
    const pak_ent *e = NULL; for (; lo < g_nents && g_ents[lo].hash == h; lo++) e = &g_ents[lo];   // the newest archive's
    return e;
}
// a file of the game by path, decompressed (malloc'd), or NULL
static uint8_t *pak_read(const char *path, size_t *len) {
    // the entry, its archive's path and vmap index copied under the lock: nativeSetRomfs / nativeVmapLoad free g_ents from another thread (2026-12-05 audit)
    pak_ent ent; char pak[sizeof g_paks[0]]; int vidx = -1;
    pthread_mutex_lock(&g_pak_mu);
    const pak_ent *found = pak_index() ? pak_find(path_hash(path)) : NULL;
    if (found) { ent = *found; vidx = g_pak_vidx[ent.pak]; memcpy(pak, g_paks[ent.pak], sizeof pak); }
    pthread_mutex_unlock(&g_pak_mu);
    const pak_ent *e = found ? &ent : NULL; if (!e || e->usz > (256u << 20) || e->csz > (256u << 20)) return NULL;
    uint8_t *raw = malloc(e->csz ? e->csz : 1), *out = NULL;
    int good = 0;
    if (raw) {
        if (vidx >= 0) {
            good = dm_vmap_read(vidx, e->off, raw, (size_t)e->csz) == (int64_t)e->csz;
        } else {
            FILE *f = fopen(pak, "rb");
            if (f) {
                good = !fseeko(f, (off_t)e->off, SEEK_SET) && fread(raw, 1, e->csz, f) == e->csz;
                fclose(f);
            }
        }
    }
    if (!good) { free(raw); return NULL; }
    unsigned c = e->attr & 15;
    if (c == 0) { *len = e->csz; return raw; }
    out = malloc(e->usz ? e->usz : 1);
    if (out && c == 2) good = ZSTD_decompress(out, e->usz, raw, e->csz) == e->usz;
    else if (out && c == 1) { z_stream z = {0}; good = inflateInit2(&z, -15) == Z_OK; if (good) { z.next_in = raw; z.avail_in = (uInt)e->csz; z.next_out = out; z.avail_out = (uInt)e->usz; good = inflate(&z, Z_FINISH) == Z_STREAM_END && z.total_out == e->usz; inflateEnd(&z); } }
    else good = 0;
    free(raw); if (!good) { free(out); LOG("[RED] [launcher] %s: could not be decompressed (attributes %#x)", path, e->attr); return NULL; }
    *len = e->usz; return out;
}
JNIEXPORT jbyteArray JNICALL Java_org_nx2a_rise_LauncherActivity_nativePakFile(JNIEnv *E, jclass c, jstring jp) {
    (void)c; const char *p = jp ? (*E)->GetStringUTFChars(E, jp, NULL) : NULL; if (!p) return NULL;
    size_t n = 0; uint8_t *d = pak_read(p, &n);
    if (!d) LOG("[launcher] %s: not in the game's archives", p);
    (*E)->ReleaseStringUTFChars(E, jp, p);
    if (!d) return NULL;
    jbyteArray a = (*E)->NewByteArray(E, (jsize)n); if (a) (*E)->SetByteArrayRegion(E, a, 0, (jsize)n, (const jbyte *)d);
    free(d); return a;
}
JNIEXPORT jint JNICALL Java_org_nx2a_rise_LauncherActivity_nativeClearCloexec(JNIEnv *E, jclass c, jint fd) {
    (void)E; (void)c;
    int fl = fcntl((int)fd, F_GETFD);
    if (fl < 0) return -1;
    return fcntl((int)fd, F_SETFD, fl & ~FD_CLOEXEC);
}
JNIEXPORT void JNICALL Java_org_nx2a_rise_LauncherActivity_nativeSetRomfs(JNIEnv *E, jclass c, jstring jp) {
    (void)c;
    const char *p = jp ? (*E)->GetStringUTFChars(E, jp, NULL) : NULL;
    if (!p) return;
    pthread_mutex_lock(&g_pak_mu);
    setenv("DM_ROMFS", p, 1);
    free(g_ents); g_ents = NULL; g_nents = 0; g_npaks = 0;
    pthread_mutex_unlock(&g_pak_mu);
    (*E)->ReleaseStringUTFChars(E, jp, p);
}
JNIEXPORT jint JNICALL Java_org_nx2a_rise_LauncherActivity_nativeVmapLoad(JNIEnv *E, jclass c, jstring jvmap, jstring jkeys, jintArray jfds) {
    (void)c;
    if (!jvmap || !jkeys || !jfds) return -22;
    const char *vp = (*E)->GetStringUTFChars(E, jvmap, NULL);
    const char *kp = (*E)->GetStringUTFChars(E, jkeys, NULL);
    jsize n = (*E)->GetArrayLength(E, jfds);
    jint *el = n > 0 ? (*E)->GetIntArrayElements(E, jfds, NULL) : NULL;
    int rc = -22;
    if (vp && kp && el && n > 0) {
        int fds[64];
        int cnt = n > 64 ? 64 : (int)n;
        for (int i = 0; i < cnt; i++) fds[i] = (int)el[i];
        pthread_mutex_lock(&g_pak_mu);
        rc = dm_vmap_load(vp, kp, fds, cnt);
        if (rc == 0) { free(g_ents); g_ents = NULL; g_nents = 0; g_npaks = 0; }
        pthread_mutex_unlock(&g_pak_mu);
    }
    if (el) (*E)->ReleaseIntArrayElements(E, jfds, el, JNI_ABORT);
    if (kp) (*E)->ReleaseStringUTFChars(E, jkeys, kp);
    if (vp) (*E)->ReleaseStringUTFChars(E, jvmap, vp);
    return (jint)rc;
}
JNIEXPORT jlong JNICALL Java_org_nx2a_rise_LauncherActivity_nativeVmapTotalBytes(JNIEnv *E, jclass c) {
    (void)E; (void)c;
    return (jlong)dm_vmap_total_bytes();
}

static void free_cstr_arr(char **a, jsize n) {
    if (!a) return;
    for (jsize i = 0; i < n; i++) free(a[i]);
    free(a);
}
static char **jstr_arr_to_c(JNIEnv *E, jobjectArray ja, jsize *out_n) {
    jsize n = ja ? (*E)->GetArrayLength(E, ja) : 0;
    *out_n = n;
    char **a = (char **)calloc((size_t)n + 1, sizeof(char *));
    if (!a) return NULL;
    for (jsize i = 0; i < n; i++) {
        jstring js = (jstring)(*E)->GetObjectArrayElement(E, ja, i);
        const char *s = js ? (*E)->GetStringUTFChars(E, js, NULL) : NULL;
        a[i] = strdup(s ? s : "");
        if (s) (*E)->ReleaseStringUTFChars(E, js, s);
        if (js) (*E)->DeleteLocalRef(E, js);
        if (!a[i]) { free_cstr_arr(a, n); return NULL; }
    }
    return a;
}
// Spawn a child executable keeping only stdin=/dev/null, stdout/stderr pipes, and keepFds[0..nk-1] mapped to FDs 3..(3+nk-1).
// Avoids Android ART ProcessBuilder's closeDescriptors() which closes all FDs >= 3 even when FD_CLOEXEC is cleared.
JNIEXPORT jintArray JNICALL Java_org_nx2a_rise_LauncherActivity_nativeSpawnWithFds(JNIEnv *E, jclass c, jobjectArray jargv, jobjectArray jenvp, jintArray jfds) {
    (void)c;
    jsize argc = 0, envc = 0;
    char **argv = jstr_arr_to_c(E, jargv, &argc);
    if (!argv || argc < 1) { free_cstr_arr(argv, argc); return NULL; }
    char **envp = jstr_arr_to_c(E, jenvp, &envc);
    if (!envp) { free_cstr_arr(argv, argc); return NULL; }

    int kfds[64]; int nk = 0;
    if (jfds) {
        jsize n = (*E)->GetArrayLength(E, jfds);
        if (n > 64) n = 64;
        if (n > 0) {
            jint *el = (*E)->GetIntArrayElements(E, jfds, NULL);
            if (!el) { free_cstr_arr(argv, argc); free_cstr_arr(envp, envc); return NULL; }
            for (jsize i = 0; i < n; i++) kfds[i] = (int)el[i];
            nk = (int)n;
            (*E)->ReleaseIntArrayElements(E, jfds, el, JNI_ABORT);
        }
    }

    int outp[2] = {-1, -1}, errp[2] = {-1, -1}, devnull = -1;
    if (pipe2(outp, O_CLOEXEC) != 0 || pipe2(errp, O_CLOEXEC) != 0 || (devnull = open("/dev/null", O_RDONLY | O_CLOEXEC)) < 0) {
        if (outp[0] >= 0) close(outp[0]); if (outp[1] >= 0) close(outp[1]);
        if (errp[0] >= 0) close(errp[0]); if (errp[1] >= 0) close(errp[1]);
        if (devnull >= 0) close(devnull);
        free_cstr_arr(argv, argc); free_cstr_arr(envp, envc);
        return NULL;
    }

    pid_t pid = fork();
    if (pid == 0) {
        // Child: async-signal-safe syscalls only. Relocate any FD < (3 + nk) before dup2 so nothing is clobbered.
        int min_tmp = 3 + nk;
        if (devnull < min_tmp) { devnull = fcntl(devnull, F_DUPFD_CLOEXEC, min_tmp); if (devnull < 0) _exit(126); }
        if (outp[1] < min_tmp) { outp[1] = fcntl(outp[1], F_DUPFD_CLOEXEC, min_tmp); if (outp[1] < 0) _exit(126); }
        if (errp[1] < min_tmp) { errp[1] = fcntl(errp[1], F_DUPFD_CLOEXEC, min_tmp); if (errp[1] < 0) _exit(126); }
        for (int i = 0; i < nk; i++) {
            if (kfds[i] < min_tmp) { kfds[i] = fcntl(kfds[i], F_DUPFD_CLOEXEC, min_tmp); if (kfds[i] < 0) _exit(126); }
        }
        if (dup2(devnull, 0) < 0 || dup2(outp[1], 1) < 0 || dup2(errp[1], 2) < 0) _exit(126);
        fcntl(0, F_SETFD, 0); fcntl(1, F_SETFD, 0); fcntl(2, F_SETFD, 0);
        for (int i = 0; i < nk; i++) {
            if (dup2(kfds[i], 3 + i) < 0) _exit(126);
            fcntl(3 + i, F_SETFD, 0);
        }
        execve(argv[0], argv, envp);
        _exit(127);
    }

    close(devnull); close(outp[1]); close(errp[1]);
    free_cstr_arr(argv, argc); free_cstr_arr(envp, envc);
    if (pid < 0) {
        close(outp[0]); close(errp[0]);
        return NULL;
    }
    jintArray res = (*E)->NewIntArray(E, 3);
    if (!res) { close(outp[0]); close(errp[0]); return NULL; }
    jint vals[3] = { (jint)pid, (jint)outp[0], (jint)errp[0] };
    (*E)->SetIntArrayRegion(E, res, 0, 3, vals);
    return res;
}
JNIEXPORT jint JNICALL Java_org_nx2a_rise_LauncherActivity_nativeWaitPid(JNIEnv *E, jclass c, jint pid) {
    (void)E; (void)c;
    if (pid <= 0) return -1;
    int st = 0; pid_t r;
    do { r = waitpid((pid_t)pid, &st, 0); } while (r < 0 && errno == EINTR);
    if (r < 0) return -1;
    if (WIFEXITED(st)) return (jint)WEXITSTATUS(st);
    if (WIFSIGNALED(st)) return (jint)(128 + WTERMSIG(st));
    return -1;
}
