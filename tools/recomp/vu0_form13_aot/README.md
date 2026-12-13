# VU0-Formblock 0x88/0xcd0

Der portable Form13-Generator erzeugt Core,
Include- und Patchfassung. Eingaben werden ausdrücklich übergeben: der AOT2-Core
(Ausgabe des portablen `vu0_matrix_aot/make_vu0_matrix_aot2.py`) und ein eigenes
lokales 4096-Byte-VU0-Codeimage.

```powershell
python tools/recomp/vu0_form13_aot/make_vu0_form13_aot.py `
  --core $aot2Core --vu0-code $vu0Code --out $newOutput
```

Die Eingaben müssen den Hashes in `manifest.json` entsprechen; der Ausgabeordner
muss neu sein. Eingabe-, Form- und Ergebnisprüfungen enden vor der ersten Ausgabe.
Das Werkzeug erzeugt Core, ein Include, Patch und eine reine Quellquittung. Es
ändert seine Eingaben nicht und übersetzt oder startet nichts.

## Form

Beide Blöcke haben 13 Originalpaare mit durchgehend NOP-Lower und unterscheiden
sich nur in der Registerbelegung (0x88: vf4/5/6/7, 0xcd0: vf1/2/15/16):

- MULx A und Cn mit vf3x, dann ein Upper-NOP;
- MULAw/MADDAx/y/z/MADDw nach B (Matrix vf8–vf11);
- MULAx/MADDAy/z/MADDw nach D (vf12–vf14), mit E an Paar 11;
- Delay-NOP.

Bei sauberem Eintritt gibt es keinen Stall. Werte und Flags nutzen weiterhin den
VU0-Rechenhelfer `Ps2VuFmacCalculate`. Der Generator leitet den Endzustand ab:
Takt C+15, PC P+0x68, nextWriteSequence S0+11, Ready-/Latest-Tabellen. Die
Zulassung verlangt Unit0, gleiche Codewörter, gebundenen VU0-Code, codeSize 4096,
einen sauberen Zustand und Budget ≥ 15. Eine Ablehnung ändert keinen Zustand.

Die Quelle enthält AOT2 unverändert und ergänzt nur den Zweig für PC 0x88/0xcd0
und den privaten Diagnosezähler `form13AotHits`. Sie ändert weder VU1-Adapter
noch Runtime, öffentliche Header, Engine11-Konfiguration, EE-Planung oder
Gerätetakt.

## Berechnung bei normalen Größenordnungen

[`normal_vector_arithmetic.patch`](normal_vector_arithmetic.patch) setzt
auf `form13_simd.cpp` aus dem geprüften SIMD-Paket auf.
Die Eingabedatei hat SHA-256
`ef205c31dd5c4a34a30f94e82eff1ebd0d6d4b92516d97ab71015a66332a494a`.
Die Ausgabe mit LF hat SHA-256
`593a48d952d7e7e0317b4d80904b80811b54f505f1bdf49c1f1875ad58c66d09`.

Der schnelle Körper erkennt die beiden vollständigen Schrittfolgen und
prüft alle gelesenen Eingaben. Ein Exponent von null wird zu vorzeichenrichtigem
Null normalisiert. Für übrige Exponenten von 96 bis 157 bleiben auch kleinste
nichtnullige Summen und größte Produkte im normalen binary32-Bereich.
Die getrennten Multiplikationen und Additionen laufen mit bestehender
Rundung zur Null und `/fp:strict`. MAC, STATUS und der letzte ACC-Wert
folgen der bisherigen Schrittfolge. Andere Eingaben behalten denselben
binary64-Körper. Der Aufrufer verbucht weiterhin 15 Gastzyklen.

Die zwei Millionen synthetischen Fälle, 61.164 gespeicherten Spielaufnahmen
und 38 vollständigen VU0-Endpunkte stimmen. Der native ABBA mit dem
Core des aktuellen Spiel-Links ergibt bei `0088` und `0cd0` jeweils
300 auf 200 ns pro Aufruf bei 100-ns-Uhrauflösung.

## Schneller Einstieg nach einem VU0-Reset

`extract_vu0_code.py` liest aus der eigenen entpackten Europa-Datei
`SCES_536.42` vierzehn MPG-Pakete und erzeugt das geprüfte VU0-Image
für `make_vu0_form13_aot.py`. Eine bestehende Ausgabe wird geschützt.

```powershell
python -B tools/recomp/vu0_form13_aot/extract_vu0_code.py $elf $vu0Code
```

Für das lokal baubare Clean-Entry-Include führt ein Befehl die
Extraktion, die geprüfte Erzeugung und die Patches des Includes aus.

```powershell
python -B tools/recomp/vu0_form13_aot/generate_clean_form13.py --elf $elf --out local/tmp/form13_neu
```

Die Standardausgabe entspricht dem geprüften Form13-Titelvergleich.
Seine Core-Hälfte von `runtime_form13_clean_entry.patch` wird beim
Core-Bau separat angewendet. Für das Include der aktuellen
Windows-Vorschau `--variant simd` angeben.

Auf das erzeugte Include folgen die Patches
`runtime_bundle/ps2_vu0_form13.inc.patch`,
`render_delivery/ps2_vu0_form13.inc.patch` und
`form13_simd_overlay.patch` in dieser Reihenfolge.
`runtime_form13_clean_entry.patch` wird anschließend auf Core und Include
gemeinsam angewendet. Die Quell- und Patch-Hashes stehen in
`runtime_form13_pins.json`. Für bytegenaue LF-Quellen den Patch mit
`git -c core.autocrlf=false -c core.eol=lf apply --no-index` im lokalen
Arbeitsverzeichnis anwenden.

Ein einzelner direkter Aufruf an PC 0x88 oder 0xcd0 kann nach dem Reset die
erneute Pipelineprüfung überspringen. Fortsetzungen und spätere
Eintrittsversuche prüfen den aktuellen Pipelinezustand. Die Form13-Rechnung
und Gastzyklen bleiben gleich. Die beiden Kontroll- und Testläufe bis Feld
7600 halten je 37 exakte Prüfdateien und 6.812 DMA1-Aufträge.
