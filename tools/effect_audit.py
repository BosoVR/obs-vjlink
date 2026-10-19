#!/usr/bin/env python3
"""Checks every effect against the current control and music system.

For each effect (effects_meta + effects/*.effect) it reports:
  - choice params (whole-number steps, 2-12 values) the Web UI can only show
    as a slider because no option names are known
  - on/off params that are not a clean 0/1 toggle
  - effects without their own "reactions" (Music reaction panel list)
  - shaders that read bands/beat/kick from the audio texture instead of the
    routed uniforms, so the Music reaction routing does not reach them
  - params the shader does not declare (dead sliders) and meta files
    without a shader

Usage: python tools/effect_audit.py [--json]
"""
import glob
import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HTML = os.path.join(ROOT, "web-ui", "vjlink-control.html")

ROUTED = ("bands", "bands_raw", "audio_bands_norm", "kick_onset", "snare_onset",
          "hat_onset", "onset_strength", "beat_phase", "beat_1_4", "beat_1_8",
          "beat_1_16", "audio_beat_pulse", "rms")
ONOFF_NAMES = re.compile(r"(^|_)(invert|mirror|enable|enabled|show|use|toggle|flip|lock)(_|$)")
# whole-number params that pick a variant (counts like "fan_blades" stay sliders)
# no metadata reactions on purpose (see tools/effect_reactions.py): own beat
# logic, own per-layer audio routing, or nothing sensible to move
NO_REACTIONS_BY_DESIGN = {
    "beat_flash", "beat_cuts", "flash_kick", "flash_radial", "flash_shake", "flash_snare",
    "hardtechno_strobe", "sidewinda_flash_objects", "strobe_color", "strobe_gate", "strobe_grid",
    "strobe_hard", "strobe_invert", "logo_pulse", "spectrum_radial", "waveform_bars",
    "code_orbit", "mandelbrot_zoom",
}
CHOICE_NAMES = re.compile(r"(sync|mode|type|style|source|pattern|shape|layout|direction|palette|band$|kernel)")


def ui_dropdowns():
    """paramDropdowns in the Web UI: names that get option lists there."""
    html = open(HTML, encoding="utf-8").read()
    m = re.search(r"const paramDropdowns = \{(.*?)\n\};", html, re.S)
    return set(re.findall(r"^\s*(\w+):", m.group(1), re.M)) if m else set()


def load_meta():
    out = {}
    for path in sorted(glob.glob(os.path.join(ROOT, "effects_meta", "**", "*.json"), recursive=True)):
        with open(path, encoding="utf-8-sig") as f:
            meta = json.load(f)
        out[os.path.splitext(os.path.basename(path))[0]] = (path, meta)
    return out


def load_shaders():
    out = {}
    for path in glob.glob(os.path.join(ROOT, "effects", "**", "*.effect"), recursive=True):
        out[os.path.splitext(os.path.basename(path))[0]] = path
    return out


def uniform_comment(src, name):
    m = re.search(r"uniform\s+\w+\s+" + re.escape(name) + r"\b[^;]*;[ \t]*(/\*.*?\*/|//[^\n]*)?", src)
    return (m.group(1) or "").strip("/* ").strip() if m else None


def options_of(p, meta, dropdowns):
    if p.get("options"):
        return p["options"]
    name = p.get("id") or p.get("name") or p.get("param")
    for c in meta.get("controls", []) or []:
        if (c.get("param") or c.get("id")) == name and c.get("options"):
            return c["options"]
    if re.search(r"\(([^)]*\d+\s*=[^)]*)\)", str(p.get("label", ""))):
        return ["inline"]
    if name in dropdowns:
        return ["ui"]
    return None


def c_sources():
    """Plugin C code: some params (screen_ring's mesh) are read on the CPU"""
    return "".join(open(p, encoding="utf-8", errors="replace").read()
                   for p in glob.glob(os.path.join(ROOT, "src", "**", "*.c"), recursive=True))


