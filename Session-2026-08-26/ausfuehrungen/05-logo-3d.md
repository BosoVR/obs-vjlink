# Logo-3D: Echtes 3D-Objekt aus dem Logo (ohne externe Tools)

Anforderung: Das Logo soll sich wie ein echtes extrudiertes 3D-Objekt um die
eigene Achse drehen lassen. In Screen Ring funktionierte das nicht. Explizit
NICHT gewünscht: externes 3D-Tool + Datei-Import. Lösung komplett per Shader.

---

## Teil 1: logo_extrude_3d komplett auf Raymarching umgebaut

`effects/3d/logo_extrude_3d.effect`, Pixel-Shader `PSLogoExtrude3D`.

### Das alte Problem

Die „Rotation" war reiner 2D-Squash:
```hlsl
p.y /= max(0.35, abs(tilt_x));   // |cos| Stauchung
p.x /= max(0.35, abs(tilt_y));
```
- Kein echtes Umdrehen (abs() verhindert Spiegelung)
- Extrusionsrichtung war fester Screen-Space-Offset, drehte nicht mit
- Keine Perspektive → Karton-Feel

### Die neue Lösung

Das Logo lebt im Objektraum: XY = Logo-Ebene (Ausdehnung = Size), Z =
Extrusionsslab (-Depth..+Depth). Pro Pixel:

1. **View-Ray** durch den Pixel (Pinhole, focal/cam_dist aus `perspective`)
2. **Inverse Rotation** des Rays in den Objektraum:
   `R = Rz·Ry·Rx`, Ray-Transform mit Rᵀ (= Inverse bei Rotation)
3. **Slab-Intersect** auf der Z-Achse → Ein-/Austritt
4. **Marching** (12/20/28 Steps via quality) durch den Slab:
   `logoCoverage(uv)` pro Sample; erster Treffer = Oberfläche,
   Rest baut Wand-Silhouette
5. **Flächen-Klassifizierung** am Treffer:
   - |z| nahe Slab-Grenze → Front-/Backface
   - sonst Seitenwand: Normale aus Alpha-Gradient (2 Extra-Taps)
6. **Shading**: Licht ist in VIEW-Space definiert und wird mit Rᵀ in den
   Objektraum transformiert → Highlights bleiben beim Drehen stabil.
   Backface automatisch gespiegelt + leicht abgedunkelt.
7. Silhouetten-Glow auch kantig (edge-on), weicher Planar-Schatten,
   Grain, Beat-Bounce (skaliert), Audio-Reakt (Depth-Puls).

### Parametrik (kompatibel gehalten)

Alle bestehenden Param-Namen unverändert (Profile bleiben gültig):
- rotation_x/y/z = statische Basiswinkel
- spin_speed = echte Drehbank-Rotation um Y (`time * spin_speed * 90°/s`,
  vorher ×60°/s auf Z ohne echte Geometrie)
- auto_rotate = sanftes Wobbeln zusätzlich
- perspective = Brennweite/Kameraabstand
- depth/bevel/material/glow/shadow/fill_opacity wirken wie dokumentiert

Der Mesh-Pfad (`DrawMesh`-Technique für engine3d) wurde NICHT angerührt.

Metadata: Beschreibung aktualisiert („true ray-marched 3D object").

## Teil 2: Screen Ring Zentrums-Logo repariert

`effects/geometric/screen_ring.effect`, Block um Zeile 696.

### Das alte Problem

Logo wurde am AABB-Eintrittspunkt gesampelt – OHNE Flächen-Unterscheidung.
Bei Schrägdrehung landete der Eintritt auf der Seitenwand → UV außerhalb
des Quads → Clamp-Sampler-Smears. Genau das, was Boso als „funktioniert
nicht" erlebt hat.

### Der Fix

- Manueller AABB-Slab statt `boxIntersect()` (braucht Ein- UND Austritt)
- **12-Step-March** durch den Slab: erster gedeckter Sample = Fläche,
  vorherige Abdeckung = Wand-Silhouette (glyph-förmig, nicht Vollblock!)
- Frontal: knackiges Logo + Rim, Rückseite ×0.84 abgedunkelt
- Wand-Eintritt: dunklere Extrusions-Silhouette in Mono-Ästhetik
- Occlusion gegen Tunnelringe bleibt (`bt_near < best_t`)
- Fallback-Ringmaske funktioniert weiterhin ohne geladenes Logo
