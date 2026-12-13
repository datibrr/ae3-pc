# Recompiler für die geprüfte PAL-Adresskarte

Das Rezept rekonstruiert den in `warm142` verwendeten PS2Recomp-Quellstand
aus dem öffentlichen Upstream-Commit `2c5fbb93…` und zwölf Hostpatches.
`manifest.json` enthält die Patchreihenfolge, vollständigen Hashes und
vorgegebenen Zeilenenden. Elf Patches liegen bereits in
`tools/recomp_feasibility_codex`. Der neue Patch erhält bei signierten
EE-Sprungbedingungen die 64-Bit-Registerbreite.

Die Befehle laufen vom Projektverzeichnis aus.

```powershell
$recipe = './tools/recomp_feasibility_codex/pal_recompiler/prepare_recompiler.py'
python -B $recipe --upstream ./external/PS2Recomp --output ./local/recomp-cli-source
```

## Quellcache

Für den eigentlichen Toolbuild eine x64 Visual Studio Developer PowerShell
mit CMake und Ninja verwenden. Die fünf Compiler-Abhängigkeiten stammen aus
gepinnten Git-Checkouts. Auf einem neuen Rechner aus dem Projektordner
einmal die folgenden frischen Pfade vorbereiten. Bei einem vorhandenen
passenden Checkout dessen Pfad direkt an das Build-Rezept übergeben.

```powershell
$recipe = './tools/recomp_feasibility_codex/pal_recompiler/prepare_recompiler.py'
$pins = Get-Content -Raw ./tools/recomp_feasibility_codex/pal_recompiler/manifest.json | ConvertFrom-Json
$ps2recomp = 'external/PS2Recomp'
$toolCheckouts = 'local/recompiler-deps'
$sources = [ordered]@{
    elfio = 'https://github.com/serge1/ELFIO.git'
    toml11 = 'https://github.com/ToruNiina/toml11.git'
    fmt = 'https://github.com/fmtlib/fmt.git'
    libdwarf = 'https://github.com/davea42/libdwarf-code.git'
    rabbitizer = 'https://github.com/Decompollaborate/rabbitizer.git'
}
New-Item -ItemType Directory -Force external, $toolCheckouts | Out-Null
git clone --no-checkout https://github.com/ran-j/PS2Recomp.git $ps2recomp
if ($LASTEXITCODE -ne 0) { throw 'PS2Recomp konnte nicht geklont werden.' }
git -C $ps2recomp checkout --detach $pins.upstream_commit
if ($LASTEXITCODE -ne 0) { throw 'Der gepinnte PS2Recomp-Commit fehlt.' }
foreach ($name in $sources.Keys) {
    $destination = Join-Path $toolCheckouts "$name-src"
    git clone --no-checkout $sources[$name] $destination
    if ($LASTEXITCODE -ne 0) { throw "Checkout für $name konnte nicht geklont werden." }
    git -C $destination checkout --detach $pins.tool_dependencies.$name.commit
    if ($LASTEXITCODE -ne 0) { throw "Der gepinnte Commit für $name fehlt." }
}
git -C (Join-Path $toolCheckouts 'toml11-src') submodule update --init --recursive
if ($LASTEXITCODE -ne 0) { throw 'Die gepinnten toml11-Submodule fehlen.' }
```

Der Build verwendet diese Checkouts offline und prüft beim Archivieren
die vollständigen gepinnten Baum-Hashes.

```powershell
python -B $recipe --upstream $ps2recomp --deps $toolCheckouts --output ./local/recomp-cli --build-tool
```

Dieser Schritt baut das Ziel `ps2_recomp` und ruft anschließend den vorhandenen
`test_body_ranges.py` für die synthetischen ELFs auf. Die Folgeeingaben für
`translate_body_map.py` liegen danach bei
`local/recomp-cli/admission/build_adapter/build_report.json` und
`local/recomp-cli/cli_tests/report.json`. Die Pfade zur eigenen PAL-ELF und zur
portablen Adresskarte kommen erst beim nachgelagerten Übersetzungsschritt hinzu.

Der lokale Nachbau vom 3. Dezember bestätigt alle 296 Dateien
des historischen Toolbaums und 3.172 Quelldateien seiner fünf
Abhängigkeiten. Der frisch gebaute Recompiler besteht alle 13
synthetischen CLI-Tests. Belege liegen unter `local/recomp-cli-release1/`.
Mit der geprüften PAL-Karte erzeugt dieses frische Tool aus der eigenen
Disc 25.440 C++-Funktionen. Die Übersetzung dauerte lokal 115 Sekunden.
Die beiden ausgewiesenen strikten Stopps und der vollständige Link
gehören weiterhin zur Spielprüfung. Der erzeugte Spielcode bleibt lokal.
Übersetzungsbericht `local/recomp-generate-release1/report.json`.

## Pfadfreier Toolbau

Der Toolbau übergibt `/d1trimfile:` für den Quellbaum und `deps/` über
`CMAKE_C_FLAGS` und `CMAKE_CXX_FLAGS`. Die Werte wiederholen die MSVC-Standardflags
von CMake (`/DWIN32 /D_WINDOWS`, bei C++ zusätzlich `/EHsc`); nur das Kürzen der
Pfade in `__FILE__` kommt hinzu. Der Code bleibt unverändert, die SHA-256 der EXE
ändert sich. Eine frisch gebaute EXE besteht dieselben synthetischen CLI-Prüfungen
(`cli_tests/report.json`) und trägt keinen lokalen Pfad mehr. Beim Ersetzen im
Prebuilt-Ordner `recompiler/ps2_recomp.exe` und dessen Manifest-Hash erneuern.
