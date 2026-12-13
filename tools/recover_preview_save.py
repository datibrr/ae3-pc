"""Check or recover committed PAL save slots from an interrupted preview session."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import sys


TOOLS = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS))
from recomp_release_preflight import (
    MANIFEST,
    RAW_CARD_BATCH,
    RAW_CARD_BYTES,
    card_slot_summary,
    check_card_target,
    launch_lock,
    read_json,
    repository_guest_lock,
    require_card_persistence,
    running_guests,
    save_card,
)


def paths_for(root, session):
    root = root.resolve(strict=True)
    session = session.resolve(strict=True)
    if not (root / MANIFEST).is_file() or session.parent != root or not session.name.startswith("session-"):
        raise ValueError("Eine Sitzung aus dem eingerichteten Vorschauordner angeben.")
    target = root / "profile/slot0.ps2"
    cards = session / "sandbox/native_cards"
    work = cards / "write_test/slot0.ps2"
    if work.resolve(strict=True) != work or target.resolve() != target:
        raise ValueError("Unerwarteter Pfad der Speicherkarte.")
    receipt = read_json(session / "card_seed_receipt.json")
    if (receipt["bytes"] != RAW_CARD_BYTES or receipt["write_back"] is not False
            or Path(receipt["copy_only_into"]).resolve() != cards):
        raise ValueError("Der Kartenbeleg gehört zu einer anderen Sitzung.")
    seed = Path(receipt["seed"]).resolve()
    if seed not in (target, session / "seed.blank.ps2"):
        raise ValueError("Der Kartenbeleg benennt eine andere Startkarte.")
    return target, work, receipt["seed_sha256"], seed == target


def inspect_work(work):
    data = work.read_bytes()
    return data, card_slot_summary(data)


def write_snapshot(path, data):
    if path.resolve() != path:
        raise ValueError(f"Unerwarteter Pfad der Sicherung. {path}")
    try:
        with path.open("xb") as output:
            output.write(data)
            output.flush()
            os.fsync(output.fileno())
    except FileExistsError:
        if path.read_bytes() != data:
            raise ValueError(f"Eine andere Sicherung liegt bereits unter {path}.") from None


def recover(session, target, work, digest, existed):
    with repository_guest_lock(), launch_lock() as locked:
        if not locked or running_guests():
            raise ValueError("Die laufende Spielsitzung hält die Speicherkarte offen.")
        data, report = inspect_work(work)
        if report["status"] != "ok" or not report["valid_slots"] or report["invalid_slots"]:
            raise ValueError("Die Arbeitskarte enthält keinen vollständig geprüften Kartensatz.")
        if target.is_file() and target.read_bytes() == data:
            return dict(report, restored=False)
        check_card_target(target, digest, existed)
        launch = session / "launch.json"
        environment = (read_json(launch).get("environment") if launch.is_file()
                       else read_json(session.parent / MANIFEST).get("runtime_environment")) or {}
        if environment.get(RAW_CARD_BATCH) == "1":
            require_card_persistence(session / "stderr.log", environment.get("PS2X_RESEARCH_MC0_WORK_ORIGIN_SHA256"),
                                     hashlib.sha256(data).hexdigest())
        if existed:
            previous = target.read_bytes()
            if hashlib.sha256(previous).hexdigest() != digest:
                raise ValueError("Die lokale Speicherkarte wurde parallel geändert.")
            old_slots = card_slot_summary(previous)["valid_slots"]
            if not set(old_slots) <= set(report["valid_slots"]):
                raise ValueError("Die Arbeitskarte enthält weniger gültige Slots als das Startabbild.")
            write_snapshot(session / "card-before-recovery.ps2", previous)
        candidate = session / "card-recovered-verified.ps2"
        write_snapshot(candidate, data)
        return dict(report, restored=save_card(target, candidate, digest, existed))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True, help="Eingerichteter Vorschauordner.")
    parser.add_argument("--session", type=Path, required=True, help="Sitzungsordner derselben Vorschau.")
    parser.add_argument("--apply", action="store_true", help="Die geprüfte Arbeitskarte nach Spielende übernehmen.")
    args = parser.parse_args(argv)
    try:
        target, work, digest, existed = paths_for(args.root, args.session)
        report = (recover(args.session.resolve(), target, work, digest, existed)
                  if args.apply else inspect_work(work)[1])
        print(json.dumps(report, ensure_ascii=False))
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.exit(2, f"Wiederherstellung fehlgeschlagen. {error}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
