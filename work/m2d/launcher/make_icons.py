"""Adaptive icons for the Android port APK from the player-approved art (icons/art.png: a Canyne-like hound in a blue scarf,
drawn on black; original art, no game assets: audit A1). Outputs work/m2d/launcher/icons/{icon.png (256x256 RGB), icon_fg.png (432x432 RGBA),
icon_bg.png (432x432 RGB)}. The art sits whole in the background layer (108 dp at 4 px/dp), scaled so its drawn part fits the 66 dp safe circle;
the foreground layer is empty. Needs Pillow."""
from pathlib import Path
from PIL import Image

OUT = Path(__file__).resolve().parent / "icons"
SIZE = 432                    # 108 dp
SAFE = SIZE * 66 / 108        # safe circle diameter, px


def main():
    art = Image.open(OUT / "art.png").convert("RGB")
    lum = art.convert("L").point(lambda v: 255 if v > 40 else 0)
    box = lum.getbbox()        # the drawn part (the background is black)
    w, h = box[2] - box[0], box[3] - box[1]
    k = SAFE / (w * w + h * h) ** 0.5          # its diagonal on the safe circle
    part = art.crop(box).resize((round(w * k), round(h * k)), Image.Resampling.LANCZOS)
    bg = Image.new("RGB", (SIZE, SIZE), art.getpixel((4, 4)))
    bg.paste(part, ((SIZE - part.width) // 2, (SIZE - part.height) // 2))
    fg = Image.new("RGBA", (SIZE, SIZE), (0, 0, 0, 0))
    m = round(SIZE * 18 / 108)                  # legacy icon: the 72 dp visible square
    legacy = bg.crop((m, m, SIZE - m, SIZE - m)).resize((256, 256), Image.Resampling.LANCZOS)
    bg.save(OUT / "icon_bg.png", optimize=True)
    fg.save(OUT / "icon_fg.png", optimize=True)
    legacy.save(OUT / "icon.png", optimize=True)
    print(f"art box {box}, scale {k:.3f}")
    for n in ("icon.png", "icon_fg.png", "icon_bg.png"):
        im = Image.open(OUT / n); print(f"wrote {n}: {im.size} {im.mode} ({(OUT / n).stat().st_size} B)")


if __name__ == "__main__":
    main()
