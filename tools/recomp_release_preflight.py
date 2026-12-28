"""Lokale Windows-Vorschau zusammenstellen, prüfen und starten."""

import argparse
from contextlib import contextmanager, nullcontext
import ctypes
import hashlib
import importlib.util
import json
import mmap
import os
from pathlib import Path, PurePosixPath
import re
from runpy import run_path
import shutil
import subprocess
import sys
from tempfile import NamedTemporaryFile, TemporaryDirectory, mkdtemp
import time


MANIFEST = "ae3-release-inputs.json"
RUNTIME_MANIFEST = "ae3-runtime-inputs.json"
DISC_MANIFEST = "disc-inputs.json"
STARTER = "recomp_release_preflight.py"
CARD_VALIDATOR = "runtime/card_fs.py"
RAW_CARD_BYTES = 16_384 * (512 + 16)
RAW_CARD_BATCH = "PS2X_RESEARCH_MC_SYNC_RPC"
LIVE_PAD_CAPTURE = "PS2X_RESEARCH_PAD_CAPTURE_LIVE"
NO_TIME_LIMIT = "--no-time-limit"
LAUNCHER_UI_ENV = "PS2X_HOST_LAUNCHER_UI"
DISPLAY_RATES = (50, 60, 75, 90, 100, 120, 144, 150, 165, 180, 200, 240, 250)
LAUNCHER_UI_LINES = frozenset((b"[ae3-ui] controls", b"[ae3-ui] settings", b"[ae3-ui] github"))
LAUNCHER_UI_MAX_LINE = max(map(len, LAUNCHER_UI_LINES)) + 1  # optional CR before LF
LAUNCHER_UI_READ_SIZE = 256 * 1024
CONTROLLER_SLOTS = ("auto", "1", "2", "3", "4")
CONTROLLER_SLOT_ENV = "PS2X_HOST_CONTROLLER_SLOT"
CONTROLLER_GUID_ENV = "PS2X_HOST_CONTROLLER_GUID"
CONTROLLER_GUID = re.compile(r"[0-9a-f]{32}")
LIST_CONTROLLERS = "--list-controllers"
INPUT_BINDINGS_ENV = "PS2X_HOST_INPUT_BINDINGS"
LIVE_INPUT_BINDINGS_ENV = "PS2X_HOST_LIVE_INPUT_BINDINGS"
LIVE_INPUT_BINDINGS_FILE = "launcher_input.bindings"
MAX_INPUT_BINDINGS_BYTES = 4096
# Wire order matches ps2x::pad_mapping. Do not sort the keys by name.
INPUT_BUTTONS = ("Up", "Down", "Left", "Right", "Cross", "Circle", "Square", "Triangle",
                 "L1", "R1", "L2", "R2", "Start", "Select", "L3", "R3")
INPUT_AXES = ("LeftX", "LeftY", "RightX", "RightY")
KEYBOARD_AXES = tuple(axis + direction for axis in INPUT_AXES for direction in ("-", "+"))
# Windows keyboard keys from the pinned Raylib header, excluding KEY_NULL,
# KEY_ESCAPE, KEY_F11 and Android-only keys.
KEYBOARD_KEYS = {32, 39, 44, 45, 46, 47, 59, 61, 96, 301,
                 *range(48, 58), *range(65, 94), *range(257, 270), *range(280, 285),
                 *range(290, 300), *range(320, 337), *range(340, 349)}
GAMEPAD_BUTTONS = range(1, 18)
GAMEPAD_AXES = {-4, -3, -2, -1, 1, 2, 3, 4}
DEFAULT_INPUT_BINDINGS = ",".join(["-99"] * (2 * len(INPUT_BUTTONS) + len(KEYBOARD_AXES) + len(INPUT_AXES)))
SCRIPTED_PAD = "PS2X_RESEARCH_PAD_PLAN"
SCRIPTED_PAD_TAPE = "session/host/research_pad_plan.txt"
RAW_CARD_RECEIPT_FORMAT = b"[raw8-clean] v=1 work_origin=%s sha256=%s\n\0"
RAW_CARD_PERSISTENCE = re.compile(rb"\[raw8-clean\] v=1 work_origin=([a-f0-9]{64}) sha256=([a-f0-9]{64})")
STARTUP_TIMEOUT_S = 45
RUNTIME_WINDOW_CLOSE = b"[run] window close requested, breaking out of loop"
ELF = "disc/SCES_536.42"
PAL_ELF = "aad6ae764e5ed8a2ff5bfcb54f217a39f588a74596319de48aa2c053ae96bf5f"
DATA = "disc/DATA.BIN"
# Keep the verified linker/template name and the installed player name separate.
EXE = "runtime/ae3_research_runner.exe"
PLAYER_EXE = "runtime/Ape Escape 3 PC.exe"
GS_DLL = "runtime/ae3_pcsx2_gs_raw_stream.dll"
GS_RESOURCES = "runtime/resources"
GS_SCRATCH = "pcsx2_gs_scratch"
BOOT2 = r"cdrom0:\SCES_536.42;1"
GS_PATHS = {
    "PS2X_RESEARCH_GS_PCSX2_DLL": GS_DLL,
    "PS2X_RESEARCH_GS_PCSX2_RESOURCES": GS_RESOURCES,
    "PS2X_RESEARCH_GS_PCSX2_SCRATCH": GS_SCRATCH,
}
HOST_TOGGLES = {"PS2X_HOST_SETTINGS", "PS2X_HOST_PAD_PROBE", "AE3_RESEARCH_PRESENTATION_STORAGE"}
CRT = ("MSVCP140.dll", "MSVCP140_ATOMIC_WAIT.dll", "VCRUNTIME140.dll", "VCRUNTIME140_1.dll")
LEGACY_SECOND_ENGINE = "runtime/ae3_microvu_exact_c20.dll"
MADD_ENGINE = "runtime/ae3_microvu_exact_c20_madd.dll"
# Pfadbereinigte microVU-Builds (microvu/manifest.json 8c59799e…, ohne Entwicklerpfade);
# die älteren Pins 6e3b1e4d…/4483007d… enthielten absolute Benutzerpfade.
MADD_PINS = {
    "runtime/ae3_microvu.dll": "dd8ed92ccc80e0a075d70f18575ac794d0520571572ea1fec27f0bb6aa7794d0",
    MADD_ENGINE: "cf3a59e1d58c93820384b70d21d0c9817ebf8e03d79737f736b19dc7804cb2c6",
}
DISC_FILES = {
    ELF, DATA, "disc/SYSTEM.CNF", "disc/IOPRP300.IMG",
    "session/host/ioprp_table_index_10.elf", "session/host/ioprp_table_index_12.elf",
}
REQUIRED = DISC_FILES | {
    EXE, GS_DLL,
    "runtime/ae3_microvu.dll", LEGACY_SECOND_ENGINE,
}
MEDIA_DLLS = (
    {"runtime/avcodec-61.dll", "runtime/avutil-59.dll", "runtime/swscale-8.dll"},
    {"runtime/avcodec-62.dll", "runtime/avutil-60.dll", "runtime/swscale-9.dll"},
)


