# VJLink Web UI And Flagship Effects Refresh Design

**Date:** 2026-06-05

**Goal:** Redesign VJLink as a simple livestream-DJ visual control deck by default, with a deeper Pro workbench for effect editing, faster AudioLink-style response control, dedicated pad-trigger effects, a rebuilt Halo Screen effect, and a Sidewinda-inspired flash/3D-object effect.

**Architecture:** Keep the OBS C plugin, `.effect` shaders, WebSocket vendor requests, and single-file Web UI for the first implementation wave. Reduce user-facing complexity through a new UI information architecture before adding more engine features, so Basic stays usable while Pro remains powerful.

**Tech Stack:** OBS plugin C, KissFFT audio analysis, cJSON state/profile storage, OBS `.effect` shaders, single-file HTML/CSS/JS Web UI, OBS websocket vendor API, PowerShell validators/build scripts.

---

## Product Position

VJLink is not trying to become a full Resolume replacement for large stages. The product target is:

- Livestream DJs who need visuals on OBS screens.
- VRChat-inspired AudioLink behavior: music drives effects automatically, but the DJ can still fire pads.
- Fast setup: type a DJ name, load a logo, choose a mood/effect, tune response, go live.
- Pro depth only when the user asks for it.

External references:

- Resolume validates the performance-instrument model: BPM sync, FFT-driven parameters, effect routings, MIDI/OSC control, and a scalable interface.
- Synesthesia validates the scene/control-panel model: each visual scene has its own aesthetic, controls, audio reaction, MIDI/OSC mapping, and logo/video import.
- LumaDeck validates the livestream-DJ flow: pick a mood, add branding, use pads, let an auto conductor run, and keep projection/output simple.

## Current Project Findings

- Main project folder: `E:\Desktop\OBS VJ ADDON\obs-vjlink`.
- Current Web UI: `web-ui/vjlink-control.html`, around 8,400 lines with CSS, markup, state, WebSocket calls, pad logic, effect registration, MIDI, AI, profiles, and inline inspector code in one file.
- Backend state already exists in `src/state/vjlink_state.c` and WebSocket requests include `GetFullState`, `SetFullState`, `SaveState`, `LoadState`, profiles, pads, band effects, audio controls, quality, macros, and logo loading.
- Audio already exposes smoothed bands, raw bands, chronotensity, onset strength, kick/snare/hat onsets, BPM phase, beat subdivisions, RMS, sensitivity, and fall rate.
- `logo_extrude_3d` and `halo_text_logo_tunnel` already exist, but they should be treated as first-pass effects. The new plan is to improve behavior, UI, defaults, and visual correctness instead of merely adding the files again.
- Dirty working tree exists in effect and renderer files. Implementation must preserve those changes and avoid reverting them.

## Reference Media Findings

### Halo Screen GIF

File: `E:\Desktop\HALO SCREEN.gif`

- 600x240.
- 158 frames.
- Contact sheet generated: `E:\Desktop\OBS VJ ADDON\analysis\halo_screen_contact_sheet.png`.
- Visual grammar: harsh monochrome, moving screen/ring bands, repeated `HALO WHO?` text, central bright logo/silhouette, vertical barcode columns, smoke/noise haze, horizontal tearing, intermittent flashes.
- The rebuilt effect should not look like flat planes spinning. It should feel like several curved screens forming orbiting Saturn-ring bands around a central extruded logo.

### Sidewinda Teaser

File: `F:\Downloads\2TD - SIDEWINDA Teaser_Final.mp4`

- 30 seconds.
- 159,511,992 bytes.
- H.264 video compression reported by Windows shell metadata.
- Sandbox did not provide a video frame decoder, so implementation should use the attached preview plus user-provided video as the visual reference during later OBS/browser verification.
- Target style from the prompt: dark flashy audio-reactive background with optional 3D objects in between, where the background still works when 3D objects are disabled.

## Design Direction

The UI should feel like a dark performance deck, not an engineering dashboard. The aesthetic should be industrial and precise, with strong monochrome foundations and restrained red/cyan/green/orange accents for states and audio bands.

Rules:

- Basic is the default.
- Basic shows only what a livestream DJ needs during a set.
- Pro is for building, mapping, saving, diagnosing, and tuning.
- Keep text labels short. Use icons/tooltips for utility actions where possible.
- Avoid nested card-on-card layouts.
- Avoid UI explanations on the main surface. Move help copy to tooltips or the settings/debug drawer.
- Make pads feel like launch pads, not generic buttons.
- Make audio reactivity controls visible and tactile.

