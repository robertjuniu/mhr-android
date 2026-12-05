# Our own Turnip build (Windows host, NDK r27c)

Upstream Mesa at the commit Turnip Gen8 V39 was built from (`2648b2059f`, 2026-11-07; the version string inside V39's `libvulkan_freedreno.so`), built for
Android/KGSL on this PC. Its fragment shader code is identical to V39's on the 31 village fragment shaders (`game-prof/vk-shaderbench.c`), and it passes
the hazard test with the same outputs (`game-prof/hazard/`). Sources and build stay in `work/toolchains/` (outside the repository).

## Set up

```bash
cd work/toolchains
python -m venv mesa-venv && mesa-venv/Scripts/python -m pip install meson ninja mako pyyaml packaging
git clone --shallow-since=2026-11-05 --single-branch --branch main https://gitlab.freedesktop.org/mesa/mesa.git mesa
git -C mesa checkout 2648b2059f
cp mesa/include/android_stub/android/sync.h mesa/include/android_stub/sync/sync.h   # a symlink, checked out as text on Windows
mkdir -p mesa-build/stub && cp ../m2d/turnip-build/bison.py mesa-build/stub/bison && cp ../m2d/turnip-build/flex.py mesa-build/stub/flex
sed "s#@NDK_BIN@#$(cygpath -m $PWD)/r27/toolchains/android-ndk-r27c/toolchains/llvm/prebuilt/windows-x86_64/bin#g" ../m2d/turnip-build/android-aarch64.template.txt > mesa-build/android-aarch64.txt
```

`src/freedreno/tests/check_xml_includes.py`: pass the file names with forward slashes (`sorted(f.replace("\\", "/") for f in files)`); on Windows the
allowlist check fails on backslashes.

`bison` / `flex` here are stand-ins: they only feed the ir3 assembler (shader-override `.asm` files and a debug round trip, never a normal compile), whose
`ir3_parse` returns NULL. A real bison/flex is needed only to use those debug paths.

## Build

```bash
N=$PWD/r27/toolchains/android-ndk-r27c/toolchains/llvm/prebuilt/windows-x86_64/bin
export PATH="$PWD/mesa-build/stub:$PWD/mesa-venv/Scripts:$N:$PATH"
cd mesa && ../mesa-venv/Scripts/meson setup ../mesa-build/b --wrap-mode=nodownload --cross-file ../mesa-build/android-aarch64.txt \
  -Dbuildtype=release -Dstrip=true -Dplatforms=android -Dvideo-codecs= -Dplatform-sdk-version=35 -Dandroid-stub=true -Dgallium-drivers= \
  -Dvulkan-drivers=freedreno -Dvulkan-beta=true -Dfreedreno-kmds=kgsl -Degl=disabled -Dandroid-libbacktrace=disabled -Dxmlconfig=disabled -Dzstd=disabled
cd .. && mesa-venv/Scripts/ninja -C mesa-build/b src/freedreno/vulkan/libvulkan_freedreno.so
```

`--wrap-mode=nodownload`: without it meson fetches subprojects (expat) on its own.

## Measuring a compiler change without the game

1. `game-prof/bench-prep.py <final modules> <bench dir>`, then `vk-shaderbench <driver.so> <bench dir>` on the phone for both drivers and
   `game-prof/stats-diff.py` on the two TSVs (instructions, nops, registers, waves).
2. `game-prof/hazard/vk-hazard <driver.so> hazard.spv <1|512> out.bin` on both drivers, several runs: the chain hashes must equal the reference driver's
   every time. A delay too short for the GPU gives wrong values that change from run to run.

## Results (2026-11-17)

| Change | FS slots | CS slots | Hazard test |
|---|---|---|---|
| A7xx delays on A8xx (`alu_to_alu` 2, `non_alu` 5, `cat3_src2_read` 1) | −12.0% | −10.1% | **wrong**: int, float, mad and half chains, run to run |
| `non_alu` 5 only (ALU → SFU, texture, memory, flow) | −2.7% | −3.4% | **wrong** for ALU → SFU; flow, memory and texture pass |

Upstream keeps the A6xx delays on A8xx (`gen == 7` only), and the hardware needs them: 3 cycles ALU → ALU, 6 ALU → SFU.
| Pre-RA scheduler latency-first within a pressure budget (`IR3_SCHED_LAT`, `patches/exp-sched-latency-first.patch`) | −0.3% to −0.6% (budgets 4–32) | −0.0% to −0.1% | not needed: an order change keeps every dependency and delay |

The light loop's nops sit in serial chains (max → and → cmps → cov → sel per light) with no independent work to put between them; `game-prof/ir3-slack.py`'s
bound (~87% of the slots) is optimistic, since it leaves out the half/full penalty and the predication rules ((rpt6)nop after prede).
