# VJLink Web UI Effects Refresh Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Modernize the VJLink Web UI for livestream-DJ use, add clearer Basic/Pro workflows, expose faster AudioLink response tuning, curate pad-trigger effects, rebuild the Halo Screen effect, and add a Sidewinda-style flash/3D-object effect.

**Architecture:** Work in waves. First stabilize UI/state/audio controls, then improve existing flagship shaders, then add the new flash/object effect, then perform OBS/browser verification. Keep the first implementation wave within the current single-file Web UI and OBS plugin architecture.

**Tech Stack:** OBS C plugin, KissFFT, cJSON, OBS `.effect` shaders, single-file HTML/CSS/JS Web UI, OBS websocket vendor API, PowerShell validation/build scripts.

---

## Files

Modify:

- `web-ui/vjlink-control.html`: Basic/Pro redesign, AudioLink controls, pad workflow, effect inspectors, settings/debug cleanup.
- `src/audio/audio_engine.c`: audio response parameters, raw/smoothed mix behavior, onset thresholds.
- `src/audio/audio_engine.h`: public audio response API if needed.
- `src/vjlink_context.h`: response-profile fields, onset threshold fields, raw mix, attack/release, peak decay.
- `src/vjlink_context.c`: default values.
- `src/controls/websocket_handler.c`: `SetAudioResponse`, state exposure, pad/effect control support.
- `src/state/vjlink_state.h`: persisted audio response, pad state, logo/effect state if missing.
- `src/state/vjlink_state.c`: parse/export/save new state fields.
- `src/rendering/band_effects.c`: pad/band response consistency.
- `src/rendering/effect_system.c`: ensure new uniforms are set and metadata controls are exposed correctly.
- `src/rendering/compositor.c`: verify true-3D/mesh pass support for logo and halo.
- `effects/geometric/halo_text_logo_tunnel.effect`: rebuild Halo Screen V2 visual behavior.
- `effects_meta/halo_text_logo_tunnel.json`: Basic/Pro controls and defaults.
- `effects/3d/logo_extrude_3d.effect`: improve pseudo-3D logo extrusion and fallback.
- `effects_meta/logo_extrude_3d.json`: controls/defaults.
- `effects/glitch/brutalist_scan_glitch.effect`: reuse for Halo/Sidewinda if suitable.
- `effects_meta/brutalist_scan_glitch.json`: controls/defaults.
- `tools/validate_upgrade_contract.ps1`: add new required checks.

Create:

- `effects/flash/sidewinda_flash_objects.effect`
- `effects_meta/flash/sidewinda_flash_objects.json`
- `docs/effect_audit_matrix_2026_06_refresh.md`
- `analysis/sidewinda_flash_objects_checklist.md`

Test/verify:

- `tools/validate_effect_meta_v2.ps1`
- `tools/validate_upgrade_contract.ps1`
- `tools/build_and_deploy_obs.ps1`
- inline JS `node --check`
- OBS Web UI at `http://localhost:8088`

---

### Task 1: Baseline Audit

**Files:**

- Create: `docs/effect_audit_matrix_2026_06_refresh.md`
- Create: `analysis/sidewinda_flash_objects_checklist.md`

- [ ] **Step 1: Record dirty worktree**

Run:

```powershell
git status --short
```

Expected: list existing modified files. Do not revert them.

- [ ] **Step 2: Run metadata validation**

Run:

```powershell
powershell -ExecutionPolicy Bypass -File tools\validate_effect_meta_v2.ps1
```

Expected: validation passes or produces a concrete file list to fix.

- [ ] **Step 3: Run Web UI JS syntax check**

Run:

```powershell
$ErrorActionPreference='Stop'
$html = Get-Content -Raw -LiteralPath 'web-ui\vjlink-control.html'
$matches = [regex]::Matches($html, '<script[^>]*>([\s\S]*?)</script>')
$js = ($matches | ForEach-Object { $_.Groups[1].Value }) -join "`n"
$tmp = Join-Path $env:TEMP 'vjlink-control-inline-check.js'
Set-Content -LiteralPath $tmp -Value $js -Encoding UTF8
node --check $tmp
```

Expected: no syntax errors.

- [ ] **Step 4: Write audit matrix skeleton**

Create `docs/effect_audit_matrix_2026_06_refresh.md` with columns:

```markdown
# VJLink 2026-06 Effect Refresh Audit

