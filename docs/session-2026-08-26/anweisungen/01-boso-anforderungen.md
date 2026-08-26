# Anweisungen von Boso – Session 2026-08-26

Chronologische Sammlung aller Anforderungen dieser Session (leicht gekürzt,
sinngemäß originalgetreu).

---

## 1. Ausgangsanforderung

> Okay lass uns es weiter entwickeln. Die nächste UI-Verbesserung, Fehler fixen,
> Visuals verbessern und bessere Visuals die in der Techno-Szene benutzt werden
> und auch Underground. Visuals-Fehler auch fixen. Alle Einstellungen besser
> machen im System, in Web-Oberfläche und auch in den Visuals/Effekten.
>
> Du musst es verstehen und dann Verbesserungen vorschlagen. Mach sie knapp,
> aber ausführlich erklären wenn ich Fragen habe.

## 2. Tools & Einfachheit

> Du kannst auch nach MCP oder Plugins suchen die du brauchst um das Tool
> besser zu machen! GitHub oder andere Sachen wie Bilderstellung (freie Sachen).
>
> Das sollte mal einfach werden. Viele Sachen sind nicht vollständig, verbuggt
> oder gehen nicht. Mit dir will ich das besser machen, du wirst Fragen haben,
> also frage. Vor allem wo es drauf aufgebaut wurde – wenn das nicht 100 % in
> der GitHub-Repo steht, also was meine Idee dahinter war.

## 3. Antworten auf die Rückfragen (Vision)

- **Vision:** „Es war zuerst nur ein Tool für Audio-Effekte, aber nun ist es
  eine Sache, um einfach und EZ für DJs und auch VJs was zu machen in OBS.
  Das Aussehen ist von Audiolink (VRChat-Tool) inspiriert mit den
  Reaktions-Slidern. Von einfach auf – lass uns die Möglichkeit bieten, es
  einfach zu halten, doch wenn du mehr willst, kannst du mehr in Pro machen.
  Performance ist mehr der VJ-Teil. Deswegen auch Port/IP und Passwort: wenn
  man will, kann einer damit dann ein VJ sein, der das einstellt."
- **Reihenfolge:** „Beides, aber die Einfachheit soll auf dem Standard-Profil
  sein. Performance und Pro sollen ihre eigenen Sachen haben. Nicht nur
  einfacher machen – ‚besser' trifft es eher."
- **Neue Effekte:** „Es ist ein Screen-Tool, also Visuals auf dem Screen eines
  DJs. Versuche mal im Internet nach Raves zu sehen und was die auf den
  Effekten auf dem Screen haben oder welche Muster etc. Shelter hatte immer
  geile Screen-Effekte und Visuals (VRChat-Rave). Aber können uns auch von
  echten Events inspirieren lassen, die gut sind."
- **Strobe Safety:** „Optionaler Schalter, Standard AUS." (Hz-Limiter optional,
  volle Härte out-of-the-box)
- **Externe Tools:** „Ja, recherchieren."

## 4. Bestehende Visuals + mehr 3D

> Ja, die bisher existierenden Visuals checken, verbessern und die Effekte
> verbessern. Noch mehr finden in der 3D-Richtung.

## 5. Arbeitsweise

> Willst du das nicht Subagent-driven machen und mehrere auf einmal? Oder ist
> es besser, dass nur du das machst?

(Antwort: Hybrid – C/WebUI einzeln wegen Konflikten, neue Shader parallel.)
Die Subagents hingen 50 Minuten → Abbruch durch Boso:

> Ich habe abgebrochen, da die Subagents gehangen haben und seit 50 Min nichts
> mehr gemacht haben. Mach weiter – alles was ich allein weitermachen sollte.

## 6. Logo-3D-Wunsch

> Kannst du auch die „Mach Logo 3D"-Funktion einbauen? Was ich meine ist: wenn
> man das Logo zum Beispiel 3D um seine eigene Achse drehen lassen will – wie
> in Screen Ring (das funktioniert da nicht). Dass man aus dem Bild ein
> 3D-Objekt bekommt, das so extrudiert ist. Keine Ahnung, wie du das umsetzen
> willst – mit so einem 3D-Logo-Tool, wo man das macht und dann eine 3D-Datei
> bekommt und die einfügen kann – das soll NICHT gemacht werden. Mach das als
> Aufgabe dazu.

→ Also: Extrusion direkt im Plugin per Shader, kein externer Import.

## 7. Upload-Anweisung

> Ich will, dass du das alles, was wir gemacht haben, auf das GitHub
> „obs-vjlink-dev" hochlädst, und einen Ordner machst, wo alle Anweisungen von
> mir in einem Unterordner davon sind, und alle Gedanken und Ausführungen von
> dir auch in einen Unterordner kommen in dem Ordner.
>
> Auführen (bauen) mache ich auf meinem anderen PC mit OBS und teste es.
