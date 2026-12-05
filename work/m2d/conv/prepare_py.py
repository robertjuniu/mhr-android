"""Prepare minimal Python 3.14 + Capstone AArch64 + patch_nso runtime for Android arm64.
Outputs:
  work/m2d/conv/out/lib/   : libpython3.14.so, libcrypto.so, libssl.so, libpy_<mod>.so (all 16 KB aligned, stripped)
  work/m2d/conv/out/py/    : stdlib.zip + scripts/ (nx_patch_runner.py, patch_nso.py, nso_asm.py, nso_code.py, sdk_patches.py, capstone/, lz4/)
"""
import shutil, subprocess, tarfile, zipfile
from pathlib import Path

root = Path(__file__).resolve().parents[3]   # the project root (this file is work/m2d/conv/prepare_py.py)
bin_ = root / "work/toolchains/r27/toolchains/android-ndk-r27c/toolchains/llvm/prebuilt/windows-x86_64/bin"
cc = str(bin_ / "clang.exe")
strip = str(bin_ / "llvm-strip.exe")
pmap = [f"-ffile-prefix-map={root}=/src", f"-ffile-prefix-map={root.as_posix()}=/src"]

tc_py_tar = root / "work/toolchains/android-conv/python-3.14.0-aarch64-linux-android.tar.gz"
dm_tools = root / "work/nx2android/nxnative/dm/tools"
venv_cap = root / "work/toolchains/venv/Lib/site-packages/capstone"

out_lib = root / "work/m2d/conv/out/lib"
out_py = root / "work/m2d/conv/out/py"
out_scripts = out_py / "scripts"
out_lib.mkdir(parents=True, exist_ok=True)
if out_py.exists():
    shutil.rmtree(out_py)
out_scripts.mkdir(parents=True, exist_ok=True)

# 1) Rebuild libnxpy_host.so
py_host = out_lib / "libnxpy_host.so"
subprocess.run([
    cc, "--target=aarch64-linux-android31", "-O2", "-fPIE", "-pie",
    "-Wl,-z,max-page-size=16384", *pmap,
    str(root / "work/m2d/conv/native/nxpy_host.c"), "-ldl", "-o", str(py_host)
], check=True)
subprocess.run([strip, "--strip-unneeded", str(py_host)], check=True)

# 2) Extract core .so + needed dynload .so (renamed libpy_<mod>.so for Android SELinux nativeLibraryDir) + trimmed stdlib.zip
KEEP_DYN = {
    "_bisect", "_blake2", "_ctypes", "_hashlib", "_heapq", "_json", "_md5",
    "_posixsubprocess", "_random", "_sha1", "_sha2", "_sha3", "_struct",
    "array", "binascii", "fcntl", "math", "select", "zlib",
}
DROP_STDLIB_PREFIXES = (
    "test/", "idlelib/", "tkinter/", "turtledemo/", "ensurepip/", "pydoc_data/",
    "unittest/", "email/", "http/", "xml/", "xmlrpc/", "sqlite3/", "asyncio/",
    "multiprocessing/", "curses/", "venv/", "wsgiref/", "dbm/", "html/",
    "urllib/", "config-3.14", "lib-dynload/", "__pycache__/",
)

stdlib_zip_path = out_py / "stdlib.zip"
with tarfile.open(tc_py_tar, "r:gz") as tf, zipfile.ZipFile(stdlib_zip_path, "w", compression=zipfile.ZIP_STORED) as zf:
    for m in tf.getmembers():
        if not m.isfile():
            continue
        name = m.name.lstrip("./")
        if name in ("prefix/lib/libpython3.14.so", "prefix/lib/libcrypto.so", "prefix/lib/libssl.so"):
            dst = out_lib / Path(name).name
            dst.write_bytes(tf.extractfile(m).read())
            subprocess.run([strip, "--strip-unneeded", str(dst)], check=False)
        elif name.startswith("prefix/lib/python3.14/lib-dynload/") and name.endswith(".so"):
            mod = Path(name).name.split(".")[0]
            if mod in KEEP_DYN:
                dst = out_lib / f"libpy_{mod}.so"
                dst.write_bytes(tf.extractfile(m).read())
                subprocess.run([strip, "--strip-unneeded", str(dst)], check=False)
        elif name.startswith("prefix/lib/python3.14/") and name.endswith(".py"):
            rel = name[len("prefix/lib/python3.14/"):]
            if any(rel.startswith(p) or rel == p for p in DROP_STDLIB_PREFIXES):
                continue
            if "/__pycache__/" in rel:
                continue
            zf.writestr(rel, tf.extractfile(m).read())

# 3) Copy patch_nso.py + helpers (exact upstream sources)
for fn in ("patch_nso.py", "nso_asm.py", "nso_code.py", "sdk_patches.py"):
    shutil.copy2(dm_tools / fn, out_scripts / fn)

# 4) Capstone Python package loading libcapstone.so from NX_NATIVE_LIB_DIR
cap_dst = out_scripts / "capstone"
cap_dst.mkdir(parents=True, exist_ok=True)
for pyf in venv_cap.glob("*.py"):
    if pyf.name != "__init__.py":
        shutil.copy2(pyf, cap_dst / pyf.name)
