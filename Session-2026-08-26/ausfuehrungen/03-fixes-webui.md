# Umgesetzte Fixes – Web UI

Datei: `web-ui/vjlink-control.html`

## 1. Auto-Reconnect (U1)

- `ws.onclose`: startet Auto-Reconnect mit exponentiellem Backoff
  (1 s → 2 s → 4 s … max 30 s, max. 6 Versuche) und zeigt im Header
  „Reconnect in Ns".
- Neu: `userDisconnectRequested` – manuelles Disconnect bricht den Kreis;
  Klick auf Connect setzt den Flag zurück.
- Bei erfolgreicher Identifizierung (op === 2): Zähler/Timer resetten,
  `syncProControlsFromServer()` zusätzlich aufrufen (holt jetzt auch
  Palette/Makros/Strobe-Werte inkl. neuem Rate-Limiter).
- `updateConnStatus()` nutzt das vorhandene `statusDot` + `statusText`.

## 2. Effect-Chain Move-Bug (U2)

Vorher: ein einziger Button „↓" mit Titel „Move down", Logik rief aber
`chainMove(idx, -1)` (nach oben), disabled an Position 0; „nach unten"
fehlte komplett.

Jetzt: zwei korrekte Buttons:
- „↑" → `chainMove(idx, -1)`, disabled bei Index 0
- „↓" → `chainMove(idx, +1)`, disabled am letzten Slot
Grid um eine Spalte erweitert.

## 3. HiDPI-Spectrum (U4)

`resizeCanvas()` skaliert das Canvas auf `devicePixelRatio`, setzt explizit
CSS-Größe, plus `ResizeObserver` auf den Container (reagiert auch auf
Layout-Änderungen ohne Window-Resize).

## 4. Auto-VJ/VJ-AI Flackern (U3)

Beide Pfade (VJ_AI-Pick und tickAutoVj) setzen jetzt denselben
`effectClickLock` (3 s), den manuelle Effektwechsel nutzen – der 20-Hz-
GetState-Poll kann den ausstehenden Effekt nicht mehr mit dem alten
Serverstand überschreiben.

## 5. Strobe-Rate-Limiter UI

Settings → Strobe Safety:
- Checkbox „Flash Rate Limiter" (Standard OFF, Text-Status ON/OFF)
- Zahlenfeld 1–40 Hz (Default 12), disabled wenn OFF
- Sendet über `SetMacros { strobe_rate_limit }` (entprellt)
- Sync aus GetState/Polling, Aufnahme in Profile-Capture/Apply
