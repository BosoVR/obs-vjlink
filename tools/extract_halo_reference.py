"""Extract every HALO SCREEN.gif frame and make indexed review sheets."""

import json
from pathlib import Path

from PIL import Image, ImageDraw


ROOT = Path(__file__).resolve().parents[1]
SOURCE = Path(r"E:\Desktop\HALO SCREEN.gif")
OUTPUT = ROOT / "halo-frame-study" / "reference-frames-v2"
OUTPUT.mkdir(parents=True, exist_ok=True)

image = Image.open(SOURCE)
records = []
elapsed_ms = 0
frames = []
for index in range(image.n_frames):
    image.seek(index)
    duration_ms = int(image.info.get("duration", 30))
    frame = image.convert("RGB")
    filename = f"frame-{index:03d}.png"
    frame.save(OUTPUT / filename)
    records.append({
        "frame": index,
        "start_ms": elapsed_ms,
        "duration_ms": duration_ms,
        "file": filename,
    })
    frames.append(frame)
    elapsed_ms += duration_ms

width, height = frames[0].size
for page_start in range(0, len(frames), 16):
    sheet = Image.new("RGB", (width * 4, (height + 24) * 4), "#151515")
    draw = ImageDraw.Draw(sheet)
    for slot, frame in enumerate(frames[page_start:page_start + 16]):
        item = records[page_start + slot]
        x = (slot % 4) * width
        y = (slot // 4) * (height + 24)
        sheet.paste(frame, (x, y + 24))
        draw.text((x + 8, y + 5),
                  f"Frame {item['frame']:03d}  {item['start_ms'] / 1000:.2f}s",
                  fill="#ffff66")
    sheet.save(OUTPUT / f"sheet-{page_start // 16 + 1:02d}.png")

sample_times_ms = [round((0.07 + index * 0.148) * 1000) for index in range(32)]
summary = Image.new("RGB", (width * 4, (height + 24) * 8), "#151515")
draw = ImageDraw.Draw(summary)
for slot, sample_ms in enumerate(sample_times_ms):
    record = next((item for item in records
                   if item["start_ms"] <= sample_ms < item["start_ms"] + item["duration_ms"]),
                  records[-1])
    x = (slot % 4) * width
    y = (slot // 4) * (height + 24)
    summary.paste(frames[record["frame"]], (x, y + 24))
    draw.text((x + 8, y + 5),
              f"{sample_ms / 1000:.2f}s  Frame {record['frame']:03d}",
              fill="#ffff66")
summary.save(OUTPUT / "reference-32-times.png")

(OUTPUT / "manifest.json").write_text(json.dumps({
    "source": str(SOURCE),
    "width": width,
    "height": height,
    "duration_ms": elapsed_ms,
    "frames": records,
}, indent=2), encoding="utf-8")
print(f"frames={len(frames)} size={width}x{height} duration_ms={elapsed_ms}")
