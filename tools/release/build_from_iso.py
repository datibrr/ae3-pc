"""Aus der eigenen europäischen PS2-Disc (SCES-53642) die lokale Laufzeitvorlage bauen.

Ein Befehl führt den geprüften Quellbau aus host_release/README.md in fester Reihenfolge aus.
Alles, was aus ELF oder ISO entsteht, wird auf diesem Rechner erzeugt. Spielunabhängige
Fremdbinärdateien kommen geprüft aus dem Ordner --prebuilt. Ein unterbrochener Bau lässt
sich mit --resume fortsetzen. --dry-run zeigt alle Befehle, ohne etwas auszuführen.
"""

import argparse
from contextlib import contextmanager
from dataclasses import dataclass, field
import errno
from hashlib import file_digest
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import stat
import subprocess
import sys
from tempfile import TemporaryDirectory
import time

TOOLS = Path(__file__).resolve().parents[1]
PROJECT = TOOLS.parent
LOCAL = PROJECT / "local"
CODEX = TOOLS / "recomp_feasibility_codex"
HOST = CODEX / "host_release"
WORK = LOCAL / "release-build"
DEFAULT_HOST_SOURCE = PROJECT / "release/host-source"
DEFAULT_PS2RECOMP = PROJECT / "external/PS2Recomp"
sys.path[:0] = [str(TOOLS / "release"), str(TOOLS), str(CODEX)]
from compile_generated import (  # noqa: E402
    NINJA, VS_BUILD_TOOLS, msvc_environment_command, parse_msvc_environment, without_foreign_flags,
)
from release.package_identity import BUILD_ID_FIELD, GROUPED_TEST_MARKER, read_build_id  # noqa: E402
from resume_generated import RESUME_REBUILD_REQUIRED  # noqa: E402
from file_access import retry_locked, write_atomic  # noqa: E402
from toolchain import CMAKE_RELATIVE, MAX_ROOT_LENGTH, windows_path_length  # noqa: E402


TOOLSET = "14.44.35207"
WINDOWS_SDK = "10.0.26100.0"
VSWHERE = (Path(os.environ.get("ProgramFiles(x86)", "C:/Program Files (x86)"))
           / "Microsoft Visual Studio/Installer/vswhere.exe")
STATE_FILE = "state.json"
PREBUILT_MANIFEST = "prebuilt-manifest.json"
RECOMPILER = "recompiler/ps2_recomp.exe"
MICROVU_PRIMARY = "microvu/primary/ae3_microvu.dll"
MICROVU_SECONDARY = "microvu/secondary/ae3_microvu_exact_c20_madd.dll"
GS_DLL = "gs/build/ae3_pcsx2_gs_raw_stream.dll"
FFMPEG_BIN = "ffmpeg/installed/bin"
REQUIRED_PREBUILT = (
    RECOMPILER,
    "iop/ae3_research_iop.lib",
    "microvu/result.json", MICROVU_PRIMARY, MICROVU_SECONDARY,
    "gs/build_receipt.json", "gs/source/source_receipt.json", "gs/release_proof.json", GS_DLL,
    "ffmpeg/build_receipt.json",
    *(f"{FFMPEG_BIN}/{name}" for name in ("avcodec-62.dll", "avutil-60.dll", "swscale-9.dll",
                                          "avcodec.lib", "avutil.lib", "swscale.lib")),
    "ffmpeg-source/ffmpeg-8.1.tar.xz",
    "host-deps/deps_receipt.json",
    "ui-archives/raylib.zip", "ui-archives/imgui.zip", "ui-archives/rlimgui.zip",
)
REQUIRED_PREBUILT_FOLDERS = ("gs-resources", "pcsx2-archives", "ffmpeg/installed/include")
OPTIONAL_PREBUILT = {
    "runner-objects": ("ps2_log_fast.cpp.obj", "research_main.cpp.obj", "ps2_debug_panel.cpp.obj"),
    "ui": ("raylib.lib", "ae3_imgui.lib", "ae3_rlimgui.lib", "receipt.json"),
}
NINJA_PROGRESS = re.compile(rb"^\[(\d+)/(\d+)\]", re.MULTILINE)


MAX_JOBS = 32
GIB_PER_JOB = 2  # MSVC mit PCH braucht je Compilerlauf grob 1–2 GiB.


def physical_memory_gib():
    """Physischer Arbeitsspeicher in GiB (Windows), sonst None."""
    if os.name != "nt":
        return None
    import ctypes

    class MemoryStatus(ctypes.Structure):
        _fields_ = [("length", ctypes.c_ulong), ("load", ctypes.c_ulong),
                    ("total_phys", ctypes.c_ulonglong), ("avail_phys", ctypes.c_ulonglong),
                    ("total_page", ctypes.c_ulonglong), ("avail_page", ctypes.c_ulonglong),
                    ("total_virtual", ctypes.c_ulonglong), ("avail_virtual", ctypes.c_ulonglong),
                    ("avail_extended", ctypes.c_ulonglong)]

    status = MemoryStatus()
    status.length = ctypes.sizeof(MemoryStatus)
    if not ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(status)):
        return None
    return status.total_phys // 2**30


