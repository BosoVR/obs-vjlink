# VJLink Session 2026-10-03 – Bug-Suche (Geschwindigkeit, Logik, Einstellbarkeit)

Komplett-Review von Audio-Analyse, BPM, Compositor, Effekt-Filter, Presets,
WebSocket-API, State, HTTP/OSC und Web UI. Alle Fixes wurden per
`gcc -fsyntax-only` gegen die libobs-Header von OBS 32.1.2 geprüft (die
Version aus `.github/workflows/build.yml`). Die BPM-Erkennung wurde zusätzlich
mit einem synthetischen Test-Harness (Kick + Offbeat-Hat, 1024-Frame-Pakete
wie bei OBS) gemessen.

## Behobene Fehler

### Audio / BPM (Geschwindigkeit + Logik)

| # | Problem | Auswirkung | Fix |
|---|---------|------------|-----|
| 1 | FFT lief nur **einmal pro OBS-Audiopaket (1024 Samples)** statt alle 512 Samples (Hop) | Analyse mit halber Rate, BPM-Detektor rechnet mit falscher Hop-Dauer → BPM, Beat-Phase und Beat-Zähler falsch | Hop wird jetzt in der Sample-Schleife verarbeitet (`audio_engine.c`) |
| 2 | Autokorrelation suchte das Maximum auch im erweiterten Lag-Bereich (40–80 BPM) | Mehr-Beat-Lags gewinnen und werden als Tempo gemeldet | Peak-Suche auf MIN..MAX_BPM begrenzt |
| 3 | Kick + Offbeat-Hat erzeugen fast gleich hohe Peaks bei 1 / 1,5 / 2 Beats | z. B. 132 BPM → 88 BPM | Onset-Signal geglättet ([1 2 1]), kürzester Lag unter den Peaks ≥ 90 % gewinnt |
| 4 | 60/40-Mittelung Autokorrelation/IOI-Histogramm auch bei verschiedenen Oktaven | Mischwerte (132 → 107 BPM) | Histogramm wird auf die Oktave gefaltet und nur bei Übereinstimmung (±6 %) gemischt |
| 5 | Tempowechsel > 20 % (nächster Track) wurde fast nie übernommen | BPM hängt am alten Track | Neuer Wert wird nach ~2 s stabiler Messung übernommen |
| 6 | Nur ganzzahlige Lags (±2 BPM bei 170 BPM) | ungenaue Anzeige, PLL-Drift | Parabolische Sub-Lag-Interpolation |
| 7 | Beat-Zähler zählte auch kleine Rückwärts-Korrekturen der PLL | `beat_2_1`/`beat_4_1` und Beat-Quantize verrutschen | Nur echter Wrap (> 0,5) zählt als Beat |
| 8 | Band-Sensitivity 0 wurde ignoriert (= volle Lautstärke) | Band ließ sich nicht stummschalten | 0..5 wird korrekt angewendet, auch bei `band:-1` |

Messung (erkanntes BPM nach 35 s, synthetischer Track):

| Tempo | vorher | nachher |
|-------|--------|---------|
| 120 | 106.0 | 120.0 |
| 128 | 145.3 | 128.4 |
| 140 | 159.5 | 140.5 |
| 160 | 114.7 | 160.9 |
| 174 | 106.8 | 175.2 |
| 180 | 99.7 | 180.8 |
| 200 | 201.9 | 201.4 |
| 220 | 119.9 | 222.5 |

Tempos unter 120 werden absichtlich verdoppelt (Techno-Floor-Logik, z. B. 95 → 190).

### Tap-Tempo

- `os_gettime_ns()` war nicht deklariert (fehlendes `util/platform.h`) → 64-Bit-Zeit
  wurde auf `int` abgeschnitten → sporadisch falsche Tap-Intervalle.
- Off-by-one: das neueste Tap-Intervall wurde nie gemittelt, 2 Taps ergaben kein BPM.
- Nach einer Pause > 2 s beginnt jetzt eine neue Tap-Sequenz (alte Taps verfälschten das neue Tempo).

### Rendering / Compositor

| Problem | Fix |
|---------|-----|
| **Chain-Blend-Modus und -Alpha wurden komplett ignoriert** – jeder Layer ersetzte den vorherigen | Neuer interner Shader `effects/common/vjlink_blend.effect`, Layer 2+ werden mit Normal/Add/Multiply/Screen + Opacity gemischt |
| Alpha-/Blend-Slider der Chain baute bei jedem Schritt die ganze Chain neu → **alle Parameter aller Layer sprangen auf Default** | Gleiche Layer-Belegung → nur Blend/Alpha aktualisieren |
| Chain wurde **pro View** gerendert (Preview + Program + Projektoren) → mehrfache GPU-Last, Feedback/Envelopes liefen schneller | Rendern einmal pro OBS-Frame, weitere Views nutzen das Ergebnis |
| Shader-Zeit lief mit N Compositor-Sources N-mal schneller | Tick wird pro OBS-Frame dedupliziert |
| Fehlgeschlagener Shader wurde **jeden Frame neu kompiliert** (Ruckler, Log-Spam) | Neuer Versuch erst nach Dateiänderung (Hot-Reload) |
| Resize (Breite/Höhe) erzeugte GPU-Targets auf dem UI-Thread | Resize wird auf dem Grafik-Thread ausgeführt |
| GIF-Logos und GIF-Media-Layer **animierten nie** (`gs_image_file_tick` erwartet Nanosekunden, bekam `0.016667f` → 0) | Echte Frame-Zeit in ns |
| Debug-Overlay-FPS zeigte immer 60 | Echte Zeitmessung |
| Fehlermeldung in den OBS-Eigenschaften wurde als **Passwortfeld** (maskiert) angezeigt | `OBS_TEXT_INFO` + Info-Typ Warning |

