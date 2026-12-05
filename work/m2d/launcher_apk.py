"""The launcher (launcher/java: org.nx2a.rise.LauncherActivity, the game's NativeActivity with the launcher's window on top) into the APK: javac against
the Android SDK's android.jar, d8 into classes.dex, and launcher/assets/* as assets/launcher/*. Only the port's own code and text: nothing of the game.
entries(w) -> [(name, bytes, alignment)] for game_mode_apk.apply."""
import os, shutil, subprocess
from pathlib import Path

SDK = Path(os.environ.get("ANDROID_HOME", Path.home() / "AppData/Local/Android/Sdk"))   # (Android Studio's default SDK folder on Windows)
PLATFORM, BUILD_TOOLS, MIN_API = SDK / "platforms/android-36/android.jar", SDK / "build-tools/36.0.0", 29
ACTIVITY = "org.nx2a.rise.LauncherActivity"

def entries(w, version, release):
    src, out = w / "launcher/java", w / "launcher/build"
    shutil.rmtree(out, ignore_errors=True); (out / "cls").mkdir(parents=True)
    # BuildInfo.java: the version the launcher shows, from the build (release: the public version, 0.1.0; else the developer build's tag)
    gen = out / "gen/org/nx2a/rise"; gen.mkdir(parents=True)
    (gen / "BuildInfo.java").write_text(f'package org.nx2a.rise;\n\nfinal class BuildInfo {{\n    static final String VERSION = "{version}";\n'
                                        f'    static final boolean RELEASE = {str(release).lower()};\n}}\n', encoding="utf-8")
    java = sorted(str(p) for p in src.rglob("*.java")) + [str(gen / "BuildInfo.java")]
    subprocess.run(["javac", "--release", "17", "-Xlint:-options", "-nowarn", "-cp", str(PLATFORM), "-d", str(out / "cls"), *java], check=True)
    classes = sorted(str(p) for p in (out / "cls").rglob("*.class"))
    subprocess.run([str(BUILD_TOOLS / "d8.bat"), "--release", "--min-api", str(MIN_API), "--lib", str(PLATFORM), "--output", str(out), *classes], check=True, shell=False)
    dex = (out / "classes.dex").read_bytes(); assert dex[:4] == b"dex\n", "d8 made no classes.dex"
    assets = [(f"assets/launcher/{p.name}", p.read_bytes(), 4) for p in sorted((w / "launcher/assets").iterdir()) if p.is_file()]
    return [("classes.dex", dex, 4)] + assets + [("assets/launcher/env-default.txt", env_default(w), 4)]

def env_default(w):
    """The profile a fresh install gets (ConvertService.ensureDefaultEnv adds the paths of its own files): env-play.txt, the one the port is played with,
    without its paths (this phone's saves, overrides and control file) and without DM_LANG (the game then follows the console language setting)"""
    keep = [l for l in (w / "env-play.txt").read_text(encoding="utf-8").splitlines() if "=" in l and "/" not in l and not l.startswith(("DM_LANG=", "#"))]
    for k in ("DM_FG_HUD_SCENE=1", "DM_OPMODE=1", "DM_PRESENT_ONEPASS=1"):   # (the three keys the first fresh-install profile had beyond env-play.txt, kept)
        if not any(l.split("=")[0] == k.split("=")[0] for l in keep): keep.append(k)
    return ("\n".join(keep) + "\n").encode("utf-8")