def default_jobs(cpus=None, memory_gib=None):
    """Alle Kerne bis auf einen, begrenzt durch den Arbeitsspeicher."""
    cpus = cpus if cpus is not None else (os.cpu_count() or 2)
    memory_gib = memory_gib if memory_gib is not None else physical_memory_gib()
    jobs = max(1, cpus - 1)
    if memory_gib:
        jobs = min(jobs, max(1, memory_gib // GIB_PER_JOB))
    return min(jobs, MAX_JOBS)


class BuildError(Exception):
    """Ein Fehler mit verständlicher deutscher Meldung für den Nutzer."""


@dataclass
class Config:
    iso: Path
    prebuilt: Path
    jobs: int
    host_source: Path
    ps2recomp: Path
    work: Path = WORK
    recompiler_sha256: str = "<SHA-256 aus prebuilt-manifest.json>"
    prebuilt_groups: frozenset = frozenset()
    manifest_sha256: str | None = None
    package_build_id: str | None = None
    grouped_ee: bool = False
    pal_hud_anchors: bool = False
    reuse_ee: bool = False  # The Windows installer opts in for ungrouped builds.
    hot_ee: bool = False  # Explicit opt-in for source builds. The standard Windows package enables this automatically.


@dataclass
class Step:
    name: str
    output: Path | None
    command: list | None = None
    done: object = None
    prepare: object = None
    resume_command: list | None = None
    progress_log: object = None
    progress_unit: str = ""  # " Gruppen", wenn Ninja Gruppen statt einzelner Dateien zählt; leer = bisheriges Format
    notes: list = field(default_factory=list)


def sha256(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def python(script, *args, isolated=False):
    # -X utf8: Kindprozesse schreiben ihr Protokoll in UTF-8; tail() liest es so. Sonst erscheinen Umlaute als Zeichensalat.
    return [sys.executable, *(("-I",) if isolated else ()), "-B", "-X", "utf8", str(script), *map(str, args)]


def retry_access(operation, *args, attempts=10):
    """Retry one read or staged copy, never the setup or compiler."""
    try:
        return retry_locked(operation, *args, attempts=attempts)
    except PermissionError as error:
        # Windows CRT open() can report EACCES without a Win32 sharing code.
        if os.name != "nt" or error.errno != errno.EACCES or getattr(error, "winerror", None) is not None:
            raise
    time.sleep(0.25)
    return operation(*args)


def read_json(path):
    return json.loads(path.read_bytes())


def complete_json(path, *artifacts):
    def check():
        try:
            return retry_access(read_json, path).get("complete") is True and all(item.is_file() for item in artifacts)
        except PermissionError:
            raise
        except (OSError, ValueError, AttributeError):
            return False
    return check


def exists(*paths):
    return lambda: all(path.is_file() for path in paths)


# Vorab-Bauteile


def safe_relative(name):
    path = PurePosixPath(name)
    if (not name or "\\" in name or ":" in name or path.is_absolute()
            or any(part in ("", ".", "..") for part in name.split("/"))):
        raise BuildError(f"Ungültiger Pfad im Manifest der Vorab-Bauteile: {name!r}")
    return path


def verify_prebuilt(root):
    """Prüft jede Datei des Vorab-Ordners gegen sein Manifest und gibt Hash und Gruppen zurück."""
    manifest_path = root / PREBUILT_MANIFEST
    if not manifest_path.is_file():
        raise BuildError(f"Das Manifest der Vorab-Bauteile fehlt: {manifest_path}")
    try:
        manifest = read_json(manifest_path)
    except ValueError as error:
        raise BuildError(f"Das Manifest der Vorab-Bauteile ist kein gültiges JSON: {error}") from error
    files = manifest.get("files") if isinstance(manifest, dict) else None
    if manifest.get("schema") != 1 or not isinstance(files, dict) or not files:
        raise BuildError("Das Manifest der Vorab-Bauteile hat ein unbekanntes Format (erwartet schema 1 und files).")
    listed = set()
    for name, digest in files.items():
        relative = safe_relative(name)
        if not isinstance(digest, str) or not re.fullmatch(r"[0-9a-f]{64}", digest):
            raise BuildError(f"Ungültige SHA-256 im Manifest der Vorab-Bauteile: {name}")
        path = root.joinpath(*relative.parts)
        if not path.is_file():
            raise BuildError(f"Vorab-Bauteil fehlt: {name}")
        if sha256(path) != digest:
            raise BuildError(f"Vorab-Bauteil ist verändert oder beschädigt: {name}")
        listed.add(relative.as_posix().casefold())
    present = {path.relative_to(root).as_posix().casefold() for path in root.rglob("*") if path.is_file()}
    unlisted = sorted(present - listed - {PREBUILT_MANIFEST.casefold()})
    if unlisted:
        raise BuildError("Nicht im Manifest aufgeführte Dateien im Vorab-Ordner: " + ", ".join(unlisted[:5]))
    missing = [name for name in REQUIRED_PREBUILT if name.casefold() not in listed]
    missing += [folder + "/" for folder in REQUIRED_PREBUILT_FOLDERS
                if not any(name.startswith(folder.casefold() + "/") for name in listed)]
    if missing:
        raise BuildError("Erforderliche Vorab-Bauteile fehlen: " + ", ".join(missing))
    groups = set()
    for group, members in OPTIONAL_PREBUILT.items():
        found = [member for member in members if f"{group}/{member}".casefold() in listed]
        if len(found) == len(members):
            groups.add(group)
        elif found:
            raise BuildError(f"Die Vorab-Gruppe {group}/ ist unvollständig. Erwartet: {', '.join(members)}")
    return sha256(manifest_path), files[RECOMPILER], frozenset(groups)


# Visual-Studio-Umgebung


def toolchain_commands(folder):
    script = folder / "msvc_environment.cmd"
    vswhere = [str(VSWHERE), "-products", "*", "-version", "[17.0,18.0)", "-format", "json", "-utf8"]
    return vswhere, script, msvc_environment_command()


def environment_script(dev_cmd):
    return (f'@echo off\r\ncall "{dev_cmd}" -no_logo -arch=x64 -host_arch=x64 '
            f"-vcvars_ver={TOOLSET} -winsdk={WINDOWS_SDK} 1>&2\r\n"
            "if errorlevel 1 exit /b %errorlevel%\r\nset\r\n")


def find_build_tools(run=subprocess.run):
    if not VSWHERE.is_file():
        raise BuildError("Der Visual Studio Installer (vswhere.exe) fehlt. Bitte Visual Studio 2022 "
                         f"Build Tools mit dem MSVC-Toolset {TOOLSET} und dem Windows SDK {WINDOWS_SDK} installieren.")
    vswhere, _, _ = toolchain_commands(LOCAL)
    result = run(vswhere, capture_output=True, encoding="utf-8", errors="replace", check=False)
    if result.returncode:
        raise BuildError(f"vswhere.exe meldet Status {result.returncode}.")
    try:
        installations = json.loads(result.stdout or "[]")
    except ValueError as error:
        raise BuildError("vswhere.exe lieferte keine lesbare Liste der Visual-Studio-Installationen.") from error
    # Jede VS-2022-Ausgabe (Build Tools, Community, Professional, Enterprise, beliebiger Ordner) genügt,
    # wenn sie das gepinnte Toolset enthält. Die Build Tools am Standardort haben Vorrang.
    raw = [row.get("installationPath") for row in installations if isinstance(row, dict)]
    found = [Path(value) for value in raw if isinstance(value, str) and value.strip()]  # Path("") wäre "."
    found = [path for path in found if path.is_dir()]
    if not found:
        raise BuildError("Keine Visual-Studio-2022-Installation gefunden. Bitte die Visual Studio 2022 Build Tools "
                         f"mit dem MSVC-Toolset {TOOLSET} und dem Windows SDK {WINDOWS_SDK} installieren.")
    found.sort(key=lambda path: path.resolve() != VS_BUILD_TOOLS.resolve())
    # Dieselben Dateien prüft der Launcher (toolchain.check): Ein Installationsordner mit leerem oder halb
    # entferntem Toolset darf nicht vor einer vollständigen Installation gewählt werden.
    complete = [path for path in found if all(file.is_file() for file in (
        *(path / "VC/Tools/MSVC" / TOOLSET / "bin/Hostx64/x64" / name for name in ("cl.exe", "lib.exe")),
        path / "Common7/Tools/VsDevCmd.bat", ninja_in(path), path / CMAKE_RELATIVE))]
    with_toolset = [path for path in found if (path / "VC/Tools/MSVC" / TOOLSET).is_dir()]
    return (complete or with_toolset or found)[0]


NINJA_RELATIVE = Path("Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja/ninja.exe")


def ninja_in(tools):
    return NINJA if tools.resolve() == VS_BUILD_TOOLS.resolve() else tools / NINJA_RELATIVE


class VsDevCmdError(BuildError):
    def __init__(self, result):
        # Never log raw shell output. It may contain paths, tokens or the entire environment.
        data = result.stderr or b""
        text = data.replace(b"\0", b"").lower()
        status = f"VsDevCmd (Status {result.returncode}, MSVC {TOOLSET}, Windows SDK {WINDOWS_SDK})"
        if b"too long" in text or b"zu lang" in text:
            de = "Die Befehlszeile ist zu lang. Prüfe PATH auf doppelte Einträge."
            en = "The command line is too long. Check PATH for duplicate entries."
        elif b"unexpected" in text or b"syntaktisch" in text or b"syntax" in text:
            de = "Syntaxfehler in cmd. Prüfe PATH auf fehlerhafte Anführungszeichen."
            en = "Command syntax error. Check PATH for mismatched quotes."
        elif b"access is denied" in text or b"zugriff verweigert" in text:
            de = "Zugriff verweigert. Prüfe die Zugriffsrechte auf die Build Tools und den TEMP-Ordner."
            en = "Access denied. Check permissions for the Build Tools and TEMP folder."
        else:
            de = "Teste VsDevCmd in einer neuen Eingabeaufforderung und prüfe die Komponenten im Visual Studio Installer."
            en = "Test VsDevCmd in a new Command Prompt and check the components in Visual Studio Installer."
        self.english = f"{status} failed. {en}"
        super().__init__(f"{status} fehlgeschlagen. {de}")


def developer_environment(run=subprocess.run):
    """Liefert genau eine x64-Entwicklerumgebung mit gepinntem Toolset und SDK."""
    LOCAL.mkdir(exist_ok=True)
    with TemporaryDirectory(prefix="ae3-msvc-", dir=LOCAL) as folder:
        return capture_environment(Path(folder), run)


def isolated_setup(setup):
    """Use only the system tools and Git for the private VS setup process."""
    root = Path(setup.get("SYSTEMROOT", "C:/Windows"))
    system = root / "System32"
    folders = [system, root, system / "Wbem", system / "WindowsPowerShell/v1.0"]
    git = shutil.which("git.exe", path=setup.get("PATH", ""))
    if git and Path(git).is_absolute() and not any(c in git for c in '"&|<>^%;\r\n'):
        folders.append(Path(git).parent)
    clean = {k: v for k, v in setup.items()
             if not k.startswith(("VSCMD_", "__VSCMD_")) and k not in
             {"VSINSTALLDIR", "VCINSTALLDIR", "VCTOOLSINSTALLDIR", "INCLUDE", "LIB", "LIBPATH",
              "VCTOOLSVERSION", "WINDOWSSDKDIR", "WINDOWSSDKVERSION", "DEVENVDIR", "CL", "_CL_", "LINK"}}
    clean["PATH"] = os.pathsep.join(map(str, folders))
    clean["VSCMD_SKIP_SENDTELEMETRY"] = "1"
    return clean


def capture_environment(folder, run):
    tools = find_build_tools(run)
    if not (tools / "VC/Tools/MSVC" / TOOLSET).is_dir():
        raise BuildError(f"Das MSVC-Toolset {TOOLSET} fehlt in {tools}. Im Visual Studio Installer die Komponente "
                         f"„MSVC v143 – VS 2022 C++ x64/x86-Buildtools (v{TOOLSET[:5]}-17.14)“ ergänzen.")
    dev_cmd = tools / "Common7/Tools/VsDevCmd.bat"
    if not dev_cmd.is_file():
        raise BuildError(f"VsDevCmd.bat fehlt in {tools}.")
    if not (tools / CMAKE_RELATIVE).is_file():
        raise BuildError(f"cmake.exe fehlt in {tools}. Im Visual Studio Installer die Komponente "
                         "„C++-CMake-Tools für Windows“ ergänzen.")
    if not ninja_in(tools).is_file():
        raise BuildError(f"Ninja fehlt in {tools}. Im Visual Studio Installer die Komponente "
                         "„C++-CMake-Tools für Windows“ ergänzen.")
    _, script, command = toolchain_commands(folder)
    script.write_text(environment_script(dev_cmd), encoding="ascii", newline="")
    # CL, _CL_, LINK und _LINK_ der Shell gelangen weder in VsDevCmd noch in einen Bauschritt.
    setup = without_foreign_flags(os.environ)
    setup.pop("VSCMD_DEBUG", None)  # Der Debugmodus schreibt die ganze Umgebung in Protokolle.
    setup["VSCMD_SKIP_SENDTELEMETRY"] = "1"
    # Die Ausgabe von `set` bleibt im Speicher und wird nie angezeigt oder gespeichert.
    # cmd /u schreibt `set` als UTF-16LE: Umlaute im Benutzernamen (TEMP, PATH) bleiben unversehrt.
    # VsDevCmd expands PATH inside cmd blocks. Quotes can break parsing (255),
    # and a long line can silently truncate PATH even with a zero exit status.
    path = setup.get("PATH", "")
    isolated = '"' in path or len(path) > 5000
    if isolated:
        setup = isolated_setup(setup)
    result = run(command, cwd=folder, env=setup, capture_output=True, check=False)
    if result.returncode == 255 and not isolated:
        isolated = True
        setup = isolated_setup(setup)
        result = run(command, cwd=folder, env=setup, capture_output=True, check=False)
    if result.returncode:
        raise VsDevCmdError(result)
    try:
        env = without_foreign_flags(parse_msvc_environment(result.stdout, preserve_case=True))
    except ValueError:
        raise BuildError("VsDevCmd lieferte keine gültige UTF-16LE-Entwicklerumgebung.") from None
    upper = {name.upper(): value for name, value in env.items()}
    if upper.get("VSCMD_ARG_TGT_ARCH") != "x64":
        raise BuildError("VsDevCmd hat keine x64-Umgebung eingerichtet.")
    if upper.get("VCTOOLSVERSION") != TOOLSET:
        raise BuildError(f"Das MSVC-Toolset {TOOLSET} fehlt. Gefunden wurde {upper.get('VCTOOLSVERSION') or 'keines'}.")
    if upper.get("WINDOWSSDKVERSION", "").rstrip("\\") != WINDOWS_SDK:
        raise BuildError(f"Das Windows SDK {WINDOWS_SDK} fehlt. Im Visual Studio Installer ergänzen.")
    compiler = shutil.which("cl.exe", path=upper.get("PATH", ""))
    if not compiler or not Path(compiler).resolve().is_relative_to(tools.resolve()):
        raise BuildError("cl.exe aus den Visual Studio 2022 Build Tools ist nicht im Suchpfad.")
    if isolated:
        if not shutil.which("git.exe", path=upper.get("PATH", "")):
            raise BuildError("Git für Windows fehlt im isolierten Suchpfad. Bitte den Git-Installationspfad prüfen.")
        # Verify SDK headers, x64 compiler and linker without executing the probe.
        source = folder / "check_vs.cpp"
        source.write_text("#include <windows.h>\nint main() { return GetCurrentProcessId() == 0; }\n",
                          encoding="ascii")
        probe = run([compiler, "/nologo", "/MD", source.name, "/Fe:check_vs.exe"], cwd=folder,
                    env=env, capture_output=True, check=False)
        if probe.returncode or not (folder / "check_vs.exe").is_file():
            raise BuildError(f"MSVC {TOOLSET} und Windows SDK {WINDOWS_SDK}: Compiler- oder Linktest "
                             f"fehlgeschlagen (Status {probe.returncode}). Im Visual Studio Installer reparieren.")
        env["AE3_ISOLATED_VS"] = "1"
    # compile_generated.py (Schritt 8) liest den Installationsordner von hier statt des Standardpfads.
    env["AE3_VS_INSTALL"] = str(tools)
    return env


# Bauschritte


def plan_steps(cfg, vs_install=VS_BUILD_TOOLS):
    work, prebuilt, host_source = cfg.work, cfg.prebuilt, cfg.host_source
    ee = work / "ee-sources"
    elf = ee / "disc-input/local/game/SCES_536.42"
    generated = ee / "final/generated"
    recompiler = ee / "recompiler/build/ps2xRecomp/ps2_recomp.exe"
    host_jobs = min(cfg.jobs, 2)
    runner_objects = prebuilt / "runner-objects" if "runner-objects" in cfg.prebuilt_groups else work / "runner-objects"
    ui = prebuilt / "ui" if "ui" in cfg.prebuilt_groups else work / "ui"
    ee_options = ["--grouped-ninja"] if cfg.grouped_ee else []
    resume_options = [] if cfg.grouped_ee else ["--jobs", cfg.jobs]
    if cfg.reuse_ee and not cfg.grouped_ee:
        ee_options.append("--stage-headers")
    hud_options = ["--pal-hud-anchors"] if cfg.pal_hud_anchors else []
    package_options = ["--package-build-id", cfg.package_build_id] if cfg.package_build_id else []
    license_inputs = work / "license-inputs.json"
    hot = hot_enabled(cfg)
    hot_options = ["--hot", work / "ee-hot"] if hot else []
    host_options = ["--optimize-host"] if hot else []
    if hot and cfg.package_build_id and cfg.work == WORK:
        host_options.append("--reuse-previous")

    def write_license_inputs():
        inputs = dict(tools=CODEX, host_receipt=work / "host/receipt.json", link_receipt=work / "link/receipt.json",
                      ps2recomp_checkout=cfg.ps2recomp, ui_archives=prebuilt / "ui-archives",
                      ui_receipt=ui / "receipt.json", pcsx2_archives=prebuilt / "pcsx2-archives",
                      gs_release_build=prebuilt / "gs", microvu_build=prebuilt / "microvu",
                      ffmpeg_source=prebuilt / "ffmpeg-source/ffmpeg-8.1.tar.xz", ffmpeg_build=prebuilt / "ffmpeg")
        text = json.dumps({key: str(value) for key, value in inputs.items()}, indent=2) + "\n"
        license_inputs.write_text(text, encoding="utf-8")

    def ninja_log():
        out = work / "ee-build"
        attempts = sorted(out.glob("resume-*/compile.log"), key=lambda path: path.stat().st_mtime)
        if attempts:
            return attempts[-1]
        log = out / "compile.log"
        return log if log.is_file() else None

    steps = [
        Step("ee-quellen", ee, python(
            HOST / "prepare_ee_sources.py", "--iso", cfg.iso, "--upstream", cfg.ps2recomp,
            "--prebuilt-recompiler", prebuilt / RECOMPILER, "--prebuilt-recompiler-sha256", cfg.recompiler_sha256,
            "--out", ee, *hud_options),
            complete_json(ee / "result.json", elf, recompiler, generated / "register_functions.cpp")),
        Step("ee-makros", work / "ee-macros", python(
            HOST / "prepare_ee_macros.py", "--host-source", host_source, "--out", work / "ee-macros"),
            complete_json(work / "ee-macros/report.json", work / "ee-macros/ps2_runtime_macros.h")),
        Step("vu0", work / "vu0", python(
            HOST / "prepare_vu0.py", "--elf", elf,
            "--core", host_source / "ae3_objects/ps2_vu1_core/d07/ps2_vu1_core.cpp", "--out", work / "vu0"),
            complete_json(work / "vu0/report.json", work / "vu0/ps2_vu0_hot_blocks.inc",
                          work / "vu0/ps2_vu0_hot_blocks_control.h", work / "vu0/ps2_vu0_form13_direct_words.inc",
                          work / "vu0/ps2_vu0_form13.inc", work / "vu0/ps2_vu0_matrix_whole.inc")),
        Step("kernel-lookups", work / "lookups", python(
            CODEX / "prepare_copied_lookups.py", "--source-only", "--elf", elf, "--recompiler", recompiler,
            "--local-root", LOCAL, "--output", work / "lookups"),
            complete_json(work / "lookups/report.json", work / "lookups/copied_lookup_provider.cpp")),
        Step("hostarchiv", work / "host", python(
            HOST / "runtime/build_host_archive.py", "--base", host_source, "--generated-vu0", work / "vu0",
            "--lookups", work / "lookups", "--generated-ee", generated, "--deps", prebuilt / "host-deps",
            "--ffmpeg-mpeg2", prebuilt / "ffmpeg/installed", "--microvu-primary", prebuilt / MICROVU_PRIMARY,
            "--microvu-secondary", prebuilt / MICROVU_SECONDARY, "--late-bosses",
            "--jobs", host_jobs, "--out", work / "host", *host_options),
            complete_json(work / "host/receipt.json", work / "host/ae3_research_runtime.lib")),
    ]
    if "runner-objects" not in cfg.prebuilt_groups:
        steps.append(Step("runner-objekte", runner_objects, python(
            HOST / "runner/build_runner_objects.py", "--base", host_source, "--tools", CODEX,
            "--deps", prebuilt / "host-deps", "--jobs", host_jobs, "--out", runner_objects),
            complete_json(runner_objects / "receipt.json", runner_objects / "ps2_log_fast.cpp.obj",
                          runner_objects / "research_main.cpp.obj", runner_objects / "ps2_debug_panel.cpp.obj")))
    if "ui" not in cfg.prebuilt_groups:
        steps.append(Step("ui-archive", ui, python(
            HOST / "ui/build_ui_archives.py", "--archives", prebuilt / "ui-archives", "--jobs", host_jobs,
            "--out", ui), complete_json(ui / "receipt.json", ui / "raylib.lib", ui / "ae3_imgui.lib",
                                        ui / "ae3_rlimgui.lib")))
    steps += [
        Step("ee-kompilierung", work / "ee-build", python(
            CODEX / "compile_generated.py", "--generated", generated, "--upstream", host_source,
            # A POSIX CMake on PATH can interpret C:/... as a relative directory under /c/...
            "--cmake", vs_install / CMAKE_RELATIVE,
            "--runtime-macros", work / "ee-macros/ps2_runtime_macros.h", "--generator", "Ninja", "--pch",
            "--no-runtime-logs", "--vcvars-ver", TOOLSET, "--winsdk", WINDOWS_SDK, "--parallel", cfg.jobs,
            "--out", work / "ee-build", "--run", *ee_options),
            complete_json(work / "ee-build/report.json", work / "ee-build/build/build.ninja"),
            resume_command=python(CODEX / "resume_generated.py", "--out", work / "ee-build", "--run",
                                  *resume_options),
            progress_log=ninja_log, progress_unit=" Gruppen" if cfg.grouped_ee else ""),
        Step("link", work / "link", python(
            HOST / "link_windows.py", "--ee-build", work / "ee-build", "--entry-objects", runner_objects,
            "--host", work / "host/ae3_research_runtime.lib", "--iop", prebuilt / "iop/ae3_research_iop.lib",
            "--raylib", ui / "raylib.lib", "--imgui", ui / "ae3_imgui.lib", "--rlimgui", ui / "ae3_rlimgui.lib",
            "--ffmpeg", prebuilt / FFMPEG_BIN, "--ffmpeg-mpeg2", "--studio-f", "--late-bosses", "--out", work / "link",
            *hot_options),
            complete_json(work / "link/receipt.json", work / "link/ae3_research_runner.exe")),
        Step("lizenzen", work / "licenses", python(
            HOST / "licenses/stage_licenses.py", "--inputs", license_inputs, "--out", work / "licenses",
            isolated=True), exists(work / "licenses/source-components.json"), prepare=write_license_inputs,
            notes=[f"(intern) schreibt {license_inputs}"]),
        Step("laufzeitvorlage", work / "windows-runtime", python(
            TOOLS / "recomp_release_preflight.py", "stage-built", "--runner", work / "link/ae3_research_runner.exe",
            "--graphics", prebuilt / GS_DLL, "--resources", prebuilt / "gs-resources",
            "--dll-dir", prebuilt / FFMPEG_BIN, "--dll-dir", (prebuilt / MICROVU_PRIMARY).parent,
            "--dll-dir", (prebuilt / MICROVU_SECONDARY).parent, "--profile", HOST / "preview_profile.json",
            "--licenses", work / "licenses", "--root", work / "windows-runtime", *package_options, isolated=True),
            exists(work / "windows-runtime/ae3-runtime-inputs.json",
                   work / "windows-runtime/runtime/ae3_research_runner.exe")),
        Step("pruefung", None, python(
            TOOLS / "recomp_release_preflight.py", "verify", "--root", work / "windows-runtime", isolated=True)),
    ]
    if hot:
        steps.insert([step.name for step in steps].index("link"), Step("ee-hot", work / "ee-hot", python(
            TOOLS / "release/ee_hot.py", "--ee-build", work / "ee-build", "--out", work / "ee-hot",
            "--jobs", cfg.jobs), hot_complete(work / "ee-build", work / "ee-hot")))
    return steps


# Zustand


def identity(cfg):
    return dict(iso=str(cfg.iso), iso_bytes=cfg.iso.stat().st_size, prebuilt=str(cfg.prebuilt),
                prebuilt_manifest_sha256=cfg.manifest_sha256, host_source=str(cfg.host_source),
                ps2recomp=str(cfg.ps2recomp), **{BUILD_ID_FIELD: cfg.package_build_id})


def save_state(path, state):
    write_atomic(path, json.dumps(state, indent=2) + "\n")


def directory_id(path):
    try:
        info = retry_locked(path.lstat)
    except FileNotFoundError:
        return None
    if (not stat.S_ISDIR(info.st_mode) or not info.st_ino
            or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT):
        raise BuildError(f"Kein eindeutig erkennbarer Bauordner: {path}")
    return [info.st_dev, info.st_ino]


def save_transfer_state(path, state):
    # Flush the handoff before renaming the only current build.
    save_state(path, state)
    with retry_locked(path.open, "r+b") as stream:
        os.fsync(stream.fileno())


def publish_update(work, pending, state, resume):
    # Publish a complete state before moving the old tree. No directory search on recovery.
    pending_id = directory_id(pending)
    current_id = directory_id(work)
    if pending_id is None:
        if resume or current_id is None:
            raise BuildError("Der bisherige Bau ist nicht mehr verfügbar.")
        target = backup_name(work)
        with TemporaryDirectory(dir=work.parent, prefix=".ae3-", ignore_cleanup_errors=True) as tmp:
            stage = Path(tmp)
            state.update(ee_previous=target.name, ee_transfer=[current_id, directory_id(stage)])
            save_transfer_state(stage / STATE_FILE, state)
            retry_locked(stage.rename, pending)
    else:
        path = pending / STATE_FILE
        info = retry_locked(path.lstat)
        if (not stat.S_ISREG(info.st_mode) or info.st_nlink != 1
                or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT
                or retry_locked(lambda: list(pending.iterdir())) != [path]):
            raise BuildError(f"Unerwartete Dateien im vorbereiteten Bau: {pending}")
        saved = retry_access(read_json, path)
        name = saved.get("ee_previous") if isinstance(saved, dict) else None
        if (not isinstance(name, str) or not re.fullmatch(re.escape(work.name) + r"\.abgebrochen-[1-9][0-9]{0,2}", name)
                or saved.get("schema") != 1 or saved.get("completed") != []):
            raise BuildError(f"Unbekannter vorbereiteter Bau: {pending}")
        target = work.with_name(name)
        source_id = current_id if current_id is not None else directory_id(target)
        if (source_id is None or saved.get("ee_transfer") != [source_id, pending_id]
                or (current_id is not None and directory_id(target) is not None)):
            raise BuildError("Die Ordner des unterbrochenen Updates haben sich geändert.")
        state.update(ee_previous=name, ee_transfer=saved["ee_transfer"])
        if state != saved:
            if resume:
                raise BuildError("Das unterbrochene Update gehört zu anderen Eingaben.")
            # A different ISO or package was explicitly chosen. Never carry old step results.
            with TemporaryDirectory(dir=work.parent, prefix=".ae3-", ignore_cleanup_errors=True) as tmp:
                replacement = Path(tmp) / STATE_FILE
                save_transfer_state(replacement, state)
                retry_locked(replacement.replace, path)

    if current_id is not None:
        if directory_id(work) != current_id or directory_id(target) is not None:
            raise BuildError("Der bisherige Bau oder sein Sicherungsziel hat sich geändert.")
        retry_locked(work.rename, target)
    if ([directory_id(target), directory_id(pending)] != state["ee_transfer"]
            or directory_id(work) is not None):
        raise BuildError("Der gesicherte Bau stimmt nicht mit dem Vorgänger überein.")
    retry_locked(pending.rename, work)
    return state


def open_state(cfg, resume, fresh=False):
    path = cfg.work / STATE_FILE
    pending = cfg.work.with_name(cfg.work.name + ".pending")
    transfer = cfg.reuse_ee and not cfg.grouped_ee
    interrupted = directory_id(pending) is not None
    if interrupted and (not transfer or not (fresh or resume)):
        raise BuildError("Ein unterbrochenes Update muss zuerst fortgesetzt werden.")
    if not resume or interrupted:
        state = dict(schema=1, **identity(cfg), completed=[])
        if cfg.grouped_ee:
            state["grouped_ee"] = True
        if cfg.pal_hud_anchors:
            state["pal_hud_anchors"] = True
        if hot_enabled(cfg):
            state["hot_ee"] = True
        if interrupted or (transfer and fresh and cfg.work.exists()):
            return publish_update(cfg.work, pending, state, resume)
        if cfg.work.exists() and fresh:
            set_aside(cfg.work)
        if cfg.work.exists():
            raise BuildError(f"Unter {cfg.work} liegt bereits ein Bau. Mit --resume fortsetzen "
                             "oder den Ordner selbst entfernen.")
        cfg.work.mkdir(parents=True)
        save_state(path, state)
        return state
    if not path.is_file():
        raise BuildError(f"Kein fortsetzbarer Bau gefunden: {path} fehlt. Ohne --resume neu beginnen.")
    state = retry_locked(read_json, path)
    expected = identity(cfg)
    changed = [key for key, value in expected.items() if state.get(key) != value]
    if state.get("grouped_ee", False) != cfg.grouped_ee:
        changed.append("grouped_ee")
    if state.get("pal_hud_anchors", False) != cfg.pal_hud_anchors:
        changed.append("pal_hud_anchors")
    if state.get("hot_ee", False) != hot_enabled(cfg):
        changed.append("hot_ee")
    if state.get("schema") != 1 or changed:
        raise BuildError("Der vorhandene Bau gehört zu anderen Eingaben (" + ", ".join(changed or ["schema"])
                         + "). Den Ordner selbst entfernen und neu beginnen.")
    return state


def backup_name(output):
    for index in range(1, 1000):
        target = output.with_name(f"{output.name}.abgebrochen-{index}")
        if not os.path.lexists(target):
            return target
    raise BuildError(f"Zu viele abgebrochene Versuche neben {output}.")


def set_aside(output):
    target = backup_name(output)
    retry_locked(output.rename, target)
    return target


def resumable_compile(output, *, preparing=False):
    try:
        report = retry_access(read_json, output / "report.json")
        # Configuration alone leaves a Ninja tree but no compiled work. Retry the
        # interrupted import only when this driver recorded its start.
        if (preparing and report.get("prepared") is True and report.get("errors") == []
                and (report.get("complete") is True or "exit_code" not in report)
                and report.get("compiled") is False and len(report["runs"]) == 1
                and not (output / "compile.log").exists() and not any(output.glob("resume-*"))):
            return False
        return (report.get("generator") == "Ninja" and report["runs"][0]["exit_code"] == 0
                and all((output / name).is_file() for name in ("build/build.ninja", "build/CMakeCache.txt")))
    except PermissionError:
        raise
    except (OSError, ValueError, KeyError, IndexError, TypeError):
        return False


# Heiße EE-Schicht (ee-hot)


def hot_enabled(cfg):
    # ee_hot needs the staged headers of the reusable neutral build; only then optimize the host too.
    return (cfg.hot_ee or bool(cfg.package_build_id)) and cfg.reuse_ee and not cfg.grouped_ee and not cfg.pal_hud_anchors


def check_package_mode(cfg):
    if not cfg.package_build_id:
        return
    if cfg.pal_hud_anchors or cfg.grouped_ee != (PROJECT / GROUPED_TEST_MARKER).is_file():
        raise BuildError("Dieser Bau muss den im Paket festgelegten Kompiliermodus verwenden.")
    if not cfg.grouped_ee and not hot_enabled(cfg):
        raise BuildError("Für dieses Paket wird der optimierte Bau benötigt.")


def hot_complete(ee_build, out):
    def check():
        try:
            if out.resolve(strict=True) != out:
                return False
            import ee_hot
            report = ee_hot.checked_report(ee_build)
            linker = Path(report["compiler_sdk_paths"]["compiler"]).with_name("link.exe")
            return len(ee_hot.verified(ee_build, out, report, linker)) == 200
        except PermissionError:
            raise
        except (FileNotFoundError, NotADirectoryError, ValueError, KeyError, TypeError, AttributeError):
            return False
    return lambda: retry_access(check)


def host_compiler_changed(cfg, step, env):
    """The optimized archive and the EE units must use the same MSVC toolset."""
    if step.name != "hostarchiv" or not hot_enabled(cfg):
        return False
    import ee_hot
    path = {key.upper(): value for key, value in env.items()}.get("PATH", "")
    compiler = shutil.which("cl.exe", path=path)
    try:
        recorded = read_json(step.output / "receipt.json")["toolset"]
        return compiler is None or ee_hot.toolset(Path(compiler)) != recorded
    except (OSError, ValueError, KeyError, TypeError):
        return True


# Ausführung


class NinjaProgress:
    def __init__(self, find_log, emit=print, unit=""):
        self.find_log, self.emit, self.last, self.unit = find_log, emit, None, unit
        self.previous = None
        self.available = True

    def begin_attempt(self):
        # Both drivers create an exclusive compile.log. A resume writes to a new directory.
        self.last = None
        try:
            self.previous = self.find_log()
            self.available = True
        except OSError:
            # Never attribute an unreadable prior attempt to the current process.
            self.available = False

    def poll(self):
        if not self.available:
            return
        try:
            log = self.find_log()
            if log is None or log == self.previous:
                return
            with log.open("rb") as stream:
                stream.seek(0, 2)
                stream.seek(max(0, stream.tell() - 4096))
                data = stream.read()
        except OSError:
            return
        if data.strip() == b"ninja: no work to do.":
            if self.last != "reused":
                self.last = "reused"
                self.emit("EE-Phase: reused", flush=True)
            return
        matches = NINJA_PROGRESS.findall(data)
        if matches:
            done, total = map(int, matches[-1])
            if done != self.last:
                self.last = done
                percent = 100 * done / total if total else 0.0
                if done < total:
                    percent = min(percent, 99.9)
                self.emit(f"  EE-Kompilierung: {percent:.1f} %{self.unit} ({done}/{total})", flush=True)


def execute(command, log, env, progress=None, interval=2.0):
    with retry_locked(log.open, "ab") as stream:
        stream.write(f"\n$ {subprocess.list2cmdline(map(str, command))}\n".encode("utf-8"))
        stream.flush()
        if progress is not None:
            progress.begin_attempt()
        # Niedrige Priorität erbt sich auf Ninja und alle Compilerläufe: der Rechner bleibt bedienbar.
        process = subprocess.Popen([str(part) for part in command], cwd=PROJECT, env=env,
                                   stdout=stream, stderr=subprocess.STDOUT,
                                   creationflags=getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0))
        try:
            while process.poll() is None:
                if progress is not None:
                    progress.poll()
                time.sleep(interval)
        except KeyboardInterrupt:
            process.wait()
            raise
        if progress is not None:
            progress.poll()
    return process.returncode


def tail(log, lines=30, *, start=0):
    try:
        with retry_locked(log.open, "rb") as stream:
            stream.seek(max(start, stream.seek(0, os.SEEK_END) - 8000))
            text = stream.read().decode("utf-8", errors="replace")
    except OSError:
        return ""
    return "\n".join(text.splitlines()[-lines:])


# Fingerprint of the inputs needed to generate this exact PAL source set.
SOURCE_INPUTS = "06e6ee3ac8e87909a927e836f3cdf4adcbd52dfc05bae2c0627bd84b3fcd44bc"


def previous_sources(cfg, state):
    if (not cfg.reuse_ee or not cfg.package_build_id or cfg.work != WORK
            or cfg.grouped_ee or cfg.pal_hud_anchors or not state.get("ee_previous")):
        return None
    import ee_reuse
    from release.package_identity import BUILD_INPUTS, build_id_from_files

    try:
        parked = ee_reuse.predecessor(cfg.work, state["ee_previous"])
        old = read_json(parked / STATE_FILE)
        if (old.get("schema") != 1 or old.get("pal_hud_anchors") or old.get("grouped_ee")
                or not isinstance(old.get("completed"), list) or "ee-kompilierung" not in old["completed"]):
            return None
        files = read_json(PROJECT / BUILD_INPUTS)["files"]
        if build_id_from_files(files) != cfg.package_build_id:
            return None
        # The full package has passed preflight. Changes to the graphics DLL
        # or the host archive alone do not affect translation.
        host = "tools/recomp_feasibility_codex/host_release/"
        prefixes = ("external/", "tools/recomp_feasibility_codex/", "python/", "prebuilt/")
        helpers = {"tools/import_disc.py", "tools/release/file_access.py"}
        recipes = {host + "replay.py", host + "manifest.json", host + "runtime/manifest.json",
                   "prebuilt/" + PREBUILT_MANIFEST}
        inputs = {k: v for k, v in files.items()
                  if (k in helpers or k.startswith(prefixes))
                  and k not in recipes and not k.startswith(host + "patches/")}
        inputs["prebuilt/" + RECOMPILER] = cfg.recompiler_sha256
        if build_id_from_files(inputs) == SOURCE_INPUTS:
            return parked.name
    except (OSError, ValueError, TypeError, KeyError, AttributeError, RuntimeError):
        pass
    return None


def resume_sources_ok(cfg):
    """Check the published PAL tree only when resuming a standard package."""
    if not cfg.package_build_id or cfg.work != WORK or not hot_enabled(cfg):
        return True
    from host_release import prepare_ee_sources as ee

    root = cfg.work / "ee-sources"
    generated = root / "final/generated"
    try:
        result = retry_locked(read_json, root / "result.json")
        if (result.get("complete") is not True or result.get("assembly_report_sha256") != ee.ASSEMBLY
                or generated.resolve(strict=True) != generated
                or sha256(root / "disc-input/local/game/SCES_536.42") != ee.ELF_SHA256
                or sha256(root / "recompiler/build/ps2xRecomp/ps2_recomp.exe") != cfg.recompiler_sha256):
            return False
        report = ee.checked_bytes(root / "final/report.json", ee.REPORT_SIZE, ee.ASSEMBLY)
        files = json.loads(report)["source_files"]
        if len(files) != ee.FILE_COUNT or {p.name for p in generated.iterdir()} != files.keys():
            return False
        for name, spec in files.items():
            ee.checked_bytes(generated / name, spec["bytes"], spec["sha256"])
    except ee.PreviousSourceError as exc:
        # A sharing or device error is not evidence that the files need replacing.
        if isinstance(exc.__cause__, OSError) and not isinstance(exc.__cause__, FileNotFoundError):
            raise exc.__cause__ from None
        return False
    except (FileNotFoundError, NotADirectoryError, ValueError, RuntimeError, AttributeError):
        return False
    return True


def resume_host_ok(cfg, step, env):
    """Check the inputs used by the linker and license staging before skipping their producer."""
    from host_release.runtime import build_host_archive as host
    roots = {"BASE": cfg.host_source, "LOOKUPS": cfg.work / "lookups", "VU0": cfg.work / "vu0"}
    recipe = read_json(HOST / "runtime/manifest.json")
    out = step.output
    try:
        if step.name == "ee-makros":
            from host_release.prepare_ee_macros import COMPACT_SHA
            return (read_json(out / "report.json").get("complete") is True
                    and sha256(out / "ps2_runtime_macros.h") == COMPACT_SHA)
        if step.name != "hostarchiv":
            prefix = "VU0:" if step.name == "vu0" else "LOOKUPS:"
            return (read_json(out / "report.json").get("complete") is True
                    and all(sha256(host.resolve(roots, name)) == pin
                            for name, pin in recipe["files"] if name.startswith(prefix)))

        import ee_hot
        record = read_json(out / "receipt.json")
        archive = out / "ae3_research_runtime.lib"
        path = {key.upper(): value for key, value in env.items()}.get("PATH", "")
        compiler = shutil.which("cl.exe", path=path)
        if (record.get("complete") is not True or record.get("archive_order_checked") is not True
                or record.get("optimized_host") != sorted(host.OPTIMIZED_UNITS)
                or not compiler or record.get("toolset") != ee_hot.toolset(Path(compiler))
                or record.get("archive") != {"path": str(archive), "bytes": archive.stat().st_size,
                                              "sha256": sha256(archive)}
                or len(recipe["members"]) != 59 or len(record["objects"]) != 59):
            return False
        for key, name in (("microvu_primary", MICROVU_PRIMARY), ("microvu_secondary", MICROVU_SECONDARY)):
            dll = cfg.prebuilt / name
            if (Path(record[key]["path"]) != dll or record[key]["bytes"] != dll.stat().st_size
                    or record[key]["sha256"] != sha256(dll)):
                return False
        for index, (member, row) in enumerate(zip(recipe["members"], record["objects"], strict=True)):
            folder = out / "obj" / f"{index:02}"
            name, pin = recipe["files"][member["source"]]
            source = host.resolve(roots, name)
            if (row["member"] != member["member"] or sha256(folder / member["member"]) != row["sha256"]
                    or Path(read_json(folder / "includes.json")["Data"]["Source"]) != source
                    or sha256(source) != pin):
                return False
        return True
    except (FileNotFoundError, NotADirectoryError, ValueError, TypeError, KeyError, IndexError, AttributeError):
        return False


# Saved atomically with the completed prefix, consulted only inside that prefix.
OUTPUT_PROOFS = {
    "runner-objekte": "receipt.json",
    "ui-archive": "receipt.json",
    "link": "receipt.json",
    "lizenzen": "source-components.json",
    "laufzeitvorlage": "ae3-runtime-inputs.json",
}


def resume_outputs_ok(cfg, step, state):
    """Check completed outputs at their producer before continuing a packaged build."""
    import recomp_release_preflight as runtime
    out = step.output
    work = cfg.work

    def matches(path, record):
        return (Path(record["path"]) == path and path.resolve(strict=True) == path
                and path.stat().st_size == record["bytes"] and sha256(path) == record["sha256"])

    try:
        receipt = out / OUTPUT_PROOFS[step.name]
        if (out.resolve(strict=True) != out or receipt.resolve(strict=True) != receipt
                or sha256(receipt) != state["output_proofs"][step.name]):
            return False
        if step.name == "laufzeitvorlage":
            manifest = runtime.verified_runtime_manifest(out)
            runner = read_json(work / "link/receipt.json")["executable"]
            return (manifest.get("package_build_id") == cfg.package_build_id
                    and manifest["runtime_environment"] == runtime.runtime_profile(read_json(HOST / "preview_profile.json"))
                    and manifest["files"][runtime.STARTER]["sha256"] == sha256(TOOLS / "recomp_release_preflight.py")
                    and manifest["files"][runtime.EXE]["sha256"] == runner["sha256"]
                    and manifest["files"]["runtime/licenses/source-components.json"]["sha256"]
                    == sha256(work / "licenses/source-components.json"))

        if step.name == "lizenzen":
            record = read_json(receipt)
            files = {row["path"]: row for row in record["files"]}
            present = set()
            pending = [out]
            while pending:
                for path in pending.pop().iterdir():
                    if path.resolve(strict=True) != path:
                        return False
                    if path.is_dir():
                        pending.append(path)
                    else:
                        present.add(path.relative_to(out).as_posix())
            if (record["schema"] != 1 or len(files) != len(record["files"])
                    or set(files) != present - {receipt.name} or "ffmpeg/source.json" not in files):
                return False
            runtime.verify_files(out, files)
            rows = {runtime.EXE: work / "link" / Path(runtime.EXE).name,
                    "runtime/licenses/source-components.json": receipt,
                    "runtime/licenses/ffmpeg/source.json": out / "ffmpeg/source.json"}
            for name in (GS_DLL, MICROVU_PRIMARY, MICROVU_SECONDARY):
                rows["runtime/" + Path(name).name] = cfg.prebuilt / name
            for name in REQUIRED_PREBUILT:
                if name.startswith(FFMPEG_BIN + "/") and name.endswith(".dll"):
                    rows["runtime/" + Path(name).name] = cfg.prebuilt / name
            runtime.check_source_dll_receipts(rows)
            exe = read_json(work / "link/receipt.json")["executable"]
            return record["runner"] == {"name": Path(runtime.EXE).name, "bytes": exe["bytes"], "sha256": exe["sha256"]}

        record = read_json(receipt)
        if record["complete"] is not True:
            return False
        if step.name == "runner-objekte":
            files = {row["object"]: row["sha256"] for row in record["objects"]}
            return (len(files) == len(record["objects"]) and files.keys() == set(OPTIONAL_PREBUILT["runner-objects"])
                    and all(sha256(out / name) == pin for name, pin in files.items()))
        if step.name == "ui-archive":
            return all(sha256(out / name) == record["archives"][name]["sha256"]
                       for name in OPTIONAL_PREBUILT["ui"] if name != "receipt.json")

        # Use the same fixed component paths as the linker, never a path from the receipt.
        from host_release.link_windows import MPEG2_LIBRARIES
        entry = (cfg.prebuilt if "runner-objects" in cfg.prebuilt_groups else work) / "runner-objects"
        ui = (cfg.prebuilt if "ui" in cfg.prebuilt_groups else work) / "ui"
        components = [*(entry / name for name in OPTIONAL_PREBUILT["runner-objects"]),
                      work / "host/ae3_research_runtime.lib", cfg.prebuilt / "iop/ae3_research_iop.lib",
                      *(ui / name for name in OPTIONAL_PREBUILT["ui"] if name != "receipt.json"),
                      *(cfg.prebuilt / FFMPEG_BIN / (name + ".lib") for name in MPEG2_LIBRARIES)]
        if (TOOLS / "recomp_achievements/upstream/SOURCE.txt").is_file():
            components.extend([out / "achievements/ae3_achievements.lib", out / "achievements/sdk/rl_achievements.lib"])
        return (step.name == "link" and matches(work / "ee-hot/receipt.json", record["optimized_ee"])
                and matches(work / "ee-build/report.json", record["ee_build"])
                and matches(work / "ee-build/build/build.ninja", record["ninja"])
                and matches(out / Path(runtime.EXE).name, record["executable"])
                and len(components) == len(record["components"])
                and all(matches(p, row) for p, row in zip(components, record["components"])))
    except (FileNotFoundError, NotADirectoryError, ValueError, TypeError, KeyError, IndexError, AttributeError):
        return False


def completed_ee_ok(out, state, jobs, env):
    """A rewind before the EE step can leave a completed tree. Never let Ninja bless a damaged one."""
    import ee_hot
    import ee_reuse
    import stat
    from hashlib import sha256 as digest
    try:
        ee_hot.checked_report(out)
        if "ee_pin" not in state:
            # Preserve the existing completed but non-reusable mode. Never mint a pin here.
            return (out / "build/build.ninja").stat().st_size > 0
        pin = state["ee_pin"]
        receipt = out / ee_reuse.RECEIPT
        info = receipt.lstat()
        if (not stat.S_ISREG(info.st_mode) or info.st_nlink != 1
                or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT
                or out.resolve(strict=True) != out or sha256(receipt) != pin):
            return False
        profile = ee_reuse.profile(out, True, jobs, parent_env=env)
        files = ee_reuse.artifacts(out, profile)
        expected = json.dumps([1, profile, files], sort_keys=True).encode()
        return digest(expected).hexdigest() == pin and receipt.read_bytes() == expected
    except (FileNotFoundError, NotADirectoryError, ValueError, TypeError, KeyError, IndexError, AttributeError):
        return False


def prepare_ee_command(cfg, step, state, env, log, executor, emit):
    """Record the pre-build profile, including when a changed input forced a restart."""
    import ee_reuse
    rebuilding = state.get("ee_rebuild") is True
    if rebuilding and cfg.package_build_id and cfg.work == WORK and hot_enabled(cfg):
        from host_release.prepare_ee_macros import COMPACT_SHA
        macros = cfg.work / "ee-macros/ps2_runtime_macros.h"
        if not resume_sources_ok(cfg) or sha256(macros) != COMPACT_SHA:
            raise BuildError("EE-Quellen geändert. Mit „Bau fortsetzen“ die Eingaben erneut herstellen.")

    state_path = cfg.work / STATE_FILE
    state.pop("ee_pending", None)
    state["ee_preparing"] = True
    save_state(state_path, state)
    # A rejected resume must start clean, even across a power loss during configuration.
    profile = ee_reuse.prepare(step, {} if rebuilding else state, env, log, executor, emit, cfg.jobs)
    if rebuilding and not profile:
        raise BuildError("Neue Compiler-Eingaben nicht bestätigt. Bitte das Protokoll prüfen und den Bau fortsetzen.")
    state.pop("ee_preparing", None)
    state.pop("ee_rebuild", None)
    command = step.command
    if profile:
        state["ee_pending"] = ee_reuse.profile_pin(profile)
        if step.output.exists():
            command = step.resume_command
    elif step.output.exists():
        set_aside(step.output)
    save_state(state_path, state)
    return command


def run_steps(cfg, steps, state, env, executor=execute, emit=print):
    total = len(steps)
    logs = cfg.work / "logs"
    state_path = cfg.work / STATE_FILE
    completed = state["completed"]
    packaged = cfg.package_build_id and cfg.work == WORK and hot_enabled(cfg)
    if completed != [step.name for step in steps[:len(completed)]]:
        raise BuildError("Die gespeicherten Bauschritte passen nicht zum aktuellen Bauplan.")
    if packaged and not isinstance(state.get("output_proofs"), dict):
        state["output_proofs"] = {}
    retry_locked(logs.mkdir, exist_ok=True)
    for index, step in enumerate(steps, 1):
        emit(f"SCHRITT {index}/{total} {step.name}", flush=True)
        # Rewinding an earlier step may leave a finished EE build outside the completed prefix.
        check_ee = (packaged and step.name == "ee-kompilierung"
                    and (index <= len(completed) or "ee_pin" in state))
        # A previous step can rewind the prefix, or state.json can still lack the
        # last entry after all 200 objects and their receipt were already written.
        check_hot = (packaged and index > len(completed) and step.name == "ee-hot" and "ee_pin" in state
                     and step.output is not None and retry_access(step.output.is_dir))
        if index <= len(completed) or check_ee or check_hot:
            if check_ee:
                emit("  Prüfe den bereits abgeschlossenen EE-Bau.", flush=True)
                ready = ("ee_pending" not in state and "ee_preparing" not in state
                         and retry_locked(completed_ee_ok, step.output, state, cfg.jobs, env))
            elif packaged and step.name == "ee-quellen":
                emit("  PAL-Quellen werden vor dem Fortsetzen geprüft.", flush=True)
                ready = resume_sources_ok(cfg)
            elif packaged and step.name in ("ee-makros", "vu0", "kernel-lookups", "hostarchiv"):
                ready = retry_locked(resume_host_ok, cfg, step, env)
            elif packaged and step.name in OUTPUT_PROOFS:
                ready = retry_access(resume_outputs_ok, cfg, step, state)
            else:
                ready = step.done is not None and step.done() and not host_compiler_changed(cfg, step, env)
            if ready:
                if index > len(completed):
                    completed.append(step.name)
                    save_state(state_path, state)
                emit("  bereits erledigt", flush=True)
                continue
            if step.done is not None:
                emit("  das bisherige Ergebnis fehlt oder ist unvollständig, baut ab hier erneut", flush=True)
            if packaged:
                for name in completed[index-1:]:
                    state["output_proofs"].pop(name, None)
            del completed[index-1:]
            save_state(state_path, state)
        if check_ee and step.output.exists():
            emit(f"  EE-Bau nicht bestätigt, gesichert unter {set_aside(step.output)}.", flush=True)
        command = step.command
        if step.name == "ee-quellen" and (previous := previous_sources(cfg, state)):
            command = [*command, "--previous-build", previous]
        rebuilt = step.name == "ee-kompilierung" and state.get("ee_rebuild") is True
        if step.output is not None and step.output.exists():
            preparing = (step.name == "ee-kompilierung" and state.pop("ee_preparing", None) is True
                         and "ee_pending" not in state and "ee_pin" not in state)
            if not rebuilt and step.resume_command is not None and resumable_compile(step.output, preparing=preparing):
                command = step.resume_command
                emit("  setzt den unterbrochenen Bau fort", flush=True)
            else:
                emit(f"  unvollständige Ausgabe verschoben nach {set_aside(step.output)}", flush=True)
        if step.prepare is not None:
            retry_locked(step.prepare)
        log = logs / f"{index:02}-{step.name}.log"
        progress = NinjaProgress(step.progress_log, emit, step.progress_unit) if step.progress_log is not None else None
        reuse = cfg.reuse_ee and not cfg.grouped_ee and step.name == "ee-kompilierung"
        renew = False
        if reuse:
            import ee_reuse
            # Resuming a compile whose seal was pending and never pinned: a receipt
            # left by the interrupted seal may be renewed, never reused.
            renew = (command is step.resume_command and bool(state.get("ee_pending"))
                     and "ee_pin" not in state)
            state.pop("ee_pin", None)
            if command is step.command:
                command = prepare_ee_command(cfg, step, state, env, log, executor, emit)
        for attempt in range(2):
            # Logs are appended on resume. Never retry because of a previous run's lock.
            start = retry_locked(log.stat).st_size if log.exists() else 0
            if reuse:
                emit("EE-Phase: build", flush=True)
            status = executor(command, log, env, progress)
            while command is step.resume_command and status == RESUME_REBUILD_REQUIRED:
                if reuse:
                    # Invalidate the previous proof before the first rename. Never import on this path.
                    state.pop("ee_pending", None)
                    state["ee_rebuild"] = True
                    save_state(state_path, state)
                    if rebuilt:
                        raise BuildError("Compiler-Eingaben erneut geändert. Mit „Bau fortsetzen“ neu prüfen.")
                    renew = False
                    rebuilt = True
                emit(f"  Compiler-Eingaben geändert. Alter Bau gesichert unter {set_aside(step.output)}.", flush=True)
                command = prepare_ee_command(cfg, step, state, env, log, executor, emit) if reuse else step.command
                start = retry_locked(log.stat).st_size if log.exists() else 0
                status = executor(command, log, env, progress)
            if not status:
                break
            details = tail(log, start=start)
            if attempt or not re.search(r"\[WinError (5|32|33)\]", details):
                break
            # Only repeat a clean step or a compiler job with a verified resume point.
            if step.output is not None and step.output.exists():
                if step.resume_command is None or not resumable_compile(step.output):
                    break
                command = step.resume_command
            emit("  Windows blockiert den Dateizugriff. Ein weiterer Versuch folgt automatisch.", flush=True)
            time.sleep(2)
        if status:
            raise BuildError(f"SCHRITT {index}/{total} {step.name} ist mit Status {status} fehlgeschlagen. "
                             f"Protokoll: {log}" + (f"\n{details}" if details else "")
                             + "\nNach der Behebung mit „Bau fortsetzen“ (--resume) weitermachen; "
                             "mit einer anderen ISO stattdessen neu bauen.")
        if step.done is not None and not step.done():
            raise BuildError(f"SCHRITT {index}/{total} {step.name} meldete Erfolg, aber sein Ergebnis fehlt "
                             f"oder ist unvollständig. Protokoll: {log}")
        pending = state.get("ee_pending") if reuse else None
        if pending:
            emit("EE-Phase: seal", flush=True)
            try:
                state["ee_pin"] = ee_reuse.seal(step.output, pending, renew=renew, jobs=cfg.jobs, parent_env=env)
            except (ee_reuse.CompilerEnvironmentUnavailable, PermissionError):
                raise
            except ee_reuse.INVALID as exc:
                emit(f"  Bau fertig, Wiederverwendung nicht bestätigt ({exc}).", flush=True)
            state.pop("ee_pending", None)
        if packaged and step.name in OUTPUT_PROOFS:
            proof = retry_access(sha256, step.output / OUTPUT_PROOFS[step.name])
            state["output_proofs"][step.name] = proof
        completed.append(step.name)
        save_state(state_path, state)


def manifest_overview(cfg, emit):
    """Liest für den Trockenlauf nur die Namen im Manifest, ohne Dateien zu prüfen."""
    try:
        files = read_json(cfg.prebuilt / PREBUILT_MANIFEST)["files"]
        names = {name.casefold() for name in files}
        cfg.recompiler_sha256 = files.get(RECOMPILER, cfg.recompiler_sha256)
        cfg.prebuilt_groups = frozenset(group for group, members in OPTIONAL_PREBUILT.items()
                                        if all(f"{group}/{member}".casefold() in names for member in members))
    except (OSError, ValueError, KeyError, TypeError, AttributeError):
        emit(f"Hinweis: {cfg.prebuilt / PREBUILT_MANIFEST} ist nicht lesbar. Gezeigt werden alle optionalen Bauschritte.")


def dry_run(cfg, emit=print):
    vswhere, script, environment = toolchain_commands(LOCAL / "ae3-msvc-<temporär>")
    emit("Trockenlauf: Es wird nichts ausgeführt und nichts geschrieben.")
    manifest_overview(cfg, emit)
    emit("WERKZEUGE")
    emit("  " + subprocess.list2cmdline(vswhere))
    emit(f"  (intern) schreibt {script}:")
    emit("    " + environment_script(VS_BUILD_TOOLS / "Common7/Tools/VsDevCmd.bat").splitlines()[1])
    emit("  " + subprocess.list2cmdline(environment))
    steps = plan_steps(cfg)
    for index, step in enumerate(steps, 1):
        emit(f"SCHRITT {index}/{len(steps)} {step.name}")
        for note in step.notes:
            emit("  " + note)
        emit("  " + subprocess.list2cmdline([str(part) for part in step.command]))
        if step.resume_command is not None:
            emit("  bei --resume: " + subprocess.list2cmdline([str(part) for part in step.resume_command]))
    return 0


LENGTH_MESSAGE = ("Der Ordnerpfad des Pakets ist zu lang ({length} Zeichen, höchstens {limit}): {path}\n"
                  "Der Bau legt darunter sehr lange Dateipfade an und würde mittendrin scheitern. "
                  "Bitte entpacke das Paket in einen kurzen Ordner, zum Beispiel C:\\Spiele\\AE3, "
                  "und starte dort neu.")


def path_too_long(root):
    return windows_path_length(root) > MAX_ROOT_LENGTH


def check_iso(iso):
    from host_release.prepare_ee_sources import read_iso_executable

    try:
        read_iso_executable(iso)
    except (OSError, ValueError) as error:
        raise BuildError(str(error)) from error


@contextmanager
def build_guard(work):
    # Stay outside both directories. A terminated launcher releases the OS lock on close.
    work.parent.mkdir(parents=True, exist_ok=True)
    with work.with_name(work.name + ".lock").open("a+b") as handle:
        handle.seek(0)
        try:
            if os.name == "nt":
                import msvcrt
                msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
            else:
                import fcntl
                fcntl.flock(handle, fcntl.LOCK_NB | fcntl.LOCK_EX)
        except OSError as exc:
            raise BuildError(f"Der Bauordner wird bereits verwendet: {work}") from exc
        yield


def build(cfg, resume, environment=developer_environment, executor=execute, emit=print, fresh=False):
    root = cfg.work.parent.parent
    if path_too_long(root):
        raise BuildError(LENGTH_MESSAGE.format(length=windows_path_length(root), limit=MAX_ROOT_LENGTH, path=root))
    check_iso(cfg.iso)
    from toolchain import check_git
    if problem := check_git():
        raise BuildError(problem + " Bitte Git für Windows installieren (zum Beispiel über den Launcher "
                         "oder: winget install --id Git.Git --exact --source winget) und neu starten.")
    for label, path in (("Host-Quellbaum", cfg.host_source), ("PS2Recomp-Checkout", cfg.ps2recomp)):
        if not path.is_dir():
            raise BuildError(f"{label} fehlt: {path}")
    emit("Vorab-Bauteile werden geprüft …", flush=True)
    cfg.manifest_sha256, cfg.recompiler_sha256, cfg.prebuilt_groups = retry_locked(verify_prebuilt, cfg.prebuilt)
    cfg.package_build_id = retry_locked(read_build_id, PROJECT, verify_files=True)
    check_package_mode(cfg)
    if cfg.package_build_id and any(
        actual.resolve() != packaged.resolve()
        for actual, packaged in ((cfg.prebuilt, PROJECT / "prebuilt"), (cfg.host_source, DEFAULT_HOST_SOURCE),
                                 (cfg.ps2recomp, DEFAULT_PS2RECOMP))
    ):
        raise BuildError("Dieser Bau muss die mit dem Paket gelieferten Vorab-Bauteile und Quellen verwenden.")
    if not resume and not fresh and cfg.work.exists():
        raise BuildError(f"Unter {cfg.work} liegt bereits ein Bau. Mit --resume fortsetzen, mit --fresh neu "
                         "beginnen (der alte Bau wird beiseitegelegt) oder den Ordner selbst entfernen.")
    emit("Visual-Studio-Umgebung wird eingerichtet …", flush=True)
    env = environment()
    if env.get("AE3_ISOLATED_VS") == "1":
        emit("Visual Studio mit isoliertem Suchpfad geprüft. Compiler- und Linktest bestanden.", flush=True)
    with build_guard(cfg.work):
        state = open_state(cfg, resume, fresh)
        steps = plan_steps(cfg, Path(env["AE3_VS_INSTALL"]))
        run_steps(cfg, steps, state, env, executor, emit)
    runtime = cfg.work / "windows-runtime"
    emit(f"Laufzeitvorlage fertig: {runtime}")
    emit("Spiel einrichten: python tools/setup_preview.py --root local/windows-preview "
         f"--runtime-root \"{runtime}\" --iso \"{cfg.iso}\"")
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--iso", type=Path, required=True, help="Eigene europäische Disc SCES-53642 als ISO.")
    parser.add_argument("--prebuilt", type=Path, required=True, help="Ordner der Vorab-Bauteile mit prebuilt-manifest.json.")
    parser.add_argument("--jobs", type=int, choices=range(1, MAX_JOBS + 1), default=default_jobs(),
                        metavar=f"1–{MAX_JOBS}", help="Parallele Compilerläufe für den EE-Bau (Hostbau höchstens 2).")
    parser.add_argument("--grouped-ee", action="store_true",
                        help="Versuch: EE-Quellen in Gruppen kompilieren. Beim Fortsetzen erneut angeben.")
    parser.add_argument("--pal-hud-anchors", action="store_true",
                        help="Die geprüften PAL-HUD-Anker für 16:9 einbauen. Beim Fortsetzen erneut angeben.")
    parser.add_argument("--hot-ee", action="store_true",
                        help="Optimierten Bau im Quellbaum aktivieren. Im Windows-Paket bereits aktiv.")
    parser.add_argument("--resume", action="store_true", help="Einen unterbrochenen Bau fortsetzen.")
    parser.add_argument("--fresh", action="store_true",
                        help="Einen vorhandenen Bau beiseitelegen (release-build.abgebrochen-N) und neu beginnen.")
    parser.add_argument("--dry-run", action="store_true", help="Alle Befehle anzeigen, ohne sie auszuführen.")
    parser.add_argument("--host-source", type=Path, default=DEFAULT_HOST_SOURCE, help=argparse.SUPPRESS)
    parser.add_argument("--ps2recomp", type=Path, default=DEFAULT_PS2RECOMP, help=argparse.SUPPRESS)
    args = parser.parse_args(argv)
    if args.hot_ee and (args.pal_hud_anchors or args.grouped_ee):
        parser.error("--hot-ee ist mit --pal-hud-anchors und --grouped-ee nicht kombinierbar.")
    if args.resume and args.fresh:
        parser.error("--resume und --fresh schließen sich aus.")
    cfg = Config(iso=args.iso.resolve(), prebuilt=args.prebuilt.resolve(), jobs=args.jobs,
                 host_source=args.host_source.resolve(), ps2recomp=args.ps2recomp.resolve(), grouped_ee=args.grouped_ee,
                 pal_hud_anchors=args.pal_hud_anchors, reuse_ee=not args.grouped_ee, hot_ee=args.hot_ee)
    try:
        if args.dry_run:
            cfg.package_build_id = read_build_id(PROJECT)
            check_package_mode(cfg)
            return dry_run(cfg)
        return build(cfg, args.resume, fresh=args.fresh)
    except (BuildError, ValueError) as error:
        print(f"Bau fehlgeschlagen. {error}", file=sys.stderr)
    except KeyboardInterrupt:
        print("Abgebrochen. Mit --resume fortsetzen.", file=sys.stderr)
        return 130
    except OSError as error:
        print(f"Bau fehlgeschlagen. {error}", file=sys.stderr)
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