### Effekt-Filter (kritisch)

Phase 3 rief ein zweites `obs_source_process_filter_begin/end` auf. `process_filter_end`
bindet dabei die frisch neu gerenderte **Originalquelle** an `image` und überschreibt
das Effekt-Ergebnis → **der Filter zeigte die unbearbeitete Quelle** und renderte die
Quelle doppelt. Jetzt wird das Ergebnis direkt (sRGB-korrekt) gezeichnet.

### Media-Layer

- Audio-reaktive Deckkraft wurde berechnet, aber nie angewendet (nur an/aus) → jetzt über den Blend-Shader.
- Skalierung wurde doppelt angewendet (scale²).
- Ohne geladene Medien lief trotzdem jeden Frame ein Full-HD-Clear-Pass → wird übersprungen.

### Presets

- `NextPreset`/`PrevPreset`, Hotkeys und Preset-Slots **taten nichts** (`vjlink_preset_apply_by_index` war leer).
- `SetPreset` fand die Built-in-Presets nicht (keine `preset_id` → leere ID) und hätte ohnehin nur den ersten Effekt gesetzt.
- Preset-Parameter wurden nach JSON-Reihenfolge statt nach Namen zugeordnet und nie angewendet.
- Jetzt: ID aus dem Dateinamen, ganze Chain inkl. Blend + Parameter wird auf den Render-Thread gequeued.

### WebSocket / State / Threads

- Param-Queue (`SetParam`) ohne Lock zwischen WebSocket-Threads und Render-Thread → verlorene Werte. Jetzt Mutex + Zusammenfassen gleicher Parameter (Slider können die Queue nicht mehr fluten). Optional `chain_index` für gestapelte Layer.
- `SetChain`: `blend_alpha: 0` wurde zu 1.0, ungültige Blend-Modi ungeprüft.
- `strobe_safety` / `strobe_rate_limit` wurden nicht gespeichert → nach OBS-Neustart wieder aus (Sicherheitsrelevant).
- `GetSceneSources` leakte bei jedem Aufruf eine Array-Referenz.

### HTTP / OSC / Web UI

- HTTP-Server (single-threaded) blockierte dauerhaft bei Verbindungen ohne Request (Browser-Preconnect) → Web UI lädt nicht, OBS hängt beim Beenden. Jetzt 2 s Socket-Timeout.
- OSC mit ungültigem Host loggte bei jedem Video-Tick (60×/s); `localhost` wird jetzt akzeptiert.
- Web UI: `GetState`-Polling alle 50 ms stapelte bei langsamer Antwort unbegrenzt Requests → In-Flight-Schutz.

## Nachtrag: ehemals offene Punkte (ebenfalls behoben)

| Punkt | Umsetzung |
|-------|-----------|
| LFOs / Preset-Animationen wurden nie ausgewertet | `param_animator.c` neu: `audio_band`, `beat_env` (`decay` pro Beat), `lfo` (global oder inline mit `waveform`/`freq`/`min`/`max`), `rms`, `sequencer`. Bindings kommen aus dem aktiven Preset, werden einmal pro gerendertem Frame angewendet und auf den Param-Bereich begrenzt. `lfo_config` setzt die globalen LFOs, `GetState.lfos` liefert echte Werte. Ein manuelles `SetParam` übernimmt den Param (Animation endet), `SetEffect`/`SetChain` beenden alle Animationen. |
| `ep_<param>` teilten sich einen Namensraum über alle Effekte | Keys jetzt `ep_<effect>.<param>`. Alte Keys werden nur noch für den Effekt gelesen, der in den Settings gespeichert ist (Migration). Web UI schreibt beim Filter-Anlegen das neue Format. |
| OBS-Eigenschaften überschrieben per Web UI gesetzte Band-Effekte | Nur Bands, deren OBS-Werte sich wirklich geändert haben, werden neu gesetzt. |
| `elapsed_time` als `float` aufsummiert | Summe in `double`, Shader bekommen die `float`-Kopie → Zeit läuft auch nach vielen Stunden mit korrekter Geschwindigkeit. |
| Videowall bekam den Feedback-Puffer | Bekommt das fertige Bild (inkl. Band-Effekte / Luma-Alpha, ohne Debug-Overlay); bei Blackout/Resize schwarz statt veraltetem Bild. |
| State-Datei wurde bei jedem Slider-Event geschrieben | Gedrosselt: höchstens ~1×/s, auf dem OBS-UI-Thread, Schreibzugriffe per Mutex serialisiert. |
| BPM-Übergangswert beim Trackwechsel | Sprung-Kandidaten unter 120 BPM werden auf die doppelte Oktave gefaltet, und auch „hohe Konfidenz“-Sprünge brauchen 3 übereinstimmende Messungen. 128 → 174: vorher kurz 86 BPM, jetzt direkt ~173. |

Zusätzlich gefunden und behoben:

- Effekt-Auswahl in den OBS-Eigenschaften (Compositor und Filter) aktualisierte die Parameter-Slider erst nach erneutem Öffnen → Modified-Callback baut die Gruppe neu.
- Das Preset-Dropdown in den OBS-Eigenschaften des Compositors hatte keine Wirkung → wendet das Preset an (auch beim Laden der Szene).
- Nach einem Effektwechsel über die OBS-Eigenschaften wurden die gespeicherten Slider-Werte des neuen Effekts nicht angewendet.

Getestet mit einem Harness, das die 12 Built-in-Presets lädt: alle Parameter werden per Namen zugeordnet, alle 23 Animationen liefern plausible, begrenzte Werte.
