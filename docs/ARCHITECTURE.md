# How MHR Android works

Monster Hunter Rise was built for the Nintendo Switch, which uses an ARM64 processor and an NVIDIA GPU driven through Nintendo's NVN graphics API. A Snapdragon phone has an ARM64 processor too, but a different operating system and a GPU that speaks Vulkan. MHR Android keeps the part that already matches (the processor) and replaces the parts that do not (the system and the graphics), so the game's own code can run at native speed.

This page walks through the pieces in the order a frame meets them.

## The setup on the phone

Everything the port needs is built from the player's own files the first time the app runs. The work is done by `ConvertService` (Java), which runs as a foreground service with a notification and saves its state after every finished piece so it can resume after the app is closed.

1. **Reading the containers.** The `nxconv` tool (C#, .NET 10 compiled for Android) opens the XCI or NSP files with the player's `prod.keys` using LibHac. It understands the base game, the 16.0.2 update (which is stored as a patch over the base game's data) and downloadable content.
2. **The file map.** Instead of extracting the 20 GB of game data, `nxconv` writes `romfs.vmap`: for every file of the game, the list of pieces it is made of, where each piece is inside the player's XCI or NSP, and the counter and key needed to decrypt it. The keys go to a separate file in the app's private storage. The map is verified byte by byte against LibHac's own reading before it is accepted.
3. **The game code.** The three program modules (`main`, `sdk` and `subsdk0`) are rewritten by nxnative's module patcher, which runs in a small Python 3.14 runtime bundled in the APK together with the Capstone disassembler. The rewrite moves the code to addresses an Android process can use and redirects the places where the game talks to the console.
4. **The shaders.** `nxconv` scans the game's archives for its 63,323 shaders and translates each one from the Switch's shader bytecode to Vulkan SPIR-V with the shader translator of the Ryujinx project, plus a few rewrites tuned for the Adreno 830. They are stored compressed in one file (`shaders.dmsv`) with a journal, so an interrupted translation resumes shader by shader.

## Running the game

**The runtime.** `libdmhost.so` is the app's native library. It loads the rewritten modules into memory and jumps into the game. The game then calls the Switch system the way it always does, and each of those calls lands in the runtime (`hle_*.cumul.c`), which answers it with Android: threads and synchronization (`hle_thread`), files (`hle_fs`), time (`hle_os`), audio through AAudio, video through MediaCodec, input, saves and so on.

**Game files.** When the game opens one of its archives, `hle_fs` looks the path up in the file map and serves reads from the player's XCI or NSP, decrypting AES-CTR on the fly with the ARMv8 cryptography instructions (`romfs_vmap.cumul.c`). This reads well over a gigabyte per second on one core. If an extracted copy of the game files exists in the app's folder, it is used instead.

## Graphics

**Recording and replay.** The game builds its frames with NVN, Nintendo's graphics API. The runtime records each NVN command into a queue, and a dedicated thread replays the queue as Vulkan (`gfx_vk_exec.cumul.c`). Splitting the work this way lets the game's thread move on while the previous frame is still being turned into Vulkan.

**Making the replay cheap.** A busy village frame has more than two thousand draws. Most of the work was making each draw cost a few microseconds:

- descriptor sets are cached by content and reused, with a small memory per shader stage so draws that only move their constant buffers skip the work entirely;
- constant buffer updates made in the middle of a frame are bound directly from where they were written instead of being copied;
- texture registrations that did not change are ignored, and texture uploads are deswizzled from the Switch's block linear layout with vectorized code;
- render passes are split and joined only where the Adreno's tiled renderer benefits from it, and barriers the tiles do not need are skipped.

**Memory.** The game manages its GPU memory in large pools. The port maps them with Vulkan sparse binding, so the game's own addresses stay valid without copying data around.

**Shaders.** Besides the translation done at setup, two rewrites run when a shader is loaded: one folds the translator's generic constant buffer reads into direct ones, which removed about 14% of the instructions of the material shaders and doubled how many of them the GPU can run at once, and one simplifies its NaN checks.

**The driver.** The APK carries a Turnip driver (Mesa's open source Vulkan driver for Adreno GPUs, in the Gen8 V39 build) and loads it with libadrenotools only for this app. The pipeline cache is kept per driver. The player can import another Turnip build, and the runtime falls back to the bundled one if it fails.

**Game settings.** A few of the RE Engine's own graphics settings (object draw distance, level of detail distance, vegetation sway) are set through the engine's own functions, so the game itself does less work on a phone screen.

## Frame generation

With frame generation on, the game renders 30 frames per second and the port shows 60. Every second frame on screen is generated between two real ones (`fg.h`, shaders in `fg/`). It runs on the GPU in a few compute passes after each real frame:

1. **HUD mask.** The HDR picture is captured right after the game composes the 3D scene and again after the HUD passes. Their difference is an exact, per pixel mask of the interface, including translucent panels. The scene without the HUD is also what the generated frame samples, so nothing of the interface leaks into it.
2. **Motion.** The game already computes motion vectors and depth for its temporal anti aliasing. Each pixel of both real frames is splatted to its position at the halfway point with a 64 bit atomic that keeps the nearest surface, so foreground objects stay in front.
3. **Gaps.** Pixels that nobody lands on are disocclusions: background that only one of the two frames sees. They are filled by searching for the background around them, never from the object that moved away.
4. **Warp.** The final pass blends the two real frames along the motion, chooses per pixel how much to trust each one, and puts the HUD of the real frame on top.
5. **Menus.** When a menu or dialog opens (a large share of the screen becomes interface, or something is drawn after the final pass), the generation pauses and real frames are shown until it closes.

The passes cost about 4 to 5 ms of GPU time per real frame on the Adreno 830.

## Presentation and pacing

The picture is scaled, rotated for the display and combined with the on screen controls in a single pass (`present/`). Each frame is given a presentation time through Android's frame timing, and the app asks Android for a 60 Hz display mode while it plays.

Two things keep the input delay low. The pacing waits for the GPU to finish the frame before asking for its slot on screen, instead of guessing how long it will take, and when frames pile up in the display queue (which happens after any pause, because the game produces frames at exactly the rate the screen consumes them) one frame is skipped on purpose to bring the queue back to its normal length.

## Heat and power

A phone cannot sustain the power a console can. `perf_android.cumul.c` handles it in layers:

- **Android performance hints (ADPF)** receive the real work time of each frame, so the system raises or lowers the clocks for the CPU threads that matter;
- **dynamic resolution** lowers the 3D scene to 90% and then 80% of its size when the GPU runs out of time or the phone warms up, with long waits before going back up to avoid bouncing;
- **a thermal rule** lowers the target from 60 to 48 frames only when the phone reaches its critical thermal state or frames keep arriving late, and returns when it cools down.

No clock is forced and no system setting is changed. The port only uses the public interfaces Android offers to games.

## The launcher

The app opens on `LauncherActivity`, a Java activity that draws its own window over the game's. The game is held back until the player taps. The launcher reads the art, logo, fonts, frames and button atlas from the player's own game archives (`launcher_android.cumul.c` reads the RE Engine's archive format and the textures are decoded on the GPU), so none of them is in the APK. It also hosts the settings, the news, the import of keys, games, saves and drivers, the on screen controls and the in game menu.