cap_init = (venv_cap / "__init__.py").read_text(encoding="utf-8")
anchor = "import ctypes, ctypes.util"
assert anchor in cap_init
cap_init = cap_init.replace(anchor, "import ctypes, ctypes.util\n_nx_ld = os.environ.get('NX_NATIVE_LIB_DIR')\n", 1)
anchor2 = "_path_list = ["
assert anchor2 in cap_init
cap_init = cap_init.replace(anchor2, "_path_list = ([_nx_ld] if _nx_ld else []) + [", 1)
(cap_dst / "__init__.py").write_text(cap_init, encoding="utf-8")

# 5) lz4.block shim calling libnxconv_native.so:nx_lz4_decompress_block
lz4_dst = out_scripts / "lz4"
lz4_dst.mkdir(parents=True, exist_ok=True)
(lz4_dst / "__init__.py").write_text("from . import block\n", encoding="utf-8")
(lz4_dst / "block.py").write_text("""import ctypes, os
_lib = ctypes.CDLL(os.path.join(os.environ['NX_NATIVE_LIB_DIR'], 'libnxconv_native.so'))
_dec = _lib.nx_lz4_decompress_block
_dec.argtypes = [ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_int]
_dec.restype = ctypes.c_int

def decompress(source, uncompressed_size=0):
    if not isinstance(source, (bytes, bytearray)):
        source = bytes(source)
    out = ctypes.create_string_buffer(uncompressed_size)
    n = _dec(source, len(source), out, uncompressed_size)
    if n < 0:
        raise ValueError(f'lz4 block decompress failed: {n}')
    return out.raw[:n]
""", encoding="utf-8")

# 6) sitecustomize.py: registers Android nativeLibraryDir MetaPathFinder for libpy_<mod>.so!
(out_scripts / "sitecustomize.py").write_text("""import importlib.abc, importlib.machinery, os, sys

class _AndroidDynloadFinder(importlib.abc.MetaPathFinder):
    def __init__(self, libdir):
        self.libdir = libdir
    def find_spec(self, fullname, path, target=None):
        if '.' in fullname:
            return None
        so = os.path.join(self.libdir, f'libpy_{fullname}.so')
        if os.path.isfile(so):
            loader = importlib.machinery.ExtensionFileLoader(fullname, so)
            return importlib.machinery.ModuleSpec(fullname, loader, origin=so)
        return None

_ld = os.environ.get('NX_NATIVE_LIB_DIR')
if _ld:
    sys.meta_path.insert(0, _AndroidDynloadFinder(_ld))
""", encoding="utf-8")

# 7) nx_patch_runner.py: runs patch_nso.py on subsdk0, sdk, main with progress + checkpoint/resume + BIG_TEXT rerun!
(out_scripts / "nx_patch_runner.py").write_text("""import os, subprocess, sys, time
from pathlib import Path

def emit(pm, done, total, label):
    print(f'PROG\\tpatch\\t{pm}\\t{done}\\t{total}\\t0\\t{label}', flush=True)

def main():
    # Usage: nx_patch_runner.py <exefs_dir> <mods_dir> [--resume]
    if len(sys.argv) < 3:
        sys.stderr.write('usage: nx_patch_runner.py <exefs_dir> <mods_dir> [--resume]\\n')
        return 2
    exefs = Path(sys.argv[1])
    mods = Path(sys.argv[2])
    resume = '--resume' in sys.argv[3:]
    mods.mkdir(parents=True, exist_ok=True)

    scripts_dir = Path(__file__).resolve().parent
    patch_nso = str(scripts_dir / 'patch_nso.py')
    plan = [
        ('subsdk0', 0, 100),
        ('sdk', 100, 250),
        ('main', 250, 1000),
    ]
    env = dict(os.environ, DM_TARGET='android')
    total = len(plan)
    for idx, (name, p0, p1) in enumerate(plan):
        src = exefs / name
        if not src.is_file():
            sys.stderr.write(f'[RED] missing NSO module: {src}\\n')
            return 3
        done_marker = mods / f'.{name}.done'
        out_bin = mods / f'{name}.patched.bin'
        if resume and done_marker.is_file() and out_bin.is_file() and out_bin.stat().st_size > 0:
            emit(p1, idx + 1, total, f'Módulo {name} já pronto')
            continue
        emit(p0, idx, total, f'Reescrevendo módulo {name} ({idx + 1}/{total})...')
        t0 = time.time()
        rc = subprocess.call([sys.executable, patch_nso, str(src), str(mods), name], env=env)
        if rc != 0:
            sys.stderr.write(f'[RED] patch_nso failed on {name} (exit {rc})\\n')
            return rc
        done_marker.write_text(f'{time.time() - t0:.2f}s\\n')
        emit(p1, idx + 1, total, f'Módulo {name} pronto ({idx + 1}/{total})')
    emit(1000, total, total, 'Módulos prontos')
    print('PATCH_READY', flush=True)
    return 0

if __name__ == '__main__':
    sys.exit(main())
""", encoding="utf-8")

# Report sizes
py_sos = sorted(p for p in out_lib.iterdir() if p.name.startswith(("libpython", "libcrypto", "libssl", "libpy_", "libcapstone", "libnxpy")))
print(f"stdlib.zip: {stdlib_zip_path.stat().st_size:,} B")
print(f"Python/Capstone/OpenSSL .so ({len(py_sos)} files): {sum(p.stat().st_size for p in py_sos):,} B")
for p in py_sos:
    print(f"  {p.name:28s} {p.stat().st_size:10,d} B")
