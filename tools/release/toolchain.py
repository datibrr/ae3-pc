"""MSVC-Build-Tools für den lokalen Windows-x64-Build."""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
from collections.abc import Callable, Sequence
from dataclasses import dataclass
from pathlib import Path

MSVC_VERSION = "14.44.35207"
SDK_VERSION = "10.0.26100.0"
NINJA_RELATIVE = Path("Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja/ninja.exe")
CMAKE_RELATIVE = Path("Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe")
_VC_COMPONENT = "Microsoft.VisualStudio.Component.VC.Tools.x86.x64"
# Reserve for the generated EE build paths under local/release-build.
MAX_ROOT_LENGTH = 80


class ToolchainError(RuntimeError):
    """Die Build-Werkzeuge konnten nicht ermittelt oder gestartet werden."""


@dataclass
class CheckResult:
    ok: bool
    install_path: Path | None
    vsdevcmd: Path | None
    missing: list[str]


def windows_path_length(root: str | Path) -> int:
    return len(str(Path(root).resolve()).encode("utf-16-le", errors="surrogatepass")) // 2


def _program_files_x86() -> Path:
    value = os.environ.get("ProgramFiles(x86)")
    if not value:
        raise ToolchainError("Die Umgebungsvariable ProgramFiles(x86) fehlt.")
    return Path(value)


def find_build_tools() -> list[Path]:
    """Liefert die von vswhere gemeldeten VS-2022-Installationen mit x86/x64-VC-Tools."""
    vswhere = (
        _program_files_x86() / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
    )
    try:
        result = subprocess.run(
            [
                str(vswhere), "-products", "*", "-version", "[17.0,18.0)", "-requires", _VC_COMPONENT,
                "-format", "json", "-utf8",
            ],
            capture_output=True,
            check=False,
        )
    except FileNotFoundError as exc:
        raise ToolchainError("vswhere.exe wurde im Visual-Studio-Installer nicht gefunden.") from exc
    except OSError as exc:
        raise ToolchainError("vswhere.exe konnte nicht gestartet werden.") from exc

    if result.returncode:
        raise ToolchainError(f"vswhere.exe meldete den Fehlercode {result.returncode}.")
    try:
        entries = json.loads(result.stdout.decode("utf-8-sig"))
    except (UnicodeError, ValueError) as exc:
        raise ToolchainError("vswhere.exe lieferte kein gültiges UTF-8-JSON.") from exc
    if not isinstance(entries, list):
        raise ToolchainError("Die Ausgabe von vswhere.exe ist keine Installationsliste.")

    paths: list[Path] = []
    for entry in entries:
        value = entry.get("installationPath") if isinstance(entry, dict) else None
        if not isinstance(value, str) or not value.strip() or "\x00" in value:
            raise ToolchainError("In der Ausgabe von vswhere.exe fehlt ein gültiger Installationspfad.")
        path = Path(value)
        if path not in paths:
            paths.append(path)
    return paths


def _check_file(path: Path, description: str, missing: list[str]) -> bool:
    try:
        if path.is_file():
            return True
    except OSError:
        missing.append(f"{description} konnte nicht geprüft werden.")
        return False
    missing.append(f"{description} fehlt.")
    return False


GIT_MISSING = "Git für Windows (git.exe im PATH) fehlt; mehrere Bauschritte rufen git auf."


def _installed_git_folders() -> list[Path]:
    """Standardordner von Git für Windows (systemweit und pro Benutzer)."""
    folders = []
    for variable in ("ProgramW6432", "ProgramFiles"):
        if os.environ.get(variable):
            folders.append(Path(os.environ[variable]) / "Git" / "cmd")
    if os.environ.get("LOCALAPPDATA"):
        folders.append(Path(os.environ["LOCALAPPDATA"]) / "Programs" / "Git" / "cmd")
    return folders


def check_git(which: Callable[[str], str | None] | None = None) -> str | None:
    """Liefert eine Mängelmeldung, wenn git.exe fehlt, sonst None.

    Ein gerade per winget installiertes Git steht noch nicht im PATH dieses Prozesses; liegt es im
    Standardordner, wird dieser Ordner für den eigenen Prozess und alle Bauschritte vorne angehängt."""
    which = which or shutil.which
    if which("git"):
        return None
    for folder in _installed_git_folders():
        if (folder / "git.exe").is_file():
            os.environ["PATH"] = str(folder) + os.pathsep + os.environ.get("PATH", "")
            return None if which("git") else GIT_MISSING
    return GIT_MISSING


def git_install_command() -> list[str]:
    """Liefert den winget-Befehl für Git für Windows, ohne ihn auszuführen."""
    return ["winget", "install", "--id", "Git.Git", "--exact", "--source", "winget"]


def run_git_install(confirm: Callable[[str], bool], log: Path | None = None) -> bool:
    """Wie run_install, aber für Git für Windows; False bei Ablehnung."""
    if not confirm("Git für Windows über winget installieren? Der Bau braucht git.exe. "
                   "Nur bei Ja wird die Installation gestartet."):
        return False
    return _run_winget(git_install_command(), log)


