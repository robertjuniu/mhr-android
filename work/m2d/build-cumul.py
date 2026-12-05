"""cumul: the cumulative build from here on. gpu-feed (desc-cut exec/core + gpu-feed perf) plus the shader-trace line in traced draws
(DM_VK_TRACE_FRAME / DM_VK_TRACE_SIZE: vertex and fragment shader keys per draw). Later changes edit gfx_vk_*.cumul.c / perf_android.cumul.c in place."""
from pathlib import Path
import hashlib, json, re, subprocess, shutil, runpy, zipfile, sys

w = Path.cwd(); p = w.parent.parent; dm = p / "work/nx2android/nxnative/dm"
srcs = {"gfx_vk_exec": w / "gfx_vk_exec.cumul.c", "gfx_vk_tex": w / "gfx_vk_tex.cumul.c", "hle_misc": w / "hle_misc.cumul.c", "nvn_deswizzle": w / "nvn_deswizzle.cumul.c", "gfx_vk_core": w / "gfx_vk_core.cumul.c", "perf_android": w / "perf_android.cumul.c", "gfx_vk_dq": w / "gfx_vk_dq.cumul.c", "gfx_vk_shader": w / "gfx_vk_shader.cumul.c", "gfx_vk_present": w / "gfx_vk_present.cumul.c", "hle_fpslock": w / "hle_fpslock.cumul.c", "hle_bigstack": w / "hle_bigstack.cumul.c", "gfx_common": w / "gfx_common.cumul.c", "front_android": w / "front_android.cumul.c", "movie_avc": w / "movie_avc.cumul.c", "hle_thread": w / "hle_thread.cumul.c", "hle": w / "hle.cumul.c", "hle_os": w / "hle_os.cumul.c", "hle_fs": w / "hle_fs.cumul.c", "romfs_vmap": w / "romfs_vmap.cumul.c", "entry": w / "entry.cumul.S", "darwin_compat": w / "darwin_compat.cumul.c", "launcher_android": w / "launcher_android.cumul.c", "audiotoolbox_aaudio": w / "audiotoolbox_aaudio.cumul.c"}
if not srcs["gfx_vk_exec"].exists():
    run = (w / "gfx_vk_exec.desc-cut.c").read_text(encoding="utf-8")
    old = "    crumb_draw(k.key[0], k.key[1], k.key[2]);\n"
    assert run.count(old) == 1
    run = run.replace(old, old + '    if (g_tracing) VKLOG("  draw shaders vs %016llx fs %016llx depth test %u write %u blend %#x colour mask %#x", (unsigned long long)k.key[0], (unsigned long long)k.key[1], k.dt, k.dw, k.blend_en, k.wmask[0]);\n')
    srcs["gfx_vk_exec"].write_text(run, encoding="utf-8")
    srcs["gfx_vk_core"].write_text((w / "gfx_vk_core.desc-cut.c").read_text(encoding="utf-8"), encoding="utf-8")
    srcs["perf_android"].write_text((w / "perf_android.gpu-feed.c").read_text(encoding="utf-8"), encoding="utf-8")

host = w / "host-cumul"; old = w / "host-gpu-feed"
shutil.copytree(old / "obj", host / "obj", dirs_exist_ok=True); shutil.copytree(old / "gen", host / "gen", dirs_exist_ok=True)
bin_ = p / "work/toolchains/r27/toolchains/android-ndk-r27c/toolchains/llvm/prebuilt/windows-x86_64/bin"
cc = bin_ / "clang.exe"; strip_ = bin_ / "llvm-strip.exe"
incs = [dm / x for x in ("android/compat/include", "host", "gfx/nvn", "gfx/tex", "gfx/nvn/include", "third_party/vulkan-headers/include", "third_party/libvpx", "third_party/stb_vorbis", "third_party/zstd", "android")] + list((host / "gen").glob("0100*"))
# Audit A2: remap PC paths out of compiled objects, keep unstripped libdmhost.sym.so on PC for tombstone symbolization, ship stripped libdmhost.so in APK
pmap = [f"-ffile-prefix-map={p}=/src", f"-ffile-prefix-map={p.as_posix()}=/src", f"-ffile-prefix-map={p.parent}=/src", f"-ffile-prefix-map={p.parent.as_posix()}=/src"]
flags = ("-O2 -g -fPIC -fno-omit-frame-pointer -ffixed-x18 -Wall -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable -Wno-format -Wno-deprecated-declarations -Wno-gnu-folding-constant -Werror=implicit-function-declaration -Werror=return-type -Werror=incompatible-pointer-types -Werror=int-conversion -D_GNU_SOURCE -DDM_ANDROID=1 -fno-strict-aliasing -fvisibility=hidden").split() + pmap
if "--release" in sys.argv: flags.append("-DDM_RELEASE=1")
objname = {"gfx_vk_exec": "android_gfx_vk_exec.c.o", "gfx_vk_tex": "android_gfx_vk_tex.c.o", "hle_misc": "host_hle_misc.c.o", "nvn_deswizzle": "gfx_tex_nvn_deswizzle.c.o", "gfx_vk_core": "android_gfx_vk_core.c.o", "perf_android": "android_perf_android.c.o", "gfx_vk_dq": "android_gfx_vk_dq.c.o", "gfx_vk_shader": "android_gfx_vk_shader.c.o", "gfx_vk_present": "android_gfx_vk_present.c.o", "hle_fpslock": "host_hle_fpslock.c.o", "hle_bigstack": "host_hle_bigstack.c.o", "gfx_common": "android_gfx_common.c.o", "front_android": "android_front_android.c.o", "movie_avc": "android_movie_avc.c.o", "hle_thread": "host_hle_thread.c.o", "hle": "host_hle.c.o", "hle_os": "host_hle_os.c.o", "hle_fs": "host_hle_fs.c.o", "romfs_vmap": "host_romfs_vmap.c.o", "entry": "host_entry.S.o", "darwin_compat": "android_compat_darwin_compat.c.o", "launcher_android": "android_launcher_android.c.o", "audiotoolbox_aaudio": "android_compat_audiotoolbox_aaudio.c.o"}
for name, src in srcs.items():
    if src.suffix == ".S":   # ELF assembly (entry.cumul.S: from host-gpu-feed/gen/entry.elf.S, darwin2elf.py's output of dm/host/entry.S): no C flags or includes
        subprocess.run([str(cc), "--target=aarch64-linux-android31", "-g", *pmap, "-c", str(src), "-o", str(host / "obj" / objname[name])], check=True); continue
    subprocess.run([str(cc), "--target=aarch64-linux-android31", *flags, "-include", str(dm / "android/compat/include/darwin_compat.h"), *[f"-I{i}" for i in incs], "-c", str(src), "-o", str(host / "obj" / objname[name])], check=True)
