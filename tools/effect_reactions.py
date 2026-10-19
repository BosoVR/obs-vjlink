#!/usr/bin/env python3
"""Each effect's own reactions to the music (effects_meta "reactions").

The effect decides what moves on what: e.g. plasma bends on the kick and
gets more saturated in bright passages, a tunnel glows on the kick and
flares on the drop. The plugin applies them while the effect renders:

    param = slider value + shaped(event) * param range * amount
            * (effect's Audio Drive / its default) * (REACT macro * 2)

Events: kick snare hat beat drop energy brightness build bass mid treble
onset. Curves: linear (default), punch, soft, gate, stomp.

Rules used here: never speed/rotation params (time * speed would jump),
never counts or modes, no reactions for effects that already have their
own beat logic (strobes, flashes, spectrum/waveform, logo pulse) or
their own per-layer audio routing (code_orbit), none for Mandelbrot Zoom
(its only free params are speed, iterations, palette and position).

Usage:
    python tools/effect_reactions.py          # write into effects_meta
    python tools/effect_reactions.py --check  # exit 1 if out of date
"""
import glob
import json
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

R = lambda on, param, amount, curve=None, smoothing=None: dict(
    on=on, param=param, amount=amount,
    **({"curve": curve} if curve else {}),
    **({"smoothing": smoothing} if smoothing is not None else {}))

# The codex_* scenes share one control set (scale, detail, intensity, hue)
GENERIC = [R("kick", "intensity", 0.15, "punch"), R("energy", "detail", 0.2, smoothing=0.6)]

