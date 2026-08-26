# Visuelle Upgrades – 5 schwache Effekte

Audit-P0-Liste abgearbeitet. Bestehende Param-Namen blieben überall erhalten
(gespeicherte Profile bleiben kompatibel), nur Ergänzungen.

---

## glitch_basic (effects/glitch/glitch_basic.effect)

Neu:
- **Per-Block RGB-Kanal-Swaps**: aktive Makroblöcke werfen R/B-Kanäle in
  zufällige Richtungen weit auseinander (hash-pro-Block, frame-quantisiert)
- **Line-Sync-Roll**: bei kick_onset > 0.25 rollt ein zufälliger Streifen
  vertikal (Klassiker analoger Sync-Fehler)
- **Scanline-Dropouts**: hash-selektierte Bildzeilen fallen auf fast-schwarz
- **Bass steuert Blockgröße**: Grid atmet zwischen 12×7 und 22×13
- **Mix-Regler** (`mix_amount`, Default 1.0): Dry/Wet; Tears/Blocks schlagen
  auch bei niedrigem Mix noch durch (punch-Term)
- Hash-Eingänge auf `frac(uv) * min(resolution, 2048)` begrenzt → keine
  Hash-Präzisions-Streifen mehr bei 4K

Metadata: `mix_amount` ergänzt.

## pixel_sort (effects/glitch/pixel_sort.effect)

- **Treble öffnet Sortierflächen**: Threshold sinkt mit bands.w (Hats hacken
  das Bild in mehr sortierte Regionen)
- **Transient-Gate**: `sort_intensity` wird über smoothstep(0.10→0.40) auf
  Transient+Beat moduliert – volle Wucht auf Kicks/Snares, ruhiges Basis-
  Schimmern dazwischen
- **Region-Re-Roll**: Regions-Hash reseeds jetzt transient-abhängig schnell
  (bis 7×/s) statt einmal pro Session → kein statisches Zu-Verlaufen mehr

## mono_outline (effects/glitch/mono_outline.effect)

- **Anti-Flicker**: Mindest-Ramp-Breite (`max(thick*60, auflösungsabhängig)`)
  verhindert Single-Pixel-Glitzern an der Threshold-Kante
- **Beat-Dicke**: beat-Envelope addiert auf thick_mul (Linien atmen im Takt)
- Division-Guard: `1.0 / max(resolution, 1.0)`
- Mojibake-Kommentar repariert

## bloom_pro (effects/postprocess/bloom_pro.effect)

- **Quality-Schalter** (neues Uniform + Metadata-Param, Default „Full"):
  - Fast = Center + 2 breite Ringe = **17 Taps** (~65 % weniger Samples)
  - Full = bisherige 49 Taps
  Fast deckt fast dieselbe Fläche ab (Ringe ×1.8 gespreizt), Gewichte renor-
  miert → kaum sichtbarer Unterschied auf Club-Distanz.
- Division-Guard bei Pixelgröße.

## holographic_foil (effects/postprocess/holographic_foil.effect)

- **Mono Bias** (neu, Default 0.35): entsättigt die Interferenzfarben Richtung
  Stahl-Schimmer – 0 = voller Regenbogen, 1 = near-monochrome. Wirkt auf
  foil/micro_foil/sparkle/beams UND drosselt den Sättigungsboost.
- **Kontur-Reaktion** (Filter-Modus): Luminanz-Gradient des Inputs (4 Extra-
  Samples) biegt den LUT-Winkel lokal → die Folie reagiert sichtbar auf
  Bildkanten und Bewegung, nicht nur auf Screen-Position.
- Metadata: `mono_bias` ergänzt.