| Effect | Category | Basic Controls | Pro Groups | Pad-Ready | Audio Response | Visual Status | Notes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| halo_text_logo_tunnel | geometric | logo, text, ring count, speed, orbit, beat, glitch, contrast | Main, Transform, AudioLink, Glitch, Color, Texture/Input | yes | kick/onset/bass/raw mix | needs V2 polish | Must match Halo contact sheet. |
| logo_extrude_3d | 3d | logo, size, depth, rotation, beat, material | Transform, Material, AudioLink, Texture/Input | yes | beat/kick/bass | needs stronger object feel | Must not look flat. |
| sidewinda_flash_objects | flash | flash, audio, rate, object mode, count, glitch, contrast, safety | Background, Object, AudioLink, Strobe Safety | yes | kick/snare/onset/raw mix | new | Background must work without objects. |
```

- [ ] **Step 5: Write Sidewinda checklist**

Create `analysis/sidewinda_flash_objects_checklist.md`:

```markdown
# Sidewinda Flash Objects Visual Checklist

- Background reacts to kick/onset with sharp flash peaks.
- Flash decay is tunable from hardtechno punch to smoother pulse.
- Objects can be disabled without making the scene empty.
- Object modes include logo, primitive, and mesh placeholder.
- Strobe safety clamps brightness and flash rate.
- Works as a generator without input source.
- Works as an overlay/postprocess when input is present.
```

---

### Task 2: Audio Response Backend

**Files:**

- Modify: `src/vjlink_context.h`
- Modify: `src/vjlink_context.c`
- Modify: `src/audio/audio_engine.c`
- Modify: `src/controls/websocket_handler.c`
- Modify: `src/state/vjlink_state.c`
- Modify: `src/state/vjlink_state.h`

- [ ] **Step 1: Add response fields**

Add context fields:

```c
float audio_attack_rate;
float audio_release_rate;
float audio_raw_mix;
float kick_onset_threshold;
float snare_onset_threshold;
float hat_onset_threshold;
float onset_boost;
float peak_decay_rate;
char  audio_response_profile[32];
```

- [ ] **Step 2: Set defaults**

Set:

```c
audio_attack_rate = 0.65f;
audio_release_rate = 0.08f;
audio_raw_mix = 0.25f;
kick_onset_threshold = 0.05f;
snare_onset_threshold = 0.04f;
hat_onset_threshold = 0.04f;
onset_boost = 1.0f;
peak_decay_rate = 0.995f;
audio_response_profile = "balanced";
```

- [ ] **Step 3: Replace hard-coded response values**

In `src/audio/audio_engine.c`, replace fixed smoothing and onset thresholds with context values:

```c
float attack = ctx->audio_attack_rate;
float release = ctx->audio_release_rate;
float rate = (raw[i] > engine->bands_smoothed[i]) ? attack : release;
```

Use `ctx->peak_decay_rate` instead of `PEAK_DECAY`.

- [ ] **Step 4: Add raw/smoothed output mix for effects**

Keep `ctx->bands_raw` unchanged. Set `ctx->bands[i]` from a mixed value:

```c
float mix = ctx->audio_raw_mix;
ctx->bands[i] = engine->bands_smoothed[i] * (1.0f - mix) + engine->bands_raw[i] * mix;
```

- [ ] **Step 5: Add `SetAudioResponse`**

Register a WebSocket request that accepts:

```json
{
  "profile": "punchy",
  "attack": 0.85,
  "release": 0.06,
  "raw_mix": 0.65,
  "kick_threshold": 0.035,
  "snare_threshold": 0.04,
  "hat_threshold": 0.045,
  "onset_boost": 1.25,
  "peak_decay": 0.985
}
```

Return all applied values.

- [ ] **Step 6: Persist response fields**

Add audio response fields to `vjlink_state` JSON export and parse.

- [ ] **Step 7: Verify**

Run metadata validation and JS syntax check after UI task wiring.

---

### Task 3: Web UI Information Architecture

**Files:**

- Modify: `web-ui/vjlink-control.html`

- [ ] **Step 1: Create UI shells**

Replace the main layout with three stable regions:

```html
<header class="vj-topbar"></header>
<main class="vj-shell">
  <aside class="vj-audiolink-rail"></aside>
  <section class="vj-live-deck"></section>
  <aside class="vj-inspector"></aside>
