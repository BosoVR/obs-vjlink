"""Review the 32 GIF phases beside full-scene OBS captures."""

import json
import sys
from pathlib import Path

from PIL import Image, ImageDraw


ROOT = Path(__file__).resolve().parents[1] / "halo-frame-study"
MANIFEST = json.loads((ROOT / "reference-frames-v2" / "manifest.json").read_text())
RECORDS = MANIFEST["frames"]
CAPTURE_TAG = sys.argv[1] if len(sys.argv) > 1 else "obs-program-16x9"
if not CAPTURE_TAG.replace("-", "").isalnum():
    raise ValueError("Capture tag must be alphanumeric or hyphenated")

for page in range(4):
    sheet = Image.new("RGB", (1200, 8 * 368), "#111111")
    draw = ImageDraw.Draw(sheet)
    for row in range(8):
        index = page * 8 + row
        second = round(0.07 + index * 0.148, 2)
        millis = round(second * 1000)
        reference = next(
            (item for item in RECORDS if item["start_ms"] <= millis <
             item["start_ms"] + item["duration_ms"]),
            RECORDS[-1],
        )
        reference_image = Image.open(
            ROOT / "reference-frames-v2" / reference["file"]
        ).convert("RGB")
        obs_filename = (
            f"obs-{CAPTURE_TAG}-timeline32-960x540-"
            + str(second).replace(".", "_") + "s.png"
        )
        obs_image = Image.open(ROOT / "obs-current" / obs_filename).convert("RGB")
        obs_image = obs_image.resize((600, 338))
        top = row * 368
        sheet.paste(reference_image, (0, top + 55))
        sheet.paste(obs_image, (600, top + 6))
        draw.text((8, top + 6),
                  f"REFERENCE {second:.2f}s  Frame {reference['frame']:03d}",
                  fill="#ffff66")
        draw.text((608, top + 344), f"OBS {second:.2f}s", fill="#ffff66")
    sheet.save(ROOT / f"compare-reference-{CAPTURE_TAG}-32-page-{page + 1}.png")

print("comparison_pages=4")

key_indices = [2, 6, 11, 18, 24, 29]
key_sheet = Image.new("RGB", (1200, len(key_indices) * 368), "#111111")
key_draw = ImageDraw.Draw(key_sheet)
for row, index in enumerate(key_indices):
    second = round(0.07 + index * 0.148, 2)
    millis = round(second * 1000)
    reference = next(
        (item for item in RECORDS if item["start_ms"] <= millis <
         item["start_ms"] + item["duration_ms"]),
        RECORDS[-1],
    )
    reference_image = Image.open(
        ROOT / "reference-frames-v2" / reference["file"]
    ).convert("RGB")
    obs_filename = (
        f"obs-{CAPTURE_TAG}-timeline32-960x540-"
        + str(second).replace(".", "_") + "s.png"
    )
    obs_image = Image.open(ROOT / "obs-current" / obs_filename).convert("RGB")
    obs_image = obs_image.resize((600, 338))
    top = row * 368
    key_sheet.paste(reference_image, (0, top + 55))
    key_sheet.paste(obs_image, (600, top + 6))
    key_draw.text((8, top + 6),
                  f"REFERENCE {second:.2f}s  Frame {reference['frame']:03d}",
                  fill="#ffff66")
    key_draw.text((608, top + 344), f"OBS {second:.2f}s", fill="#ffff66")
key_sheet.save(ROOT / f"compare-reference-{CAPTURE_TAG}-6-key-moments.png")
