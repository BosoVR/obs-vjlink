# Umgesetzte Fixes – Backend

## 1. Doppelte Audio-Fütterung (F1)

`src/sources/audio_filter.c` komplett überarbeitet:

- `audio_capture_callback`, `activate()`, `deactivate()` und die
  Callback-Registrierung im `destroy()` **entfernt**.
- `vjlink_audio_filter_audio` (filter_audio) ist jetzt die EINZIGE Analyse-
  Fütterung. Kommentar im Dateikopf warnt davor, wieder beide Wege zu
  registrieren.
- Audio wird unverändert durchgereicht (Pass-Through) wie vorher.

## 2. BPM-Oktav-Fix für 120–230 BPM (F2)

`src/audio/bpm_detector.c`:

- Autokorrelation wird jetzt bis `max_lag * 2` berechnet (Lags bis ~141 statt
  ~70), damit Oktav-Varianten echte Korrelationswerte haben statt 0.
- Oktav-Fenster von [120,185] auf [120,195] erweitert; Varianten-Entscheidung
  nutzt jetzt reale `autocorr[]`-Werte mit Guard gegen den berechneten Bereich.
- **Neue Halbtempo-Rettung** (`TEMPO_TECHNO_FLOOR=120`,
  `TEMPO_UPGRADE_RATIO=0.72`): Liegt der Lock unter 120 BPM und der doppelt
  schnelle Lag trägt ≥72 % dessen Korrelation, wird auf das Doppelte
  hochgestuft (95→190 Hardtechno, 110→220 Uptempo). Evidenzbasiert, kein
  blindes Verdoppeln – echte 95-BPM-Balladen haben keinen starken Lag-29 und
  bleiben korrekt.

## 3. Tap-BPM wirklich wirksam (F8)

- Neu: `vjlink_bpm_detector_manual_tap(det, bpm)` – setzt BPM, relockt PLL
  (`beat_period_hops`, `phase_increment`), Phase auf 0, `tap_hold_hops = 750`
  (~8 s Sperre für Auto-Korrelation).
- Neu: `active_bpm_detector` im Context (Muster wie active_band_fx);
  audio_filter.c registriert den Detector beim Erstellen und entfernt ihn beim
  Zerstören.
- hotkey_manager.c ruft jetzt den Manual-Tap auf (WebSocket-TapBPM geht über
  dieselbe Funktion).
- BPM-Schalter aus dem Filter: bei `bpm_enabled=false` werden BPM/Confidence/
  Beat-Phasen kontrolliert auf 0 geglätet, damit Beat-Effekte sauber stoppen.

## 4. Tote Regler verdrahtet (F9)

- Engine: `user_band_gains[4]` + `bpm_enabled` + Setter
  (`vjlink_audio_engine_set_band_gains/set_bpm_enabled`) + Accessor
  `vjlink_audio_engine_get_bpm_detector`.
- Gains wirken in `extract_bands` zusätzlich zur fixen Bandkompensation,
  geclampt 0–4.
- Filter-Properties: toter „Smoothing"-Slider entfernt (globale Attack/Release
  gibt es im Web UI), Band-Gains + BPM-Schalter sind live.

## 5. State-Save atomar + richtiger Pfad + Migration (F3/F4)

`src/state/vjlink_state.c`:

- **Pfad**: `obs_module_config_path("state/vjlink_state_v2.json")` ist jetzt
  PRIMÄR (%APPDATA%\obs-studio\plugin_config\obs-vjlink\...) – immer
  beschreibbar. Alter Daten-Ordner-Pfad nur noch als Legacy-Lesequelle.
- **Migration**: Beim Laden, falls am neuen Pfad nichts liegt, wird die alte
  Datei gelesen, angewendet und an den neuen Ort gespeichert.
- **Atomar schreiben**: `atomic_write_file()` schreibt `<path>.tmp`, rotiert
  das Ziel nach `<path>.bak` und benennt dann um; Fehler → Rollback aus .bak.
  Genutzt für State UND Profile. Ein Crash kann den letzten guten Stand nicht
  mehr zerstören.
- Schema-Check toleranter: unbekannte/ältere Versionen werden akzeptiert, nur
  NEUERE Versionen (> aktuelle) werden abgelehnt.

## 6. Media-Layer Crash-Fix (F5)

`src/rendering/media_layer.c`: `vjlink_media_layer_set` und `_clear`
wrappen alle Bild-/Textur-Operationen in `obs_enter_graphics()` /
`obs_leave_graphics()`. Das serialisiert auch gegen den Render-Thread, der
`layer->image.texture` liest.

## 7. Strobe-Hz-Limiter (optional, Standard AUS)

Komplett durchgereicht:

1. `vjlink_context.h/.c`: `strobe_rate_limit_hz` (0 = AUS) +
   Helper `vjlink_strobe_limit_rate(param_name, value)` – clamped die
   Param-Namen `flash_rate` und `strobe_rate`.
2. compositor.c (`set_chain_param`) und websocket_handler.c
   (`SetBandParam`) rufen den Helper vor dem Speichern des Werts auf.
3. WebSocket: `GetState` liefert `strobe_rate_limit`; `SetMacros` nimmt
   `strobe_rate_limit` (0–40 Hz, geclampt).
4. State v2: Feld `strobe_rate_limit_hz` persistiert + Live-Sync in
   `parse_state`.
5. Web UI Settings → Strobe Safety: Checkbox „Flash Rate Limiter" (Standard
   OFF) + Hz-Zahlenfeld (1–40, Default 12), Sync über GetState/Polling,
   Aufnahme in captureCurrentSettings/applyProfile.

## 8. Strobe-Raten vereinheitlicht (S2)

- strobe_hard.effect: Faktor ×0.02 entfernt → `frac(beat_1_16 +
  time * rate * lerp(0.5, 1.5, macro_speed))` = echte Hz.
- strobe_invert.effect: ×0.012 entfernt, gleiche Semantik.
- strobe_color.effect: neues Uniform `strobe_rate` (echte Hz) + Metadata-Param
  „Strobe Rate (Hz)" (0–8, Default 1.0); Labels aller drei auf „(Hz)"
  gestellt.
