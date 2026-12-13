# PCSX2-Grafikbridge und microVU

Diese Staging-Wurzel enthält Quellarchive und Baurezepte für
`ae3_pcsx2_gs_raw_stream.dll`, `ae3_microvu.dll` und
`ae3_microvu_exact_c20_madd.dll`. Die Prüfsummen der vorhandenen DLLs,
der Buildbelege, der Quellvarianten und der Lizenztexte stehen
in `../source-components.json`.

`source/archives/pcsx2.tar.gz` enthält den gepinnten PCSX2-Quellbaum
`8552a8983835612169a05398dac97b58c38bd983` ohne das unbenutzte
Verzeichnis `3rdparty/winpixeventruntime`. Die vorhandenen GS- und
microVU-Builds führen WinPix nicht als Eingabe. Originalarchiv, ausgelassene
Dateien und Änderungen in den beiden Staging-Manifesten sind im Quellenbeleg
aufgeführt. Alle übrigen Dateiinhalte und die fünf weiteren Quellarchive
sind unverändert.

In einer Windows-x64-Entwicklerkonsole mit MSVC 14.44.35207, Windows SDK
10.0.26100.0, Python 3.11+, CMake und Ninja aus diesem Ordner starten.

```powershell
python -B source/gs/build.py --archives source/archives --out gs-release-build
python -I -B source/microvu/build.py --archives source/archives --out microvu-build
```

Der Quellenbeleg bindet die aktuellen DLLs an die Buildnachweise zur
Pfadbereinigung. Die Binärdateien wurden aus den vollständigen gepinnten
Archiven gebaut. Beim gefilterten Archiv sind alle 2.518 verbliebenen
Dateien bytegleich. Die GS-Quellzusammenstellung aus diesem Archiv ist
geprüft. Ein DLL-Neubau aus der gefilterten Variante steht noch aus.
