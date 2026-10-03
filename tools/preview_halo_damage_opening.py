"""Compare text-removal strengths for user-supplied Halo background frames."""

from pathlib import Path
from PIL import Image, ImageFilter, ImageOps, ImageDraw

ROOT = Path(__file__).resolve().parents[1]
FRAMES = ROOT / "halo-frame-study" / "reference-frames-v2"
OUT = ROOT / "halo-frame-study" / "damage-opening-candidates.png"
INDICES = (0, 32, 80, 120, 144)
RADII = (5, 7, 9, 13)

sheet = Image.new("RGB", (600 * len(INDICES), 240 * (len(RADII) + 1)), "black")
draw = ImageDraw.Draw(sheet)
for column, frame in enumerate(INDICES):
    raw = Image.open(FRAMES / f"frame-{frame:03d}.png").convert("L")
    sheet.paste(raw.convert("RGB"), (column * 600, 0))
    for row, size in enumerate(RADII, start=1):
        background = raw.filter(ImageFilter.MinFilter(size)).filter(ImageFilter.MaxFilter(size))
        background = background.filter(ImageFilter.GaussianBlur(1.0))
        sheet.paste(background.convert("RGB"), (column * 600, row * 240))
        draw.text((column * 600 + 5, row * 240 + 5), f"frame {frame} / opening {size}", fill="yellow")

sheet.save(OUT)
print(OUT)