</main>
<footer class="vj-pad-strip"></footer>
```

- [ ] **Step 2: Move Basic content**

Basic shows:

- connection/status
- BPM/beat
- AudioLink rail
- effect browser
- active quick controls
- pads
- save/profile
- settings

- [ ] **Step 3: Move Pro content**

Pro shows:

- sources
- band trigger slots
- effect chain
- inspector tabs
- pad editor
- macros
- MIDI/OSC
- diagnostics

- [ ] **Step 4: Remove main-surface help paragraphs**

Move instructional copy to `title` tooltips, settings notes, or debug drawer.

- [ ] **Step 5: CSS pass**

Use a dark industrial palette with stable dimensions:

```css
:root {
  --bg: #060607;
  --panel: #101114;
  --panel-2: #17191d;
  --line: #2a2e35;
  --text: #edf0f2;
  --muted: #8a929b;
  --red: #ff3030;
  --cyan: #00d9ff;
  --green: #10b981;
  --amber: #f59e0b;
  --radius: 6px;
}
```

- [ ] **Step 6: Mobile/stream laptop checks**

Verify at:

```text
1440x1000
1280x720
390x844
```

Expected: no overlapping text, no clipped buttons, pads remain stable.

---

### Task 4: Basic AudioLink Controls

**Files:**

- Modify: `web-ui/vjlink-control.html`
- Modify: `src/controls/websocket_handler.c`

- [ ] **Step 1: Add response profile control**

Basic inspector control:

```text
Response: Raw | Punchy | Balanced | Smooth | Manual
```

- [ ] **Step 2: Add punch/smooth slider**

For Basic, expose one slider:

```text
Punch <----> Smooth
```

Map it to attack/release/raw mix:

```js
const punch = value / 100;
const payload = {
  profile: 'manual',
  attack: 0.35 + punch * 0.6,
  release: 0.18 - punch * 0.14,
  raw_mix: 0.1 + punch * 0.75,
  peak_decay: 0.998 - punch * 0.018
};
await sendRequest('SetAudioResponse', payload);
```

- [ ] **Step 3: Add Hardtechno preset button**

Button sends:

```js
await sendRequest('SetAudioResponse', {
  profile: 'hardtechno_punch',
  attack: 0.95,
  release: 0.04,
  raw_mix: 0.8,
  kick_threshold: 0.03,
  snare_threshold: 0.04,
  hat_threshold: 0.04,
  onset_boost: 1.35,
  peak_decay: 0.982
});
```

- [ ] **Step 4: Show raw vs smoothed meters**

AudioLink rail shows:

- filled band = current mixed value
- thin marker = raw peak
- threshold line = trigger threshold

---

### Task 5: Pad-Only Effect Workflow

**Files:**

- Modify: `web-ui/vjlink-control.html`
- Modify: `src/controls/websocket_handler.c`
- Modify: `src/state/vjlink_state.c`

- [ ] **Step 1: Define pad effect library**

Add curated list:

```js
const PAD_EFFECT_LIBRARY = [
  'flash_kick',
  'flash_snare',
  'hardtechno_strobe',
  'beat_cuts',
  'flash_shake',
  'strobe_grid',
  'logo_extrude_3d',
  'halo_text_logo_tunnel',
  'brutalist_scan_glitch',
  'sidewinda_flash_objects'
];
```

- [ ] **Step 2: Add pad action types**

Pad actions:

```js
['momentary', 'toggle', 'oneshot', 'chain_snapshot']
```

- [ ] **Step 3: Basic pad edit modal**

Basic edit fields:

- label
- color
- action
- effect family
- intensity
- quantize

- [ ] **Step 4: Pro pad editor**

Pro edit fields:

- exact effect ID
- chain snapshot
- params
- logo slots
- MIDI target
- velocity mapping

- [ ] **Step 5: Persist pad banks through backend**

Stop relying on localStorage as primary storage. Store pad banks in `GetFullState`/`SetFullState`.

---

### Task 6: Halo Screen V2

**Files:**

- Modify: `effects/geometric/halo_text_logo_tunnel.effect`
- Modify: `effects_meta/halo_text_logo_tunnel.json`
- Modify: `web-ui/vjlink-control.html`

- [ ] **Step 1: Update defaults**

Set:

```json
{
  "main_text": 6,
  "ring_text_1": 6,
  "ring_text_2": 6,
  "ring_text_3": 6,
  "screen_count": 3,
  "screen_segments": 11,
  "screen_arc": 128,
  "screen_y_motion": 0.42,
  "glitch_enable": 1,
  "mono_contrast": 2.2
}
```

`6` remains `BOSO` in the current option list.

- [ ] **Step 2: Make three orbiting screen rings the primary render**

Ensure the screen-panel/ring code dominates over old flat text tunnel behavior. Default output should visibly show three curved screen bands.

- [ ] **Step 3: Strengthen center 3D logo**

Use depth shading, bevel/rim lighting, and z rotation so the center logo reads as a thick object.

- [ ] **Step 4: Add Basic Halo quick panel**

When active effect is `halo_text_logo_tunnel`, show:

- logo slot
- name/text
- ring count
- ring speed
- orbit
- beat bounce
- glitch
- contrast

- [ ] **Step 5: Add Pro Halo panel**

Show grouped controls:

- Rings
- Screens
- Logo
- AudioLink
- Glitch
- Monochrome

- [ ] **Step 6: Visual verification**

Compare against:

```text
E:\Desktop\OBS VJ ADDON\analysis\halo_screen_contact_sheet.png
```

Expected:

- frame-like states with three ring/screen bands
- central object visible
- text readable but broken/glitched
- vertical scan columns and haze visible
- no flat-only spinning planes

---

### Task 7: Logo Extrusion Upgrade

**Files:**

- Modify: `effects/3d/logo_extrude_3d.effect`
- Modify: `effects_meta/logo_extrude_3d.json`
- Modify: `web-ui/vjlink-control.html`

- [ ] **Step 1: Add logo status UI**

Show:

```text
Logo Slot 1: Loaded / Missing / Fallback
```

- [ ] **Step 2: Improve pseudo-depth**

Increase side-wall sampling quality for medium/high quality modes and keep low mode safe.

- [ ] **Step 3: Add material defaults**

Materials:

- White Plastic
- Chrome
- Matte
- Neon Edge

- [ ] **Step 4: Add later-cache UI as disabled Pro affordance**

Add a disabled Pro row:

```text
Generate 3D Logo Cache: Coming in mesh-cache wave
```

Do not implement offline mesh generation in this wave.

---

### Task 8: Sidewinda Flash Objects Effect

**Files:**

- Create: `effects/flash/sidewinda_flash_objects.effect`
- Create: `effects_meta/flash/sidewinda_flash_objects.json`
- Modify: `web-ui/vjlink-control.html`

- [ ] **Step 1: Metadata**

Create metadata:

```json
{
  "schema_version": 2,
  "effect_id": "sidewinda_flash_objects",
  "name": "Sidewinda Flash Objects",
  "category": "flash",
  "role": "generator",
  "performance_group": "pad_flash",
  "quality_cost": "medium",
  "requires_input": false,
  "description": "Hard monochrome audio-reactive flash background with optional 3D objects.",
  "controls": [
    { "param": "flash_intensity", "label": "Flash", "type": "float", "default": 0.75, "min": 0, "max": 1, "step": 0.01, "group": "Main", "basic": true, "advanced": false, "audio_target": "kick", "save": true },
    { "param": "audio_react", "label": "Audio React", "type": "float", "default": 1.0, "min": 0, "max": 2, "step": 0.05, "group": "AudioLink", "basic": true, "advanced": false, "audio_target": "onset", "save": true },
    { "param": "object_mode", "label": "Object Mode", "type": "select", "default": 0, "min": 0, "max": 3, "step": 1, "group": "Object", "basic": true, "advanced": false, "audio_target": null, "save": true, "options": ["Off", "Logo", "Primitive", "Mesh"] },
    { "param": "object_count", "label": "Objects", "type": "float", "default": 3, "min": 0, "max": 12, "step": 1, "group": "Object", "basic": true, "advanced": false, "audio_target": null, "save": true },
    { "param": "glitch", "label": "Glitch", "type": "float", "default": 0.45, "min": 0, "max": 1, "step": 0.01, "group": "Glitch", "basic": true, "advanced": false, "audio_target": "onset", "save": true },
    { "param": "contrast", "label": "Contrast", "type": "float", "default": 1.8, "min": 0.2, "max": 4, "step": 0.05, "group": "Color", "basic": true, "advanced": false, "audio_target": null, "save": true }
  ],
  "audio_link": {
    "enabled": true,
    "inputs": ["bands", "bands_raw", "kick_onset", "snare_onset", "onset_strength", "rms"],
    "targets": ["flash_intensity", "audio_react", "glitch", "object_count"]
  }
}
```

- [ ] **Step 2: Shader behavior**

Shader should render:

- reactive monochrome flash field
- torn horizontal bands
- smoky noise
- optional object silhouettes
- kick/snare/onset response
- strobe-safety-compatible intensity

- [ ] **Step 3: Add to effect library**

Add to `effectNames`, flash category, Pro trigger group, and pad effect library.

- [ ] **Step 4: Verify object-off mode**

Set `object_mode = 0`.

Expected: background still looks intentional and audio-reactive.

---

### Task 9: State/Profile Cleanup

**Files:**

- Modify: `src/state/vjlink_state.c`
- Modify: `src/state/vjlink_state.h`
- Modify: `web-ui/vjlink-control.html`

- [ ] **Step 1: Persist UI mode**

Basic/Pro mode saves through backend state.

- [ ] **Step 2: Persist audio response**

All response profile values save/load.

- [ ] **Step 3: Persist pads**

All banks save/load through backend.

- [ ] **Step 4: Preserve localStorage import**

Keep legacy import button only. Do not bootstrap from old localStorage by default.

---

### Task 10: Verification And Deployment

**Files:**

- Modify only files that fail checks.

- [ ] **Step 1: Validate metadata**

Run:

```powershell
powershell -ExecutionPolicy Bypass -File tools\validate_effect_meta_v2.ps1
```

Expected: pass.

- [ ] **Step 2: Validate upgrade contract**

Run:

```powershell
powershell -ExecutionPolicy Bypass -File tools\validate_upgrade_contract.ps1
```

Expected: pass.

- [ ] **Step 3: Validate JS**

Run the inline JS syntax check from Task 1.

Expected: no syntax errors.

- [ ] **Step 4: Build and deploy**

Run:

```powershell
powershell -ExecutionPolicy Bypass -File tools\build_and_deploy_obs.ps1 -ObsDir 'F:\obs-studio' -AlsoDeploySdk
```

Expected: DLL and data deploy to `F:\obs-studio` and `E:\Desktop\OBS VJ ADDON\obs-sdk`.

- [ ] **Step 5: OBS verification**

In OBS:

- Add/verify VJLink Audio Analyzer.
- Add/verify VJLink Compositor.
- Open `http://localhost:8088`.
- Test Basic mode.
- Test Pro mode.
- Load a logo PNG.
- Select Halo Screen.
- Select Logo Extrude.
- Select Sidewinda Flash Objects.
- Trigger pads.
- Switch response to Hardtechno Punch and verify kick behavior.