REACTIONS = {
    "acid_mandala": [R("kick", "spiral_warp", 0.25, "punch"), R("energy", "complexity", 0.12, smoothing=0.6), R("drop", "spiral_warp", 0.4)],
    "analog_name_field": [R("snare", "glitch_amount", 0.35, "punch"), R("kick", "bloom_amount", 0.2), R("hat", "flicker", 0.2), R("drop", "tear_amount", 0.5)],
    "ascii_art": [R("beat", "contrast", 0.15)],
    "beat_blocks": [R("energy", "density", 0.3, smoothing=0.5), R("drop", "color_variation", 0.5)],
    "beat_rings": [R("kick", "glow_amount", 0.3, "punch")],
    "bloom_pro": [R("kick", "intensity", 0.15, "punch"), R("drop", "intensity", 0.4)],
    "brutalist_scan_glitch": [R("drop", "horizontal_tear", 0.5), R("hat", "noise_smoke", 0.15)],
    "color_grade": [R("beat", "pp_brightness", 0.08), R("drop", "pp_saturation", 0.2), R("brightness", "pp_saturation", 0.08, smoothing=0.7)],
    "concrete_pulse": [R("kick", "pulse_strength", 0.25, "punch"), R("snare", "concrete_grain", 0.2)],
    "crt_pro": [R("kick", "halation", 0.2, "punch"), R("drop", "halation", 0.4), R("hat", "interlace", 0.15)],
    "crt_scanlines": [R("hat", "flicker", 0.3), R("kick", "vignette_amount", 0.12)],
    "crt_slit_field": [R("snare", "glitch_amount", 0.3, "punch"), R("kick", "bloom_amount", 0.2), R("drop", "tear_amount", 0.5), R("hat", "flicker", 0.15)],
    "cyber_grid": [R("kick", "horizon_glow", 0.25, "punch"), R("drop", "impact_flash", 0.8)],
    "datamosh": [R("snare", "intensity", 0.3, "punch"), R("drop", "displacement", 0.5)],
    "demoscene_plasma": [R("kick", "xor_pattern", 0.2, "punch")],
    "displacement": [R("kick", "disp_amount", 0.3, "punch"), R("drop", "disp_amount", 0.6)],
    "dna_helix": [R("kick", "strand_thickness", 0.25, "punch"), R("energy", "helix_radius", 0.15, smoothing=0.6)],
    "feedback": [R("drop", "fb_mix", 0.3), R("kick", "fb_zoom", 0.15, "punch")],
    "fire_emitter": [R("kick", "heat_intensity", 0.2, "punch"), R("energy", "flame_height", 0.2, smoothing=0.5)],
    "galaxy_spiral": [R("beat", "star_density", 0.15), R("drop", "arm_tightness", 0.3)],
    "galaxy_tunnel": [R("kick", "nebula_density", 0.2, "punch"), R("drop", "nebula_density", 0.5)],
    "glitch_basic": [R("snare", "glitch_amount", 0.3, "punch"), R("kick", "rgb_amount", 0.25)],
    "hex_cell_reactor_3d": [R("kick", "edge_glow", 0.3, "punch"), R("drop", "intensity", 0.4), R("energy", "depth_zoom", 0.15, smoothing=0.6)],
    "hex_tunnel": [R("kick", "glow_width", 0.25, "punch"), R("drop", "glow_width", 0.4)],
    "holographic_foil": [R("beat", "foil_intensity", 0.2), R("drop", "beam_amount", 0.5)],
    "ifs_fractal": [R("kick", "ifs_fold", 0.12, "punch"), R("energy", "ifs_scale", 0.1, smoothing=0.7)],
    "industrial_strobe_tunnel": [R("drop", "strobe_amount", 0.4), R("snare", "distortion", 0.25, "punch")],
    "iridescent_mesh": [R("kick", "fresnel_strength", 0.25, "punch"), R("energy", "metallic", 0.15, smoothing=0.6)],
    "julia_set": [R("kick", "julia_zoom", 0.05, "punch"), R("energy", "orbit_radius", 0.1, smoothing=0.7)],
    "kaleidoscope": [R("kick", "zoom", 0.08, "punch"), R("snare", "complexity", 0.15)],
    "laser_fan_rig_3d": [R("kick", "intensity", 0.25, "punch"), R("drop", "fog_glow", 0.5), R("hat", "flicker_amount", 0.2)],
    "laser_scan": [R("kick", "glow_size", 0.25, "punch"), R("drop", "haze_amount", 0.4)],
    "lava_lamp": [R("kick", "glow_amount", 0.2, "punch"), R("energy", "warmth", 0.15, smoothing=0.7)],
    "liquid_metal": [R("kick", "distortion", 0.2, "punch"), R("brightness", "reflectivity", 0.2, smoothing=0.6)],
    "liquid_sim": [R("kick", "caustic_strength", 0.3, "punch"), R("energy", "surface_height", 0.15, smoothing=0.6)],
    "logo_extrude_3d": [R("drop", "glow", 0.4), R("snare", "side_light", 0.15)],
    "matrix_rain": [R("kick", "head_glow", 0.3, "punch"), R("energy", "density", 0.2, smoothing=0.6), R("drop", "brightness", 0.3)],
    "metaballs": [R("energy", "smoothness", 0.15, smoothing=0.6), R("drop", "ball_size", 0.3)],
    "mono_outline": [R("kick", "edge_thickness", 0.25, "punch"), R("snare", "wall_cut", 0.3)],
    "particle_screen_3d": [R("drop", "brightness_boost", 0.4), R("hat", "dot_softness", -0.1)],
    "particle_storm": [R("kick", "storm_intensity", 0.2, "punch"), R("energy", "turbulence", 0.15, smoothing=0.6), R("drop", "color_shift", 0.5)],
    "pixel_sort": [R("snare", "sort_intensity", 0.3, "punch"), R("energy", "sort_length", 0.2, smoothing=0.6)],
    "plasma_classic": [R("kick", "distortion", 0.25, "punch"), R("brightness", "saturation", 0.15, smoothing=0.6), R("drop", "distortion", 0.5)],
    "rgb_split": [R("kick", "split_amount", 0.3, "punch"), R("drop", "split_amount", 0.6)],
    "sacred_geometry": [R("kick", "line_width", 0.2, "punch"), R("energy", "pattern_scale", 0.1, smoothing=0.7)],
    "screen_ring": [R("drop", "bloom_amount", 0.4), R("snare", "glitch_amount", 0.2, "punch")],
    "smoke_volume": [R("kick", "density", 0.15, "punch"), R("build", "density", 0.2, smoothing=0.7)],
    "sphere_field": [R("kick", "glow_intensity", 0.15, "punch"), R("drop", "glow_intensity", 0.4)],
    "torus_knot": [R("snare", "deform_amount", 0.2, "punch"), R("drop", "deform_amount", 0.4)],
    "toxic_sludge": [R("kick", "toxic_glow", 0.25, "punch"), R("energy", "oil_slicks", 0.15, smoothing=0.6)],
    "tunnel_classic": [R("kick", "color_intensity", 0.2, "punch"), R("drop", "color_intensity", 0.5)],
    "type_animator": [R("hat", "jitter_amount", 0.2), R("drop", "glow_amount", 0.4)],
    "vaporwave_sunset": [R("kick", "grid_glow", 0.25, "punch"), R("drop", "impact_flash", 0.8), R("build", "sun_slits", 0.3, smoothing=0.7)],
    "vhs_glitch": [R("snare", "noise_intensity", 0.3, "punch"), R("drop", "tracking_error", 0.5)],
    "virtual_drug": [R("kick", "chromatic", 0.2, "punch"), R("energy", "trip_intensity", 0.15, smoothing=0.6), R("drop", "breathing", 0.4)],
    "voronoi": [R("kick", "edge_width", 0.15, "punch")],
    "wireframe_city": [R("kick", "fog_density", 0.15, "punch"), R("drop", "fog_density", 0.4)],
    "witch_sigil": [R("kick", "drip_amount", 0.25, "punch"), R("drop", "sigil_size", 0.2)],
    "logo_runner": [R("kick", "logo_scale", 0.12, "punch"), R("drop", "trail", 0.5)],
    "ct_acid_wave": [R("kick", "wave_amp", 0.2, "punch"), R("snare", "melt_amount", 0.2, "punch"), R("drop", "squelch", 0.3)],
    "ct_acid_y2k": [R("kick", "zoom_punch", 0.3, "punch"), R("snare", "spike_length", 0.15, "punch"), R("energy", "melt", 0.15, smoothing=0.6)],
    "ct_ascii_terminal": [R("snare", "scramble", 0.3, "punch"), R("kick", "glow_amount", 0.25, "punch")],
    "ct_baugasm": [R("kick", "hero_size", 0.08, "punch"), R("drop", "gradient_mix", 0.4)],
    "ct_biomorph": [R("kick", "membrane_glow", 0.15, "punch"), R("energy", "breath_amount", 0.2, smoothing=0.6)],
    "ct_computer_vision": [R("kick", "edge_amount", 0.2, "punch"), R("snare", "scan_amount", 0.2, "punch")],
    "ct_dreamscape": [R("kick", "bob_amount", 0.15, "punch"), R("drop", "star_amount", 0.3), R("hat", "mote_amount", 0.2)],
    "ct_halftone": [R("snare", "dot_gain", 0.2, "punch")],
    "ct_hyper_bloom": [R("kick", "core_intensity", 0.15, "punch"), R("energy", "halation", 0.2, smoothing=0.6)],
    "ct_industrial": [R("kick", "ray_amount", 0.2, "punch"), R("drop", "smoke_density", 0.3)],
    "ct_micro_industrial": [R("snare", "text_density", 0.2, "punch"), R("drop", "frame_amount", 0.4)],
    "ct_neo_swiss": [R("kick", "disc_size", 0.12, "punch"), R("drop", "red_amount", 0.3)],
    "ct_surreal_3d": [R("kick", "float_amount", 0.15, "punch"), R("drop", "fog_density", 0.3)],
    "ct_thermal_heatmap": [R("kick", "temp_gain", 0.12, "punch"), R("snare", "heat_ring", 0.3, "punch")],
    "ct_vaporwave_os": [R("kick", "floor_pulse", 0.3, "punch"), R("snare", "glitch_amount", 0.25, "punch")],
    "ct_y2k_bubble": [R("kick", "squash_amount", 0.25, "punch"), R("hat", "sparkle", 0.3)],
    "codex_acid_wave": [R("kick", "warp", 0.25, "punch"), R("drop", "lime_mix", 0.3)],
    "codex_acid_y2k": [R("kick", "ripple_amount", 0.25, "punch"), R("energy", "chrome_power", 0.1, smoothing=0.6)],
    "codex_ascii_furnace": [R("kick", "ember_glow", 0.3, "punch"), R("snare", "contrast", 0.1, "punch")],
    "codex_baugasm_ribbon": GENERIC,
    "codex_biomorph_cells": GENERIC,
    "codex_cv_contours": [R("kick", "edge_gain", 0.12, "punch"), R("snare", "scan_width", 0.2, "punch")],
    "codex_dreamscape": GENERIC,
    "codex_halftone_bass": [R("kick", "ink_amount", 0.2, "punch")],
    "codex_halftone_cmyk": [R("kick", "registration", 0.25, "punch")],
    "codex_hyper_bloom": GENERIC,
    "codex_industrial_gate": [R("kick", "gate_open", 0.25, "punch"), R("snare", "roughness", 0.2, "punch")],
    "codex_micro_industrial": [R("kick", "accent", 0.3, "punch")],
    "codex_neo_swiss": [R("kick", "red_weight", 0.2, "punch")],
    "codex_surreal_orbit": GENERIC,
    "codex_thermal_bodies": [R("kick", "contrast", 0.12, "punch"), R("energy", "body_size", 0.15, smoothing=0.6)],
    "codex_vapor_broadcast": [R("snare", "tracking", 0.3, "punch")],
    "codex_vapor_plaza": [R("kick", "column_height", 0.15, "punch")],
    "codex_y2k_chrome": GENERIC,
}

