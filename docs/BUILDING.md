# Building MHR Android from source

This guide is for developers who want to change the port and build their own APK. If you only want to play, download the APK from the [releases page](https://github.com/robertjuniu/mhr-android/releases) instead.

Building is not a one command affair yet. The port sits on top of [nx2android](https://github.com/shirai91/nx2android), and a few of its inputs are produced by nx2android's own tools for this game. Those inputs are described below but not published here, because some of them are made from the game itself.

## What you need

| Tool | Version used | Where it goes |
|---|---|---|
| Windows 10 or 11 | | The build scripts call the Windows builds of the tools below. |
| Git and Git Bash | any recent | |
| Python | 3.12 or newer | On your `PATH`. |
| Android NDK | r27c | `work/toolchains/r27/toolchains/android-ndk-r27c/` |
| Android SDK | platform `android-36`, build tools `36.0.0` | `ANDROID_HOME`, or Android Studio's default folder |
| JDK | 21 | `javac` on your `PATH` |
| .NET SDK | 10 | `work/toolchains/dotnet/`, with NuGet packages in `work/toolchains/nuget/` |
| Python for Android | 3.14.0, aarch64 Android build from python.org | `work/toolchains/android-conv/python-3.14.0-aarch64-linux-android.tar.gz` |
| Capstone (Python package) | 5.x | installed in `work/toolchains/venv/` |

## 1. Get nx2android at the right commit

The runtime is a set of edited copies of nx2android's sources (`work/m2d/*.cumul.c`) built over nx2android's own objects, so you need the exact commit it was built against.

```
git clone https://github.com/shirai91/nx2android work/nx2android
git -C work/nx2android checkout 68b5968be9fb72708c6fa0f5f3ffcd2c071b8029
git -C work/nx2android apply ../nx2android-local/local-changes.patch
cp -r work/nx2android-local/untracked/. work/nx2android/
```

The commit is also written in [`work/nx2android-local/BASE.txt`](../work/nx2android-local/BASE.txt).

## 2. Produce the inputs that come from your copy of the game

These are made by nx2android's tools from your own game files and are not part of this repository.

1. **Host objects and generated headers.** Run nx2android's Android build for the game, `python work/nx2android/nxnative/dm/android/build.py --game 0100B04011742000 --lib`, and copy its object files and its `gen/` folder into `work/m2d/host-gpu-feed/obj/` and `work/m2d/host-gpu-feed/gen/`.
2. **Base APK.** Package that build with nx2android's APK tools and save the result as `work/m2d/m2d-gpu-feed.apk`. The build replaces its native library, manifest, resources and icons, and adds the launcher, the driver and the converter, so only its layout matters.
3. **Signing key.** Put your own APK signing key at `work/m1b/nx2a-home/signing-key.json`, in the JSON format read by nx2android's `apk/mkapk.py` (the RSA key fields plus `cert`, the certificate in hex). Keep it private and back it up: Android only updates an app over an install signed with the same key.

## 3. Build the on device converter

The setup that runs on the phone is a .NET program plus a small Python runtime. Build and package both once, and again whenever you change anything in `work/m2d/conv/`.

```
cd work/m2d
python conv/prepare_py.py
python conv/pack_conv.py
```

`prepare_py.py` builds the Python side (the interpreter, a trimmed standard library, Capstone for AArch64 and the module rewriter). `pack_conv.py` publishes `nxconv` for `linux-bionic-arm64` as a self contained .NET 10 app and writes `conv/out/apk_libs/` and `conv/out/runtime.zip`, which the APK build picks up.

## 4. Compile the shaders of the port

The frame generation and the final presentation pass are GLSL files in `work/m2d/fg/` and `work/m2d/present/`. Compile them into the headers the runtime includes:

```
python fg-shaders.py
```

## 5. Build the APK

```
python build-turnip.py drivers/turnip-v39/Turnip_Gen8_V39.zip dev
python build-turnip.py drivers/turnip-v39/Turnip_Gen8_V39.zip dev --release
```

The first argument is the Turnip driver to bundle, as an AdrenoTools package. The releases use the Turnip Gen8 V39 build by StevenMXZ; put it at that path or point to another package. The second argument is the developer build's name.

| Flag | Effect |
|---|---|
| *(none)* | A developer build: `debuggable`, shows its name as the version, keeps the measurement code. |
| `--release` | The public build: not debuggable, `DM_RELEASE` defined, version `0.1.0`, and nothing derived from the game compiled in. |
| `--with-validation` | Also packs the Vulkan validation layer (27.7 MB), for debugging. |
| `--ext-romfs` | Adds the all files access permission, only needed to read game files from outside the app's own folders. |

The output is `work/m2d/m2d-turnip-<name>.apk` (or `-release.apk`), signed and 16 KB aligned. The build checks that no folder of your computer ended up inside the native library; you can check the whole APK the same way with any search tool.

## 6. Install

```
adb install -r m2d-turnip-dev.apk
```

The app keeps its data in `Android/data/org.nx2a.rise.m1b/` and in its private folder. Installing over an older build keeps both. Uninstalling removes both, including saves, so back up your saves first.

## Working on the code

- The runtime is plain C built with the NDK's clang. Most of it is in `gfx_vk_exec.cumul.c` (the replay of the game's graphics), `gfx_vk_core.cumul.c` (devices, memory, pipelines), `gfx_vk_present.cumul.c` (presentation and pacing) and `fg.h` (frame generation).
- Most behaviour can be switched at run time through the profile (`env.txt`) and, in developer builds, through a control file the runtime polls, which makes it possible to compare two settings in the same session without restarting the game.
- The launcher is plain Java against the Android SDK, without Gradle or AndroidX, compiled by `launcher_apk.py` with `javac` and `d8`.
- [ARCHITECTURE.md](ARCHITECTURE.md) explains how the pieces fit together.
