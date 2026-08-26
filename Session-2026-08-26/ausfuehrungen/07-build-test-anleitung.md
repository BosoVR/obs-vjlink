# Build & Test auf dem OBS-PC

Alle Änderungen sind rein im Repo (C-Quellen, Shader, Metadata, Web UI).
Bauen und testen auf dem PC mit OBS-Installation.

---

## 1. Build & Deploy

Repo klonen/pullen und das vorhandene Deploy-Skript nutzen:

```powershell
powershell -ExecutionPolicy Bypass -File tools\build_and_deploy_obs.ps1 -ObsDir 'F:\obs-studio' -AlsoDeploySdk
```

(Pfad `-ObsDir` an die eigene OBS-Installation anpassen. Das Skript baut per
CMake/VS2022, kopiert DLL nach `obs-plugins\64bit` und alle Data-Ordner –
inklusive der neuen Effekte und der aktualisierten Web UI.)

Alternativ manuell:

```powershell
cmake -G "Visual Studio 17 2022" -A x64 -DOBS_DIR="Pfad/zu/obs-studio" -B build
cmake --build build --config Release
```

## 2. Vor dem Test

1. OBS **komplett beenden** (auch Tray), dann neu starten
2. Web UI mit **Strg+F5** hart neuladen (alter JS-Cache!)

## 3. Was zuerst auffallen MUSS (früher kaputt)

| Test | Erwartung |
|------|-----------|
| Musik laufen lassen, BPM ansehen | Hardtechno 170–220 zeigt jetzt das ECHTE Tempo (kein Halbes mehr) |
| Tap-BPM-Hotkey mehrmals im Takt tippen | BPM springt sofort aufs getippte Tempo und BLEIBT ~8 s stabil; Beat-Puls startet beim Tipp |
| Audio-Filter-Properties | Band-Gain-Slider verändern sichtbar die Bänder; BPM aus → Beat-Effekte stoppen sauber |
| Effekt-Kette: Slot verschieben | ↑/↓-Buttons bewegen korrekt; Reihenfolge ändert die Layer-Reihenfolge |
| Web UI während OBS läuft schließen/neu öffnen, oder OBS-Neustart | Auto-Reconnect zählt hoch und verbindet selbst wieder; Header zeigt „Reconnect in Ns" |
| Auto-VJ einschalten | Kein Flackern des Effektnamens mehr beim Wechsel |
| Spectrum-Panel auf HiDPI-Display | Gestochen scharf |
| Logo laden → Logo Extrude 3D → Spin Speed hoch | Logo dreht sich als ECHTES 3D-Objekt um Y; Rückseite gespiegelt dunkler; Seitenwände folgen der Logoform; Licht bleibt stabil |
| Screen Ring → logo_spin_x/y hoch | Zentrums-Logo rotiert sauber OHNE Smears; bei Kantensicht glyph-förmige dunkle Extrusions-Silhouette |

## 4. Neue Effekte prüfen

| Effekt | Check |
|--------|-------|
| Particle Screen (3D) | Input an der Compositor? Punkte zeigen Bildinhalt; Bass pumpt Größe; Kick streut Funken; ohne Input läuft prozedurales Muster |
| Hex Cell Reactor (3D) | Honigwaben pulsen in Wellen vom Zentrum; Fugen glühen; Zoom atmet mit Beat |
| Laser Fan Rig (3D) | Strahlenfächer sweeped; bei Kicks springen Winkel; Dropouts flackern; Fog-Glow sichtbar |

## 5. Strobe-Limiter (optionaler Schalter)

1. Settings → Strobe Safety
2. „Flash Rate Limiter" anhaken → Status ON, Hz-Feld aktiv (Default 12)
3. hardtechno_strobe mit flash_rate 30 Hz stellen → sichtbares Flashing
   langsamer als 12 Hz? Dann greift der Limiter (OBS-Log zeigt
   „Strobe rate limiter: ... -> ..." Einträge)
4. Haken raus → volle Härte wieder da
5. Profil speichern/laden → Limiter-Zustand kommt mit

## 6. Visuelle Upgrades gegenchecken

- glitch_basic: Blöcke werfen RGB-Kanäle auseinander; Roll-Streifen bei
  Kicks; schwarze Dropout-Zeilen; Mix-Regler wirkt
- pixel_sort: sortierte Flächen „atmen" mit den Transients statt statisch zu
  stehen; viele Hats = mehr Sortierflächen
- mono_outline: Linien pulsieren im Beat; keine Pixel-Randfunken mehr
- bloom_pro: Quality auf Fast → gleicher Look, spürbar weniger GPU-Last
  (Task-Manager/Diagnostics-FPS vergleichen)
- holographic_foil: Mono Bias auf 0.8+ → fast monochromer Schimmer;
  Folienwinkel folgt Bildkonturen

## 7. Falls etwas nicht geht

- OBS-Log (`Help → Log Files`) nach `[VJLink]` Zeilen sehen:
  Shader-Fehler landen dort UND im Web UI Diagnostics-Panel
- State-Probleme: neue Datei liegt unter
  `%APPDATA%\obs-studio\plugin_config\obs-vjlink\state\vjlink_state_v2.json`;
  daneben entstehen `.tmp`/.bak bei jedem Save
- Alter Zustand unter dem alten Daten-Pfad wird beim ersten Start automatisch
  übernommen (Migration)
