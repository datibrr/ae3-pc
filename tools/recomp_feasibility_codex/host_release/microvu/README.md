# microVU-Quelloverlay für Windows x64

Dieses Overlay baut die primäre `ae3_microvu.dll` mit PATH1-Ring und die
sekundäre `ae3_microvu_exact_c20_madd.dll` mit dem belegten E255-/FMAC-Pfad
aus derselben PCSX2-Quellbasis. Die Quelldateien und die benötigten Archive
sind über SHA-256 im Manifest gebunden.

Die vier Archivdateien aus dem Manifest in einen lokalen Ordner legen. In
einer Visual-Studio-x64-Entwicklerkonsole mit MSVC 14.44.35207 und Windows SDK
10.0.26100.0 werden Python ab 3.11, CMake ab 3.25 und Ninja benötigt.

```powershell
python -B .\build.py --archives "C:\Pfad\zu\Quellarchiven" --out "C:\Pfad\zum\neuen\Build"
```

Der Prüfnachweis `result.json` nennt relative DLL-Pfade, Größen, SHA-256,
Exporte und ABI-Versionen. Ein neuer Link erzeugt eigene PE-Metadaten. Für
einen Runner, der DLLs per SHA bindet, gelten die Werte des aktuellen Builds.

Die PCSX2-Quellbasis ist v1.7.4988, Revision
`8552a8983835612169a05398dac97b58c38bd983`. Lizenztexte und
Urhebervermerke bleiben bei den PCSX2- und Bibliotheksquellen erhalten.
