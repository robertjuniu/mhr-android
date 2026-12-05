/* libnxconv_host.so: native Android arm64 launcher for .NET 10 (linux-bionic-arm64).
 * 1) Disables Android Scudo heap pointer tagging (M_BIONIC_SET_HEAP_TAGGING_LEVEL = 0)
 *    before loading libhostfxr.so so HOST_RUNTIME_CONTRACT pointers pass cleanly to MonoVM.
 * 2) Uses hostfxr_initialize_for_dotnet_command_line + hostfxr_set_runtime_property_value
 *    to point System.Private.CoreLib.dll inside TRUSTED_PLATFORM_ASSEMBLIES to the managed
 *    app directory (<files>/conv/dotnet/) while keeping native .so libraries in nativeLibraryDir
 *    (required by Android SELinux W^X on API 29+). */
#include <dlfcn.h>
#include <limits.h>
#include <malloc.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef M_BIONIC_SET_HEAP_TAGGING_LEVEL
#define M_BIONIC_SET_HEAP_TAGGING_LEVEL (-204)
#endif

typedef void *hostfxr_handle;
typedef struct {
    size_t size;
    const char *host_path;
    const char *dotnet_root;
} hostfxr_initialize_parameters;

typedef int32_t (*fn_init_cli)(int argc, const char **argv, const hostfxr_initialize_parameters *params, hostfxr_handle *handle);
typedef int32_t (*fn_get_prop)(hostfxr_handle handle, const char *name, const char **value);
typedef int32_t (*fn_set_prop)(hostfxr_handle handle, const char *name, const char *value);
typedef int32_t (*fn_run_app)(hostfxr_handle handle);
typedef int32_t (*fn_close)(hostfxr_handle handle);

static char *replace_corlib_in_tpa(const char *tpa, const char *app_dir) {
    const char *needle = "System.Private.CoreLib.dll";
    size_t app_len = strlen(app_dir);
    size_t needle_len = strlen(needle);
    size_t tpa_len = strlen(tpa);

    /* Allocate generous buffer: old TPA + new corlib path + separators */
    char *out = (char *)malloc(tpa_len + app_len + needle_len + 16);
    if (!out) return NULL;
    char *w = out;

    const char *p = tpa;
    int replaced = 0;
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t seg_len = colon ? (size_t)(colon - p) : strlen(p);
        int is_corlib = (seg_len >= needle_len &&
                         memcmp(p + seg_len - needle_len, needle, needle_len) == 0 &&
                         (seg_len == needle_len || p[seg_len - needle_len - 1] == '/'));
        if (w != out) *w++ = ':';
        if (is_corlib) {
            memcpy(w, app_dir, app_len); w += app_len;
            *w++ = '/';
            memcpy(w, needle, needle_len); w += needle_len;
            replaced = 1;
        } else {
            memcpy(w, p, seg_len); w += seg_len;
        }
        if (!colon) break;
        p = colon + 1;
    }
    if (!replaced) {
        if (w != out) *w++ = ':';
        memcpy(w, app_dir, app_len); w += app_len;
        *w++ = '/';
        memcpy(w, needle, needle_len); w += needle_len;
    }
    *w = '\0';
    return out;
}