def check(
    required_msvc: str = MSVC_VERSION,
    required_sdk: str = SDK_VERSION,
    require_git: bool = False,
) -> CheckResult:
    """Prüft alle Kandidaten und liefert den ersten mit den wenigsten Mängeln.

    Mit ``require_git`` zählt ein fehlendes git.exe ebenfalls als Mangel (Bauschritte 1, 3, 6, 7 und 10)."""
    result = _check_msvc(required_msvc, required_sdk)
    if require_git and (problem := check_git()):
        return CheckResult(False, result.install_path, result.vsdevcmd, [*result.missing, problem])
    return result


def _check_msvc(required_msvc: str, required_sdk: str) -> CheckResult:
    common: list[str] = []
    try:
        root = _program_files_x86()
    except ToolchainError as exc:
        return CheckResult(False, None, None, [str(exc)])

    header = root / "Windows Kits" / "10" / "Include" / required_sdk / "um" / "windows.h"
    _check_file(header, f"Windows-SDK {required_sdk}: um\\windows.h", common)

    try:
        installs = find_build_tools()
    except ToolchainError as exc:
        return CheckResult(False, None, None, [str(exc), *common])
    if not installs:
        return CheckResult(
            False, None, None,
            ["Keine Visual-Studio-Installation mit x86/x64-VC-Tools gefunden.", *common],
        )

    candidates: list[CheckResult] = []
    for path in installs:
        missing = common.copy()
        bin_dir = path / "VC" / "Tools" / "MSVC" / required_msvc / "bin" / "Hostx64" / "x64"
        for name in ("cl.exe", "lib.exe"):
            _check_file(bin_dir / name, f"MSVC {required_msvc} (Host und Ziel x64): {name}", missing)
        devcmd = path / "Common7" / "Tools" / "VsDevCmd.bat"
        has_devcmd = _check_file(devcmd, "Common7\\Tools\\VsDevCmd.bat", missing)
        _check_file(path / NINJA_RELATIVE, "C++-CMake-Tools für Windows (Ninja)", missing)
        _check_file(path / CMAKE_RELATIVE, "C++-CMake-Tools für Windows (cmake.exe)", missing)
        candidates.append(CheckResult(not missing, path, devcmd if has_devcmd else None, missing))
    return min(candidates, key=lambda candidate: len(candidate.missing))


REQUIRED_COMPONENTS = (
    "Microsoft.VisualStudio.Component.VC.14.44.17.14.x86.x64",
    "Microsoft.VisualStudio.Component.Windows11SDK.26100",
    "Microsoft.VisualStudio.Component.VC.CMake.Project",
)


def install_command(existing: Path | None = None) -> list[str]:
    """Liefert den Installationsbefehl, ohne ihn auszuführen.

    Ist schon eine Visual-Studio-Installation vorhanden, meldet winget nur „bereits installiert“ und ergänzt
    nichts. Dann ergänzt der Visual Studio Installer die fehlenden Komponenten in genau dieser Installation."""
    adds = [part for component in REQUIRED_COMPONENTS for part in ("--add", component)]
    if existing is not None:
        installer = _program_files_x86() / "Microsoft Visual Studio" / "Installer" / "setup.exe"
        return [str(installer), "modify", "--installPath", str(existing), *adds,
                "--passive", "--norestart"]
    override = " ".join(["--passive --wait", *adds])
    return [
        "winget", "install", "--id", "Microsoft.VisualStudio.2022.BuildTools",
        "--exact", "--source", "winget", "--override", override,
    ]


def run_install(confirm: Callable[[str], bool], log: Path | None = None, existing: Path | None = None) -> bool:
    """Liefert False bei Ablehnung, True bei Erfolg; meldet Startfehler als Ausnahme.

    Mit ``log`` läuft winget ohne Konsolenfenster und ohne Eingabekanal; die Ausgabe landet in der Datei,
    damit ein Fehlschlag (zum Beispiel ohne Administratorrechte) nachvollziehbar bleibt."""
    question = (
        f"Fehlende Komponenten (MSVC 14.44, Windows SDK 26100, CMake) in der vorhandenen Visual-Studio-"
        f"Installation {existing} mit dem Visual Studio Installer von Microsoft ergänzen? "
        if existing is not None else
        "Visual Studio 2022 Build Tools von Microsoft über winget installieren? ")
    if not confirm(question + "Der Download umfasst mehrere GB. Nur bei Ja wird die Installation gestartet."):
        return False
    command = install_command(existing)
    if existing is not None:
        return _run_winget(elevated(command), log, repairing_visual_studio=True)
    return _run_winget(command, log)


def elevated(command: list[str]) -> list[str]:
    """Startet den Visual Studio Installer über UAC und wartet auf sein Ende.

    setup.exe verlangt Administratorrechte; ein direkter Start aus dem Launcher schlüge mit WinError 740
    fehl. Start-Process -Verb RunAs zeigt die UAC-Abfrage, wartet und gibt den Exitcode weiter."""
    def quoted(text: str) -> str:
        return "'" + text.replace("'", "''") + "'"
    arguments = subprocess.list2cmdline(command[1:])
    script = (f"$p = Start-Process -FilePath {quoted(command[0])} -ArgumentList {quoted(arguments)} "
              "-Verb RunAs -Wait -PassThru -ErrorAction Stop; exit $p.ExitCode")
    return ["powershell", "-NoProfile", "-NonInteractive", "-Command", script]


