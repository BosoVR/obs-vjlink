# Analyse-Befunde (vor den Fixes)

Systemische Untersuchung des Codes durch drei parallele Analysen (C-Backend,
Web UI, Shader). Die wichtigsten Funde, priorisiert.

---

## Backend (src/)

| # | Befund | Stelle | Schwere |
|---|--------|--------|---------|
| F1 | **Doppelte Audio-Fütterung**: `audio_capture_callback` UND `filter_audio` speisen beide die Engine → jedes Sample 2×, Onsets/BPM/Band-History komplett verfälscht | audio_filter.c | KRITISCH |
| F2 | **BPM-Oktav-Fehler im Hardtechno-Bereich**: Autokorrelation nur für Lags 24–70 berechnet; Sweet-Spot-Fenster 120–185 BPM schloss 190+ aus → 190-BPM-Track blieb bei 95 hängen | bpm_detector.c:273–304 | KRITISCH |
| F3 | **State-Save nicht atomar**: `fopen(..., "wb")` trunciert direkt; Crash mitten im Schreiben = Setup weg. Kein Backup | vjlink_state.c:603–608 | HOCH |
| F4 | **State-Pfad im Programmverzeichnis**: Primärpfad von `obs_module_file` abgeleitet (oft schreibgeschützt) → Speichern konnte systematisch fehlschlagen | vjlink_state.c:83–106 | HOCH |
| F5 | **GPU-Zugriff ohne Graphics-Kontext**: `vjlink_media_layer_set` macht `gs_image_file_free/init` aus dem WebSocket-Thread → Access-Violation-Risiko + Race gegen Render-Thread | media_layer.c:54–91 | HOCH (Crash) |
| F6 | Band-Slots werden ohne Sperre aus dem WS-Thread geschrieben (Torn Reads) | band_effects.c / websocket_handler.c | MITTEL-HOCH |
| F7 | HTTP-Server: einzelnes blockierendes recv() ohne Timeout – ein toter Client friert das Web UI ein | http_server.c:139 | MITTEL |
| F8 | Tap-BPM wirkungslos: Detektor überschrieb ctx->bpm spätestens nach ~270 ms wieder | hotkey_manager.c / bpm_detector.c | MITTEL |
| F9 | Tote Filter-Properties: smoothing, bass/lowmid/highmid/treble_gain, bpm_enabled wurden gelesen, aber nie verwendet | audio_filter.c:148–195 | MITTEL |
| F10 | SetParam wirkt nur auf Chain-Slot 0 (hartkodiert), obwohl 8 Slots existieren | compositor_source.c:599 | LÜCKE |
| F11 | PLL zog Beat-Phase an JEDEM Onset inkl. Offbeat-Hats → Flackern bei Hardtechno | bpm_detector.c:367–377 | MITTEL |

## Shader (effects/)

| # | Befund | Umfang |
|---|--------|--------|
| S1 | **NaN-Risiko**: `pow(1.0 - beat_phase, N)` ohne saturate – bei beat_phase > 1 → NaN → Black-Frames | 64 Stellen in 35 Dateien |
| S2 | **Strobe-Raten inkonsistent**: hardtechno_strobe = echte Hz; strobe_hard ×0.02, strobe_invert ×0.012 (Faktor ~50 langsamer); strobe_color hatte gar keine Rate | Flash-Familie |
| S3 | Kein Frequenz-Limiter: flash_rate bis 40 Hz möglich (Default 18!), strobe_safety limitierte nur Helligkeit | Epilepsie-Risiko |
| S4 | particle_render: PS-Double-Loop über 16k State-Textur pro Pixel → unbenutzbar langsam | particles |
| S5 | 13 Effekte geben Alpha=1.0 zurück → schwarz ab als Filter über Quelle | tunnels/3d/retro |
| S6 | 37 Effekte deklarieren audio_tex, sampeln sie nie (tote Bindings) | informativ |
| S7 | Divisionen ohne Guard: tunnel_classic/julia_set `resolution.x/resolution.y`; mono_outline `1.0/resolution` | Einzelfälle |
| S8 | Schwache Effekte laut Audit: glitch_basic, pixel_sort, mono_outline, bloom_pro, holographic_foil | P0-Liste |

## Web UI (web-ui/vjlink-control.html, ~9.200 Zeilen)

| # | Befund |
|---|--------|
| U1 | Kein Auto-Reconnect: nach WS-Abbruch blieb das UI tot bis Reload |
| U2 | Chain-Move: nur EIN Button mit ↓-Label, aber Logik bewegte nach OBEN; „nach unten" fehlte ganz |
| U3 | Auto-VJ/VJ-AI setzten activeEffect OHNE Klick-Lock → GetState-Poll überschrieb mit altem Wert → sichtbares Flackern |
| U4 | Spectrum-Canvas ohne devicePixelRatio → unscharf auf HiDPI |
| U5 | Slider ohne Zahleneingabe, alert()/confirm() statt Toasts, keine Effekt-Suche (für spätere Wellen notiert) |
| U6 | Debug-Tab rät Feldnamen; Latenz-Anzeige toter Code; Quality-Bias wirkt kaum (für spätere Wellen notiert) |

## Externe Recherche (Visuals & Tools)

**Shelter/VRChat-Raves:** Signature-Look ist der Particle-Screen
(Luminanz-Zerlegung des Inputs in Leuchtpunkte), „Virtual Drugs"-Screen-Filter
(daher stammt der bestehende virtual_drug-Effekt), Hologramm-Volumetrik,
geslicte Screens überall.

**Echte Events:** Time Warp baut Hex-Zellen/Honeycomb-Decken („The Cells"),
Strobo-Muster-Räume, Eis-Höhlen-Perspektiven; Awakenings setzt auf Rauch +
Lichtsäulen; Branchenstandard: Glitch/Pixel-Sort, Neon-Outlines, sparsame
Tunnel-Flüge.

**Tools:** Playwright-MCP (automatische Web-UI-Tests) und Context7 (OBS-API-Docs)
als Empfehlung notiert; Bild-KI nicht nötig (Shader brauchen keine Assets).
