/* libnxpy_host.so: native Android arm64 launcher for embedded CPython 3.14.
 * Expects NX_PY_HOME in environment (directory containing stdlib.zip and scripts/).
 * argv matches standard python3: libnxpy_host.so <script.py> [args...],
 * so os.execve(sys.executable, [sys.executable] + sys.argv, env) works seamlessly! */
#include <dlfcn.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef int (*Py_BytesMain_t)(int argc, char **argv);

int main(int argc, char **argv) {
    char self[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n <= 0) { fprintf(stderr, "nxpy_host: readlink failed\n"); return 10; }
    self[n] = '\0';
    char exe_full[PATH_MAX];
    memcpy(exe_full, self, (size_t)n + 1);
    char *slash = strrchr(self, '/');
    if (!slash) { fprintf(stderr, "nxpy_host: bad exe path\n"); return 11; }
    *slash = '\0';

    const char *old_ld = getenv("LD_LIBRARY_PATH");
    char ld_buf[PATH_MAX * 2];
    if (old_ld && old_ld[0]) snprintf(ld_buf, sizeof(ld_buf), "%s:%s", self, old_ld);
    else snprintf(ld_buf, sizeof(ld_buf), "%s", self);
    setenv("LD_LIBRARY_PATH", ld_buf, 1);
    setenv("NX_NATIVE_LIB_DIR", self, 1);

    const char *py_home = getenv("NX_PY_HOME");
    if (!py_home || !py_home[0]) {
        fprintf(stderr, "nxpy_host: NX_PY_HOME not set\n");
        return 2;
    }
    char py_path[PATH_MAX * 3];
    snprintf(py_path, sizeof(py_path), "%s/scripts:%s/stdlib.zip", py_home, py_home);
    setenv("PYTHONHOME", py_home, 1);
    setenv("PYTHONPATH", py_path, 1);
    setenv("PYTHONNOUSERSITE", "1", 1);
    setenv("PYTHONDONTWRITEBYTECODE", "1", 1);
    setenv("PYTHONUNBUFFERED", "1", 1);
    setenv("PYTHONUTF8", "1", 1);

    char libpy[PATH_MAX];
    snprintf(libpy, sizeof(libpy), "%s/libpython3.14.so", self);
    void *h = dlopen(libpy, RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
        fprintf(stderr, "nxpy_host: dlopen(%s): %s\n", libpy, dlerror());
        return 12;
    }
    Py_BytesMain_t py_main = (Py_BytesMain_t)dlsym(h, "Py_BytesMain");
    if (!py_main) {
        fprintf(stderr, "nxpy_host: dlsym(Py_BytesMain): %s\n", dlerror());
        return 13;
    }

    /* Ensure argv[0] is the full path so sys.executable resolves cleanly for os.execve */
    char **py_argv = (char **)calloc((size_t)(argc + 1), sizeof(char *));
    py_argv[0] = exe_full;
    for (int i = 1; i < argc; i++) py_argv[i] = argv[i];
    int rc = py_main(argc, py_argv);
    free(py_argv);
    return rc;
}