## Mode Model: Basic / Normal / Pro

The approved UI model has three modes:

- **Basic:** default livestream-DJ deck. Curated effects, short quick controls, AudioLink response, pads, profile/save, no technical parameter wall.
- **Normal:** the familiar current control surface. Full everyday effect browsing and normal controls remain available without opening the deep workbench.
- **Pro:** full workbench. Effect groups, advanced parameters, grouped inspector, per-parameter AudioLink modulation, pad internals, debug, performance and saving tools.

Mode behavior:

- Basic uses a curated effect catalog: Live Deck, Triggers, Brand.
- Normal uses the standard effect categories.
- Pro adds workflow groups such as Main Visual, Content FX, Logo FX, and Band Trigger FX.
- Effect metadata must drive which controls appear in Basic, Normal, and Pro. `controls` is preferred over legacy `params`, with `params` only as fallback.

## Basic Mode: Club Deck

Basic mode is the first screen and should fit a laptop stream setup.

Layout:

- Top bar: connection status, active profile, BPM, beat pulse, Basic/Pro switch, save indicator, settings.
- Left vertical AudioLink rail: Bass, Low-Mid, High-Mid, Treble, Kick, Snare, Onset. Each has a compact live meter and threshold marker.
- Center area: active visual/effect deck with category tabs, favorite effects, and active effect quick controls.
- Bottom area: performance pads, bank switch, pad mode toggle, and quick blackout/tap BPM.
- Right inspector: collapsible in Basic; shows only the active effect's 4-8 Basic controls and Audio Response controls.

Basic controls always include:

- Effect on/off.
- Intensity.
- Speed.
- Audio React.
- Response: Punchy to Smooth.
- Trigger threshold.
- Beat bounce.
- One effect-specific hero control.

Basic hides:

- Raw shader errors.
- Full modulation matrix.
- Full chain editor.
- OSC/MIDI deep mapping.
- AI learning details.
- Per-parameter hidden shader controls.

## Pro Mode: VJ Workbench

Pro mode exposes the full toolset but stays organized by workflow.

Layout:

- Left column: sources, AudioLink meters, band trigger slots, input/logo slots.
- Center column: effect chain, program/preview state, pads, macros.
- Right column: inspector tabs.
- Bottom strip: quantize, transport/tap, MIDI/OSC status, diagnostics, performance quality.

Inspector tabs:

- Effect: direct effect parameters.
- AudioLink: modulation source, amount, threshold, response, attack/release.
- Transform: position, scale, rotation, depth, camera.
- Color: palette, contrast, material, invert, glow.
- Glitch: tear, scanlines, barcode, smear, frame drop.
- Pads: assigned pad action, chain snapshot, velocity behavior, quantize.
- Saving: profile/show/bundle.
- Debug: paths, shader errors, loaded DLL/data/Web UI, state file, build target.

## Audio Response Upgrade

The current audio path already has raw and smoothed bands, but the UI and backend should expose a clear response model.

Add an AudioLink response profile:

- `Raw`: use raw band values and onsets for sharp kick/snare reactions.
- `Punchy`: fast attack, medium release, suited for hardtechno.
- `Balanced`: current default style.
- `Smooth`: slower visual falloff.
- `Manual`: separate attack, release, raw mix, onset boost, threshold, and sensitivity.

Core controls:

- Master gain.
- Per-band sensitivity.
- Raw/smoothed mix.
- Attack.
- Release.
- Kick onset threshold.
- Snare onset threshold.
- Hold frames.
- Peak decay.
- Strobe safety clamp.

Backend changes:

- Replace hard-coded `ATTACK_RATE` and onset thresholds with context fields that are set by WebSocket.
- Add `SetAudioResponse` and include response values in `GetState`/`GetFullState`.
- Preserve `audio_fall_rate` for compatibility, but treat it as release in the new UI.
- Add preset defaults: Hardtechno Punch, Clean Stream, Soft Ambient, Strobe Safe.

## Pad Effects

Pads should trigger a smaller curated set of effects that are designed for instant hits.

Pad-only effect families:

- Kick flash.
- Snare flash.
- Hardtechno strobe hit.
- Beat cut.
- Glitch punch.
- Logo pop.
- Text burst.
- Freeze/echo hit.
- Camera shake.
- Halo ring burst.

Pad behavior:

- Momentary trigger.
- Toggle.
- One-shot with decay.
- Quantized trigger on next beat/bar.
- Velocity amount.
- Chain snapshot trigger.

Basic exposes pad assignment as: hold/edit pad, choose effect family, choose color, save.
Pro exposes pad internals: target effect, parameters, chain, quantize, velocity mapping, MIDI binding.