int main(int argc, const char **argv) {
    mallopt(M_BIONIC_SET_HEAP_TAGGING_LEVEL, 0);

    if (argc < 2) {
        fprintf(stderr, "nxconv_host: usage: libnxconv_host.so <app.dll> [args...]\n");
        return 2;
    }

    char self[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n <= 0) {
        fprintf(stderr, "nxconv_host: readlink(/proc/self/exe) failed\n");
        return 10;
    }
    self[n] = '\0';
    char *slash = strrchr(self, '/');
    if (!slash) {
        fprintf(stderr, "nxconv_host: invalid exe path\n");
        return 11;
    }
    char lib_dir[PATH_MAX];
    size_t dir_len = (size_t)(slash - self);
    memcpy(lib_dir, self, dir_len);
    lib_dir[dir_len] = '\0';

    /* Derive managed app_dir from argv[1] (e.g. /data/.../files/conv/dotnet/nxconv.dll) */
    char app_dir[PATH_MAX];
    const char *app_slash = strrchr(argv[1], '/');
    if (app_slash && (size_t)(app_slash - argv[1]) < sizeof(app_dir)) {
        size_t alen = (size_t)(app_slash - argv[1]);
        memcpy(app_dir, argv[1], alen);
        app_dir[alen] = '\0';
    } else {
        strcpy(app_dir, ".");
    }

    char fxr_path[PATH_MAX];
    /* Preload bundled OpenSSL 3 from lib_dir (before Android BoringSSL) if present */
    if (snprintf(fxr_path, sizeof(fxr_path), "%s/libcrypto.so", lib_dir) < (int)sizeof(fxr_path))
        dlopen(fxr_path, RTLD_NOW | RTLD_GLOBAL);
    if (snprintf(fxr_path, sizeof(fxr_path), "%s/libssl.so", lib_dir) < (int)sizeof(fxr_path))
        dlopen(fxr_path, RTLD_NOW | RTLD_GLOBAL);
    if (snprintf(fxr_path, sizeof(fxr_path), "%s/libhostfxr.so", lib_dir) >= (int)sizeof(fxr_path)) {
        fprintf(stderr, "nxconv_host: path too long\n");
        return 12;
    }

    void *h = dlopen(fxr_path, RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
        fprintf(stderr, "nxconv_host: dlopen(%s): %s\n", fxr_path, dlerror());
        return 13;
    }

    fn_init_cli p_init = (fn_init_cli)dlsym(h, "hostfxr_initialize_for_dotnet_command_line");
    fn_get_prop p_get  = (fn_get_prop)dlsym(h, "hostfxr_get_runtime_property_value");
    fn_set_prop p_set  = (fn_set_prop)dlsym(h, "hostfxr_set_runtime_property_value");
    fn_run_app  p_run  = (fn_run_app)dlsym(h, "hostfxr_run_app");
    fn_close    p_cls  = (fn_close)dlsym(h, "hostfxr_close");
    if (!p_init || !p_get || !p_set || !p_run || !p_cls) {
        fprintf(stderr, "nxconv_host: missing hostfxr hosting symbols\n");
        return 14;
    }

    hostfxr_initialize_parameters params;
    params.size = sizeof(params);
    params.host_path = self;
    params.dotnet_root = lib_dir;

    hostfxr_handle ctx = NULL;
    int32_t rc = p_init(argc - 1, argv + 1, &params, &ctx);
    if (rc != 0 || !ctx) {
        fprintf(stderr, "nxconv_host: hostfxr_initialize_for_dotnet_command_line failed: %#x\n", rc);
        return rc ? rc : 15;
    }

    const char *tpa = NULL;
    if (p_get(ctx, "TRUSTED_PLATFORM_ASSEMBLIES", &tpa) == 0 && tpa) {
        char *fixed = replace_corlib_in_tpa(tpa, app_dir);
        if (fixed) {
            p_set(ctx, "TRUSTED_PLATFORM_ASSEMBLIES", fixed);
            free(fixed);
        }
    }

    const char *ndir = NULL;
    if (p_get(ctx, "NATIVE_DLL_SEARCH_DIRECTORIES", &ndir) == 0 && ndir) {
        size_t need = strlen(ndir) + strlen(lib_dir) + 8;
        char *nbuf = (char *)malloc(need);
        if (nbuf) {
            snprintf(nbuf, need, "%s:%s/:", ndir, lib_dir);
            p_set(ctx, "NATIVE_DLL_SEARCH_DIRECTORIES", nbuf);
            free(nbuf);
        }
    }

    int32_t run_rc = p_run(ctx);
    p_cls(ctx);
    return (int)run_rc;
}