SPEEDISH = ("speed", "rate", "rotation", "spin", "scroll", "fly", "flow")


def param_ids(meta):
    out = {}
    for p in meta.get("params") or []:
        if isinstance(p, dict):
            pid = p.get("id") or p.get("name")
            if pid:
                out[pid] = p
    return out


def render(reactions):
    lines = ",\n".join("    " + json.dumps(r, ensure_ascii=False) for r in reactions)
    return '"reactions": [\n' + lines + "\n  ]"


def main():
    check = "--check" in sys.argv
    errors, changed = [], []
    paths = {os.path.splitext(os.path.basename(p))[0]: p for p in
             glob.glob(os.path.join(ROOT, "effects_meta", "**", "*.json"), recursive=True)}
    for eid, reactions in REACTIONS.items():
        path = paths.get(eid)
        if not path:
            errors.append(f"{eid}: no metadata file")
            continue
        text = open(path, encoding="utf-8-sig").read()
        meta = json.loads(text)
        ids = param_ids(meta)
        for r in reactions:
            p = ids.get(r["param"])
            if not p:
                errors.append(f"{eid}: unknown param {r['param']}")
            elif any(w in r["param"] for w in SPEEDISH):
                errors.append(f"{eid}: {r['param']} looks like a speed param")
        if meta.get("reactions") == reactions:
            continue
        changed.append(eid)
        if check:
            continue
        body = text.rstrip()
        if "reactions" in meta:
            meta["reactions"] = reactions
            out = json.dumps(meta, ensure_ascii=False, indent=2) + "\n"
        else:
            assert body.endswith("}")
            out = body[:-1].rstrip() + ",\n  " + render(reactions) + "\n}\n"
        json.loads(out)
        with open(path, "w", encoding="utf-8", newline="") as f:
            f.write(out)
    for e in errors:
        print("ERROR:", e)
    if check:
        if changed:
            print("Effect reactions out of date:", ", ".join(changed))
            return 1
        print("Effect reactions up to date.")
    else:
        print(f"Reactions written for {len(changed)} effects.")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
