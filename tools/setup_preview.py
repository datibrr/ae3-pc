"""Set up the local Windows preview from a player's European disc image."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import stat
import sys
from tempfile import TemporaryDirectory


TOOLS = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS))
from release.file_access import write_atomic
from release.package_identity import (
    BUILD_ID_FIELD, RUNTIME_ID_FIELD, has_backup_card, is_reparse_point, outdated_installation,
    read_package_identity, require_build_id, require_installed_identity, update_backup,
)
from recomp_release_preflight import (
    CONTROLLER_SLOTS,
    DISPLAY_RATES,
    LIST_CONTROLLERS,
    MANIFEST,
    NO_TIME_LIMIT,
    RAW_CARD_BYTES,
    RUNTIME_MANIFEST,
    attach_disc,
    check_crt,
    launch,
    launch_lock,
    list_controllers,
    package_manifest,
    running_guests,
    sha256,
    verified_runtime_manifest,
    verify,
)


def choose_iso():
    try:
        import tkinter
        from tkinter import filedialog
    except ImportError as error:
        raise OSError("Die Dateiauswahl ist nicht verfügbar. Den ISO-Pfad mit --iso angeben.") from error

    try:
        window = tkinter.Tk()
    except tkinter.TclError as error:
        raise OSError("Die Dateiauswahl ist nicht verfügbar. Den ISO-Pfad mit --iso angeben.") from error
    window.withdraw()
    try:
        filename = filedialog.askopenfilename(
            parent=window,
            title="Ape Escape 3 – Europäische PS2-Disc auswählen",
            filetypes=[("PS2-Disc-Image", "*.iso")],
        )
    except tkinter.TclError as error:
        raise OSError("Die Dateiauswahl ist nicht verfügbar. Den ISO-Pfad mit --iso angeben.") from error
    finally:
        window.destroy()
    return Path(filename) if filename else None


def require_runtime_template(path):
    if path is None:
        raise ValueError("Für die erste Einrichtung fehlt --runtime-root mit der lokal gebauten Laufzeitvorlage.")
    root = path.resolve()
    if not (root / RUNTIME_MANIFEST).is_file():
        raise ValueError(
            f"Die lokal gebaute Laufzeitvorlage fehlt unter {root}. Erwartet wird {RUNTIME_MANIFEST}. "
            "Die Bauanleitung steht in tools/recomp_feasibility_codex/host_release/README.md "
            "unter „Windows-Vorschau zusammenstellen“. Für eine vorhandene Vorlage --runtime-root angeben."
        )
    return root


def restored_card(output, *, installed=False):
    """Find a Raw8 card without traversing links or junctions."""
    profile = output / "profile"
    card = profile / "slot0.ps2"
    for path, is_kind in ((output, stat.S_ISDIR), (profile, stat.S_ISDIR), (card, stat.S_ISREG)):
        try:
            attributes = path.lstat()
        except FileNotFoundError:
            if path == output or installed:
                return None
            raise FileExistsError(f"Der Spielordner enthält keine einzelne wiederhergestellte Speicherkarte: {output}") from None
        if not is_kind(attributes.st_mode) or is_reparse_point(attributes):
            raise FileExistsError(f"Unerwarteter Pfad im vorhandenen Spielordner: {path}")
    if not installed and (set(output.iterdir()) != {profile} or set(profile.iterdir()) != {card}):
        raise FileExistsError(f"Der Spielordner enthält zusätzliche Dateien: {output}")
    if attributes.st_size != RAW_CARD_BYTES:
        raise ValueError(f"Die wiederhergestellte Speicherkarte hat keine gültige Raw8-Größe: {card}")
    return card


def copy_profile_card(card, staging):
    data = card.read_bytes()
    if len(data) != RAW_CARD_BYTES or sha256(card) != hashlib.sha256(data).hexdigest():
        raise ValueError("Die Speicherkarte wurde beim Kopieren geändert.")
    profile = staging / "profile"
    profile.mkdir()
    with (profile / "slot0.ps2").open("xb") as target:
        target.write(data)
        target.flush()
        os.fsync(target.fileno())


def installation_card(output):
    """Keep the CLI and the final installation swap protected even without the launcher."""
    card = restored_card(output)
    if card is None and has_backup_card(output):
        raise FileExistsError(
            f"Gesicherter Spielstand in {output.name}.before-… gefunden. "
            f"Bitte die gewünschte slot0.ps2 nach {output / 'profile'} kopieren "
            "oder für einen Neustart einen leeren Installationsordner verwenden.")
    return card


def publish_installation(staging, output, backup, rename):
    if restored_card(backup) is not None:
        raise FileExistsError(f"Die Sicherung der Speicherkarte ist bereits vorhanden: {backup}")
    if installation_card(output) is None:
        rename(staging, output)
        return
    # Keep the original outside TemporaryDirectory so an interrupted rename can be recovered.
    rename(output, backup)
    try:
        card = restored_card(backup)
        if card is None:
            raise OSError(f"Die Sicherung der Speicherkarte fehlt: {backup}")
        copy_profile_card(card, staging)
        rename(staging, output)
    except BaseException:
        try:
            if output.exists() or output.is_symlink():
                raise FileExistsError(output)
            rename(backup, output)
        except OSError as error:
            raise OSError(f"Die vorherige Speicherkarte liegt weiterhin in der Sicherung: {backup}") from error
        raise


def publish_update(staging, output, expected, rename):
    with launch_lock() as acquired:
        if not acquired or running_guests():
            raise OSError("Bitte das laufende Spiel schließen und die Einrichtung fortsetzen.")
        previous = outdated_installation(output, MANIFEST, expected)
        if previous is None:
            raise ValueError("Das Update benötigt eine vorhandene ältere PAL-Installation.")
        backup = update_backup(output, expected)
        if previous == output and (backup.exists() or backup.is_symlink()):
            raise FileExistsError(f"Die Sicherung der vorherigen Installation ist bereits vorhanden: {backup}")
        card = restored_card(previous, installed=True)
        if card is not None:
            copy_profile_card(card, staging)
        if previous == output:
            original = output.lstat()
            rename(output, backup)
        try:
            rename(staging, output)
        except OSError as error:
            if previous == output and not os.path.lexists(output):
                try:
                    if not os.path.samestat(original, backup.lstat()):
                        raise OSError("Die Sicherung wurde beim Update ausgetauscht.")
                    rename(backup, output)
                except OSError as rollback:
                    raise OSError(f"Einrichtung fehlgeschlagen ({error}). Sicherung prüfen: {backup} ({rollback})") from rollback
                raise
            raise OSError(f"Einrichtung fehlgeschlagen ({error}). Die vorherige Installation liegt unter {backup}.") from error


def install(iso_path, runtime_root, output, *, expected_build_id=None, runtime_id=None, upgrade=False):
    from import_disc import prepare_disc, pycdlib, rename_when_released
    from pycdlib.pycdlibexception import PyCdlibException

    iso_path = iso_path.resolve(strict=True)
    if not iso_path.is_file() or iso_path.suffix.casefold() != ".iso":
        raise ValueError("Bitte eine ISO-Datei der europäischen PS2-Disc SCES-53642 auswählen.")
    backup = output.with_name(output.name + ".profile-before-setup")
    if upgrade:
        if outdated_installation(output, MANIFEST, expected_build_id) is None:
            raise ValueError("Das Update benötigt eine vorhandene ältere PAL-Installation.")
    else:
        if restored_card(backup) is not None:
            if restored_card(output) is not None:
                raise FileExistsError(f"Im Spielordner und in der Sicherung liegt eine Speicherkarte: {backup}")
            rename_when_released(backup, output)
        installation_card(output)

    runtime_root = require_runtime_template(runtime_root)
    check_crt(runtime_root)
    runtime = verified_runtime_manifest(runtime_root)
    if expected_build_id is not None:
        require_build_id(runtime, expected_build_id)
    runtime_bytes = sum(entry["bytes"] for entry in runtime["files"].values())

    output.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix="ae3-vorschau-", dir=output.parent) as temporary:
        staging = Path(temporary).resolve() / "spiel"
        try:
            with iso_path.open("rb") as source:
                disc = pycdlib.PyCdlib()
                disc.open_fp(source)
                try:
                    prepare_disc(disc, staging, additional_bytes=runtime_bytes)
                finally:
                    disc.close()
        except PyCdlibException as error:
            raise ValueError("Die ISO enthält keine lesbare Ape-Escape-3-Disc der erwarteten Version.") from error
        count = attach_disc(runtime_root, staging, expected_build_id=expected_build_id)
        if runtime_id is not None:
            marker = staging / MANIFEST
            manifest = package_manifest(staging, MANIFEST)
            manifest[RUNTIME_ID_FIELD] = runtime_id
            write_atomic(marker, json.dumps(manifest, ensure_ascii=False, indent=2) + "\n")
        if upgrade:
            publish_update(staging, output, expected_build_id, rename_when_released)
        else:
            publish_installation(staging, output, backup, rename_when_released)
    return count


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True, help="Neuer oder bereits eingerichteter Spielordner.")
    parser.add_argument("--runtime-root", type=Path, help="Lokal gebaute Laufzeitvorlage für die erste Einrichtung.")
    parser.add_argument("--iso", type=Path, help="Eigene europäische Disc als ISO. Ohne Angabe öffnet die Dateiauswahl.")
    operation = parser.add_mutually_exclusive_group()
    operation.add_argument("--prepare-only", action="store_true", help="Einrichten und prüfen, ohne das Spiel zu starten.")
    operation.add_argument(LIST_CONTROLLERS, action="store_true", help="Verfügbare Controller als JSON ausgeben.")
    operation.add_argument("--launcher-ui", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--upgrade", action="store_true", help=argparse.SUPPRESS)
    duration = parser.add_mutually_exclusive_group()
    duration.add_argument("--minutes", type=int, default=45, metavar="1–180", help="Laufzeit der internen Vorschau.")
    duration.add_argument(NO_TIME_LIMIT, dest="minutes", action="store_const", const=None,
                          help="Das Spielfenster ohne Spielzeitlimit öffnen.")
    parser.add_argument("--capture-pad", action="store_true", help="Live-Pad-Abfragen in dieser lokalen Sitzung aufzeichnen.")
    parser.add_argument("--controller-slot", choices=CONTROLLER_SLOTS, default="auto",
                        help="Controller für Spieler 1 automatisch wählen oder an einen Platz binden.")
    parser.add_argument("--controller-guid", help="Bei einem festen Platz zusätzlich die Geräte-GUID prüfen.")
    parser.add_argument("--input-bindings", type=Path, help="Lokale JSON-Datei mit Eingabebelegung.")
    parser.add_argument("--live-input-bindings", type=Path, help=argparse.SUPPRESS)
    parser.add_argument("--target-fps", type=int, choices=DISPLAY_RATES, default=50, help=argparse.SUPPRESS)
    parser.add_argument("--background-controller", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--vsync", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--show-stats", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--resolution-scale", type=int, choices=(1, 2, 3), help="Interne PS2-Renderauflösung vervielfachen.")
    args = parser.parse_args(argv)
    if args.minutes is not None and not 1 <= args.minutes <= 180:
        parser.error("Die Laufzeit muss zwischen 1 und 180 Minuten liegen.")
    if args.launcher_ui and (args.capture_pad or args.iso or args.runtime_root):
        parser.error("--launcher-ui ist nur beim Start eines eingerichteten Spiels mit Live-Eingabe verfügbar.")
    if args.background_controller and not args.launcher_ui:
        parser.error("--background-controller erfordert --launcher-ui")
    if (args.target_fps != 50 or args.vsync or args.show_stats) and not args.launcher_ui:
        parser.error("Anzeigeoptionen erfordern --launcher-ui.")
    if args.live_input_bindings is not None and not args.launcher_ui:
        parser.error("--live-input-bindings erfordert --launcher-ui.")
    if args.upgrade and not (args.prepare_only and args.iso and args.runtime_root):
        parser.error("--upgrade erfordert --prepare-only, --iso und --runtime-root.")
    output = args.root.parent.resolve() / args.root.name
    try:
        identity = read_package_identity(TOOLS.parent)
        expected_build_id = identity.build_id if identity else None
        runtime_id = identity.runtime_id if identity else None
        if args.upgrade:
            count = install(args.iso, args.runtime_root, output, expected_build_id=expected_build_id,
                            runtime_id=runtime_id, upgrade=True)
            print(f"{count} Paketdateien eingerichtet und geprüft.")
            return 0
        if identity and (output / MANIFEST).is_file():
            manifest = package_manifest(output, MANIFEST)
            require_installed_identity(manifest, identity)
            if manifest.get(BUILD_ID_FIELD) != identity.build_id:
                # The UI only reads the seal. Verify the actual incoming package before reusing a build.
                if read_package_identity(TOOLS.parent, verify_files=True) != identity:
                    raise ValueError("Das Paket wurde während der Prüfung geändert.")
        if args.list_controllers:
            if (args.iso or args.runtime_root or args.capture_pad or args.controller_slot != "auto"
                    or args.controller_guid is not None or args.input_bindings is not None
                    or args.minutes != 45 or args.resolution_scale is not None):
                parser.error("--list-controllers benötigt nur den Pfad zur Installation per --root.")
            # ASCII escapes are valid UTF-8 and keep Windows console encodings out of the protocol.
            print(json.dumps(list_controllers(output), ensure_ascii=True, separators=(",", ":")))
            return 0
        if (output / MANIFEST).is_file():
            if args.iso is not None:
                raise ValueError("Für eine weitere Disc einen neuen Spielordner angeben.")
            if args.prepare_only:
                print(f"{verify(output)} Paketdateien geprüft.")
                return 0
        else:
            installation_card(output)
            runtime_root = require_runtime_template(args.runtime_root)
            iso_path = args.iso if args.iso is not None else choose_iso()
            if iso_path is None:
                return 0
            count = install(iso_path, runtime_root, output, expected_build_id=expected_build_id, runtime_id=runtime_id)
            print(f"{count} Paketdateien eingerichtet und geprüft.")
            if args.prepare_only:
                return 0
        # A launcher-only update can keep an older executable. Report the package we just checked.
        release_version = None
        if identity:
            from release.launcher_updates import VERSION
            release_version = VERSION.removeprefix("v")
        return launch(output, args.minutes, prepare_only=False, no_card=False, muted=False,
                      release_version=release_version,
                      resolution_scale=args.resolution_scale, capture_pad=args.capture_pad,
                      controller_slot=args.controller_slot, controller_guid=args.controller_guid,
                      input_bindings=args.input_bindings, launcher_ui=args.launcher_ui,
                      live_input_bindings=args.live_input_bindings, target_fps=args.target_fps,
                      vsync=args.vsync, show_stats=args.show_stats, background_controller=args.background_controller)
    except ImportError as error:
        print(f"Einrichtung fehlgeschlagen. Python-Abhängigkeit fehlt ({error.name}).", file=sys.stderr)
        if error.name == "pycdlib":
            print("Im Projektordner ausführen: python -m pip install -r requirements.txt", file=sys.stderr)
    except (OSError, ValueError, KeyError, TypeError) as error:
        print(f"Einrichtung fehlgeschlagen. {error}", file=sys.stderr)
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