objects = sorted((host / "obj").glob("*.o")); assert len(objects) == 146   # 144 + launcher_android + romfs_vmap
sym_so, ship_so = host / "libdmhost.sym.so", host / "libdmhost.so"
subprocess.run([str(cc), "--target=aarch64-linux-android31", "-fuse-ld=lld", "-Wl,--error-limit=0", "-Wl,-z,max-page-size=16384", "-Wl,--build-id", "-Wl,-z,nostart-stop-gc", "-Wl,-Bsymbolic-functions", "-shared", "-Wl,-soname,libdmhost.so", "-o", str(sym_so), *map(str, objects), *["-l" + l for l in ("android", "log", "vulkan", "aaudio", "nativewindow", "mediandk", "z", "m", "dl")]], check=True)
shutil.copy2(sym_so, ship_so)
subprocess.run([str(strip_), "--strip-unneeded", str(ship_so)], check=True)
# Normalize any remaining prebuilt third-party .o assert(__FILE__) absolute PC paths in .rodata in-place (same byte length, NUL-padded -> zero ELF layout shift)
so_data = bytearray(ship_so.read_bytes())
for prefix in (str(dm) + "\\", dm.as_posix() + "/", str(p) + "\\", p.as_posix() + "/"):
    pb = prefix.encode("utf-8")
    i = 0
    while (i := so_data.find(pb, i)) >= 0:
        end = so_data.find(b"\x00", i)
        if end < 0: break
        rel = bytes(so_data[i + len(pb):end]).replace(b"\\", b"/")
        so_data[i:end] = rel.ljust(end - i, b"\x00")
        i = end
ship_so.write_bytes(bytes(so_data))
home = re.escape(Path.home().name.encode())   # the build machine's user folder name
leaked = re.findall(rb"(?<![A-Za-z])[A-Za-z]:(?:\\|/(?!/))[^\x00\n\r\"]{3,120}|OneDrive|Users[/\\]" + home, bytes(so_data))
assert not leaked, f"PC paths leaked into stripped libdmhost.so: {leaked[:5]}"
baseline, new = w / "m2d-gpu-feed.apk", w / "m2d-cumul.apk"
script = dm / "android/apk/mkapk.py"; sys.argv = [str(script), str(host / "libdmhost.so"), str(new)]; api = runpy.run_path(str(script))
key = json.loads((p / "work/m1b/nx2a-home/signing-key.json").read_text()); cert = bytes.fromhex(key.pop("cert"))
with zipfile.ZipFile(baseline) as z:
    entries = [(n, (host / "libdmhost.so").read_bytes() if n == "lib/arm64-v8a/libdmhost.so" else z.read(n), 16384 if n.endswith(".so") else 4) for n in z.namelist()]
zz, cd, end = api["build_zip"](entries)
new.write_bytes(api["sign_v2"](zz, cd, end, {a: int(v) for a, v in key.items()}, cert))
with zipfile.ZipFile(baseline) as a, zipfile.ZipFile(new) as b:
    assert a.namelist() == b.namelist() and [n for n in a.namelist() if a.read(n) != b.read(n)] in ([], ["lib/arm64-v8a/libdmhost.so"])
sha = lambda path: hashlib.sha256(path.read_bytes()).hexdigest()
(w / "cumul-apk-checks.json").write_text(json.dumps({"baseline": sha(baseline), "candidate": sha(new), "host": sha(host / "libdmhost.so"), "signer": hashlib.sha256(cert).hexdigest()}, indent=2))
print("cumulative APK", sha(new), flush=True)
