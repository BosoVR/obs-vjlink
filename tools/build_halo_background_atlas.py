"""Build a text-free animated damage backdrop from the supplied Halo GIF.

The source GIF is a visual reference. Its typography/center emblem are removed
before the texture is used behind the user's editable rings and imported logo.
"""

from pathlib import Path
from PIL import Image, ImageFilter
import numpy as np

ROOT = Path(__file__).resolve().parents[1]
FRAMES = ROOT / "halo-frame-study" / "reference-frames-v2"
OUT = ROOT / "effects" / "assets" / "halo_motion_atlas.png"
SLICES = 16
WIDTH, HEIGHT = 600, 240


def smoothstep(a: float, b: float, value: float) -> float:
    t = max(0.0, min(1.0, (value - a) / (b - a)))
    return t * t * (3.0 - 2.0 * t)


def build_slice(frame: int) -> Image.Image:
    raw = Image.open(FRAMES / f"frame-{frame:03d}.png").convert("L")
    # Opening removes 1–3 px serif glyph strokes while keeping large cloud,
    # tearing, and block shapes. A 7 px window retains more of the reference
    # than the previous 13 px atlas.
    opened = raw.filter(ImageFilter.MinFilter(7)).filter(ImageFilter.MaxFilter(7))
    opened = opened.filter(ImageFilter.GaussianBlur(0.6))
    blurred = opened.filter(ImageFilter.GaussianBlur(18.0))
    blurred_pixels = blurred.load()
    pixels = opened.load()
    # Replace the reference's own central emblem with a low-frequency fill
    # interpolated from the surrounding background. A black oval here would
    # itself look like an unwanted ring around the user's 3D logo.
    for y in range(25, 215):
        vertical = smoothstep(25, 60, y) * (1.0 - smoothstep(180, 215, y))
        left, right = blurred_pixels[165, y], blurred_pixels[435, y]
        for x in range(165, 436):
            horizontal = smoothstep(165, 210, x) * (1.0 - smoothstep(390, 435, x))
            weight = vertical * horizontal
            if weight:
                fill = left + (right - left) * ((x - 165) / 270.0)
                pixels[x, y] = round(pixels[x, y] * (1.0 - weight) + fill * weight)
    return opened


slices = []
for index in range(SLICES):
    frame = round(index * 157 / (SLICES - 1))
    slices.append(np.asarray(build_slice(frame), dtype=np.float32))

# Moving words leave dark letter-shaped holes even after spatial opening.
# A temporal median suppresses those holes through the central text band
# while the edge corruption stays animated and intact.
median = np.median(np.stack(slices), axis=0)
x = np.arange(WIDTH, dtype=np.float32)[None, :]
y = np.arange(HEIGHT, dtype=np.float32)[:, None]
horizontal = np.clip((x - 60.0) / 35.0, 0.0, 1.0) * np.clip((555.0 - x) / 35.0, 0.0, 1.0)
vertical = np.clip((y - 25.0) / 30.0, 0.0, 1.0) * np.clip((205.0 - y) / 30.0, 0.0, 1.0)
cleanup = horizontal * vertical * 0.85

atlas = Image.new("L", (WIDTH, HEIGHT * SLICES))
for index, frame in enumerate(slices):
    clean = np.clip(frame * (1.0 - cleanup) + median * cleanup, 0, 255)
    atlas.paste(Image.fromarray(clean.astype(np.uint8)), (0, index * HEIGHT))
atlas.convert("RGB").save(OUT)
print(OUT)
