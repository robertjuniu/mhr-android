"""Pack on-device converter artifacts for inclusion in the APK:
  - work/m2d/conv/out/apk_libs/*.so  -> lib/arm64-v8a/ (16 KB aligned in APK)
  - work/m2d/conv/out/runtime.zip    -> assets/conv/runtime.zip (deflated; unpacked to files/conv/ once per APK version)
"""
import os, shutil, subprocess, zipfile
from pathlib import Path

root = Path(__file__).resolve().parents[3]   # the project root (this file is work/m2d/conv/pack_conv.py)
conv = root / "work/m2d/conv"
out = conv / "out"
dotnet_exe = root / "work/toolchains/dotnet/dotnet.exe"
dotnet_out = out / "dotnet"
py_out = out / "py"
lib_out = out / "lib"
apk_libs = out / "apk_libs"

# 1) Publish updated nxconv.dll (.NET 10 linux-bionic-arm64)
env = os.environ.copy()
env["DOTNET_CLI_TELEMETRY_OPTOUT"] = "1"
env["DOTNET_ROOT"] = str(root / "work/toolchains/dotnet")
env["NUGET_PACKAGES"] = str(root / "work/toolchains/nuget")
subprocess.run([
    str(dotnet_exe), "publish", str(conv / "nxconv/nxconv.csproj"),
    "-c", "Release", "-r", "linux-bionic-arm64", "-p:SelfContained=true",
    "-o", str(dotnet_out)
], env=env, check=True)

# 2) Collect all converter .so files into apk_libs/ (16 KB alignment checked later by zipalign -c -P 16 4)
if apk_libs.exists():
    shutil.rmtree(apk_libs)
apk_libs.mkdir(parents=True)

for f in lib_out.glob("*.so"):
    shutil.copy2(f, apk_libs / f.name)

for f in dotnet_out.glob("*.so"):
    # libcoreclr.so, libhostfxr.so, libhostpolicy.so, libSystem.*.so
    shutil.copy2(f, apk_libs / f.name)

# 3) Pack managed .dll/.json + Python stdlib.zip + scripts/ into compressed runtime.zip
rt_zip = out / "runtime.zip"
with zipfile.ZipFile(rt_zip, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
    for f in sorted(dotnet_out.iterdir()):
        if not f.is_file():
            continue
        if f.suffix in (".dll", ".json"):
            zf.write(f, f"dotnet/{f.name}")
    for f in sorted(py_out.rglob("*")):
        if f.is_file() and "__pycache__" not in f.parts:
            rel = f.relative_to(py_out).as_posix()
            zf.write(f, f"py/{rel}")

libs_total = sum(f.stat().st_size for f in apk_libs.glob("*.so"))
print(f"apk_libs: {len(list(apk_libs.glob('*.so')))} .so files, {libs_total:,} B ({libs_total / 1048576:.2f} MB)")
print(f"runtime.zip: {rt_zip.stat().st_size:,} B ({rt_zip.stat().st_size / 1048576:.2f} MB)")
