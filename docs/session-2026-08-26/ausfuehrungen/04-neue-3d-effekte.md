# Neue 3D-Rave-Effekte

Drei neue Generator-Effekte in `effects/3d/` + Metadata in `effects_meta/`,
im Web UI unter Kategorie „3D" registriert (inkl. Anzeige-Namen, Pro-Gruppe,
Parameter-Definitionen und NEW-Effekt-Markierung).

Gemeinsame Basis aller drei: Techno-Palette-Funktion (palette_id 0–5,
identische Farbwelt wie die bestehenden Effekte), saturate-Disziplin,
Aspect-Guards (`max(resolution.y, 1.0)`), O(1)-pro-Pixel (keine teuren
Loops), Audio-Anbindung über bands/kick_onset/beat_phase/macro_*.

---

## particle_screen_3d – „Particle Screen"

Der Shelter/VRChat-Rave-Signature-Look: Das Input-Bild (Kamera, Media, Logo)
wird in ein Raster leuchtender Punkte zerlegt.

- Pro Pixel: Gitterzelle berechnen, Quelle am Zellzentrum samplen
  (O(1), kein Zellen-Loop!), Luminanz → Punktgröße/-helligkeit, weicher
  runder Dot-Mask.
- Bass (size_pulse) wächst die Punkte, Beat-Envelope + macro_energy pumpen.
- Kick-Scatter: zufällige dunkle Zellen blitzen als Funken auf.
- color_mode: 0=Input-Farbe, 1=Palette-Duotone nach Luminanz, 2=Palette-Scan
  über Spalten.
- has_input_source-Fallback: prozedurale Plasma-Welle speist die Matrix,
  damit der Effekt nie schwarz steht.
- Params: cell_size (16–240), dot_softness, size_pulse, brightness_boost,
  kick_scatter, color_mode, gap_darkness, mix_amount, audio_drive.

## hex_cell_reactor_3d – „Hex Cell Reactor"

Time-Warp-„The Cells"-Honeycomb: Festival-Decke aus Hexagon-Zellen.

- Axiale Hex-Koordinaten; pro Zelle Hash-ID + „Dark Cells"-Sparsity.
- Radiale Pulswellen vom Zentrum (sin³-Crest), Wellendichte/Tempo per Param,
  Bass staucht die Wellenabstände.
- Kanten-Glow auf den Fugen (seam mask), Zentren-Bloom-Haze.
- Perspektivischer Atem-Zoom (depth_zoom) zieht auf dem Beat rein.
- Hat-Flicker: einzelne Zellen zucken auf Treble-Onsets.
- Params: cell_scale, pulse_speed, wave_density, edge_glow, depth_zoom,
  cell_sparsity, intensity, audio_drive.

## laser_fan_rig_3d – „Laser Fan Rig"

Club-Laser-Anlage: Fächer scharfer Strahlen von einem Punkt über der Bühne.

- Analytische Strahl-Mathematik (Abstand Punkt↔Strahl), KEIN Raymarch →
  billig bei jeder Auflösung. Max. 16 Strahlen.
- Sweep mit Phasen-Offset pro Strahl; **Snap on Beat**: bei kick_onset
  springen die Strahlen auf neue Zielwinkel (hash-pro-Beat-Gruppe).
- Scanner-Dropouts: hash-basierte Ausfälle (flicker_amount).
- Fog-Glow um jeden Strahl (breiter Gauß) + Haze an der Rig-Position,
  Hot-Core-Weißaufhellung wo Strahlen überlappen.
- Rig-Position frei (origin_x/y), Strahlfarben aus Palette (Goldener-Winkel-
  Versatz).
- Params: beam_count, scan_speed, fan_width, beam_sharpness, fog_glow,
  flicker_amount, snap_on_beat, origin_x, origin_y, intensity, audio_drive.

## Registrierung Web UI

`registerNewEffects()` erweitert um:
- effectCategories['3d'] += die drei IDs
- effectNames: Particle Screen / Hex Cell Reactor / Laser Fan Rig
- NEW_EFFECTS-Markierung
- effectProGroups.pro_main += alle drei
- effectParams.<id>: vollständige Slider-/Options-Definitionen passend zur
  Metadata
