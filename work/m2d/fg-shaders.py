"""fg-shaders.py: compiles the present's one-pass shaders (present/) into present_spv.h, and the frame generation's compute shaders (fg/*.comp, with fg/fg_common.glsl) with the NDK's glslc into fg_spv.h, which
gfx_vk_present.cumul.c includes (through fg.h). Run it after changing a shader, before build-turnip.py."""
from pathlib import Path
import struct, subprocess, tempfile

w = Path(__file__).resolve().parent
glslc = w.parents[1] / "work/toolchains/r27/toolchains/android-ndk-r27c/shader-tools/windows-x86_64/glslc.exe"
out = ["// generated from fg/*.comp by fg-shaders.py (glslc --target-env=vulkan1.1 -O)"]
with tempfile.TemporaryDirectory() as t:
    for sh in sorted((w / "fg").glob("*.comp")):
        spv = Path(t) / (sh.stem + ".spv")
        subprocess.run([str(glslc), "--target-env=vulkan1.1", "-O", "-I", str(w / "fg"), str(sh), "-o", str(spv)], check=True)
        b = spv.read_bytes(); words = struct.unpack(f"<{len(b) // 4}I", b)
        out.append(f"static const uint32_t {sh.stem}_spv[] = {{{', '.join(f'{x:#010x}' for x in words)}}};")
        print(sh.name, len(b), "bytes")
(w / "fg_spv.h").write_text("\n".join(out) + "\n", encoding="utf-8", newline="\n")
# The present in one pass (gfx_vk_present.cumul.c cmp_draw): present/*.vert, *.frag into present_spv.h
out = ["// generated from present/*.vert, *.frag by fg-shaders.py (glslc --target-env=vulkan1.1 -O)"]
with tempfile.TemporaryDirectory() as t:
    for sh in sorted([*(w / "present").glob("*.vert"), *(w / "present").glob("*.frag")]):
        spv = Path(t) / (sh.name + ".spv")
        subprocess.run([str(glslc), "--target-env=vulkan1.1", "-O", str(sh), "-o", str(spv)], check=True)
        b = spv.read_bytes(); words = struct.unpack(f"<{len(b) // 4}I", b)
        out.append(f"static const uint32_t {sh.stem}_{sh.suffix[1:]}_spv[] = {{{', '.join(f'{x:#010x}' for x in words)}}};")
        print(sh.name, len(b), "bytes")
(w / "present_spv.h").write_text("\n".join(out) + "\n", encoding="utf-8", newline="\n")
