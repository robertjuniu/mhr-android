<p align="center">
  <img src="docs/images/logo.png" width="220" alt="MHR Android logo, a hunting dog with a blue scarf" />
</p>

<h1 align="center">MHR Android</h1>

<p align="center">
  <a href="https://github.com/robertjuniu/mhr-android/releases/latest"><img src="https://img.shields.io/github/v/release/robertjuniu/mhr-android?style=flat-square&color=d4a017&label=release" alt="Latest release" /></a>
  <a href="https://github.com/robertjuniu/mhr-android/releases"><img src="https://img.shields.io/github/downloads/robertjuniu/mhr-android/total?style=flat-square&color=4c8bf5&label=downloads" alt="Downloads" /></a>
  <img src="https://img.shields.io/badge/Android-10%2B-3ddc84?style=flat-square&logo=android&logoColor=white" alt="Android 10 or newer" />
  <img src="https://img.shields.io/badge/Vulkan-1.3-ac162c?style=flat-square&logo=vulkan&logoColor=white" alt="Vulkan 1.3" />
  <img src="https://img.shields.io/badge/arch-arm64-555555?style=flat-square" alt="arm64" />
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-blue?style=flat-square" alt="MIT license" /></a>
</p>

<p align="center">
  <a href="https://github.com/robertjuniu/mhr-android/releases/latest"><img src="https://img.shields.io/badge/Download_the_APK-0.1.0-2ea44f?style=for-the-badge&logo=android&logoColor=white" alt="Download the APK" /></a>
  &nbsp;
  <a href="docs/ARCHITECTURE.md"><img src="https://img.shields.io/badge/How_it_works-read_more-6f42c1?style=for-the-badge&logo=readthedocs&logoColor=white" alt="How it works" /></a>
  &nbsp;
  <a href="docs/BUILDING.md"><img src="https://img.shields.io/badge/Build_from_source-guide-24292f?style=for-the-badge&logo=github&logoColor=white" alt="Build from source" /></a>
</p>

MHR Android is a fan made port of **Monster Hunter Rise: Sunbreak** for Android phones. It is not an emulator. The game's own ARM64 code runs directly on the phone's processor, the Switch system services it talks to are answered by a native runtime, and its graphics are translated to Vulkan and drawn by a bundled Turnip driver. On a Galaxy S25 it holds 60 frames per second on screen through a long hunt while drawing about 4 W.

The app does not contain the game. You bring your own copy and the keys of your own console, and everything is prepared on the phone itself in a few minutes. No computer is needed to play.

> [!IMPORTANT]
> This project is not affiliated with, endorsed by or connected to Capcom or Nintendo. It ships no game files, no keys and no copyrighted assets from the game. To use it you need a copy of Monster Hunter Rise and its Sunbreak expansion that you own, updated to version 16.0.2, and the `prod.keys` file from your own Nintendo Switch. Please support the developers by buying the game.

## Contents