def audit():
    dropdowns = ui_dropdowns()
    csrc = c_sources()
    metas = load_meta()
    shaders = load_shaders()
    rows = []
    for eid, (mpath, meta) in metas.items():
        spath = shaders.get(eid)
        src = open(spath, encoding="utf-8-sig").read() if spath else ""
        r = {"id": eid, "meta": os.path.relpath(mpath, ROOT), "shader": spath and os.path.relpath(spath, ROOT),
             "choice_without_options": [], "soft_toggles": [], "dead_params": [],
             "reactions": len(meta.get("reactions") or []), "texture_audio": [], "routed_inputs": []}
        for p in meta.get("params", []):
            name = p.get("id") or p.get("name") or p.get("param")
            if not name:
                continue
            if src and not re.search(r"uniform\s+\w+\s+" + re.escape(name) + r"\b", src) \
                    and '"' + name + '"' not in csrc:
                r["dead_params"].append(name)
            mn, mx, st = p.get("min", 0), p.get("max", 1), p.get("step", 0)
            count = int(round(mx - mn)) + 1 if st and st >= 1 else 0
            comment = uniform_comment(src, name) or ""
            is_choice = CHOICE_NAMES.search(name) or re.search(r"\d\s*=\s*[A-Za-z]", comment)
            if st and st >= 1 and 2 <= count <= 12 and not (mn == 0 and mx == 1) and is_choice:
                if not options_of(p, meta, dropdowns):
                    r["choice_without_options"].append({"name": name, "label": p.get("label") or p.get("name"),
                                                        "min": mn, "max": mx, "comment": uniform_comment(src, name)})
            if mn == 0 and mx == 1 and (not st or st < 1) and ONOFF_NAMES.search(name) \
                    and not re.search(r"(amount|strength|mix)$", name):
                r["soft_toggles"].append({"name": name, "step": st, "comment": uniform_comment(src, name)})
        for u in ROUTED:
            if re.search(r"uniform\s+\w+\s+" + u + r"\b", src):
                r["routed_inputs"].append(u)
        # audio texture row 2 (bands, beat, kick ...) is y = 2.5/4 = 0.625
        for m in re.finditer(r"audio_tex\.\w+\([^;]*?(0\.625|2\.5\s*/\s*4|0\.6\d*)\b", src):
            r["texture_audio"].append(src[max(0, m.start() - 0):m.end()][:90])
        rows.append(r)
    for sid, spath in shaders.items():
        if sid not in metas and "/common/" not in spath.replace("\\", "/") and not sid.startswith("particle_"):
            rows.append({"id": sid, "shader": os.path.relpath(spath, ROOT), "meta": None})
    return rows


def main():
    rows = audit()
    if "--json" in sys.argv:
        print(json.dumps(rows, indent=1))
        return 0
    failed = 0
    for r in rows:
        if r.get("meta") is None:
            failed += 1
            print(f"{r['id']}: shader without metadata")
            continue
        issues = []
        if r["choice_without_options"]:
            issues.append("choices without names: " + ", ".join(
                f"{c['name']}[{c['min']:g}-{c['max']:g}]" + (f" ({c['comment']})" if c['comment'] else "")
                for c in r["choice_without_options"]))
        if r["soft_toggles"]:
            issues.append("on/off as slider: " + ", ".join(t["name"] for t in r["soft_toggles"]))
        if not r["reactions"] and r["id"] not in NO_REACTIONS_BY_DESIGN:
            issues.append("no reactions")
        if r["texture_audio"]:
            issues.append(f"reads music from the texture ({len(r['texture_audio'])}x)")
        if not r["routed_inputs"]:
            issues.append("no routed music input")
        if r["dead_params"]:
            issues.append("params not in shader: " + ", ".join(r["dead_params"]))
        if issues:
            failed += 1
            print(f"{r['id']}:\n  - " + "\n  - ".join(issues))
    if failed:
        print(f"{failed} effect(s) not on the current control/music system")
        return 1
    print(f"All {len(rows)} effects are on the current control/music system.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
