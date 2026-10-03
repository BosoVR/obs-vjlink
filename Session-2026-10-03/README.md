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

## Runde 3: Basic / Normal / PRO + Hintergrund

### Web UI (alle Modi)

| Problem | Fix |
|---------|-----|
| Eingebaute Parameter-Tabelle wich an **131 Stellen** von den echten Effekt-Metadaten ab (z. B. Hex Tunnel `hex_scale` 0.5–5/Default 2 statt 2–20/8); Effekte ohne Eintrag zeigten generische Regler (speed/intensity …), die es im Effekt gar nicht gibt | `effects_meta` wird per `tools/gen_ui_effect_meta.py` ins HTML eingebettet und beim Start angewendet (auch offline / file://). `--check` prüft, ob die Einbettung aktuell ist |
| Metadaten-Merge löschte UI-Optionen (Beat Cuts „Pattern“ zeigte 12 falsche Einträge) | Nur definierte Werte überschreiben |
| Dropdown-Namenslisten ignorierten den Wertebereich (Voronoi Color Mode: 3 Optionen für 2 Werte) | Genau eine Option pro gültigem Wert |
| **Backend verwarf den UI-Snapshot** (Effekt, Parameter, Bands, Palette, Makros, Logos, Mappings, Pads) → nach Reload/OBS-Neustart alles weg | Backend speichert alle UI-Felder unverändert mit |
| OBS-Neustart stellte die Show nicht wieder her | Backend stellt Effekt/Chain + Parameter, Bands inkl. Parameter, Palette, Makros, Gain, Sensitivity, Logos, Transparent/Debug, GPU-Quality selbst wieder her |
| Profil laden → direkt danach alter Stand zurückgeladen | Nach dem Laden wird gespeichert statt neu gelesen |
| Profil: Strobe-Safety nur angezeigt, nie angewendet; Sensitivity, PRO-Chain, GPU-Quality, OSC nicht im Profil | Werden gespeichert und angewendet |
| Profilnamen: „Bühne 2“ → Datei „Bhne_2“, Liste zeigte andere Namen, Kollisionen | Name = Dateiname (Umlaute, Leerzeichen bleiben) |
| Einstellungen: Transparent/Debug-Schalter sprangen sofort zurück | Beide Checkboxen + Schalter synchron |
| Debug Overlay nur bei Quellname „VJLink Compositor“/„VJLink“/„vjlink“ | Neuer Request `SetDebugOverlay` |
| Pad-Tasten: Strg+R/Strg+W lösten Pads aus und blockierten den Browser; gehaltene Taste = Dauerfeuer; Tasten in Dropdowns | Modifier/Repeat/SELECT ignoriert |
| Pad speicherte veralteten Chain-Slot statt aktuellem Effekt | Chain nur bei echtem Stack |
| Pad mit Beat-Quantize: Parameter landeten im alten Effekt | Backend hält Parameter bis zum Wechsel |
| Band-Alpha 0 % wurde als 100 % angezeigt | `??` statt `||` |
| Source-Trigger aus → Quelle blieb unsichtbar; Slots wurden nie frei; >8 still ignoriert; >4 Media-Layer möglich | Sichtbarkeit wird wiederhergestellt, Slots wiederverwendet, Limits angezeigt |
| Nach Reload kannte das UI aktive Trigger/Media-Layer nicht | Sync beim Verbinden |
| Custom Words / Halo-Text: Umlaute verschwanden | ÄÖÜß → AE/OE/UE/SS |
| Falsches Passwort: Endlos-Reconnect | Stop bei Auth-Fehler |
| Spektrum im UI war Zufall aus 4 Bändern | Echtes 64-Band-FFT-Spektrum vom Plugin |
| Audio-Mappings galten über Effektgrenzen (falscher Bereich) | Pro Effekt |
| Sensitivity 0 wurde beim Sync ignoriert | behoben |

### PRO

| Problem | Fix |
|---------|-----|
| PRO-Regler wurden beim Verbinden **nie** vom Server übernommen (falsches Antwort-Format gelesen) | Korrekt entpackt; dazu Quality, OSC, Transparent, Debug |
| Makros CHAOS/COLOR wirkten in 2 von 78 Effekten, ENERGY in 14, SPEED in 10, Palette in 38 | Globaler Master-Pass (`effects/common/vjlink_master.effect`) + SPEED als Zeitskala (0.25×–4×) für alle Effekte, ohne Doppelwirkung bei Effekten, die es selbst können |
| GPU-Quality wirkte nur in 3 Shadern; UI zeigte MEDIUM, Backend lief HIGH | LOW/MEDIUM rendern intern mit 50 %/75 % Auflösung; Anzeige synchron |
| Beat-Quantize „BAR“ = 4 Beats ab Klick statt Taktanfang; ohne BPM wechselte der Effekt **nie** | Taktraster; ohne Beat sofort, max. 8 s Wartezeit |
| Diagnose: FPS = Browser, „Audio Hz“ = BPM, Latenz immer „—“ | Echte OBS-Render-FPS, Analyse-Rate, gemessene Latenz |
| Auto-VJ/AI ignorierten Beat-Quantize; Auto-VJ schaltete unbeaufsichtigt den Hardtechno-Strobe ein | Quantize respektiert; Strobe + Post-FX aus dem Pool |

### Hintergrund (Backend)

- Config-Datei, Presets und HTTP-Server nutzten `fopen` → unter Windows scheiterten Pfade mit Umlauten (z. B. Benutzername „Jürgen“): Einstellungen wurden nie gespeichert. Jetzt `os_fopen` (UTF-8).
- Videowall blieb schwarz/eingefroren, wenn der Compositor in keiner sichtbaren Szene liegt (der beschriebene Anwendungsfall) → die Wall rendert den Compositor bei Bedarf selbst. Sie zeigt jetzt außerdem das fertige Bild.
- Log-Spam: jeder Band-Regler-Schritt und alle 5 s Band-Werte auf INFO → nur noch Änderungen bzw. DEBUG.
- About-Dialog zeigte v1.4.0; DNA Helix war im OBS-Dropdown versteckt, obwohl er funktioniert.

### Shader-Check

Alle `pow()`-Aufrufe mit möglicherweise negativer Basis (NaN-Gefahr → schwarze/flackernde Pixel) wurden geprüft: keine echten Treffer.

## Runde 4: weitere Leistungs- und Logikfehler, Verbesserungen

### Logik

| Problem | Fix |
|---------|-----|
| Mehrere „VJLink Audio Analyzer“-Filter (z. B. Desktop + Mikro) schrieben abwechselnd in dieselben Werte → Bänder/BPM flackerten zwischen den Quellen; TapBPM traf den zuletzt angelegten Filter | Genau eine Engine steuert die Analyse; eine andere übernimmt erst, wenn die aktive 0,5 s still ist. Tap trifft immer die aktive |
| Filter deaktiviert / Medienquelle pausiert → Audiowerte froren auf dem letzten Stand ein, Effekte pulsierten weiter | Watchdog: ohne Audio klingen Bänder/Onsets/Spektrum aus, BPM nach 2 s auf 0 |
| Band-Flash Attack/Release/Hold liefen pro Frame → bei 30 fps halb so schnell wie bei 60 fps | Zeitbasiert (Referenz 60 fps, bestehende Einstellungen bleiben gleich) |
| Media-Layer mit Deckkraft: Alpha wurde quadriert (50 % → 25 %) | Getrennte Alpha-Blendfunktion |
| Flash-Effekte als OBS-Filter blitzten nie (`band_activation` immer 0) | Folgt dem lautesten Band wie in der Chain |
| Quantize „2 BAR“: Anzeige sprang während des Wartens auf den alten Effekt zurück | Kein Effekt-Sync, solange ein Wechsel aussteht |
| Quellnamen mit `"`, `'`, `\` oder `<>` zerstörten die Quellenliste / Klicks gingen an die falsche Quelle | Korrektes HTML/JS-Escaping |
| Ohne Verbindung zeigte das UI erfundene Werte (128 BPM, 85 % Konfidenz) wie echte; nach Verbindungsabbruch froren die Anzeigen ein | Demo klar als „DEMO“ markiert und läuft nach Abbruch wieder |
| HTTP-Server: `%20` usw. wurden nicht dekodiert | Percent-Decoding (mit erneuter Pfadprüfung) |
| Preset-Reihenfolge (Next/Prev, Hotkey-Slots) hing vom Dateisystem ab | Alphabetisch sortiert |

### Leistung

| Vorher | Jetzt |
|--------|-------|
| Pro Effekt und Frame wurden **alle** Shader-Parameter (bis ~150) auf Default zurückgesetzt | Defaults einmal beim Kompilieren, pro Frame nur noch die Textur-Slots |
| Effekt-Filter kopierte jeden Frame die komplette Quelle in einen „prev“-Puffer | Nur für Effekte, die `prev_tex` lesen (3 von 78) |
| Compositor kopierte jeden Frame die Ausgabe in den Feedback-Puffer | Nur wenn ein Effekt ihn liest |
| Audio-Textur wurde vom Compositor und jedem Filter hochgeladen | Einmal pro Frame |
| Halo-Ring-Text: ~50 nacheinander abgewartete Requests; Pads/Profile/Custom Words ähnlich | Neue Batch-Requests `SetParams` / `SetBandParams` (mit Fallback für alte Plugin-Versionen) |
| Audio-Modulation schickte pro Mapping 20 Requests/s, auch ohne Änderung | Nur bei echter Wertänderung |
| 3D-Meshes als dynamische Vertex-Buffer | Statisch |

## Runde 5: „Fix mehr“

| Problem | Fix |
|---------|-----|
| Der OBS-Eigenschaften-Dialog zeigte interne Shader-Uniforms (`audio_tex`, `rms`, `pad_trigger`, `text_char_*`, `ring*_char_*` …) als Schieberegler | Interne und als `hidden` markierte Parameter werden ausgeblendet |
| Die GPU-Qualität „Low/Medium“ wirkte bei den teuersten Raymarch-Shadern (Metaballs, Sphere Field, DNA Helix, Torus Knot, Tunnel Classic) nicht auf die Schrittzahl | Die Schritte skalieren mit der Qualität (50 % / 75 % / 100 %) |
| Der Audio-Filter rief pro Paket (~47×/s) `malloc`/`free` auf und nahm fest 2 Kanäle an | Stack-Puffer mit Heap-Fallback; Kanalzahl kommt aus dem OBS-Audioausgang (5.1/7.1 korrekt) |
| Beim ersten Wechsel auf einen Effekt ruckelte die Ausgabe (Shader-Kompilierung mitten in der Show) | Neuer Request `PrewarmEffects`: Pads, Band-Slots, Chain und Auto-VJ-Pool werden im Hintergrund vorkompiliert (ein Shader pro Frame); beim OBS-Start auch die wiederhergestellte Show |
| Screen Ring: Der Regler „Beat Pulse“ wurde gelesen, aber nie auf das 3D-Logo angewendet | Er skaliert jetzt den Logo-Bounce (Default 0,68 = wie bisher) |
| Die 3D-Mesh-Rotation ignorierte das SPEED-Makro und verlor nach Stunden Laufzeit an Genauigkeit | Folgt der Effektuhr; Dauerrotation wird in doppelter Genauigkeit gerechnet |
| Compiler-Warnungen (ungenutzte Variablen) | Entfernt |

## Runde 6: noch mehr Fixes

| Problem | Fix |
|---------|-----|
| Band-Effekte: Pro aktivem Band wurde das komplette Bild noch einmal mit OBS-Standard-Blending umkopiert → RGB wurde jedes Mal mit Alpha multipliziert (transparente Ausgabe wurde mit jedem aktiven Band dunkler) und jedes Band kostete einen zusätzlichen Vollbild-Durchgang | Alle Band-Effekte werden zuerst gerendert, dann in **einem** Durchgang auf die Basis geblendet |
| Feedback-Puffer (Trails, `prev_tex`-Effekte) wurde mit OBS-Standard-Blending kopiert → das „vorige Bild“ war abgedunkelt | Kopie ohne Blending |
| Effekt-Filter: „Transparent Background“ AUS hatte keine Wirkung – dunkle Bereiche waren trotzdem durchsichtig | Bei AUS wird deckend gezeichnet |
| Logo laden (OBS-Dialog oder Web-UI) dekodierte PNG/GIF auf dem Grafik-Thread → kurzer Hänger der gesamten OBS-Ausgabe | Dekodieren im Hintergrund-Thread, nur der Textur-Upload läuft auf dem Grafik-Thread |
| Media-Layer setzen: Dekodieren lief unter der Grafik-Sperre → gleicher Hänger, bei großen GIFs deutlich spürbar | Dekodieren ohne Sperre, nur Upload und Tausch unter der Sperre |
| OSC: `GetTickCount()` (≈15,6 ms Auflösung unter Windows) + „seit letztem Senden“-Logik → 30 Hz kamen als ~15–20 Hz an | Hochauflösende Uhr und fester Sendeplan |
| Web-UI: RND mit Schrittweite 0 erzeugte `NaN`; eine wirkungslose Stop-Schleife beim Öffnen eines Band-Tabs | Abgesichert bzw. entfernt |

## Merge mit `master` (3D Halo / Logo-Workshop)

`master` hat parallel ähnliche Fixes bekommen. Beim Zusammenführen gilt:

- **TapBPM:** Die Mailbox aus `master` wird übernommen, aber nur die Audio-Engine liest sie, die gerade die Analyse steuert.
- **Shader-Fehler:** Die Retry-Sperre bleibt `compile_failed` mit Neuversuch über Hot-Reload. `load_attempted` wird zusätzlich gesetzt.
- **Param-Queue:** Bleibt `vjlink_queue_param` mit Zusammenfassen und Quantize-Hold, nutzt aber den Struct-Typ aus `master`. Der Strobe-Limiter aus `master` wirkt auf alle Wege, auch auf `SetBandParams` und die OBS-Regler (`requested_param_values`).
- **OBS-Regler:** Effektwerte werden zusätzlich aus dem verschachtelten Objekt `_vjlink_values_<effekt>` gelesen. Die effektspezifischen Keys `ep_<effekt>.<param>` haben Vorrang.
- **Web-UI:** Die Batch-Requests senden jetzt den aktiven Chain-Slot mit (`getActiveChainBackendIndex`).
- **Fehlende Includes:** `strobe_limiter.h` wird jetzt in `compositor.c` und `band_effects.c` eingebunden. `vjlink_strobe_reapply_requested` war vorher implizit deklariert.
- **Tests:** `tests/core_regressions.c` und `tests/web_ui_regressions.test.js` laufen durch.

## Runde 7: Bessere Audio-Erkennung und Effekt-Anbindung

### Audio-Analyse
| Vorher | Jetzt |
|--------|-------|
| Bänder hingen direkt von der Lautstärke ab: Leise Quellen bewegten Effekte kaum, laute waren dauerhaft „voll“ | **Auto-Level** (Standard: an): Jedes Band wird an seinem eigenen Dynamikbereich der letzten Sekunden gemessen. Im Test hat der Bass bei jeder Lautstärke 94–96 % Hub (vorher 28–71 %). Abschaltbar im PRO-Audio-Panel |
| Kick-Erkennung mit festem Schwellwert: In einem Test-Groove (128 BPM) wurde **0 von 59** Kicks erkannt | Adaptiver Schwellwert (Mittelwert + 1,5 σ), Flanken-Erkennung, Sperrzeit gegen Doppel-Trigger, Kick muss ein Bass-Ereignis sein: **42–49 von 59** erkannt, kaum Fehltreffer, unabhängig von der Lautstärke. HiHats: 77/77 |
| Bandgrenzen fest für 48 kHz (bei 44,1 kHz ~9 % verschoben) | Aus der echten Samplerate berechnet |
| – | Neu: **Beat-Puls** (1 auf dem Schlag, klingt über den Beat ab), **Energie**, **Helligkeit** (Spektral-Schwerpunkt), **Trend** (Breakdown ↔ Build-up), **Drop-Erkennung** (Bass kommt nach ≥ 1,5 s Breakdown zurück) |

### Anbindung an die Effekte: Jeder Effekt entscheidet selbst
- **Eigene Reaktionen pro Effekt** (`effects_meta/<effekt>.json` → `"reactions"`): Jeder Effekt legt fest, welcher seiner Regler auf welches Ereignis reagiert. Beispiele:
  - Plasma: Kick → Distortion, Helligkeit → Sättigung, Drop → stärkere Distortion
  - Tunnel: Kick → Farbintensität, Drop → Aufleuchten
  - Laser-Rig: Kick → Intensität, HiHat → Flackern, Drop → Nebel-Glow
  - 58 Effekte haben eigene Reaktionen. Strobes, Flashes, Spektrum/Waveform und Logo-Pulse haben schon eigene Beat-Logik und bleiben unverändert.
- **Wirkt überall**, wo der Effekt läuft: in der Chain, als Band-Effekt und als OBS-Filter.
- **Der Regler bleibt die Basis**: Die Reaktion kommt oben drauf und wird auf den Bereich des Reglers begrenzt. Presets, Regler und Mappings funktionieren weiter.
- Es reagieren nur Regler wie Glow, Distortion oder Größe, nie Geschwindigkeiten (die Animation würde sonst springen) und keine Anzahl- oder Modus-Regler.
- **Stärke**:
  - pro Effekt über seinen eigenen „Audio Drive“-Regler, dessen Standardwert „wie gedacht“ bedeutet;
  - global über **REACT** (PRO → Performance Macros): 0 = aus, 50 = wie gedacht, 100 = doppelt.
- In der Web-UI zeigt jeder Effekt unter seinem Namen, worauf er reagiert, z. B. „Kick → Distortion“.
- Reaktionen werden mit `python tools/effect_reactions.py` gepflegt. Das Skript prüft auch, dass jeder Regler existiert und kein Geschwindigkeits-Regler ist.
- **Eigene Audio-Mappings** laufen zusätzlich im Plugin (`SetParamMappings`): jeden Frame, ohne Netzwerk-Jitter, auch bei geschlossenem Browser-Tab. Neue Quellen: Kick, Snare, HiHat, Beat, Energie, Drop, Helligkeit.
- **Anzeigen** im PRO-Audio-Panel: Kick, Snare, HiHat, Beat, Energie und Drop live.

### Für Effekt-Autoren: neue Shader-Uniforms
Werden automatisch gesetzt, sobald ein Shader sie deklariert:

```hlsl
uniform float4 audio_bands_norm;  // auto-gelevelte Bänder (bass, lowmid, highmid, treble)
uniform float  audio_beat_pulse;  // 1 auf dem Schlag, klingt über den Beat ab
uniform float  audio_energy;      // Gesamtenergie 0..1
uniform float  audio_brightness;  // 0 = dunkel/bassig .. 1 = hell
uniform float  audio_trend;       // -1 Breakdown .. 0 stabil .. +1 Build-up
uniform float  audio_drop;        // 1 beim Drop, klingt über ~2 s ab
```

Zusätzlich in `audio_tex` Zeile 2: Pixel 9 = (beat_pulse, energy, brightness, drop), Pixel 10 = auto-gelevelte Bänder, Pixel 11 = (trend·0,5+0,5, kick, snare, hat). Die bestehenden Uniforms (`bands`, `kick_onset`, …) bleiben; `bands` folgt bei aktivem Auto-Level den gelevelten Werten.