- [Highlights](#highlights)
- [Requirements](#requirements)
- [Getting started](#getting-started)
- [Performance](#performance)
- [Settings](#settings)
- [Frame generation](#frame-generation)
- [Saves](#saves)
- [Custom Turnip drivers](#custom-turnip-drivers)
- [Privacy and safety](#privacy-and-safety)
- [How it works](#how-it-works)
- [Building from source](#building-from-source)
- [Project layout](#project-layout)
- [Status and known limitations](#status-and-known-limitations)
- [FAQ](#faq)
- [Credits](#credits)
- [License and legal notes](#license-and-legal-notes)

## Highlights

**Runs the real game, natively.** Monster Hunter Rise was compiled for the Switch's ARM64 processor, the same family your phone uses. Instead of emulating a console, MHR Android loads the game's own modules, patches the few places that touch the console directly and lets them run at full speed. Calls into the Switch system (files, threads, time, audio, input, saves) are handled by a native runtime written for Android.

**Vulkan renderer with a bundled Turnip driver.** Every NVN graphics call the game makes is recorded and replayed as Vulkan on a dedicated thread. The app carries its own copy of the open source Turnip driver (Mesa) and loads it only for itself, so your system driver is never replaced and nothing needs root.

**60 frames on screen with frame generation.** The game renders 30 real frames and a generated frame is placed between every two of them, built from the game's own motion vectors and depth. Menus and the HUD are detected and kept out of the generation, so text stays sharp. If you prefer, you can play at 60 real frames or lock the game to 30.

**Low input delay.** The presentation pacing waits for the GPU at the right moment, keeps the display queue short and drains it when it fills up after a pause or a loading screen. In a hunt with frame generation the time from the game's frame to the screen stays between 66 and 76 ms.

**Made to stay cool.** Android's performance hints follow the real frame time, dynamic resolution steps between three levels before the phone starts to throttle, and a thermal rule drops to 48 frames only when 60 can no longer be held. Measured on a Galaxy S25 without a cooler, a ten minute hunt kept the skin temperature around 40 °C.

**A launcher in the style of the game.** The start screen uses the art, logo, fonts and frames of your own copy of the game, read from your files the first time it opens. Tap anywhere to play. There are no system bars and no extra screens between the launcher and the game.

**Everything prepared on the phone.** Pick your XCI or NSP files and your `prod.keys` and the app builds everything it needs. The game files are read straight from your XCI through a small map, so the 20 GB of game data are never copied again. The game's code is prepared for Android and its 63 thousand shaders are translated to Vulkan in a background service that shows its progress in a notification and resumes where it stopped.

**Touch controls you can arrange.** A full on screen controller with two analog sticks, a layout editor, per button sizes, opacity and vibration. A physical controller hides it automatically.

**Brings your saves and your driver.** Import a save exported as a `.zip` from a Switch emulator (your current save is backed up first) and import your own Turnip driver if you want to try a newer one.

**English and Portuguese.** The launcher speaks both and follows your phone's language until you pick one.

## Requirements

| | |
|---|---|
| **Phone** | A Snapdragon 8 Elite phone (Adreno 830). Developed and tested on a Samsung Galaxy S25. Other Adreno 8xx and Mali (Mediatek) phones may work but have not been tried. |
| **Android** | Android 10 or newer, arm64. |
| **Game** | Monster Hunter Rise with the Sunbreak expansion, updated to **16.0.2** (title `0100B04011742000`), as XCI or NSP files dumped from a copy you own. Downloadable content you own is picked up too. |
| **Keys** | The `prod.keys` file dumped from your own Nintendo Switch. |
| **Storage** | About 1.3 GB for the prepared files, plus the space your XCI or NSP files already take. |
| **Time** | A few minutes for the first setup. |

## Getting started

1. **Download** `MHR-Android-0.1.0.apk` from the [latest release](https://github.com/robertjuniu/mhr-android/releases/latest) on your phone and install it. Android will ask you to allow installs from your browser or file manager the first time.
2. **Open MHR Android.** The launcher opens on a quiet screen because it has nothing from the game yet.
3. **Import your keys.** Open Settings (the small button in the corner), go to the first tab and tap **Console keys (prod.keys)**. Pick your file. It is checked and kept in the app's private storage.
4. **Pick your game files.** Tap **Game files (XCI / NSP)** and select your base game and update, plus any DLC files you own. You can select several files at once. The launcher tells you what it found.
5. **Let it prepare.** The setup starts on its own. A golden progress bar shows each step and a notification keeps you informed if you leave the app. You can pause, resume or cancel at any time, and if the app is closed it continues from the last finished piece when you open it again.
6. **Tap anywhere to play.** When the setup is done the art of your game appears and the screen invites you in.

<details>
<summary><b>What happens during the setup</b></summary>
<br>

The setup runs in three steps, all on the phone and all inside the app's private folders.

1. **Game files.** Your XCI or NSP is opened with your keys and a small map (`romfs.vmap`) is written that tells the game where each of its files lives inside your XCI and how to decrypt it. Nothing is extracted. The map is checked byte by byte against the original before it is accepted, and if some unusual file layout cannot be mapped the setup falls back to a normal extraction.
2. **Game code.** The game's three program modules are rewritten for Android, the same way for every copy, with a small Python runtime and the Capstone disassembler bundled in the APK.
3. **Shaders.** All 63,323 shaders are found in the game data and translated to Vulkan SPIR-V with the shader translator from the Ryujinx project, then compressed into one file. This takes about four to six minutes on a Snapdragon 8 Elite and can be resumed shader by shader.

The temporary files are removed at the end. Uninstalling the app removes everything it created and leaves your XCI or NSP files untouched.
</details>

## Performance

Measured on a Samsung Galaxy S25 (Snapdragon 8 Elite, 12 GB) during a real hunt, without a cooler and with the phone unplugged.

| | Frame generation (default) | 60 real frames |
|---|---|---|
| Frames on screen | 59.3 per second, 99.8% of them on time | 60 per second while the phone is cool |
| GPU time per real frame | about 15 ms at 30 real frames | about 10 to 11 ms |
| Power draw | about 3.9 W | about 6.5 to 8 W |
| Input delay (game frame to screen) | 66 to 76 ms | 38 to 44 ms when cool |
| Temperature | skin around 40 °C after 10 minutes | needs a cooler to stay at 60 |

The phone can only sustain about 4.5 W without getting hot, which is why frame generation is the default: it gives a smooth 60 on screen for roughly half the power of rendering 60 real frames.

## Settings

All of these are in the launcher and most of them are also in the pause menu while you play.

| Setting | What it does |
|---|---|
| **Resolution** | 1080p runs the game as a docked Switch (the 3D scene at 1344x756), 720p as a handheld one. Dynamic resolution can lower the scene a little when the phone gets warm. |
| **Frame generation** | Turns the generated frames on or off. |
| **Frame rate** | 30 or 60. With frame generation on, 60 means 30 real frames shown as 60. |
| **Low latency** | Keeps the display queue short. Recommended. |
| **Show FPS** | A small frame counter in the corner. |
| **Game volume** | The game's own volume, independent of the phone's media volume. |
| **Vibration** | Rumble and haptic feedback on touch controls. |
| **On screen controls** | Show or hide them, open the layout editor, change each button's size or reset the layout. |
| **Graphics driver** | The built-in Turnip or one you imported. |
| **Pin the app** | Uses Android's screen pinning so a stray swipe does not leave the game. |
| **Language** | Português or English for the launcher. The game follows its own language setting. |

<details>
<summary><b>Advanced settings for testers</b></summary>
<br>

The runtime reads a small profile file (`env.txt`, in `Android/data/org.nx2a.rise.m1b/files`) when the game starts. The first setup writes it from [`work/m2d/env-play.txt`](work/m2d/env-play.txt), the same profile the port is developed and played with. Some useful keys:

| Key | Default | Meaning |
|---|---|---|
| `DM_FG` | `2` | Frame generation: `0` off, `2` interpolation between real frames. |
| `DM_FPS_PIN` | `60` | Target frame rate: `60`, `48`, `40` or `30`. |
| `DM_DYNRES` | `1` | Dynamic resolution: `1` automatic, `0` off, or a fixed scale such as `0.8`. |
| `DM_RE_DRAWDIST` | `0.75` | Distance at which small objects are drawn, as a fraction of the game's own. |
| `DM_RE_LOD` | `0.75` | Level of detail distance scale. |
| `DM_RE_SHADOW` | `1` | Shadow map size. Keep it at `1`. |
| `DM_VK_DRIVER` | `libvulkan_freedreno.so` | The bundled Turnip. Remove the line to use the system driver. |

These are meant for testing. If something breaks, delete `env.txt` and the defaults are written again the next time the setup runs.
</details>

## Frame generation

Generating a believable frame between two real ones needs more than blending two pictures. MHR Android takes several things from inside the game's own rendering.

- **The scene before the HUD.** The picture is captured right after the game finishes the 3D scene and again after it draws the HUD. Comparing the two gives an exact mask of every piece of interface on screen, so the generated frame moves the world and keeps the HUD from the real frame, pixel for pixel.
- **The game's motion vectors and depth.** Every pixel is pushed along the motion the game itself computed for its temporal anti aliasing, and depth decides which surface wins when two meet. Pixels that only appear in the next frame (a hunter's cape uncovering the snow behind it) are filled from the background instead of smearing the foreground.
- **Menus are left alone.** When a menu, a dialog or a full screen panel opens, the generation pauses for those frames and the screen shows only real ones. The decision is made every frame from how much of the picture the interface covers and what is drawn after the final pass.
- **Pacing.** Each frame is handed to the display at a planned time, the queue is kept short, and a frame is dropped on purpose when the queue fills up after a pause, so the delay returns to normal within seconds.

The whole generation runs in seven compute shaders written for the Adreno 830 and costs about 4 to 5 ms of GPU time per real frame. The details are in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md#frame-generation).

## Saves

Saves live in the app's private storage, exactly as the game writes them.

- **Import.** Settings, first tab, **Save (.zip)**. Choose a `.zip` exported from a Switch emulator such as Eden. Both the folder for the game (`0100B04011742000`) and the full `user/save/...` tree are recognized. The archive is checked (paths, size and the presence of the game's save files) and staged, and only when you tap **Apply** is your current save backed up and the new one put in place.
- **Backups.** Every import keeps the previous save in a dated folder next to it, so an import can always be undone.

## Custom Turnip drivers

Settings, Graphics, **Custom Turnip (.zip)** accepts a driver in the AdrenoTools package format (a `.zip` with `meta.json` and the driver library). The driver is stored inside the app and only used by it. If it fails to load, the game falls back to the built-in Turnip automatically and the launcher tells you so on the next start.

## Privacy and safety

- **No internet.** The app does not request the internet permission. Nothing is uploaded or downloaded.
- **Your keys stay private.** `prod.keys` and the decryption keys of the file map are kept in the app's internal storage, which other apps cannot read. Android backups are disabled for the app, so they are never copied to a cloud backup or to a new phone either.
- **Your files are read, never changed.** Your XCI and NSP files are opened read only through Android's file picker.
- **Small set of permissions.** Vibration, a foreground service and a notification for the setup, and a wake lock so the setup is not interrupted when the screen turns off. No storage permission is needed on Android 11 and newer.
- **Uninstalling cleans up.** Everything the app created lives in its own folders and goes away with it.

## How it works

```
  your XCI / NSP ──► file map (romfs.vmap) ──► the game's file system calls
  your prod.keys       decrypted on the fly           │
                                                     ▼
  game modules ──► rewritten for Android ──► run natively on the ARM64 CPU
                                                     │  Switch system calls
                                                     ▼
                                      native runtime (threads, files, time,
                                      audio, input, saves, ...)
                                                     │  NVN graphics calls
                                                     ▼
                            recorded, replayed as Vulkan on its own thread
                            shaders pre translated, textures deswizzled
                                                     │
                                                     ▼
                     frame generation ──► paced presentation ──► screen
```

The runtime is built on [nxnative](https://github.com/seedds/nxnative) and its Android port [nx2android](https://github.com/shirai91/nx2android). MHR Android adds the work needed to make this particular game playable and fast on a phone: a two stage replay of the game's graphics, descriptor and constant buffer caching, sparse memory, a shader rewrite step tuned for the Adreno 830, frame generation, presentation pacing, thermal management, the launcher and the on device setup. [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) explains each part.

## Building from source

Building the APK yourself is meant for developers who want to work on the port. It needs Windows, the Android NDK r27c, the Android SDK (platform 36 and build tools 36.0.0), JDK 21, the .NET 10 SDK, Python 3.12 or newer and `glslc`, plus a checkout of nx2android at the commit in [`work/nx2android-local/BASE.txt`](work/nx2android-local/BASE.txt) with the local changes applied. The full steps, including the inputs that cannot be published, are in [docs/BUILDING.md](docs/BUILDING.md).

```
cd work/m2d
python conv/prepare_py.py
python conv/pack_conv.py
python fg-shaders.py
python build-turnip.py drivers/turnip-v39/Turnip_Gen8_V39.zip dev --release
```

## Project layout

| Path | What is there |
|---|---|
| `work/m2d/*.cumul.c` | The runtime: system services (`hle_*`), the Vulkan renderer (`gfx_vk_*`), presentation and pacing, performance and thermal control (`perf_android`), the Android front end and the file map reader (`romfs_vmap`). |
| `work/m2d/fg/`, `fg.h` | Frame generation: the compute shaders and the code that drives them. |
| `work/m2d/present/` | The shaders that put the final picture on screen in a single pass. |
| `work/m2d/launcher/` | The launcher in Java, its texts in two languages, the app icon and the license notices. |
| `work/m2d/conv/` | The on device setup: the .NET converter (`nxconv`), its native helpers and the scripts that package the .NET and Python runtimes. |
| `work/m2d/turnip-build/` | Recipes and patches used to study and rebuild the Turnip driver. |
| `work/m2d/build-*.py` | The build: runtime library, APK assembly, manifest and launcher. |
| `work/nx2android-local/` | The nx2android commit this project is based on and the changes made to it. |
| `docs/` | Architecture, build guide and images. |

## Status and known limitations

This is version **0.1.0**, the first public release. The village, hunts, menus and saves all work on the phone it was built on, but it is young software.

- Only the Galaxy S25 (Adreno 830) has been tested. Other phones, especially with other GPUs, are likely not to work yet.
- Only the 16.0.2 update of the game is supported.
- The on device setup has been validated piece by piece (the shader translation matches the computer version bit for bit, and so do the rewritten modules), but it has not yet been run from start to end on many different dumps. Please report anything that fails, with the launcher's log if possible.
- Reading the game straight from an XCI stored on a USB drive has not been measured yet.
- Frame generation can still show small artifacts around fast moving thin objects and at the edges of the screen when the camera turns quickly.
- Sustaining 60 real frames needs a cooler on most phones. Frame generation does not.

## FAQ

<details>
<summary><b>Is this an emulator?</b></summary>
<br>

No. An emulator imitates a whole console. MHR Android runs only this one game, executing its own ARM64 code directly and answering its calls to the Switch system with native Android code. That is why it can run at full speed on a phone.
</details>

<details>
<summary><b>Where do I get the game and the keys?</b></summary>
<br>

From your own Nintendo Switch and your own copy of the game. This project does not provide, link to or help find game files or keys from anywhere else, and issues asking for them will be closed.
</details>

<details>
<summary><b>Do I need a computer?</b></summary>
<br>

No. Once your game files and keys are on your phone, the app does everything. A computer is only needed if you want to build the app from source.
</details>

<details>
<summary><b>How much space does it take?</b></summary>
<br>

About 1.3 GB on top of your game files: the translated shaders (about 0.8 GB), the rewritten game code (about 0.3 GB) and the driver's pipeline cache. The 20 GB of game data are read straight from your XCI or NSP and never copied.
</details>

<details>
<summary><b>Can I use a controller?</b></summary>
<br>

Yes. Bluetooth and USB controllers that Android recognizes as gamepads work, and the on screen controls hide while one is in use.
</details>

<details>
<summary><b>Does online play work?</b></summary>
<br>

No. The app has no internet access and the game's online services are not available. It is a single player experience, with your followers and palicoes by your side.
</details>

<details>
<summary><b>Can I keep my save from a Switch emulator?</b></summary>
<br>

Yes. Export it as a `.zip` and import it from the launcher, as described in [Saves](#saves).
</details>

## Credits

MHR Android was developed by [robertjuniu](https://github.com/robertjuniu), with the assistance of artificial intelligence tools during development.

It stands on the work of many open source projects, and it would not exist without them:

- [nxnative](https://github.com/seedds/nxnative) by seedds, the native runtime this port is built on, and [nx2android](https://github.com/shirai91/nx2android) by shirai91, its Android port.
- [Mesa](https://www.mesa3d.org) and its Turnip Vulkan driver, in the Gen8 V39 build by StevenMXZ.
- [libadrenotools](https://github.com/bylaws/libadrenotools) by Billy Laws, which lets the app load its own driver.
- The [Ryujinx](https://github.com/Ryubing/Ryujinx) shader translator, and [LibHac](https://github.com/Thealexbarney/LibHac) by Alex Barney for reading game containers.
- Zstandard, libvpx, stb_vorbis, bcdec, ZstdSharp, Capstone, Python, .NET, OpenSSL and the other libraries listed in [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt).
- The file format research of REE.PAK.Tool by Ekey, MHR Tex Chopper by AsteriskAmpersand and deko3d by fincs.

## License and legal notes

The code in this repository is released under the [MIT License](LICENSE). The third party components keep their own licenses, collected in [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt) and viewable inside the app under Settings, System, Third party licenses.

Monster Hunter, Monster Hunter Rise, Monster Hunter Rise: Sunbreak, CAPCOM and RE ENGINE are trademarks of Capcom Co., Ltd. Nintendo Switch is a trademark of Nintendo. Android is a trademark of Google LLC. Snapdragon and Adreno are trademarks of Qualcomm. All other trademarks belong to their owners. This repository and its releases contain no code, art, audio, text or keys from the game or from Nintendo, and the app only works with a copy of the game that its user owns.
