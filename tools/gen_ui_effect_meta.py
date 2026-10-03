#!/usr/bin/env python3
"""Embed effects_meta/*.json into web-ui/vjlink-control.html.

The Web UI used to carry its own hand-written copy of every effect's
parameter ranges/defaults, which drifted from the real metadata (131
mismatches). The metadata is now embedded between two markers and applied
at startup, so the UI is correct even when it is opened from disk and
the metadata fetch is not possible.

Usage:
    python tools/gen_ui_effect_meta.py          # rewrite the HTML block
    python tools/gen_ui_effect_meta.py --check  # exit 1 if out of date
"""
import glob
import json
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HTML = os.path.join(ROOT, "web-ui", "vjlink-control.html")
META_DIR = os.path.join(ROOT, "effects_meta")
BEGIN = "/* BEGIN EMBEDDED EFFECT META (tools/gen_ui_effect_meta.py) */"
END = "/* END EMBEDDED EFFECT META */"

PARAM_KEYS = (
    "param", "id", "name", "label", "type", "group", "basic", "advanced",
    "pro", "hidden", "audio_target", "save", "ui_hint", "min", "max",
    "step", "default", "options",
)


def load_meta():
    out = {}
    paths = sorted(glob.glob(os.path.join(META_DIR, "**", "*.json"),
                             recursive=True))
    for path in paths:
        effect_id = os.path.splitext(os.path.basename(path))[0]
        with open(path, encoding="utf-8-sig") as f:
            meta = json.load(f)
        entry = {}
        if meta.get("name"):
            entry["name"] = meta["name"]
        if isinstance(meta.get("reactions"), list):
            entry["reactions"] = meta["reactions"]
        for list_key in ("params", "controls"):
            items = meta.get(list_key)
            if not isinstance(items, list):
                continue
            entry[list_key] = [
                {k: p[k] for k in PARAM_KEYS if k in p}
                for p in items if isinstance(p, dict)
            ]
        out[effect_id] = entry
    return out


def build_block():
    data = json.dumps(load_meta(), ensure_ascii=False, separators=(",", ":"),
                      sort_keys=True)
    return BEGIN + "\nconst EMBEDDED_EFFECT_META = " + data + ";\n" + END


def main():
    with open(HTML, encoding="utf-8") as f:
        html = f.read()
    start = html.find(BEGIN)
    stop = html.find(END)
    if start < 0 or stop < 0:
        print("markers not found in", HTML)
        return 1
    block = build_block()
    current = html[start:stop + len(END)]
    if "--check" in sys.argv:
        if current != block:
            print("Embedded effect metadata is out of date: "
                  "run python tools/gen_ui_effect_meta.py")
            return 1
        print("Embedded effect metadata is up to date.")
        return 0
    html = html[:start] + block + html[stop + len(END):]
    with open(HTML, "w", encoding="utf-8", newline="") as f:
        f.write(html)
    print("Embedded metadata for", len(load_meta()), "effects.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
