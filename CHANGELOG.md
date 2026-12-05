# Changelog

## 0.1.0

The first public release.

- Runs Monster Hunter Rise: Sunbreak 16.0.2 natively on ARM64 Android phones, tested on the Galaxy S25 (Snapdragon 8 Elite).
- Vulkan renderer for the game's NVN graphics, with a bundled Turnip Gen8 V39 driver loaded only by the app.
- Frame generation from the game's own motion vectors and depth, with the HUD and menus kept out of it: 60 frames on screen for about 4 W in a hunt.
- Low latency presentation pacing, dynamic resolution in three steps and a thermal rule that steps down to 48 frames only when needed.
- A launcher in the style of the game, built from the player's own copy, with settings for resolution, frame generation, frame rate, latency, FPS counter, volume, vibration, controls and language.
- Setup entirely on the phone: the game is read straight from the player's XCI or NSP through a file map, its code is prepared for Android and its 63,323 shaders are translated in a resumable background service.
- Import of saves exported as `.zip` from Switch emulators, with an automatic backup of the current save.
- Import of custom Turnip drivers in the AdrenoTools format, with automatic fallback to the bundled one.
- Configurable on screen controls with a layout editor and per button sizes.
- English and Portuguese.
