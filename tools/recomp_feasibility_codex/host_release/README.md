# Host-Quellen für den lokalen Release-Lauf

## Werkzeuge und Startpunkt

Der geprüfte Build verwendet Visual Studio 2022 Build Tools mit dem
x64-MSVC-Toolset **14.44.35207** und Windows SDK **10.0.26100.0**.
In der x64-Entwicklerumgebung müssen `cl.exe` und `lib.exe` aus
diesem Toolset im Suchpfad stehen. `runtime/manifest.json` nennt ihre
erwarteten SHA-256-Werte. Host, Runner und UI prüfen die Compilerbytes
beim Build. `Get-Command cl.exe, lib.exe` zeigt die gewählten Pfade.
CMake, Ninja, Git und Python ab 3.11 werden ebenfalls benötigt.
Der FFmpeg-Bau nutzt Bash und GNU Make aus der x64-Umgebung.

Der [Quellcache des Recompilers](../pal_recompiler/README.md#quellcache)
liefert `$ps2recomp` und `$toolCheckouts`. Für die aktuelle Vorschau
die Studio-F-Assembly und den Link mit FFmpeg 8.1 verwenden.

## Host-Replay

Der Replay erzeugt den Host-Quellbaum aus einem lokalen PS2Recomp-Checkout auf `2c5fbb93…`, den zwei konsolidierten Basispatches und den gepinnten Host-Patches. Alle Eingabe- und Zielprüfsummen stehen in `manifest.json`. Die Pfade der Patches sind relativ zur Lieferung. Der Replay verwendet bei Git ausschließlich den lokalen Checkout und erzeugt einen neuen Ausgabeordner.

## Replay

Der Replay verwendet standardmäßig die beiden Basispatches aus
`base/`. `--base-patches` erlaubt einen anderen Ordner mit denselben
geprüften Dateien. Der neue Ausgabeordner liegt unter `local/`.

```powershell
python -B tools/recomp_feasibility_codex/host_release/replay.py --upstream $ps2recomp --out local/tmp/host_release_neu
```

Der normale Lauf braucht weder Runner noch historische Compilerantworten. `verification.json` enthält zwölf Host-Quellpins und neun Pins für die DLL-Pfadbehandlung. Der Windows-Host sucht beide microVU-DLLs neben seiner EXE. Ein separater, privater Referenzbeleg kann mit `--reference <Beleg> --reference-root <ursprünglicher-Worktree>` zusätzlich den historischen Compile-Quellstand der ersten zehn Dateien vergleichen. Diese Option liest die Quellprüfsummen aus dem privaten Beleg und bindet für den Vergleich die früheren Include-Pfade zurück.

`PS2X_RESEARCH_GS_QUEUE_DEPTH1024=1` wählt beim Start des lokalen
Worker-Versuchs 1.024 Kommando-Plätze. Für Uploads gelten 32 MiB.
Paket 21 verwendet 256 Plätze. Paket 22 aktiviert 1.024 Plätze im
Vorschauprofil.

Die objektspezifischen Suchpfade des Hostarchivs stehen in `runtime/manifest.json`. Die portable microVU-Engine hat eine eigene Quelllieferung. Die D3D11-Bridge führt ihre Auflösung in einem getrennten Patch. [D3D11-Vorschau](../gs_pipelined_presentation_codex/README.md)

Die Option `--mapped-controller` ergänzt den separat gebauten
Controller-Kandidaten. Ein eindeutig aktiver Controller kann einen
untätigen Controller ablösen, etwa wenn ein virtuelles Pad den ersten
Slot belegt. Der Test mit simulierten Geräten prüft auch Hotplug und
Fokus. Ein echter Controller-Test steht aus. Die Quellquittung führt
die drei Controller-Dateien unter `mapped_controller_sources`.

## Speicherkarte unter Windows

Der Host-Replay prüft unter `raw8_host_sources` den Windows-Kartenpfad
und die beiden Kopien des gemeinsamen IOP-Headers. Das IOP-Baurezept
wendet den dazugehörigen Patch für die SIO2-Auftragsbindung an.
Bei einer Vorschau mit `PS2X_RESEARCH_MC_SYNC_RPC=1` bindet der
Launcher die Quittung an die konkrete Arbeitskarte und prüft das
Raw8-Dateisystem vor der Übernahme ins Spielerprofil. Der Kartentest
belegt einen erfolgreichen Zeitlimitstopp und verweigert die Übernahme
nach einem erzwungenen Flush-Fehler. Der frische Link besteht die
Speicherprobe mit bytegleicher Karte und Quittung. Die Laufzeitvorlage
prüft 101 Dateien. Das Vorschauprofil aktiviert die Bündelung nach
den regulären Fensterschluss-Tests mit vorhandener und frisch
formatierter Karte. Die Paketprüfung verlangt die passende
Quittungsschnittstelle im Runner und den mitgelieferten Kartenprüfer.

## VU0-Quellen für die aktuelle Vorschau

`prepare_vu0.py` erzeugt die Includes für Form13, Matrix und
Hotblöcke, den Kontrollheader und `form13_normal_only.cpp` aus
der eigenen PAL-ELF. `$core` zeigt auf den für diesen Host
vorgesehenen `ps2_vu1_core.cpp`.

```powershell
python -B tools/recomp_feasibility_codex/host_release/prepare_vu0.py --elf $elf --core $core --out local/tmp/host_release_vu0
```

Der private Ausgabeordner enthält fünf Build-Eingaben mit Hashbeleg.
Die Form13-Vorlage enthält die generische SSE-Arithmetik. Die belegten
Register, Operanden und Rechenschritte entstehen aus dem VU0-Bild.
Das erzeugte C++ und die ausführbaren COFF-Sektionen des Einzelbaus
sind bytegleich mit den bisherigen Dateien. Bei der Basis ohne
eingebetteten Form13-Körper benennt `regenerate_form13` in der
Replay-Quittung den Pfad für das lokal erzeugte C++.
Für den Windows-Quellbuild kann der Replay mit `--without-static-vu1`
den geprüften alternativen `ps2_vu1_core.cpp` vorbereiten. Seine
Quellquittung enthält `PS2X_DISABLE_VU1_STATIC_AOT=1`. Diese Definition
gilt für das Core-Objekt unter `ae3_objects/ps2_vu1_core/d07`. Es lässt
16 statische VU1-Includes aus lokalen Aufnahmen weg. Die übliche
microVU-Ausführung und der vorhandene Interpreter für Rückfälle
bleiben aktiv. Die Option ist unabhängig von `--mapped-controller`.
Ein nativer Annahme- und Rückfalltest reproduzierte die Endzustände.
Im Spiel stimmen beide 7.600-Felder-Kandidaten mit der frischen
Kontrolle überein, einschließlich 7.008 DMA1-Worker-Aufträgen je Lauf.
[Feldmessung und Volltest](../../../docs/TEMPO.md#windows-quellbuild-ohne-private-vu1-standblöcke)

## Die drei Kernel-Lookup-Quellen

`prepare_copied_lookups.py --source-only` gewinnt beide Lookup-Routinen
und den gemeinsamen Provider aus derselben eigenen PAL-ELF. Die
historischen Savestate- und Buildbelege der Forschung sind dafür
entbehrlich. Der Recompiler muss exakte Funktionswörter, beide
Einstiege pro Routine und die erwarteten Quellhashes liefern. Die
aktuelle lokale CLI und die historische CLI erzeugen dieselben drei
Dateien. Der Einzelbau mit dem rekonstruierten Host liefert dieselben
ausführbaren COFF-Sektionen wie die bisherigen drei Objekte. Die
Ausgabe bleibt unter `local/`.

Der gemeinsame lokale Link ersetzt die drei Lookup-Objekte und
Form13-SIMD. Er hält alle 25.899 Exporte und startet aus einem Paket
mit 119 geprüften Dateien. Sein sichtbarer Kaltstart bis F2999 liefert
das bytegleiche 1.024 × 1.024-Sprachwahlbild und eine neue private
Paketkarte. Der Test umfasst einen PC und eine Minute ohne Eingabe.
Belege im Tempo-Worktree unter
`local/tmp/release_seed_compile_codex1/disc_rebuild_preview1/receipt.json`
und `local/tmp/release_pal_disc_rebuild1/preview/session-md4uvohw`.

Ein weiterer lokaler Link verwendet dieselben Objekte und lässt die
Forschungs-DEF und ihre Import-Library-Optionen weg. Die 31 mit dem
Paket geprüften DLLs beziehen keine Imports aus der Runner-EXE.
Der Kandidat hat null PE-Exporte und zeigt das bytegleiche
Sprachwahlbild bei F2999. Die Prüfung deckt einen Kaltstart mit
frischer Paketkarte ab. Beide Vergleiche bis F7600 liefern je
37 exakt gleiche RAM-, Spieler-, Eingabe- und Bilddateien sowie
die erwarteten DMA1-Arbeiten. Belege in
`local/tmp/release_seed_compile_codex1/disc_no_export1`,
`local/tmp/release_pal_no_export1/preview/session-lzqw_iu2` und
`release_disc_no_exports_full1/result.json` im GS-/VU1-Testordner.

```powershell
$local = (Resolve-Path -LiteralPath 'local').Path
python -B tools/recomp_feasibility_codex/prepare_copied_lookups.py --source-only --elf $elf --recompiler $recompiler --local-root $local --output (Join-Path $local 'lookup-sources')
```

Die Liste `additional_runtime_sources` im Bericht enthält die drei
Compilerquellen. Die zwei ebenfalls erzeugten Registry-Dateien gehören
nicht in den Host-Link. Die beleggebundene Option `--copied-lookups`
des Forschungslinkers verwendet weiterhin ihren eigenen Bericht.

## IOP-Archiv aus Quellen

`iop/build_iop.py` baut die 33 IOP-Objekte in der bisherigen
Archivreihenfolge aus dem von `replay.py` erzeugten Host-Quellbaum.
Das Manifest bindet die Quell- und Headerbytes. Zwei Patches stellen
die aktiven Fassungen her. Elf Objekte verwenden die belegte
SIO2-Headerfassung aus der Basis. Der Build übernimmt die Compiler-
und Bibliothekswerkzeuge der x64 Visual Studio Developer Shell.
Die Quittung enthält ihre geprüften Hashes und alle Objektdateien.

```powershell
python -B tools/recomp_feasibility_codex/host_release/iop/build_iop.py --base $hostSource --out local/iop-build
```

Der Quellbau stimmt in allen 14.824 ausführbaren COFF-Sektionen
mit dem aktiven Archiv überein. Je 24 native Lifecycle-Runden
liefern bytegleiche Ausgaben. Die Spielprüfung mit dem neu
archivierten IOP folgt. Lokaler Beleg im Tempo-Worktree unter
`local/tmp/castle_b_switch_sol3/iop_release_delivery1_build_check`.

## Abhängigkeiten und microVU

`deps/prepare_host_deps.py --archives $archive --out local/host-deps`
zieht die Windows-Header, FFmpeg-DLLs und Importbibliotheken aus vier
lokalen, gepinnten Archiven. Die Ausgabe dient als `--deps` für den
Hostbau. URLs, Herkunft, Versionen und die vorhandenen Lizenzdateien
stehen im Manifest. Für das verwendete FFmpeg-Binärarchiv fehlt der
vollständige Satz an Lizenztexten für eine Weitergabe. Für den
lokal gebauten MPEG-2-Pfad extrahiert `--without-ffmpeg` nur die
geprüften UI-Eingaben.

`microvu/build.py --archives $vuArchives --out local/microvu-build`
baut beide DLLs aus der gepinnten PCSX2-Quellbasis. Im nativen
Vergleich stimmen elf Arena-Gruppen, drei Schloss-Endzustände und
der erwartete Überlauf-Rückfall. Im Hostbau binden
`--microvu-primary <DLL>` und `--microvu-secondary <DLL>` jeweils
Größe und Prüfsumme der neu gebauten Bibliothek. Beide Spielvergleiche
bis F7600 mit dem neu gebauten Host, IOP, GS und microVU stimmen in
je 37 Dateien exakt. Der Beleg liegt im Tempo-Worktree unter
`local/tmp/release_seed_compile_codex1/portable_microvu_full2/result.json`.

## Windows-Hostarchiv aus Quellen

`runtime/build_host_archive.py` baut die 59 Host-Objekte in der bisherigen
Archivreihenfolge. Das Manifest prüft die exakten Quellen und Header. Die
fünf Eingabewurzeln enthalten den mit `replay.py --mapped-controller
--without-static-vu1` vorbereiteten Host, den lokal erzeugten VU0-Code,
die drei Kernel-Lookup-Quellen, die beiden erzeugten EE-Header und die
Header der externen Abhängigkeiten. Die Pfade können unabhängig gewählt
werden. `--prepare-only` prüft die Quellen und schreibt die
Compiler-Aufrufe.

```powershell
python -B tools/recomp_feasibility_codex/host_release/runtime/build_host_archive.py --base $hostSource --generated-vu0 $vu0Sources --lookups $lookupSources --generated-ee $eeHeaders --deps $dependencyHeaders --out local/host-build
```

Der vollständige Vergleichsbau aus verschobenen Quellwurzeln stimmt in
54.055 ausführbaren COFF-Sektionen und allen 59 Include-Sätzen mit dem
aktiven Archiv überein. Der gemeinsame Spieltest mit dem neuen IOP und
der neu gebauten GS-DLL folgt. Lokaler Beleg im Tempo-Worktree unter
`local/tmp/host_archive_portable_title1/relocated1/build`.

## Lokaler EE-Compiler

`prepare_ee_sources.py` leitet die Compiler-Eingaben aus der eigenen
PAL-ISO ab. Dazu braucht es den gepinnten lokalen PS2Recomp-Checkout,
die fünf lokalen Abhängigkeiten aus `pal_recompiler/manifest.json`
und eine x64-Entwicklerumgebung für Visual Studio. Der neue Ausgabeordner
unter `local/` enthält pro Schritt ein Log. `--prepare-only` prüft
den Boot-Eintrag und die ELF und zeigt die Befehle, ohne Ausgabedateien
anzulegen. Wer die passende PAL-ELF schon lokal extrahiert hat, kann
sie über `--elf` direkt angeben.
Für den anschließenden Ninja-Objektbau werden Visual Studio 2022
Build Tools am Standardpfad mit dem dort installierten Ninja verwendet.

```powershell
python -B tools/recomp_feasibility_codex/host_release/prepare_ee_sources.py --iso $iso --upstream $ps2recomp --deps $toolCheckouts --out local/prepared-ee
$generated = 'local/prepared-ee/final/generated'
```

Der Ablauf aus dem separat entpackten Quellarchiv hat mit der PAL-ISO
den Recompiler frisch gebaut und alle 13 synthetischen CLI-Prüfungen
bestanden. Eine falsche Region und eine falsche ELF wurden ohne
Ausgabeordner abgewiesen.
Die 25.484 erzeugten Dateien entsprechen in Größe und Prüfsumme den
Compiler-Eingaben der geprüften Vorschau. Die Dispatch-Tabelle enthält
388.093 Adressen für 25.481 Funktionsquellen.
Die CMake-Konfiguration aus dem entpackten Archiv liefert bei allen
25.483 Ninja-Kanten einschließlich PCH dieselben Quellen und
Compileroptionen wie der geprüfte Spielbuild.

Der vollständige PAL-Compilerordner enthält auch die beiden aus der
eigenen Disc übersetzten Körper für die Geräteauswahl. Der kompakte
EE-Makroheader entsteht aus dem portablen Host-Quellbaum. Der
Vorbereitungslauf bindet den bytegleichen Header und zählt 25.476
Quellen einschließlich Registry.

```powershell
python -B tools/recomp_feasibility_codex/host_release/prepare_ee_macros.py --host-source $hostSource --out local/ee-macros
python -B tools/recomp_feasibility_codex/compile_generated.py --generated $generated --upstream $hostSource --runtime-macros local/ee-macros/ps2_runtime_macros.h --generator Ninja --pch --no-runtime-logs --parallel 2 --out local/ee-build --run
```

Der Compiler legt mit PCH 25.477 Objekte an. Die PAL-Gerätetabellen
bereitet [die EE-Assembly](../pal_first_delta/README.md#geräteauswahl-im-original-pausenmenü)
vor. Beim Vergleich der 25.555 Compiler-Eingaben mit dem
vorigen Vollbau ändern sich die beiden Menükörper, die Registry und
eine IOP-Headerdeklaration. Die Ninja-Abhängigkeitsliste des
EE-Baus enthält diesen IOP-Header nicht.

Der vorherige vollständige PCH-Bau mit `--parallel 4` brauchte
auf dem Entwicklungsrechner rund 39 Minuten aktive Ninja-Zeit
über zwei Abschnitte. Der jüngste serielle Bau brauchte 110
Minuten. Die Zahl variiert mit CPU und Last. Ein unterbrochener
Lauf lässt sich nach erneuter Eingabeprüfung mit
`python -B tools/recomp_feasibility_codex/resume_generated.py --out local/ee-build --run`
fortsetzen. Belege im Tempo-Worktree unter
`local/tmp/release_seed_compile_codex1/{release_full_compile1,release_final_ee_compile1}`.

## Runner, Fensterelemente und Link

Der Bau der drei Runner-Objekte verwendet den portablen Host-Quellbaum,
die versionierte Startquelle und die vorbereiteten Abhängigkeiten.
Die drei UI-Archive entstehen aus den gepinnten Raylib-, ImGui- und
rlImGui-Quellen. Der Raylib-Bau übernimmt die getestete Korrektur für
das Schließen der Audioausgabe.

```powershell
python -B tools/recomp_feasibility_codex/host_release/runner/build_runner_objects.py --base $hostSource --tools tools/recomp_feasibility_codex --deps $dependencyHeaders --out local/runner-objects
python -B tools/recomp_feasibility_codex/host_release/ui/build_ui_archives.py --archives $archive --out local/ui-build
python -B tools/recomp_feasibility_codex/host_release/link_windows.py --ee-build $eeBuild --entry-objects local/runner-objects --host $hostLib --iop $iopLib --raylib $raylibLib --imgui $imguiLib --rlimgui $rlimguiLib --ffmpeg local/ffmpeg-mpeg2/installed/bin --ffmpeg-mpeg2 --studio-f --out local/runner-link
```

Der native Vergleich umfasst 3.421 gleiche ausführbare Sektionen
für die Runner-Objekte und 8.133 gleiche Sektionen in den UI-Archiven.
Die Linkvorbereitung verwendet das vollständige Ninja-Objektziel mit
25.482 EE-Objekten einschließlich der fünf White-Bausteine.
Vor dem EE-Bau den PAL-Stand mit dem korrigierten Pausenmenü und
[`--white-boss-sources`](../pal_first_delta/README.md#übergang-zum-weißen-affen)
assemblieren. Der Link prüft die Quellprüfsummen und Symbole.
Der Quellbau vom 03.12. kompilierte vor dieser Ergänzung
25.477 EE-Objekte in einem neuen Ordner und linkt die EXE mit den
lokal gebauten Hostarchiven. Sie hat null PE-Exporte und hält beide
Vergleiche bis F7600 mit je 37 exakten Dateien. Beleg im Tempo-Worktree
unter `local/tmp/release_seed_compile_codex1/portable_fresh_direct_full1/result.json`.

Für die Studio-F-Vorschau zusätzlich die [Studio-F-Assembly](../pal_first_delta/README.md#roter-roboter-in-studio-f)
verwenden und beim Link `--studio-f` übergeben. Dieser Vollbau umfasst
25.483 EE-Objekte. Die Kompilation lief in einem eigenen Ninja-Ordner
von 1 bis 25.483 durch und verwendet dieselbe PAL-Quellprüfung. Der
Linkbeleg der aktuellen Vorschau und das Compilerprotokoll liegen im
Tempo-Worktree unter `local/tmp/studio_f_portable_codex1`.

## Windows-Vorschau zusammenstellen

`stage-built` erzeugt die Laufzeitvorlage direkt aus Runner, Grafik-DLL,
Shadern und den lokal gebauten Abhängigkeiten. Das vorbereitete
PAL-Profil liegt daneben in `preview_profile.json`. Es aktiviert Ton,
die Controller-Zuordnung und das PC-Einstellungsmenü.
Mitgelieferte PCSX2- und FFmpeg-Quellbelege müssen zu den tatsächlich
gebauten DLLs passen. `stage-built` prüft ihre Binäridentitäten vor
dem Kopieren der Paketdateien.
Der optionale Ordner `--licenses` wird unter `runtime/licenses`
in das Paket und dessen Prüfliste übernommen. Für FFmpeg passen die
drei Bibliotheken je Fassung zur EXE. Beide geprüften Fassungen
7.1 und 8.1 werden akzeptiert. `verify --root` prüft fertige
Pakete und Laufzeitvorlagen vor dem Disc-Import.

Für die Vorschau aus dem aktuellen Quellbau stellt
`licenses/stage_licenses.py` die Lizenzablage aus den tatsächlichen
Bauausgaben zusammen. Die Datei hinter `--inputs` enthält die
folgenden Pfade. Relative Pfade beginnen im Ordner der JSON-Datei.

| Schlüssel | Eingabe |
| --- | --- |
| `tools` | `tools/recomp_feasibility_codex` |
| `host_receipt`, `link_receipt` | `receipt.json` des Hostarchivs und des Windows-Links |
| `ps2recomp_checkout` | Lokaler Checkout auf dem gepinnten Upstream-Commit |
| `ui_archives`, `ui_receipt` | Verzeichnis der UI-Quellarchive und Quittung der drei UI-Bibliotheken |
| `pcsx2_archives`, `gs_release_build` | Verzeichnis der gepinnten GS-Quellarchive und Ausgabe von `source_build/build.py` |
| `microvu_build` | Ausgabe von `microvu/build.py` mit `result.json` |
| `ffmpeg_source`, `ffmpeg_build` | Gepinntes FFmpeg-Archiv und Ausgabe mit `build_receipt.json` |

Der Stager prüft die Quellarchive, Buildbelege, sechs DLLs und den
Runner. Der Paketstarter bindet den Runner und die DLLs erneut an
die Lizenzablage.

```powershell
$releaseTools = 'tools/recomp_feasibility_codex/host_release'
python -I -B "$releaseTools/licenses/stage_licenses.py" --inputs local/release-inputs.json --out local/runtime-licenses
python -I -B tools/recomp_release_preflight.py stage-built --runner $runner --graphics $gsBridge --resources $gsResources --dll-dir $ffmpegBin --dll-dir $microvuPrimary --dll-dir $microvuSecondary --profile "$releaseTools/preview_profile.json" --licenses local/runtime-licenses --root local/windows-runtime
python -I -B tools/recomp_release_preflight.py verify --root local/windows-runtime
python -B tools/import_disc.py $iso --package-output local/windows-vorschau
python -I -B tools/recomp_release_preflight.py attach-disc --runtime-root local/windows-runtime --root local/windows-vorschau
python -I -B local/windows-vorschau/recomp_release_preflight.py launch
```

Nach dem lokalen Bau der Laufzeitvorlage unter `local/windows-runtime`
öffnet `tools/start_preview.cmd` bei der ersten Einrichtung die
Dateiauswahl für die eigene PAL-ISO. Fehlt die Laufzeitvorlage,
nennt der Starter den erwarteten Ordner und die Bauanleitung.
Der neue Spielordner
`local/windows-preview` enthält anschließend die lokal importierte
Disc und eine eigene Karte. Beim nächsten Start verwendet der
Starter diesen Ordner wieder. Die Programme akzeptieren auch
`--iso`, `--root` und `--runtime-root` für andere lokale Pfade.
`--prepare-only` richtet die Vorschau ein und prüft sie ohne Spielstart.
Die Einrichtung benötigt Python ab 3.11, das in `requirements.txt`
gepinnte `pycdlib` und die [Microsoft Visual C++ v14 Redistributable für x64](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist/).
Die Python-Abhängigkeit vor dem ersten Start im Projektordner mit
`python -m pip install -r requirements.txt` installieren.
Vor dem großen Disc-Import
prüft sie die lokale Laufzeitvorlage, die Windows-C++-Laufzeit und
den freien Platz für Disc-Daten und Laufzeit.
Die Vorschau startet mit doppelter interner Renderauflösung.
Mit `--resolution-scale 1`, `2` oder `3` lässt sie sich beim
Spielstart wählen. Das Bildseitenverhältnis wird separat im
Originalmenü zwischen 4:3 und 16:9 gewechselt.

Für einen gezielten Diagnoselauf schaltet `tools/start_preview.cmd --capture-pad`
die lokale Aufzeichnung der vom Spiel abgefragten Padwerte ein. Beim
regulären Schließen steht die CSV unter
`<Sitzung>/sandbox/host/research_live_pad_samples.csv`. Der Starter zeigt
den Pfad nach erfolgreichem Export an. Die Aufzeichnung umfasst bis zu
262.144 Abfragen. Eine verkürzte Aufzeichnung wird im Protokoll markiert.

```powershell
python -B tools/recomp_feasibility_codex/capture_to_pad_plan.py $session --out local/diagnose.pad
```

Der Konverter prüft den Abschlussbeleg, die Nummerierung und die Werte.
Unterschiedliche Abfragen im selben Gastfeld passen nicht in das
feldbasierte Band. Der Konverter meldet dann das betroffene Feld.

Mit der PAL-ISO und der FFmpeg-8.1-Vorlage prüft diese Einrichtung
190 Dateien. Die Gegenproben lehnen ein ungültiges Image und das
Übernehmen einer anderen ISO in einen vorhandenen Spielordner ab.
Die Abbruchlogik der Dateiauswahl wurde separat ohne Fenster geprüft.

Die Laufzeitvorlage enthält den lokal aus der PAL-ELF erzeugten Spielcode.
Der eingerichtete Spielordner enthält zusätzlich Disc-Daten,
Speicherkarten und Sitzungsprotokolle. Beide Ordner sind für lokale
Tests bestimmt. Vor einem öffentlichen Export die explizit ausgewählten
Quell- und Werkzeugdateien aus Git und die zugehörigen Lizenzdateien
prüfen. `verify --root` ist die Integritätsprüfung eines lokalen Pakets.
Das lokale Quell-ZIP lässt sich mit `python -B tools/check_source_export.py
`--archive <ZIP> --selection <Pfadliste>` prüfen. Die Pfadliste nennt je
Zeile eine ausdrücklich ausgewählte Git-Datei. Geprüft werden der
exakte ZIP-Inhalt, reguläre Dateieinträge, UTF-8-Quelltext und typische
Spuren privater Dateien. Herkunft und Lizenzunterlagen sind eine eigene
Prüfung.

Der lokale Test erzeugt 113 Laufzeitdateien. Der Import aus der eigenen
PAL-ISO fügt die sechs Disc-Eingaben hinzu. Alle 119 Dateien und die
Startvorbereitung sind auch mit dem vollständigen Quellbuild geprüft.
Das lokale Paket liegt im Tempo-Worktree unter
`local/tmp/release_pal_fresh1/preview`. Der sichtbare Start liefert
bei F2999 dasselbe Sprachwahlbild in 1.024 × 1.024, endet regulär
und legt eine eigene Paketkarte an.

Die schlankere lokale Vorschau verwendet die MSVC-Ausgaben
`avcodec-62.dll`, `avutil-60.dll` und `swscale-9.dll` aus FFmpeg 8.1.
Aktiv sind der MPEG-2-Decoder, der MPEG-Video-Parser und swscale.
Der Quellbau läuft im x64-MSVC-Entwicklerkontext mit Bash und GNU Make.
Die Eingabe `ffmpeg-8.1.tar.xz` liegt im Paket unter
`runtime/licenses/ffmpeg/` und wird beim Bau per SHA-256 geprüft.

```bash
bash tools/recomp_feasibility_codex/host_release/deps/build_mpeg2_msvc.sh ffmpeg-8.1.tar.xz local/ffmpeg-mpeg2
```

Die Header liegen danach unter `installed/include`, die DLLs und
Importbibliotheken unter `installed/bin`. Nach erfolgreicher Installation
bindet `build_receipt.json` das Quellarchiv, das Bauskript, alle drei DLLs
und ihre Importbibliotheken über Größe und SHA-256. Der Beleg verwendet
relative Dateinamen. Für einen frischen Hostbau
nimmt `build_host_archive.py --ffmpeg-mpeg2 local/ffmpeg-mpeg2/installed`
die 31 geprüften 8.1-Header. Der Build benötigt dazu die mit
`prepare_host_deps.py --without-ffmpeg` vorbereiteten UI-Eingaben.
Im Quellvergleich stimmen alle 59 Compiler-Aufrufe mit dem
geprüften 8.1-Plan überein. Der native MPEG-Neubau aus diesem
Plan reproduziert alle 240 effektiven Includes und 1.931
ausführbaren COFF-Sektionen. Beleg im Tempo-Worktree unter
`local/tmp/ff81_direct_cli_codex1/native_component_result.json`.
Für einen vorhandenen Hostbau tauscht der Archivhelfer das
MPEG-Objekt im x64-Entwicklerkontext aus.

```powershell
python -I -B tools/recomp_feasibility_codex/host_release/runtime/rebuild_mpeg_archive.py --host local/host-build --ffmpeg local/ffmpeg-mpeg2/installed --out local/host-mpeg2
```

`link_windows.py` akzeptiert danach `--host local/host-mpeg2/ae3_research_runtime.lib`
und `--ffmpeg-mpeg2 --ffmpeg local/ffmpeg-mpeg2/installed/bin`.

Der neue Link ersetzt ein MPEG-Objekt im Hostarchiv. Die anderen
58 Mitglieder und die direkten Link-Objekte bleiben unverändert.
Der Archivhelfer reproduziert 1.931 ausführbare Sektionen des
geprüften MPEG-Objekts bytegenau.
Alle vier synthetischen Testbilder werden dekodiert und in RGBA
gewandelt. Die maximale Kanalabweichung zu 7.1 beträgt 2 von 255.
Der Frischstart zeigt den Feuerfilm und die Charakterwahl. 2.035
Pad-Zeilen und beide F7600-Läufe mit je 37 Dateien sind exakt.
Das lokale Paket unter `local/tmp/ff81p/preview` prüft 106 Dateien,
einschließlich der privaten Disc-Eingaben und des FFmpeg-Quellarchivs
mit Lizenztext und Zuordnung der DLL-Prüfsummen. Belege in
`local/tmp/ff81p/{preview_receipt.json,cold,gates}` im Tempo-Worktree.
Der sichtbare Paketstart endet nach einer Minute regulär bei F2999
und liefert dasselbe Sprachwahlbild wie das Paket mit FFmpeg 7.1.

## Basispatches für die Git-Übernahme

- **Teil 1** enthält Host-Runtime sowie PCSX2-SPU2 und BDEC/MPEG2-VLC. Die Quellhinweise zu PCSX2, GPL/LGPL, SIO2 und den MPEG2-Tabellen gehören mit den betreffenden Dateien zusammen.
- **Teil 2** enthält objektspezifische Headerkopien und den PCSX2-IDEC-Farbimport. Der Replay kennt zusätzlich die geprüfte Fassung ohne `form13_normal_only.cpp`. Die Fassung liegt lokal unter `local/tmp/form13_simd_release_codex1/host_base_without_form13` im Tempo-Worktree.
- Die geprüften Patchpfade enthalten keine IRX-, ELF-, ISO- oder Binärdateien. Die 20 bekannten spielabgeleiteten VU-Includes und die drei lokal erzeugten Lookup-Objekte sind in den Basislieferungen ausgelassen. Der private Core-Compile führt außerdem `ps2_vu0_hot_blocks.inc` separat.

Die mitgelieferte Variante von Teil 2 erzeugt Form13 lokal aus der eigenen PAL-ELF. Die Replay-Quittung nennt dafür den Pfad unter `regenerate_form13`.

## Pfadfreies IOP-Archiv

`iop/build_iop.py` übergibt jedem Objekt `/d1trimfile:` für den Quellbaum und den
Ausgabeordner und ruft `lib.exe` im Ordner `obj/` mit bloßen Objektnamen auf. Ohne
diese Änderung speichert das Archiv die absoluten Pfade seiner Objekte. Das Bauplan-
Manifest (`iop/manifest.json`) bleibt unverändert; nur Archiv- und Objekt-SHA-256
ändern sich. Der Zwei-Quellcohorten-Plan mit 33 Objekten und die Include-Prüfung
sind unberührt. Hinweis: Der Plan setzt weiterhin `AGRESSIVE_LOGS` und
`PS2_RUNTIME_LOGS`, siehe die Regeln für den späteren Spielbuild.