def _run_winget(
    command: list[str], log: Path | None, *, repairing_visual_studio: bool = False,
) -> bool:
    installer = "Der Visual Studio Installer" if repairing_visual_studio else "winget"
    hint = f" Protokoll: {log}" if log is not None else ""
    try:
        if log is None:
            subprocess.run(command, check=True)
        else:
            log.parent.mkdir(parents=True, exist_ok=True)
            with log.open("ab") as stream:
                subprocess.run(
                    command, check=True, stdin=subprocess.DEVNULL, stdout=stream,
                    stderr=subprocess.STDOUT, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
                )
    except subprocess.CalledProcessError as exc:
        if repairing_visual_studio and exc.returncode in (1641, 3010):
            raise ToolchainError("Visual Studio wurde ergänzt. Ein Windows-Neustart ist erforderlich. "
                                 f"Öffne danach AE3.cmd erneut.{hint}") from exc
        raise ToolchainError(f"{installer} meldete den Fehlercode {exc.returncode}.{hint}") from exc
    except OSError as exc:
        raise ToolchainError(f"{installer} konnte nicht gestartet werden.{hint}") from exc
    return True


def _cmd_diagnostic(data: bytes) -> str:
    if data.startswith((b"\xff\xfe", b"\xfe\xff")):
        return data.decode("utf-16", errors="replace").strip()
    if b"\x00" in data:
        return data.decode("utf-16-le", errors="replace").strip()
    return data.decode("oem" if os.name == "nt" else "utf-8", errors="replace").strip()


def dev_environment(vsdevcmd: str | Path) -> dict[str, str]:
    """Liest die x64-Entwicklerumgebung, ohne die eigene Umgebung zu verändern."""
    try:
        path = os.fspath(vsdevcmd)
    except TypeError as exc:
        raise ToolchainError("Für VsDevCmd.bat wurde kein gültiger Pfad übergeben.") from exc
    if not isinstance(path, str) or not path or any(c in path for c in '"%\r\n\x00'):
        raise ToolchainError("Der Pfad zu VsDevCmd.bat ist leer oder enthält für cmd unzulässige Zeichen.")

    system_root = os.environ.get("SystemRoot")
    exe = str(Path(system_root) / "System32" / "cmd.exe") if system_root else "cmd.exe"
    # cmd /s entfernt das erste und das letzte Anführungszeichen um den Befehl.
    # /d deaktiviert AutoRun, /v:off die verzögerte Expansion, /u kodiert „set“ als UTF-16LE.
    command = (
        f'"{exe}" /d /v:off /u /s /c '
        f'""{path}" -arch=x64 -host_arch=x64 -vcvars_ver={MSVC_VERSION} >nul && set"'
    )
    try:
        result = subprocess.run(command, executable=exe, capture_output=True, check=False)
    except OSError as exc:
        raise ToolchainError("cmd.exe konnte für VsDevCmd.bat nicht gestartet werden.") from exc
    if result.returncode:
        detail = _cmd_diagnostic(result.stderr)
        suffix = f": {detail}" if detail else "."
        raise ToolchainError(f"VsDevCmd.bat meldete den Fehlercode {result.returncode}{suffix}")

    try:
        text = result.stdout.decode("utf-16-le").removeprefix("\ufeff")
    except UnicodeError as exc:
        raise ToolchainError("Die Ausgabe von cmd.exe ist kein gültiges UTF-16LE.") from exc

    env: dict[str, str] = {}
    # Nur CR/LF trennen Windows-Zeilen. Einträge wie =C:=... sind keine Variablen.
    for line in text.split("\n"):
        name, sep, value = line.removesuffix("\r").partition("=")
        if sep and name:
            env[name] = value
    if not env:
        raise ToolchainError("cmd.exe lieferte keine auswertbare Entwicklerumgebung.")
    return env


def main(argv: Sequence[str] | None = None) -> int:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(errors="backslashreplace")
    args = list(sys.argv[1:] if argv is None else argv)
    usage = "Aufruf: python toolchain.py {check|install-command}"
    if args in (["-h"], ["--help"]):
        print(usage)
        return 0
    if args == ["install-command"]:
        print(subprocess.list2cmdline(install_command()))
        return 0
    if args != ["check"]:
        print(usage, file=sys.stderr)
        return 1

    result = check(require_git=True)
    if result.ok:
        print(f"Build-Werkzeuge für x64 sind vollständig: {result.install_path}")
        return 0
    print("Build-Werkzeuge sind nicht vollständig.")
    if result.install_path is not None:
        print(f"Geprüfte Installation mit den wenigsten Mängeln: {result.install_path}")
    for item in result.missing:
        print(f"- {item}")
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
