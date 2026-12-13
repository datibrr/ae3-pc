"""Set up the local Windows preview from a player's European disc image."""

import argparse
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory


TOOLS = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS))
from recomp_release_preflight import (
    CONTROLLER_SLOTS,
    DISPLAY_RATES,
    LIST_CONTROLLERS,
    MANIFEST,
    NO_TIME_LIMIT,
    RUNTIME_MANIFEST,
    attach_disc,
    check_crt,
    launch,
    list_controllers,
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
            "Die Bauanleitung steht in tools/recomp/host_release/README.md "
            "unter „Windows-Vorschau zusammenstellen“. Für eine vorhandene Vorlage --runtime-root angeben."
        )
    return root


def install(iso_path, runtime_root, output):
    from import_disc import prepare_disc, pycdlib, rename_when_released
    from pycdlib.pycdlibexception import PyCdlibException

    iso_path = iso_path.resolve(strict=True)
    if not iso_path.is_file() or iso_path.suffix.casefold() != ".iso":
        raise ValueError("Bitte eine ISO-Datei der europäischen PS2-Disc SCES-53642 auswählen.")
    if output.exists() or output.is_symlink():
        raise FileExistsError(output)

    runtime_root = require_runtime_template(runtime_root)
    check_crt(runtime_root)
    runtime = verified_runtime_manifest(runtime_root)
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
        count = attach_disc(runtime_root, staging)
        rename_when_released(staging, output)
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
    parser.add_argument("--vsync", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--show-stats", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--resolution-scale", type=int, choices=(1, 2, 3), help="Interne PS2-Renderauflösung vervielfachen.")
    args = parser.parse_args(argv)
    if args.minutes is not None and not 1 <= args.minutes <= 180:
        parser.error("Die Laufzeit muss zwischen 1 und 180 Minuten liegen.")
    if args.launcher_ui and (args.capture_pad or args.iso or args.runtime_root):
        parser.error("--launcher-ui ist nur beim Start eines eingerichteten Spiels mit Live-Eingabe verfügbar.")
    if (args.target_fps != 50 or args.vsync or args.show_stats) and not args.launcher_ui:
        parser.error("Anzeigeoptionen erfordern --launcher-ui.")
    if args.live_input_bindings is not None and not args.launcher_ui:
        parser.error("--live-input-bindings erfordert --launcher-ui.")
    output = args.root.resolve()
    try:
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
            if output.exists():
                raise FileExistsError(output)
            runtime_root = require_runtime_template(args.runtime_root)
            iso_path = args.iso if args.iso is not None else choose_iso()
            if iso_path is None:
                return 0
            print(f"{install(iso_path, runtime_root, output)} Paketdateien eingerichtet und geprüft.")
            if args.prepare_only:
                return 0
        return launch(output, args.minutes, prepare_only=False, no_card=False, muted=False,
                      resolution_scale=args.resolution_scale, capture_pad=args.capture_pad,
                      controller_slot=args.controller_slot, controller_guid=args.controller_guid,
                      input_bindings=args.input_bindings, launcher_ui=args.launcher_ui,
                      live_input_bindings=args.live_input_bindings, target_fps=args.target_fps,
                      vsync=args.vsync, show_stats=args.show_stats)
    except ImportError as error:
        print(f"Einrichtung fehlgeschlagen. Python-Abhängigkeit fehlt ({error.name}).", file=sys.stderr)
        if error.name == "pycdlib":
            print("Im Projektordner ausführen: python -m pip install -r requirements.txt", file=sys.stderr)
    except (OSError, ValueError, KeyError, TypeError) as error:
        print(f"Einrichtung fehlgeschlagen. {error}", file=sys.stderr)
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
