"""make_licenses.py (run from work/m2d): launcher/assets/LICENSES.txt, the license texts of everything the APK carries, taken from the packages themselves
(nxnative and its third_party, the NuGet packages, the Python and Capstone builds). The launcher shows it in Sistema -> Licenças de terceiros."""
import io, tarfile, zipfile
from pathlib import Path

w = Path(__file__).resolve().parent.parent; root = w.parent.parent; tc = root / "work/toolchains"
nx = root / "work/nx2android/nxnative"; tp = nx / "dm/third_party"; ng = tc / "nuget"

MIT = """Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE."""

def rd(p): return Path(p).read_text(encoding="utf-8", errors="replace").strip()
def nupkg_license(pkg):   # the LICENSE file inside a .nupkg
    z = zipfile.ZipFile(next((ng / pkg).glob("*/*.nupkg")))
    n = next(n for n in z.namelist() if n.lower().endswith("license") or n.lower().endswith("license.txt") or n.lower().endswith("license.md"))
    return z.read(n).decode("utf-8", "replace").strip()
def tar_member(tgz, name):
    with tarfile.open(tgz, "r:gz") as t: return t.extractfile(name).read().decode("utf-8", "replace").strip()

py_tar = tc / "android-conv/python-3.14.0-aarch64-linux-android.tar.gz"
parts = [
    ("nxnative (seedds), base of the port's host and its Android port nx2android (shirai91), which keeps nxnative's license file in the same tree", rd(nx / "LICENSE")),
    ("Ryujinx: Ryujinx.Graphics.Shader, Ryujinx.Common, Spv.Generator (shader translator)", rd(tp / "ryujinx/LICENSE.txt")),
    ("Mesa 3D, Turnip Vulkan driver (build Turnip Gen8 V39 by StevenMXZ)", "Copyright (c) The Mesa 3D Authors\n\n" + MIT),
    ("libadrenotools (Billy Laws)", rd(tp / "libadrenotools/LICENSE")),
    ("Zstandard (Meta)", rd(tp / "zstd/LICENSE")),
    ("libvpx (The WebM Project)", rd(tp / "libvpx/LICENSE")),
    ("stb_vorbis (Sean Barrett)", rd(tp / "stb_vorbis/LICENSE")),
    ("bcdec (Sergii Kudlai)", rd(tp / "bcdec/LICENSE")),
    ("LibHac 0.19.0 (Alex Barney), MIT", "Copyright (c) 2018-2022 Alex Barney\n\n" + MIT),
    ("ZstdSharp.Port 0.8.5 (Oleg Stepanischev), MIT", "Copyright (c) 2025 Oleg Stepanischev\n\n" + MIT),
    ("Gommon (GreemDev)", nupkg_license("gommon")),
    ("Humanizer (.NET Foundation and Contributors), MIT", "Copyright (c) .NET Foundation and Contributors\n\n" + MIT),
    ("Microsoft.IO.RecyclableMemoryStream (Microsoft), MIT", "Copyright (c) Microsoft Corporation\n\n" + MIT),
    (".NET 10 runtime (.NET Foundation and Contributors), MIT", "Copyright (c) .NET Foundation and Contributors\n\n" + MIT),
    ("MsgPack.Cli 1.0.1 (FUJIWARA, Yusuke), Apache License 2.0", "Copyright 2010-2016 FUJIWARA, Yusuke\nLicensed under the Apache License, Version 2.0 (full text at the end of this file)."),
    ("OpenSSL 3 (libssl, libcrypto; from the Python build), Apache License 2.0", "Copyright (c) 1998-2025 The OpenSSL Project Authors\nLicensed under the Apache License, Version 2.0 (full text at the end of this file)."),
    ("Python 3.14 (Python Software Foundation)", tar_member(py_tar, "./prefix/lib/python3.14/LICENSE.txt")),
    ("Capstone 5 (Nguyen Anh Quynh and contributors)", rd(next((tc / "venv/Lib/site-packages").glob("capstone-*.dist-info")) / "LICENSE.TXT") if list((tc / "venv/Lib/site-packages").glob("capstone-*.dist-info/LICENSE.TXT")) else rd(tc / "venv/Lib/site-packages/capstone/LICENSE.TXT")),
]
apache = (root / "work/m2d/launcher/apache-2.0.txt")
out = ["MHR Android: third-party licenses", "",
       "Unofficial fan project, not affiliated with Capcom or Nintendo. Monster Hunter Rise and Monster Hunter Rise: Sunbreak (c) CAPCOM CO., LTD.",
       "Monster Hunter, CAPCOM and RE ENGINE are trademarks of Capcom. Nintendo Switch is a trademark of Nintendo. Nothing of the game is in this app.", ""]
for title, text in parts:
    out += ["=" * 78, title, "=" * 78, "", text, ""]
out += ["=" * 78, "Apache License, Version 2.0 (MsgPack.Cli, OpenSSL)", "=" * 78, "", rd(apache), ""]
dst = w / "launcher/assets/LICENSES.txt"; dst.write_text("\n".join(out), encoding="utf-8")
print(dst, dst.stat().st_size, "bytes,", len(parts) + 1, "licenses")