def sha256(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def read_json(path):
    return json.loads(path.read_bytes())


def receipt_file(row):
    path = Path(row["path"])
    size = path.stat().st_size
    if size != row.get("bytes", size) or sha256(path) != row["sha256"]:
        raise ValueError(f"Lokaler Beleg stimmt nicht mehr: {path.name}")
    return path


def option(command, flag):
    return command[command.index(flag) + 1]


def sources(plan):
    """Relate one already accepted local D1 plan to installation-relative paths."""
    if not plan.get("d1_diagnostics") or not plan.get("gs_pipelined"):
        raise ValueError("Der Beleg muss zum geprüften DMA1-/GS-Startprofil gehören.")
    report = read_json(receipt_file(plan["prepared_report"]))
    if not report["prepared"] or report.get("private_card"):
        raise ValueError("Der Beleg muss einen vorbereiteten Start ohne mitgebrachte Karte beschreiben.")
    command = plan["command"]
    exe = receipt_file(plan["executable"])
    bridge = receipt_file(plan["gs_pipelined"]["PS2X_RESEARCH_GS_PCSX2_DLL"])
    disc = Path(option(command, "--cd-root"))
    elf = Path(option(command, "--elf"))
    inputs = report["inputs_before"]
    expected_elf = inputs[str(elf)]
    if (expected_elf != PAL_ELF or option(command, "--boot2") != BOOT2
            or elf.name != "SCES_536.42"
            or any(sha256(path) != expected_elf for path in (elf, disc / elf.name))):
        raise ValueError("Die Disc passt nicht zur geprüften Europa-ELF des Startbelegs.")
    for path in (disc / "SYSTEM.CNF", disc / "IOPRP300.IMG"):
        if sha256(path) != inputs[str(path)]:
            raise ValueError(f"Disc-Datei stimmt nicht mehr mit dem Startbeleg überein: {path.name}")
    rows = {
        ELF: elf,
        DATA: disc / "DATA.BIN",
        "disc/SYSTEM.CNF": disc / "SYSTEM.CNF",
        "disc/IOPRP300.IMG": disc / "IOPRP300.IMG",
        f"runtime/{exe.name}": exe,
        f"runtime/{bridge.name}": bridge,
    }
    for dll in sorted(exe.parent.glob("*.dll")):
        rows.setdefault(f"runtime/{dll.name}", dll)
    for module in report["cold_iop"]["modules"]:
        path = receipt_file(dict(path=module["prepared_path"], sha256=module["module_sha256"],
                                 bytes=module["module_bytes"]))
        rows[f"session/host/{path.name}"] = path
    resources = Path(report["extra_environment"]["PS2X_RESEARCH_GS_PCSX2_RESOURCES"])
    for path in sorted(resources.rglob("*")):
        if path.is_file():
            rows[f"runtime/resources/{path.relative_to(resources).as_posix()}"] = path
    return rows


def check_layout(names):
    names = set(names)
    missing = REQUIRED - names
    if MADD_ENGINE in names:
        missing.discard(LEGACY_SECOND_ENGINE)
    if missing:
        raise ValueError(f"Pflichtdatei fehlt im Manifest: {min(missing)}")
    media = names & (MEDIA_DLLS[0] | MEDIA_DLLS[1])
    if media not in MEDIA_DLLS:
        raise ValueError("Das Paket braucht avcodec, avutil und swscale aus derselben FFmpeg-Fassung.")
    if not any(name.startswith("runtime/resources/shaders/dx11/") for name in names):
        raise ValueError("D3D11-Shader fehlen im Manifest.")


def check_media_link(names, runner):
    media = set(names) & (MEDIA_DLLS[0] | MEDIA_DLLS[1])
    with runner.open("rb") as source, mmap.mmap(source.fileno(), 0, access=mmap.ACCESS_READ) as executable:
        for name in sorted(media):
            if executable.find(PurePosixPath(name).name.encode("ascii") + b"\0") == -1:
                raise ValueError(f"FFmpeg-DLL passt nicht zur Laufzeit: {name}")


def check_source_dll_receipts(rows):
    pcsx2_receipt = rows.get("runtime/licenses/source-components.json")
    if pcsx2_receipt is not None:
        source = read_json(pcsx2_receipt)
        if "runner" in source:
            runner = rows[EXE]
            expected_runner = dict(name=PurePosixPath(EXE).name, bytes=runner.stat().st_size, sha256=sha256(runner))
            if source["runner"] != expected_runner:
                raise ValueError("Der Quellbeleg passt nicht zum mitgelieferten Runner.")
        names = {GS_DLL, LEGACY_SECOND_ENGINE, *MADD_PINS} & rows.keys()
        expected = [dict(name=PurePosixPath(name).name, bytes=rows[name].stat().st_size,
                         sha256=sha256(rows[name])) for name in sorted(names)]
        reported = source["pcsx2"]["built_binaries"]
        if sorted(reported, key=lambda row: row["name"]) != expected:
            raise ValueError("Der PCSX2-Quellbeleg passt nicht zu den mitgelieferten Grafik- und microVU-DLLs.")

    ffmpeg_receipt = rows.get("runtime/licenses/ffmpeg/source.json")
    if ffmpeg_receipt is not None:
        names = (MEDIA_DLLS[0] | MEDIA_DLLS[1]) & rows.keys()
        expected = {PurePosixPath(name).name: sha256(rows[name]) for name in names}
        if read_json(ffmpeg_receipt)["dlls"] != expected:
            raise ValueError("Der FFmpeg-Quellbeleg passt nicht zu den mitgelieferten DLLs.")


def check_engine_pins(files, runner):
    if MADD_ENGINE not in files:
        return
    digests = {name: files[name]["sha256"] for name in MADD_PINS}
    if digests == MADD_PINS:
        return
    # Fresh links embed the exact binary pins checked by the VU loader.
    with runner.open("rb") as source, mmap.mmap(source.fileno(), 0, access=mmap.ACCESS_READ) as executable:
        for name, digest in digests.items():
            if (not isinstance(digest, str) or not re.fullmatch(r"[a-f0-9]{64}", digest)
                    or executable.find(digest.encode("ascii") + b"\0") == -1):
                raise ValueError(f"microVU-DLL passt nicht zur Laufzeit: {name}")


def check_card_mode(files, profile, runner):
    if (profile or {}).get(RAW_CARD_BATCH) != "1":
        return
    if CARD_VALIDATOR not in files:
        raise ValueError("Für gebündelte Speicherzugriffe fehlt der Kartenprüfer im Manifest.")
    with runner.open("rb") as source, mmap.mmap(source.fileno(), 0, access=mmap.ACCESS_READ) as executable:
        if executable.find(RAW_CARD_RECEIPT_FORMAT) == -1:
            raise ValueError("Dieser Runner unterstützt die gebündelte Speicherkarte mit Abschlussquittung noch nicht.")


def runtime_profile(values):
    profile = {}
    for key, value in values.items():
        if key in GS_PATHS:
            continue
        if key in HOST_TOGGLES:
            if value not in ("0", "1"):
                raise ValueError(f"Ungültiger Wert für Laufzeitschalter: {key}")
            profile[key] = value
            continue
        if not re.fullmatch(r"(?:PS2X_RESEARCH|AE3_GS)_[A-Z0-9_]+", key):
            raise ValueError(f"Unbekannter Laufzeitschalter: {key}")
        if not re.fullmatch(r"[0-9]+(?::[0-9]+)*", value) and (key, value) != ("PS2X_RESEARCH_MC_MEDIA", "absent"):
            raise ValueError(f"Ungültiger Wert für Laufzeitschalter: {key}")
        profile[key] = value
    expected = {
        "PS2X_RESEARCH_MC_MEDIA": "absent",
        "PS2X_RESEARCH_MANUAL_VISIBLE_SESSION": "1",
        "PS2X_RESEARCH_GS_WORKER": "1",
        "PS2X_RESEARCH_GS_RAW_GIF": "1",
        "PS2X_RESEARCH_GS_PIPELINED_PRESENT": "1",
        "PS2X_RESEARCH_D1_MPG": "1",
        "PS2X_RESEARCH_D1_FLUSHA": "1",
    }
    if any(profile.get(key) != value for key, value in expected.items()):
        raise ValueError("Das Startprofil gehört nicht zur geprüften DMA1-/GS-Vorschau.")
    return profile


def stage(plan_path, root, *, runtime_only=False):
    plan = read_json(plan_path)
    rows = sources(plan)
    check_layout(rows)
    rows[STARTER] = Path(__file__).resolve()
    profile = runtime_profile(plan["runtime_environment"]) if "runtime_environment" in plan else None
    if runtime_only:
        if profile is None:
            raise ValueError("Für die Laufzeitvorlage fehlt das geprüfte Startprofil.")
        rows = {name: source for name, source in rows.items()
                if name == STARTER or name.startswith("runtime/")}
    check_media_link(rows, rows[EXE])
    return stage_files(rows, profile, root, runtime_only)


def stage_built(runner, graphics, resources, dll_dirs, profile_path, root, *, licenses=None, package_build_id=None):
    profile = runtime_profile(read_json(profile_path))
    rows = {EXE: runner, GS_DLL: graphics, STARTER: Path(__file__).resolve()}
    for directory in dll_dirs:
        for path in sorted(directory.resolve(strict=True).glob("*.dll")):
            name = f"runtime/{path.name}"
            if name in rows:
                raise ValueError(f"Doppelte Laufzeitdatei: {name}")
            rows[name] = path
    resources = resources.resolve(strict=True)
    for path in sorted(resources.rglob("*")):
        if path.is_file():
            rows[f"{GS_RESOURCES}/{path.relative_to(resources).as_posix()}"] = path
    if licenses is not None:
        licenses = licenses.resolve(strict=True)
        if not licenses.is_dir():
            raise ValueError("Für die Lizenzdateien ist ein Ordner erforderlich.")
        for path in sorted(licenses.rglob("*")):
            if path.is_file():
                rows[f"runtime/licenses/{path.relative_to(licenses).as_posix()}"] = path
    check_layout(set(rows) | DISC_FILES)
    check_media_link(rows, runner)
    check_engine_pins({name: {"sha256": sha256(rows[name])} for name in MADD_PINS if name in rows}, runner)
    check_source_dll_receipts(rows)
    return stage_files(rows, profile, root, runtime_only=True, package_build_id=package_build_id)


def stage_files(rows, profile, root, runtime_only, *, package_build_id=None):
    if package_build_id is not None and not re.fullmatch(r"[a-f0-9]{64}", package_build_id):
        raise ValueError("Gültige Bau-Paketkennung erwartet.")
    if (profile or {}).get(RAW_CARD_BATCH) == "1":
        rows = {**rows, CARD_VALIDATOR: card_validator_path()}
    check_card_mode(rows, profile, rows[EXE])
    root = root.resolve()
    root.mkdir(parents=True, exist_ok=False)
    entries = {}
    for name, source in rows.items():
        target = package_path(root, name)
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
        entries[name] = dict(bytes=source.stat().st_size, sha256=None if name == DATA else sha256(source))
    manifest = {
        "version": 1,
        "region": "SCES-53642",
        "files": entries,
    }
    if profile is not None:
        manifest["runtime_environment"] = profile
    if package_build_id is not None:
        manifest["package_build_id"] = package_build_id
    check_engine_pins(entries, package_path(root, EXE))
    write_manifest(root / (RUNTIME_MANIFEST if runtime_only else MANIFEST), manifest)
    if runtime_only:
        verify_files(root, entries)
        return len(entries)
    return verify(root)


def write_manifest(path, manifest):
    with path.open("x", encoding="utf-8") as target:
        json.dump(manifest, target, ensure_ascii=False, indent=2)
        target.write("\n")


def package_path(root, name):
    parts = PurePosixPath(name).parts
    if (not parts or name != "/".join(parts)
            or any(part in (".", "..") or ":" in part or "\\" in part for part in parts)):
        raise ValueError(f"Ungültiger relativer Paketpfad: {name}")
    path = root.joinpath(*parts).resolve()
    if not path.is_relative_to(root):
        raise ValueError(f"Paketdatei liegt außerhalb des Verzeichnisses: {name}")
    return path


def package_manifest(root, name):
    manifest = read_json(package_path(root, name))
    if manifest["version"] != 1 or manifest["region"] != "SCES-53642":
        raise ValueError("Manifest für Windows mit SCES-53642 erwartet.")
    if "package_build_id" in manifest:
        build_id = manifest["package_build_id"]
        if not isinstance(build_id, str) or not re.fullmatch(r"[a-f0-9]{64}", build_id):
            raise ValueError("Ungültige Bau-Paketkennung im Manifest.")
    return manifest


def verify_files(root, files):
    for name, expected in files.items():
        path = package_path(root, name)
        if not path.is_file():
            raise ValueError(f"Paketdatei fehlt: {name}")
        digest = expected["sha256"]
        if (name != DATA or digest is not None) and (not isinstance(digest, str)
                                                     or not re.fullmatch(r"[a-f0-9]{64}", digest)):
            raise ValueError(f"SHA-256 fehlt im Manifest: {name}")
        if path.stat().st_size != expected["bytes"] or (digest and sha256(path) != digest):
            if name == ELF:
                raise ValueError("Falsche Europa-Disc: SCES-53642-ELF stimmt nicht mit dem Startbeleg überein.")
            raise ValueError(f"Paketdatei weicht vom geprüften Stand ab: {name}")


def check_disc_elf(files):
    if files[ELF]["sha256"] != PAL_ELF:
        raise ValueError("Falsche Europa-Disc: Im Manifest fehlt der geprüfte SCES-53642-Hash.")


def verified_runtime_manifest(root):
    manifest = package_manifest(root, RUNTIME_MANIFEST)
    files = manifest["files"]
    if STARTER not in files or any(name != STARTER and not name.startswith("runtime/") for name in files):
        raise ValueError("Die Laufzeitvorlage enthält unerwartete Pfade.")
    profile = runtime_profile(manifest["runtime_environment"])
    check_layout(set(files) | DISC_FILES)
    runner = package_path(root, EXE)
    check_card_mode(files, profile, runner)
    check_media_link(files, runner)
    check_engine_pins(files, runner)
    verify_files(root, files)
    return dict(manifest, runtime_environment=profile)


def attach_disc(runtime_root, root, *, expected_build_id=None):
    """Add the pinned runtime to a prepared user disc without copying DATA.BIN."""
    runtime_root, root = runtime_root.resolve(), root.resolve()
    disc = package_manifest(root, DISC_MANIFEST)
    disc_files = disc["files"]
    if set(disc_files) != DISC_FILES:
        raise ValueError("Der Disc-Import muss genau die sechs geprüften Eingaben liefern.")
    for name in ("runtime", STARTER, MANIFEST):
        path = root / name
        if path.exists() or path.is_symlink():
            raise FileExistsError(path)

    runtime = verified_runtime_manifest(runtime_root)
    if expected_build_id is not None and runtime.get("package_build_id") != expected_build_id:
        raise ValueError("Die Laufzeitvorlage gehört zu einem anderen Baupaket.")
    runtime_files = runtime["files"]
    if PLAYER_EXE in runtime_files:
        raise ValueError("Die Laufzeitvorlage enthält bereits eine Spielanwendung.")
    files = {**disc_files, **runtime_files}
    files[PLAYER_EXE] = files.pop(EXE)
    check_disc_elf(disc_files)
    verify_files(root, disc_files)
    with TemporaryDirectory(prefix="ae3-runtime-", dir=root) as temporary:
        staged = Path(temporary)
        for name in runtime_files:
            target = package_path(staged, name)
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(package_path(runtime_root, name), target)
        verify_files(staged, runtime_files)
        package_path(staged, EXE).rename(package_path(staged, PLAYER_EXE))
        check_crt(staged)
        verify_files(root, disc_files)
        manifest = dict(version=1, region="SCES-53642", files=files,
                        runtime_environment=runtime["runtime_environment"])
        if "package_build_id" in runtime:
            manifest["package_build_id"] = runtime["package_build_id"]
        write_manifest(staged / MANIFEST, manifest)
        for name in ("runtime", STARTER, MANIFEST):
            (staged / name).rename(root / name)
    return len(files)


def is_x64_dll(path):
    with path.open("rb") as stream:
        header = stream.read(64)
        if len(header) != 64 or header[:2] != b"MZ":
            return False
        stream.seek(int.from_bytes(header[60:64], "little"))
        pe = stream.read(26)
    return (len(pe) == 26 and pe[:6] == b"PE\0\0\x64\x86" and pe[24:26] == b"\x0b\x02"
            and bool(int.from_bytes(pe[22:24], "little") & 0x2000))


def check_crt(root):
    if os.name != "nt":
        return
    windows = Path(os.environ["SystemRoot"])
    system = windows / "System32"
    if sys.maxsize < 2**32 and (windows / "Sysnative").is_dir():
        system = windows / "Sysnative"
    for dll in CRT:
        # The x64 runner searches its own executable directory first.
        runtime = root / "runtime" / dll
        selected = runtime if runtime.is_file() else system / dll
        if not selected.is_file():
            raise ValueError(f"Windows-C++-Laufzeit fehlt ({dll}). Das x64-VC++-Redistributable wird benötigt.")
        if not is_x64_dll(selected):
            raise ValueError(f"Windows-C++-Laufzeit {selected}: x64-PE-Datei erwartet.")


def installed_executable(root, manifest):
    # The manifest selects the executable. Never prefer an unlisted file on disk.
    files = manifest.get("files", {})
    if EXE in files and PLAYER_EXE in files:
        raise ValueError("Mehrere Spielanwendungen im Manifest.")
    return package_path(root, PLAYER_EXE if PLAYER_EXE in files else EXE)


def verified_manifest(root):
    root = root.resolve()
    manifest = package_manifest(root, MANIFEST)
    files = manifest["files"]
    runner = installed_executable(root, manifest)
    check_layout({EXE if name == PLAYER_EXE else name for name in files})
    check_disc_elf(files)
    check_card_mode(files, manifest.get("runtime_environment"), runner)
    check_media_link(files, runner)
    check_engine_pins(files, runner)
    verify_files(root, files)
    check_crt(root)
    return manifest


def verify(root):
    root = root.resolve()
    if not (root / MANIFEST).exists() and (root / RUNTIME_MANIFEST).is_file():
        return len(verified_runtime_manifest(root)["files"])
    return len(verified_manifest(root)["files"])


def clean_runtime_environment():
    return {key: value for key, value in os.environ.items()
            if not key.upper().startswith(("PS2X_", "AE3_", "GOW_"))}


def list_controllers(root):
    root = root.resolve()
    runner = installed_executable(root, verified_manifest(root))
    with runner.open("rb") as source, mmap.mmap(source.fileno(), 0, access=mmap.ACCESS_READ) as executable:
        if executable.find(LIST_CONTROLLERS.encode("ascii") + b"\x00") == -1:
            raise ValueError("Dieser Runner unterstützt die Controller-Erkennung noch nicht. Bitte das Spiel neu bauen.")
    try:
        result = subprocess.run([str(runner), LIST_CONTROLLERS], cwd=runner.parent,
                                env=clean_runtime_environment(), capture_output=True, timeout=8,
                                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    except subprocess.TimeoutExpired as error:
        raise ValueError("Die Controller-Erkennung hat das Zeitlimit überschritten.") from error
    if result.returncode or len(result.stdout) > 16_384:
        raise ValueError("Die Controller-Erkennung ist fehlgeschlagen.")
    try:
        controllers = json.loads(result.stdout.decode("utf-8"))
    except (ValueError, RecursionError) as error:
        raise ValueError("Die Controller-Erkennung hat kein gültiges UTF-8-JSON geliefert.") from error
    if not isinstance(controllers, list) or len(controllers) > len(CONTROLLER_SLOTS) - 1:
        raise ValueError("Die Controller-Liste der Laufzeit ist ungültig.")
    slots = set()
    for controller in controllers:
        if (not isinstance(controller, dict) or set(controller) != {"slot", "name", "guid", "mapped"}
                or type(controller["slot"]) is not int or str(controller["slot"]) not in CONTROLLER_SLOTS[1:]
                or not isinstance(controller["name"], str)
                or not isinstance(controller["guid"], str) or not CONTROLLER_GUID.fullmatch(controller["guid"])
                or type(controller["mapped"]) is not bool or controller["slot"] in slots):
            raise ValueError("Ein Controller-Eintrag der Laufzeit ist ungültig.")
        slots.add(controller["slot"])
    return controllers


def read_input_bindings(path):
    def unique_fields(pairs):
        fields = {}
        for key, value in pairs:
            if key in fields:
                raise ValueError(f"Die Eingabebelegung enthält `{key}` mehrfach.")
            fields[key] = value
        return fields

    if not path.is_file():
        raise ValueError("Die Eingabebelegung muss eine Datei sein.")
    with path.open("rb") as source:
        raw = source.read(MAX_INPUT_BINDINGS_BYTES + 1)
    if len(raw) > MAX_INPUT_BINDINGS_BYTES:
        raise ValueError("Die Eingabebelegung ist zu groß.")
    try:
        data = json.loads(raw.decode("utf-8"), object_pairs_hook=unique_fields)
    except (UnicodeDecodeError, json.JSONDecodeError, RecursionError) as error:
        raise ValueError("Die Eingabebelegung muss gültiges UTF-8-JSON sein.") from error
    if (not isinstance(data, dict) or data.keys() - {"schema", "keyboard", "gamepad"}
            or type(data.get("schema")) is not int or data["schema"] != 1):
        raise ValueError("Für die Eingabebelegung wird Schema 1 benötigt.")

    def values(device, keys, buttons, axes):
        bindings = data.get(device, {})
        if not isinstance(bindings, dict) or bindings.keys() - set(keys):
            raise ValueError(f"Die Eingabebelegung enthält ungültige Einträge für `{device}`.")
        for key in keys:
            if key not in bindings:
                yield "-99"  # Preserve the runtime default, including secondary keys.
                continue
            value = bindings[key]
            if value is None:
                yield "0"
                continue
            allowed = buttons if key in INPUT_BUTTONS else axes
            if type(value) is not int or value not in allowed:
                raise ValueError(f"Die Eingabebelegung für `{device}.{key}` ist ungültig.")
            yield str(value)

    keyboard = values("keyboard", INPUT_BUTTONS + KEYBOARD_AXES, KEYBOARD_KEYS, KEYBOARD_KEYS)
    gamepad = values("gamepad", INPUT_BUTTONS + INPUT_AXES, GAMEPAD_BUTTONS, GAMEPAD_AXES)
    return ",".join((*keyboard, *gamepad))


# Host launch helpers from manual_launcher.py, start_manual_visible.py,
# start_package1.py and run_research.py. Keeping their package closure here
# lets the staged starter run without a repository or a Python module path.
@contextmanager
def launch_lock():
    """One manual launcher at a time; kernel ownership disappears on process exit."""
    if os.name != 'nt':
        raise OSError('Dieser Forschungsstarter benötigt derzeit Windows.')
    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    kernel.CreateMutexW.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_wchar_p]
    kernel.CreateMutexW.restype = ctypes.c_void_p
    kernel.WaitForSingleObject.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
    kernel.WaitForSingleObject.restype = ctypes.c_uint32
    kernel.ReleaseMutex.argtypes = [ctypes.c_void_p]
    kernel.CloseHandle.argtypes = [ctypes.c_void_p]
    handle = kernel.CreateMutexW(None, False, 'Local\\ApeEscape3NativeResearchLauncher')
    if not handle:
        raise ctypes.WinError(ctypes.get_last_error())
    acquired = False
    try:
        status = kernel.WaitForSingleObject(handle, 0)
        if status not in (0, 0x80, 0x102):
            raise ctypes.WinError(ctypes.get_last_error())
        acquired = status in (0, 0x80)
        yield acquired
    finally:
        if acquired:
            kernel.ReleaseMutex(handle)
        kernel.CloseHandle(handle)

def running_guests():
    shell = shutil.which('pwsh') or shutil.which('powershell.exe')
    if not shell:
        raise OSError('PowerShell für die Prüfung laufender Testprozesse fehlt.')
    query = ("ConvertTo-Json -InputObject @(Get-Process -Name 'ae3_research_runner','Ape Escape 3 PC' "
             "-ErrorAction SilentlyContinue | ForEach-Object {$_.Id}) -Compress")
    result = subprocess.run([shell, '-NoProfile', '-NonInteractive', '-Command', query],
                            capture_output=True, text=True, encoding='utf8', errors='replace', timeout=10, check=True)
    pids = json.loads(result.stdout)
    if not isinstance(pids, list) or any(type(pid) is not int or pid <= 0 for pid in pids):
        raise ValueError('Ungültige Antwort bei der Prüfung laufender Testprozesse.')
    return pids


def read_runner_records(journal):
    try:
        data = journal.read_bytes()
    except FileNotFoundError:
        return []
    complete = data[:data.rfind(b"\n") + 1]
    return [json.loads(line) for line in complete.splitlines() if line.strip()]


class LauncherUiRelay:
    """Forward only complete, allowlisted lines while the runner owns its log."""

    def __init__(self, source):
        self.source = source
        self.pending = b""
        self.discarding = False

    def poll(self):
        data = self.source.read(LAUNCHER_UI_READ_SIZE)
        if not data:
            return False
        lines = (self.pending + data).split(b"\n")
        self.pending = lines.pop()
        if lines and self.discarding:
            # The first newline ends the oversized line skipped on the last poll.
            lines = lines[1:]
            self.discarding = False
        for line in lines:
            line = line.removesuffix(b"\r")
            if line in LAUNCHER_UI_LINES:
                print(line.decode("ascii"), flush=True)
        if self.discarding or len(self.pending) > LAUNCHER_UI_MAX_LINE:
            self.pending = b""
            self.discarding = True
        return True


class LiveInputBindings:
    """Mirror usable revisions of the launcher profile into this private session."""

    def __init__(self, source, target):
        self.source = source
        self.target = target
        self.next_poll = 0.0
        self.observed = None
        self.last_packet = None

    def stamp(self):
        stat = self.source.stat()
        return (stat.st_dev, stat.st_ino, stat.st_size, stat.st_mtime_ns, stat.st_ctime_ns)

    def poll(self):
        now = time.monotonic()
        if now < self.next_poll:
            return
        self.next_poll = now + 0.25
        try:
            stamp = self.stamp()
            if stamp == self.observed:
                return
            try:
                bindings = read_input_bindings(self.source)
            except ValueError:
                if self.stamp() == stamp:
                    self.observed = stamp
                return
            if self.stamp() != stamp:
                return
            packet = "\n" if bindings == DEFAULT_INPUT_BINDINGS else bindings + "\n"
            if packet != self.last_packet:
                self.replace(packet.encode("ascii"))
                self.last_packet = packet
            self.observed = stamp
        except OSError:
            # Missing/locked input and a busy runtime reader preserve the last
            # good packet. Try again on the next poll without flooding the log.
            return

    def replace(self, packet):
        pending = None
        try:
            with NamedTemporaryFile(prefix=".launcher-input-", dir=self.target.parent, delete=False) as stream:
                pending = Path(stream.name)
                stream.write(packet)
            os.replace(pending, self.target)
        finally:
            if pending is not None:
                pending.unlink(missing_ok=True)


def watch_runner(process, journal, process_path, record, started_at, hard_timeout_s,
                 *, startup_timeout_s=STARTUP_TIMEOUT_S, ui_relay=None, live_input=None):
    startup_deadline = started_at + startup_timeout_s
    phase = "startup"
    try:
        process_path.write_text(json.dumps(record, ensure_ascii=False) + "\n", encoding="utf-8")
        while process.poll() is None:
            if ui_relay is not None:
                ui_relay.poll()
            if live_input is not None:
                live_input.poll()
            ready = phase == "startup" and any(row.get("event") == "before_run" for row in read_runner_records(journal))
            now = time.monotonic()
            if phase == "startup":
                remaining = startup_deadline - now
                if remaining <= 0:
                    if process.poll() is not None:
                        break
                    raise subprocess.TimeoutExpired(process.args, startup_timeout_s)
                if ready:
                    phase = "session"
            if phase == "session":
                remaining = None if hard_timeout_s is None else started_at + hard_timeout_s - now
                if ui_relay is None:
                    process.wait(timeout=None if remaining is None else max(0.0, remaining))
                    break
                if remaining is not None and remaining <= 0:
                    if process.poll() is not None:
                        break
                    raise subprocess.TimeoutExpired(process.args, hard_timeout_s)
            interval = 0.1 if ui_relay is None else 0.05
            try:
                process.wait(timeout=interval if remaining is None else min(interval, remaining))
            except subprocess.TimeoutExpired:
                continue
            break
        if ui_relay is not None:
            for _ in range(4):  # Drain the final writes without unbounded post-exit work.
                if not ui_relay.poll():
                    break
        code = process.returncode
    except subprocess.TimeoutExpired:
        record["timeout_phase"] = phase
        code = 125
    except KeyboardInterrupt:
        record["interrupted"] = True
        code = 130
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()
    record.update(runner_exit=process.returncode, starter_exit=code)
    process_path.write_text(json.dumps(record, ensure_ascii=False) + "\n", encoding="utf-8")
    return code

def runner_end_result(code, records, stdout):
    terminal = next((row for row in reversed(records) if row.get("event") in {"finished", "failed"}), {})
    if terminal.get("exit_code") == code:
        if terminal["event"] == "failed" and terminal.get("error"):
            return code, f"Runnerfehler (Exit {code}) – {terminal['error']}"
        if (code == 72 and terminal["event"] == "finished"
                and terminal.get("status") == "runtime_return_unclassified"):
            with stdout.open("rb") as log:
                size = log.seek(0, os.SEEK_END)
                log.seek(max(0, size - 64 * 1024))
                if RUNTIME_WINDOW_CLOSE in log.read():
                    return 0, "Spielfenster geschlossen."
    return code or 1, f"Der Runner endete unerwartet (Exit {code})."

def prepare_card(target, output):
    """Use a card as a seed. A new card starts with erased raw pages."""
    target = target.resolve()
    if target.exists():
        if not target.is_file() or target.stat().st_size != RAW_CARD_BYTES:
            raise ValueError(f"Die Speicherkarte muss eine Raw8-Datei mit {RAW_CARD_BYTES} Byte sein. Pfad {target}")
        return target, sha256(target), True
    seed = output.with_suffix(".blank.ps2")
    with seed.open("xb") as stream:
        stream.write(b"\xff" * RAW_CARD_BYTES)
    return seed, sha256(seed), False

def check_card_target(target, digest, existed):
    if target.exists() != existed or (existed and sha256(target) != digest):
        raise ValueError(f"Die lokale Speicherkarte wurde parallel geändert. Pfad {target}")

def require_card_persistence(log, origin_digest, card_digest):
    with log.open("rb") as source:
        size = source.seek(0, os.SEEK_END)
        source.seek(max(0, size - 64 * 1024))
        records = [match.groups() for line in source.read().splitlines()
                   if (match := RAW_CARD_PERSISTENCE.fullmatch(line))]
    if not isinstance(origin_digest, str) or records != [(origin_digest.encode("ascii"), card_digest.encode("ascii"))]:
        raise ValueError("Der Runner hat die unveränderte Arbeitskopie der gebündelten Speicherkarte nicht bestätigt.")


def card_validator_path():
    here = Path(__file__).resolve().parent
    if (here / MANIFEST).is_file() or (here / RUNTIME_MANIFEST).is_file():
        return package_path(here, CARD_VALIDATOR)
    return here / "recomp_feasibility_codex/save_phase1_claude1/card_fs.py"


def card_slot_summary(data, validator=None):
    read_slots = run_path(str(validator or card_validator_path()))["inspect_bytes"]
    report = read_slots(data)
    slots = report.get("slots", {})
    empty_slots = [slot for slot, info in slots.items()
                   if info.get("magic_ok") and info.get("crc_ok") and info.get("nonzero_flag") is False
                   and not info.get("length_mismatch")]
    invalid_slots = [slot for slot, info in slots.items()
                     if info["present"] and not info["valid"] and slot not in empty_slots]
    return dict(status=report["status"], valid_slots=report.get("valid_slots", []),
                empty_slots=empty_slots, invalid_slots=invalid_slots, errors=report["errors"])


def save_card(target, work, digest, existed, *, persistence=None, validator=None):
    """Commit a complete copy after an ordinary exit, keeping the previous card on error."""
    check_card_target(target, digest, existed)
    data = work.read_bytes()
    if len(data) != RAW_CARD_BYTES:
        raise ValueError(f"Die Arbeitskopie hat keine gültige Raw8-Größe. Pfad {work}")
    card_digest = hashlib.sha256(data).hexdigest()
    if card_digest == digest and existed:
        return False
    if card_digest != digest and persistence is not None:
        require_card_persistence(*persistence, card_digest)
        report = card_slot_summary(data, validator)
        if report["status"] not in ("ok", "formatted_without_save_dir") or report["invalid_slots"]:
            raise ValueError("Die Arbeitskopie enthält einen unvollständigen Kartensatz.")
    target.parent.mkdir(parents=True, exist_ok=True)
    pending = None
    try:
        with NamedTemporaryFile(prefix=".ae3-card-", dir=target.parent, delete=False) as stream:
            pending = Path(stream.name)
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        check_card_target(target, digest, existed)
        os.replace(pending, target)
    finally:
        if pending:
            pending.unlink(missing_ok=True)
    return True


def cooperative_budget_stop(report, native_exit):
    """Nur ein belegter regulärer Budgetstopp, kein Absturz und kein hartes Timeout."""
    records = report.get('runner_records') or []
    requested = any(r.get('event') == 'cooperative_stop_requested' and r.get('budget_expired') is True
                    and r.get('hard_timeout_enforced') is False for r in records)
    finished = any(r.get('event') == 'finished' and r.get('status') == 'budget_observed_stop'
                   and r.get('exit_code') == 124 and r.get('hard_timeout_enforced') is False for r in records)
    return requested and finished and native_exit == 124 and not report.get('timed_out')


def file_identity(path):
    if os.name != "nt":
        raise OSError("The private card profile requires Windows file identities")
    from ctypes import wintypes

    class Info(ctypes.Structure):
        _fields_ = [("attributes", wintypes.DWORD), ("creation", wintypes.FILETIME), ("access", wintypes.FILETIME),
                    ("write", wintypes.FILETIME), ("volume", wintypes.DWORD), ("size_high", wintypes.DWORD),
                    ("size_low", wintypes.DWORD), ("links", wintypes.DWORD), ("index_high", wintypes.DWORD),
                    ("index_low", wintypes.DWORD)]
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
                                   wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    kernel.CreateFileW.restype = wintypes.HANDLE
    kernel.GetFileInformationByHandle.argtypes = [wintypes.HANDLE, ctypes.POINTER(Info)]
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    handle = kernel.CreateFileW(str(path), 0x80000000, 1, None, 3, 0x00200080, None)
    if handle == ctypes.c_void_p(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        info = Info()
        if not kernel.GetFileInformationByHandle(handle, ctypes.byref(info)):
            raise ctypes.WinError(ctypes.get_last_error())
    finally:
        kernel.CloseHandle(handle)
    if info.attributes & 0x410:
        raise ValueError("Private card work copy must be a plain file")
    return info.volume, info.index_high, info.index_low, info.links


def private_card(seed_pin, out, sandbox, report):
    """Copy a pinned raw card only into this sandbox; never write back to the seed."""
    seed, digest = seed_pin
    data = seed.read_bytes()
    if len(data) != RAW_CARD_BYTES or hashlib.sha256(data).hexdigest() != digest:
        raise ValueError("Memory card seed must be one raw 8650752-byte image matching its SHA256")
    if seed.resolve().is_relative_to(sandbox.resolve()):
        raise ValueError("Memory card seed must come from outside the new sandbox")

    def create(target, payload):
        with target.open("xb") as stream:
            stream.write(payload)
            stream.flush()
            os.fsync(stream.fileno())

    receipt = out / "card_seed_receipt.json"
    create(receipt, (json.dumps(dict(seed=str(seed), seed_sha256=digest, bytes=RAW_CARD_BYTES,
                                     copy_only_into=str(sandbox / "native_cards"), write_back=False), indent=2) + "\n").encode("utf-8"))
    directory = sandbox / "native_cards"
    directory.mkdir()
    create(directory / "slot0.ps2", data)
    origin = (f"AE3-MC-COPY-1\nbytes={RAW_CARD_BYTES}\nsha256={digest}\nsource_sha256={digest}\n"
              f"receipt_sha256={sha256(receipt)}\ntool_sha256={sha256(Path(__file__))}\n").encode("ascii")
    if len(origin) != 336:
        raise ValueError("Unexpected card origin size")
    create(directory / "slot0.origin", origin)
    work_directory = directory / "write_test"
    work_directory.mkdir()
    work = work_directory / "slot0.ps2"
    create(work, data)
    volume, index_high, index_low, links = file_identity(work)
    if links != 1:
        raise ValueError("Private card work copy must not be hard-linked")
    work_origin = (f"AE3-MC-WRITE-TEST-1\nbytes={RAW_CARD_BYTES}\nseed_sha256={digest}\nseed_origin_sha256={hashlib.sha256(origin).hexdigest()}\n"
                   f"volume={volume:08x}\nfile_index={index_high:08x}{index_low:08x}\n").encode("ascii")
    if len(work_origin) != 239:
        raise ValueError("Unexpected work origin size")
    create(work_directory / "slot0.work-origin", work_origin)
    if sha256(seed) != digest:
        raise ValueError("Memory card seed changed while copying")
    environment = dict(PS2X_RESEARCH_MC_MEDIA="write-test-raw8", PS2X_RESEARCH_MC0_SHA256=digest,
                       PS2X_RESEARCH_MC0_ORIGIN_SHA256=hashlib.sha256(origin).hexdigest(),
                       PS2X_RESEARCH_MC0_WORK_ORIGIN_SHA256=hashlib.sha256(work_origin).hexdigest())
    report["private_card"] = dict(seed=str(seed), seed_sha256=digest, mode="write-test-raw8", work_copy=str(work), write_back=False,
                                  receipt=str(receipt), environment=environment)
    return environment


def repository_guest_lock():
    """Keep the extra file reservation for the repository's own CLI."""
    location = Path(__file__).resolve().parent
    if (location / MANIFEST).is_file():
        return nullcontext()
    path = location / "recomp_tempo_lead/sol3/manual_start/guest_start_lock.py"
    if not path.is_file():
        return nullcontext()
    spec = importlib.util.spec_from_file_location("ae3_repository_guest_lock", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.exclusive_guest_start("Lokale Windows-Vorschau")


def launch(root, minutes, prepare_only, no_card, muted, *, resolution_scale=None, capture_pad=False,
           replay_pad=False, controller_slot="auto", controller_guid=None, input_bindings=None,
           launcher_ui=False, live_input_bindings=None, target_fps=50, vsync=False, show_stats=False,
           background_controller=False, release_version=None):
    """Start from the staged installation using only its relative inputs.

    A recorded pad tape replaces the controller only when the caller asks for it
    (replay_pad). Older packages may still carry the tape and its switch from a
    replay check; the ordinary player start ignores both. None keeps the
    startup deadline and starts a manual session without a play timer."""
    root = root.resolve()
    manifest = verified_manifest(root)
    runner = installed_executable(root, manifest)
    profile = manifest.get("runtime_environment")
    if profile is None:
        raise ValueError("Für dieses Paket fehlt das Startprofil. Erneut vom vorbereiteten Startbeleg zusammenstellen.")
    profile = runtime_profile(profile)
    if type(target_fps) is not int or target_fps not in DISPLAY_RATES or type(vsync) is not bool or type(show_stats) is not bool:
        raise ValueError("Ungültige Anzeigeoptionen.")
    if type(background_controller) is not bool or (background_controller and not launcher_ui):
        raise ValueError("Controller im Hintergrund erfordert den interaktiven Launcher.")
    if (target_fps != 50 or vsync or show_stats) and not launcher_ui:
        raise ValueError("Anzeigeoptionen erfordern das sichtbare Spiel mit Launcher-Menü.")
    if live_input_bindings is not None and not launcher_ui:
        raise ValueError("Die laufende Eingabebelegung erfordert das sichtbare Spiel mit Launcher-Menü.")
    if controller_slot not in CONTROLLER_SLOTS:
        raise ValueError("Für den Controller ist „Automatisch“ oder ein Geräteplatz von 1 bis 4 nötig.")
    fixed_slot = controller_slot != "auto"
    if controller_guid is not None and (not fixed_slot or not isinstance(controller_guid, str)
                                        or not CONTROLLER_GUID.fullmatch(controller_guid)):
        raise ValueError("Die Controller-GUID braucht einen festen Geräteplatz und 32 kleine Hexadezimalzeichen.")
    if fixed_slot and replay_pad:
        raise ValueError("Eine feste Controller-Zuweisung ist nur mit Live-Eingabe verfügbar.")
    if input_bindings is not None and replay_pad:
        raise ValueError("Eine eigene Eingabebelegung ist nur mit Live-Eingabe verfügbar.")
    bindings = read_input_bindings(input_bindings) if input_bindings is not None else None
    if launcher_ui:
        if (prepare_only or replay_pad or capture_pad or profile.get(LIVE_PAD_CAPTURE) == "1"
                or "PS2X_RESEARCH_PAD_MAILBOX" in profile or "PS2X_RESEARCH_CROSS_WINDOW" in profile):
            raise ValueError("Das Pausenmenü des Launchers ist nur beim sichtbaren Spiel mit Live-Eingabe verfügbar.")
        profile.pop("PS2X_HOST_PAD_PROBE", None)
        profile[LAUNCHER_UI_ENV] = "1"
        if target_fps != 50:
            profile["PS2X_HOST_TARGET_FPS"] = str(target_fps)
        if background_controller:
            profile["PS2X_HOST_BACKGROUND_CONTROLLER"] = "1"
        if vsync:
            profile["PS2X_HOST_VSYNC"] = "1"
        if show_stats:
            profile["PS2X_HOST_STATS"] = "1"
    scripted = profile.pop(SCRIPTED_PAD, None)
    if replay_pad:
        if capture_pad or profile.get(LIVE_PAD_CAPTURE) == "1":
            raise ValueError("Padband-Wiedergabe und Live-Pad-Aufzeichnung schließen sich aus.")
        if scripted != "1" or SCRIPTED_PAD_TAPE not in manifest["files"]:
            raise ValueError("Dieses Paket enthält kein geprüftes Padband zur Wiedergabe.")
        profile[SCRIPTED_PAD] = "1"
    if capture_pad:
        profile[LIVE_PAD_CAPTURE] = "1"
    capture_live = profile.get(LIVE_PAD_CAPTURE) == "1"
    live_input_supported = False
    needs_display = target_fps != 50 or vsync or show_stats
    if minutes is None or capture_live or fixed_slot or bindings is not None or live_input_bindings is not None or needs_display or background_controller:
        with runner.open("rb") as source, mmap.mmap(source.fileno(), 0, access=mmap.ACCESS_READ) as executable:
            if background_controller and executable.find(b"PS2X_HOST_BACKGROUND_CONTROLLER\x00") == -1:
                raise ValueError("Dieser Runner unterstützt noch keine Controller-Eingaben im Hintergrund.")
            if needs_display and executable.find(b"PS2X_HOST_TARGET_FPS\x00") == -1:
                raise ValueError("Dieser Runner unterstützt die Anzeigeoptionen noch nicht. Bitte das Spiel neu bauen.")
            if minutes is None and executable.find(NO_TIME_LIMIT.encode("ascii") + b"\x00") == -1:
                raise ValueError("Dieser Runner unterstützt Spielen ohne Zeitlimit noch nicht. Bitte das Spiel neu bauen.")
            if capture_live and executable.find(LIVE_PAD_CAPTURE.encode("ascii") + b"\x00") == -1:
                raise ValueError("Dieser Runner unterstützt die Live-Pad-Aufzeichnung noch nicht.")
            if fixed_slot and executable.find(CONTROLLER_SLOT_ENV.encode("ascii") + b"\x00") == -1:
                raise ValueError("Dieser Runner unterstützt feste Controller-Plätze noch nicht. Bitte das Spiel neu bauen.")
            if controller_guid is not None and executable.find(CONTROLLER_GUID_ENV.encode("ascii") + b"\x00") == -1:
                raise ValueError("Dieser Runner unterstützt die Controller-GUID noch nicht. Bitte das Spiel neu bauen.")
            if bindings is not None and executable.find(INPUT_BINDINGS_ENV.encode("ascii") + b"\x00") == -1:
                raise ValueError("Dieser Runner unterstützt eigene Eingabebelegungen noch nicht. Bitte das Spiel neu bauen.")
            if live_input_bindings is not None:
                live_input_supported = executable.find(LIVE_INPUT_BINDINGS_ENV.encode("ascii") + b"\x00") != -1
    if fixed_slot:
        profile[CONTROLLER_SLOT_ENV] = controller_slot
    if controller_guid is not None:
        profile[CONTROLLER_GUID_ENV] = controller_guid
    if bindings is not None:
        profile[INPUT_BINDINGS_ENV] = bindings
    if resolution_scale is not None:
        if resolution_scale not in (1, 2, 3):
            raise ValueError("Die interne Renderauflösung unterstützt 1×, 2× oder 3×.")
        profile["AE3_GS_RESOLUTION_SCALE"] = str(resolution_scale)
    session = Path(mkdtemp(prefix="session-", dir=root)).resolve()
    sandbox = session / "sandbox"
    elf = sandbox / "input/elf/SCES_536.42"
    elf.parent.mkdir(parents=True)
    (sandbox / "temp").mkdir()
    (sandbox / GS_SCRATCH).mkdir()
    shutil.copyfile(package_path(root, ELF), elf)
    (sandbox / "host").mkdir()
    for name in manifest["files"]:
        if (name.startswith("session/host/") and (replay_pad or name != SCRIPTED_PAD_TAPE)
                and name != f"session/host/{LIVE_INPUT_BINDINGS_FILE}"):
            source = package_path(root, name)
            shutil.copyfile(source, sandbox / "host" / source.name)
    live_input = None
    if live_input_supported:
        profile[LIVE_INPUT_BINDINGS_ENV] = "1"
        live_input = LiveInputBindings(live_input_bindings, sandbox / "host" / LIVE_INPUT_BINDINGS_FILE)
        live_input.poll()
    env = clean_runtime_environment()
    profile.update({key: str(package_path(sandbox if relative == GS_SCRATCH else root, relative))
                    for key, relative in GS_PATHS.items()})
    profile.update(PS2X_RESEARCH_AUDIO_MUTED="1" if muted else "0",
                   PS2X_RESEARCH_EXPORT_RDRAM="0", PS2X_RESEARCH_EXPORT_EE_CONTEXT="0")
    card_target = None
    if not no_card:
        card_target = package_path(root, "profile/slot0.ps2")
        seed, digest, card_exists = prepare_card(card_target, session / "seed")
        card = {}
        profile.update(private_card((seed, digest), session, sandbox, card))
        work_card = Path(card["private_card"]["work_copy"])
    env.update(profile, TEMP=str(sandbox / "temp"), TMP=str(sandbox / "temp"))
    if release_version and (env.get("RL_SESSION") or env.get("RL_ACH_TEST")):
        env["AE3_RELEASE_VERSION"] = release_version
    journal = sandbox / "runner.jsonl"
    timer_args = [NO_TIME_LIMIT] if minutes is None else ["--budget-ms", str(minutes * 60_000)]
    command = [str(runner), "--elf", str(elf), "--cd-root", str(package_path(root, "disc")),
               "--sandbox", str(sandbox), *timer_args, "--report", str(journal),
               "--visible", "--boot2", BOOT2, "--cold-iop-module", "host:ioprp_table_index_10.elf", "--cold-iop-cdvd"]
    with (session / "launch.json").open("x", encoding="utf-8") as output:
        json.dump({"command": command, "environment": profile}, output, ensure_ascii=False, indent=2)
    print(f"Start vorbereitet. Protokolle unter {session}", flush=True)
    if prepare_only:
        return 0

    with repository_guest_lock(), launch_lock() as locked:
        if not locked or running_guests():
            print("Ein anderer nativer Start oder Testlauf läuft bereits.", file=sys.stderr)
            return 75
        if card_target is not None:
            check_card_target(card_target, digest, card_exists)
        stdout = session / "stdout.log"
        with (stdout.open("xb") as out, (session / "stderr.log").open("xb") as err,
              (stdout.open("rb") if launcher_ui else nullcontext()) as ui_log):
            started_at = time.monotonic()
            process = subprocess.Popen(command, cwd=sandbox, env=env, stdout=out, stderr=err)
            record = {"pid": process.pid, "executable": command[0], "sandbox": str(sandbox)}
            deadline_s = None if minutes is None else minutes * 60 + 90
            relay = None if ui_log is None else LauncherUiRelay(ui_log)
            code = watch_runner(process, journal, session / "process.json", record, started_at, deadline_s,
                                ui_relay=relay, live_input=live_input)
        records = read_runner_records(journal)
        budget_stop = minutes is not None and cooperative_budget_stop(dict(runner_records=records, timed_out=False), code)
        result, message = runner_end_result(code, records, stdout)
        if budget_stop:
            result, message = 0, "Das normale Zeitlimit wurde erreicht."
        if record.get("timeout_phase") or record.get("interrupted"):
            result, message = code or 1, "Die Sitzung wurde vorzeitig beendet."
        persistence = None
        if card_target is not None and profile.get(RAW_CARD_BATCH) == "1":
            persistence = session / "stderr.log", profile["PS2X_RESEARCH_MC0_WORK_ORIGIN_SHA256"]
            last_record = records[-1] if records else {}
            if result == 0 and ((not budget_stop and code != 72) or last_record.get("event") != "finished"
                                or last_record.get("exit_code") != code):
                result, message = 1, "Der Runner hat das Ende der Kartensitzung nicht bestätigt."
        if card_target is not None and result == 0:
            try:
                validator = package_path(root, CARD_VALIDATOR) if persistence is not None else None
                if save_card(card_target, work_card, digest, card_exists, persistence=persistence, validator=validator):
                    print(f"Speicherkarte aktualisiert. {card_target}", flush=True)
            except (OSError, ValueError) as error:
                print(f"{error} Die private Arbeitskopie liegt unter {work_card}", file=sys.stderr)
                return 1
        elif card_target is not None:
            print(f"Die private Arbeitskopie liegt unter {work_card}", file=sys.stderr)
        if profile.get(LIVE_PAD_CAPTURE) == "1":
            live_pad = sandbox / "host/research_live_pad_samples.csv"
            with (session / "stderr.log").open("rb") as diagnostic:
                if live_pad.is_file() and any(line.startswith(b"[research-pad-live] exported ") for line in diagnostic):
                    print(f"Aufgezeichnete Pad-Abfragen: {live_pad}", flush=True)
        print(message, flush=True)
        return result


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    derive = commands.add_parser("stage", help="Einen geprüften Start lokal in ein neues Verzeichnis kopieren.")
    derive.add_argument("--plan", type=Path, required=True)
    derive.add_argument("--root", type=Path, required=True)
    derive.add_argument("--runtime-only", action="store_true", help="Eine Vorlage mit ausschließlich der Laufzeit erstellen.")
    built = commands.add_parser("stage-built", help="Eine Laufzeitvorlage direkt aus lokal gebauten Dateien erstellen.")
    built.add_argument("--runner", type=Path, required=True)
    built.add_argument("--graphics", type=Path, required=True, help="Lokal gebaute GS-DLL.")
    built.add_argument("--resources", type=Path, required=True, help="Ordner mit den GS-Ressourcen.")
    built.add_argument("--dll-dir", type=Path, action="append", required=True,
                       help="Ausgabeordner für FFmpeg oder microVU. Für mehrere Ordner wiederholen.")
    built.add_argument("--profile", type=Path, required=True, help="Geprüftes Windows-Startprofil.")
    built.add_argument("--licenses", type=Path, help="Ordner mit den Lizenz- und Herkunftsdateien der Laufzeit.")
    built.add_argument("--package-build-id", help=argparse.SUPPRESS)
    built.add_argument("--root", type=Path, required=True)
    attach = commands.add_parser("attach-disc", help="Eine Laufzeitvorlage zum lokalen Disc-Import hinzufügen.")
    attach.add_argument("--runtime-root", type=Path, required=True)
    attach.add_argument("--root", type=Path, required=True, help="Ordner aus import_disc.py --package-output.")
    validate = commands.add_parser("verify", help="Paket oder Laufzeitvorlage ohne Spielstart prüfen.")
    validate.add_argument("--root", type=Path, required=True)
    start = commands.add_parser("launch", help="Die lokale Windows-Vorschau starten.")
    start.add_argument("--root", type=Path, help="Paketordner (Standard beim Starter im Paket: sein Ordner).")
    duration = start.add_mutually_exclusive_group()
    duration.add_argument("--minutes", type=int, default=45, metavar="1–180")
    duration.add_argument(NO_TIME_LIMIT, dest="minutes", action="store_const", const=None,
                          help="Das Spielfenster ohne Spielzeitlimit öffnen.")
    start.add_argument("--prepare-only", action="store_true", help="Sitzung vorbereiten und ohne Spielstart beenden.")
    start.add_argument("--no-card", action="store_true", help="Für einen Test ohne Speicherkarte starten.")
    start.add_argument("--mute", action="store_true", help="Tonausgabe für den Test stummschalten.")
    start.add_argument("--capture-pad", action="store_true", help="Live-Pad-Abfragen in dieser lokalen Sitzung aufzeichnen.")
    start.add_argument("--controller-slot", choices=CONTROLLER_SLOTS, default="auto",
                       help="Controller für Spieler 1 automatisch wählen oder an einen Platz binden.")
    start.add_argument("--controller-guid", help="Bei einem festen Platz zusätzlich die Geräte-GUID prüfen.")
    start.add_argument("--input-bindings", type=Path, help="Lokale JSON-Datei mit Eingabebelegung.")
    start.add_argument("--replay-pad", action="store_true",
                       help="Das im Paket geprüfte Padband statt des Controllers abspielen (Diagnose).")
    start.add_argument("--resolution-scale", type=int, choices=(1, 2, 3),
                       help="Interne PS2-Renderauflösung vervielfachen (Vorgabe aus dem Startprofil).")
    args = parser.parse_args(argv)
    if args.action == "launch":
        if args.minutes is not None and not 1 <= args.minutes <= 180:
            start.error("Die Laufzeit muss zwischen 1 und 180 Minuten liegen.")
        if args.root is None:
            args.root = Path(__file__).resolve().parent
            if not (args.root / MANIFEST).is_file():
                start.error("--root muss auf ein vorbereitetes Paket zeigen.")
    try:
        if args.action == "launch":
            return launch(args.root, args.minutes, args.prepare_only, args.no_card, args.mute,
                          resolution_scale=args.resolution_scale, capture_pad=args.capture_pad,
                          replay_pad=args.replay_pad, controller_slot=args.controller_slot,
                          controller_guid=args.controller_guid, input_bindings=args.input_bindings)
        if args.action == "stage":
            count = stage(args.plan, args.root, runtime_only=args.runtime_only)
        elif args.action == "stage-built":
            count = stage_built(args.runner, args.graphics, args.resources, args.dll_dir, args.profile, args.root,
                                licenses=args.licenses, package_build_id=args.package_build_id)
        elif args.action == "attach-disc":
            count = attach_disc(args.runtime_root, args.root)
        else:
            count = verify(args.root)
        print(f"{count} Paketdateien geprüft.")
    except (OSError, ValueError, KeyError, TypeError) as error:
        print(f"Startvorbereitung fehlgeschlagen. {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
