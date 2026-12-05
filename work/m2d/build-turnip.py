"""turnip: the cumulative APK plus libadrenotools, its hooks and a Turnip driver package (an AdrenoTools .zip: meta.json + the library), so the
app can load that driver for itself only (DM_VK_DRIVER=<libraryName> in env.txt; gfx_vk_core.cumul.c vk_init). Without DM_VK_DRIVER it runs the
system driver exactly as m2d-cumul.apk. Usage: build-turnip.py <driver.zip> <tag>  ->  m2d-turnip-<tag>.apk"""
from pathlib import Path
import hashlib, json, subprocess, runpy, zipfile, sys

w = Path.cwd(); p = w.parent.parent; dm = p / "work/nx2android/nxnative/dm"
flags_in = [a for a in sys.argv[1:] if a.startswith("--")]
pos = [a for a in sys.argv[1:] if not a.startswith("--")]
release = "--release" in flags_in
with_val = "--with-validation" in flags_in   # Audit A3: drop 27.7 MB Vulkan validation layer unless explicitly requested
ext_romfs = "--ext-romfs" in flags_in       # Audit A4: drop MANAGE_EXTERNAL_STORAGE unless external RomFS is requested
pkg, tag = Path(pos[0]), pos[1]
RELEASE_VERSION = "0.1.0"   # the public version (GitHub releases); developer builds show their tag (ver0.7.3 -> 0.7.3)
version = RELEASE_VERSION if release else tag.removeprefix("ver")
argv = sys.argv; sys.argv = [str(w / "build-cumul.py")] + (["--release"] if release else []); runpy.run_path(str(w / "build-cumul.py")); sys.argv = argv   # cumulative host + m2d-cumul.apk first

with zipfile.ZipFile(pkg) as z:
    meta = json.loads(z.read("meta.json")); lib = meta["libraryName"]; drv = z.read(lib)
assert lib.startswith("lib") and lib.endswith(".so"), lib   # Android extracts only lib*.so from an APK

# libadrenotools and its hooks as dm/android/build.py --adrenotools builds them
bin_ = p / "work/toolchains/r27/toolchains/android-ndk-r27c/toolchains/llvm/prebuilt/windows-x86_64/bin"
out = w / "host-cumul/adrenotools"; out.mkdir(exist_ok=True)
AT = dm / "third_party/libadrenotools"; LN = AT / "lib/linkernsbypass"
ATF = ["--target=aarch64-linux-android31", "-O2", "-fPIC", "-w", f"-ffile-prefix-map={p}=/src", f"-ffile-prefix-map={p.as_posix()}=/src", f"-I{AT / 'include'}", f"-I{AT}", f"-I{LN}"]
ATL = ["-fuse-ld=lld", "-shared", "-Wl,-z,max-page-size=16384", "-static-libstdc++", "-landroid", "-llog", "-ldl"]
libs = [("libadrenotools.so", [AT / "src/driver.cpp", AT / "src/bcenabler.cpp", LN / "android_linker_ns.cpp", LN / "elf_soname_patcher.cpp"], []),
        ("libhook_impl.so", [AT / "src/hook/hook_impl.cpp", LN / "android_linker_ns.cpp", LN / "elf_soname_patcher.cpp"], ["-fvisibility=hidden"])]
libs += [(f"lib{h}.so", [AT / f"src/hook/{h}.c"], ["-Wl,-z,global", f"-L{out}", "-lhook_impl"]) for h in ("main_hook", "file_redirect_hook", "gsl_alloc_hook")]
for name, files, extra in libs:
    cc = bin_ / ("clang++.exe" if any(f.suffix == ".cpp" for f in files) else "clang.exe")
    subprocess.run([str(cc), *ATF, *map(str, files), "-o", str(out / name), f"-Wl,-soname,{name}", *ATL, *extra], check=True)
    subprocess.run([str(bin_ / "llvm-strip.exe"), "--strip-unneeded", str(out / name)], check=True)

out_tag = f"{tag}-release" if release else tag
baseline, new = w / "m2d-cumul.apk", w / f"m2d-turnip-{out_tag}.apk"
script = dm / "android/apk/mkapk.py"; sys.argv = [str(script), str(w / "host-cumul/libdmhost.so"), str(new)]; api = runpy.run_path(str(script)); sys.argv = argv
key = json.loads((p / "work/m1b/nx2a-home/signing-key.json").read_text()); cert = bytes.fromhex(key.pop("cert"))
extra = {f"lib/arm64-v8a/{n}": (out / n).read_bytes() for n, _, _ in libs} | {f"lib/arm64-v8a/{lib}": drv}
# On-device converter native libs (.NET 10 bionic-arm64 + Python 3.14 + Capstone AArch64 + OpenSSL 3 + native helpers) & runtime.zip
conv_out = w / "conv/out"
if (conv_out / "apk_libs").is_dir():
    for sf in sorted((conv_out / "apk_libs").glob("*.so")):
        extra[f"lib/arm64-v8a/{sf.name}"] = sf.read_bytes()
conv_rt = conv_out / "runtime.zip"
dropped = set() if with_val else {"lib/arm64-v8a/libVkLayer_khronos_validation.so"}
with zipfile.ZipFile(baseline) as z:
    entries = [(n, z.read(n), 16384 if n.endswith(".so") else 4) for n in z.namelist() if n not in dropped]
names = {n for n, _, _ in entries}; assert not names & extra.keys()
entries += [(n, b, 16384) for n, b in extra.items()]
if conv_rt.is_file():
    entries.append(("assets/conv/runtime.zip", conv_rt.read_bytes(), 4))
sys.path.insert(0, str(w)); import game_mode_apk; entries = game_mode_apk.apply(api, entries, release=release, ext_romfs=ext_romfs, version=version)
zz, cd, end = api["build_zip"](entries)
new.write_bytes(api["sign_v2"](zz, cd, end, {a: int(v) for a, v in key.items()}, cert))
replaced = {'AndroidManifest.xml', 'resources.arsc', 'res/drawable-nodpi-v4/icon.png', 'res/drawable-nodpi-v4/icon_fg.png', 'res/drawable-nodpi-v4/icon_bg.png'}
with zipfile.ZipFile(baseline) as a, zipfile.ZipFile(new) as b:
    expected_names = (set(a.namelist()) - dropped) | extra.keys() | {'res/xml/game_mode_config.xml', 'classes.dex'} | {n for n in b.namelist() if n.startswith(('assets/launcher/', 'assets/conv/'))}
    assert set(b.namelist()) == expected_names
    assert all(a.read(n) == b.read(n) for n in a.namelist() if n not in replaced and n not in dropped)
sha = lambda b: hashlib.sha256(b).hexdigest()
(w / f"turnip-{out_tag}-apk-checks.json").write_text(json.dumps({"baseline": sha(baseline.read_bytes()), "candidate": sha(new.read_bytes()), "driver_package": sha(pkg.read_bytes()),
    "driver": meta, "driver_lib": lib, "driver_lib_sha256": sha(drv), "signer": sha(cert), "release": release, "validation_layer": with_val, "ext_romfs": ext_romfs}, indent=2))
print("turnip APK", new.name, sha(new.read_bytes()), f"({new.stat().st_size:,} B)", "DM_VK_DRIVER=" + lib, flush=True)