## Halo Screen Effect V2

Effect ID remains `halo_text_logo_tunnel`.

Visual target:

- Three default screen rings, like curved Saturn-ring screens around the logo.
- Default text: `BOSO`.
- Each ring can have its own text.
- Rings orbit, bob up/down, swing, and depth-sort.
- Center logo rotates as a 3D object, not a flat 2D plane.
- Monochrome high contrast by default.
- Glitch, scanlines, barcode columns, smoke/haze, and frame tear are controllable.

Basic controls:

- Logo slot.
- Name/text.
- Ring count.
- Ring speed.
- Screen orbit.
- Beat bounce.
- Glitch.
- Contrast/invert.

Pro controls:

- Per-ring text.
- Per-ring speed, radius, arc, depth, height, y-motion, swing.
- Screen segment count.
- Screen perspective.
- Logo size, depth, spin X/Y/Z, material, bevel.
- Audio targets for ring pulse, logo pulse, y-motion, glitch, barcode, strobe hits.
- Smoke, scanline, black crush, white clip, vignette.

Implementation note:

- The center logo should reuse the logo extrusion model. If true mesh generation is not possible in the first wave, shader-based pseudo-extrusion is acceptable, but the UI must label it as realtime logo extrusion and not require the user to manually create a 3D file.
- A later Pro export pipeline can convert a PNG alpha mask into an offline mesh or signed distance field cache, stored under plugin data, but this is not required for the first usable release.

## Logo Extrusion System

Goal: A user adds a 2D PNG logo and VJLink renders it as a 3D-looking object.

First wave:

- Shader-based extrusion from alpha/luma mask.
- Multiple logo slots.
- Alpha threshold, depth, bevel, material, glow, shadow, rotation, beat bounce.
- Clear fallback when no logo is loaded.

Second wave:

- Optional preprocessing workflow: "Generate 3D logo cache".
- Save cache in plugin data.
- Mesh or SDF artifact is tied to logo path/hash.
- UI explains status: missing, generated, outdated, regenerate.

## Sidewinda-Inspired Flash Object Effect

New effect family name: `sidewinda_flash_objects`.

Visual target:

- Background is the main hero: audio-reactive white/gray flashes, torn bands, rhythmic high-contrast pulses, smoky texture.
- Optional 3D objects appear between flashes.
- The effect still looks good with 3D objects disabled.

Basic controls:

- Flash intensity.
- Audio react.
- Flash rate.
- Object mode: Off, Logo, Shape, Mesh.
- Object count.
- Glitch.
- Contrast.
- Strobe safety.

Pro controls:

- Object type: extruded logo, cube stack, torus, sphere field, imported mesh placeholder.
- Object depth, rotation speed, scale, spread, opacity.
- Background tear, scanlines, noise, bloom, black crush, white clip.
- Audio target selection: kick, snare, onset, bass, treble, RMS.
- Per-band flash mapping.

## State And Saving

The backend state path should remain canonical.

Required saving behavior:

- Web UI starts from `GetFullState`.
- LocalStorage is fallback/import-only.
- Basic mode changes autosave through backend.
- Pro can save profile, show, and bundle.
- Pads, logo slots, audio response profile, effect parameters, and UI mode all persist.

## Verification Strategy

Every implementation wave should run:

```powershell
powershell -ExecutionPolicy Bypass -File tools\validate_effect_meta_v2.ps1
powershell -ExecutionPolicy Bypass -File tools\validate_upgrade_contract.ps1
powershell -ExecutionPolicy Bypass -File tools\build_and_deploy_obs.ps1 -ObsDir 'F:\obs-studio' -AlsoDeploySdk
```

Additional checks:

- JSON parse all `effects_meta/**/*.json`.
- Extract inline JS from `web-ui/vjlink-control.html` and run `node --check`.
- Open Web UI at `http://localhost:8088` inside OBS.
- Verify Basic at laptop and mobile widths.
- Verify Pro at 1440x1000 or wider.
- Verify Halo against `analysis\halo_screen_contact_sheet.png`.
- Verify Sidewinda effect against the attached video/preview once OBS playback is available.
- Verify audio response using hardtechno/kick-heavy test audio.

## Scope Split

This is too large for one implementation pass. Use workstreams:

1. UI information architecture and visual refresh.
2. Audio response backend and UI controls.
3. Pad-only effect model.
4. Halo Screen V2.
5. Logo extrusion system.
6. Sidewinda flash/object effect.
7. State/profile cleanup and QA.