- [ ] **Step 6: Visual signoff**

Pass conditions:

- Basic is usable without reading help text.
- Pro exposes deep controls without cluttering Basic.
- Hardtechno kick response is sharp when Punch/Raw is selected.
- Smooth mode still exists for softer visuals.
- Pads trigger only curated pad-ready actions by default.
- Halo Screen shows three curved screen rings plus central 3D-feeling logo.
- Sidewinda background works with objects disabled.
- No overlapping UI text at target viewports.

---

## Subagent Split

Recommended parallel work after approval:

- Worker A: UI shell and Basic/Pro layout.
- Worker B: Audio response backend and WebSocket state.
- Worker C: Pads and state/profile persistence.
- Worker D: Halo Screen V2 and logo extrusion polish.
- Worker E: Sidewinda Flash Objects and pad-ready effect registration.
- Worker F: validation, build/deploy, OBS/browser QA.

## Current Risks

- The Web UI is a very large single HTML file; focused edits are safer than a framework rewrite in the first wave.
- True mesh extrusion from PNG is a bigger feature than shader pseudo-extrusion. First wave should make realtime extrusion look good; mesh-cache generation can follow later.
- Browser verification in this sandbox hit a startup/protocol limitation. Final implementation must still be visually verified through OBS at `http://localhost:8088`.
- The worktree already has modified files. Implementation must preserve and build on them.
