"""Verify the final PAL callback against the regenerated Seaside prefix."""

import argparse
import csv
import json
from pathlib import Path
import re
import struct
import sys

from first_delta import REGISTRY_ROW, TABLE_BASE, checked, read_translation, sha
from seaside_owner import MAP_SHA as SEASIDE_MAP_SHA, POSTIMAGES as SEASIDE_POSTIMAGES


START, END = 0x6044F8, 0x604530
SYMBOL = b"FUN_006044f8_0x6044f8"
BODY_NAME = SYMBOL.decode() + ".cpp"
MAP_SHA = "d0de27b7db04d65d74beb821f2cf0e11ab2bcc49af506d8dead2432288e2feee"
ANNOTATION_SHA = "8477f7d0d604e665fdd8b3145113422aa88e650fcbf95223e06aa796f4d78774"
ELF_SPANS = (
    (START, END, "61a20021f08c1ae88b3c1b70bf4af8b1a77a51700addb26934b0de0bd7f471af"),
    (0x606B9C, 0x606BA4, "9fd59a52ee07fdaaf29acab92a733dbcfffefb0b90b20928b7b82608e82cb48b"),
    (0x6B6A9C, 0x6B6AA0, "feda240e12bfda4f4679a904a44422584d9b60b82f4c85279a1819ec6adf8c03"),
)
POSTIMAGES = {
    BODY_NAME: "4b31bcdab610dbf74f7c4b7d78e75dd167a1050535f603e330ecc53e3e4db1a5",
    "ps2_recompiled_functions.h": "6011f71f878904e87fc393400e5aea8c7a70ced6c96bf3254692eb075a2beb21",
    "ps2_recompiled_stubs.h": "57b7f2b6a58aee9c60d56dcd17065fb2062786d5707026b14825db6c66829a14",
    "register_functions.cpp": "2dda63ed9c01481b3009d6529f32c151ad3b8ea413d66da708a8c7a3d4092389",
}


def checked_prefix(receipt):
    report = json.loads(receipt.read_bytes())
    if not report["complete"] or report["computed_hashes"] != SEASIDE_POSTIMAGES:
        raise ValueError("A verified Seaside owner merge is required")
    files = {name: (receipt.parent / name).read_bytes() for name in SEASIDE_POSTIMAGES}
    if {name: sha(raw) for name, raw in files.items()} != SEASIDE_POSTIMAGES:
        raise ValueError("Seaside outputs differ from the checked prefix")
    existing = {int(pc, 16) for _, _, pc in REGISTRY_ROW.findall(files["register_functions.cpp"])}
    if (len(existing) != 387902 or not {0x6044B8, 0x60453C, 0x606B48, 0x606DC8, 0x606E2C} <= existing
            or not existing.isdisjoint(range(START, END, 4))):
        raise ValueError("Callback body or registered call context overlaps or differs")
    return files


def prepare(root, elf_path, seaside_map, seaside_merge, output):
    tools = root / "tools/recomp_feasibility_codex"
    sys.path.insert(0, str(tools))
    from body_map import read_elf_word
    from translate import ELF_SHA256, fingerprint

    parent = json.loads(seaside_map.read_bytes())
    context = Path(parent["output_map"]).resolve(strict=True)
    if (not parent["complete"] or not parent["inputs_unchanged"] or parent["missing_initializers"]
            or parent["mapped_entries"] != 147 or len(parent["entry_points"]) != 153):
        raise ValueError("A completed Seaside owner map is required")
    annotation = tools / "halloween_d_function_entries.csv"
    inputs = (Path(__file__).resolve(), Path(__file__).with_name("first_delta.py").resolve(),
              Path(__file__).with_name("seaside_owner.py").resolve(), tools / "body_map.py", tools / "translate.py",
              elf_path, seaside_map, seaside_merge, context, annotation,
              *(seaside_merge.parent / name for name in SEASIDE_POSTIMAGES))
    before = {str(path): fingerprint(path) for path in inputs}
    checked_prefix(seaside_merge)
    if (before[str(context)] != parent["output_fingerprint"]
            or before[str(context)]["sha256"] != SEASIDE_MAP_SHA
            or sha(annotation.read_text(encoding="utf-8").encode("utf-8")) != ANNOTATION_SHA
            or before[str(elf_path)]["sha256"] != ELF_SHA256):
        raise ValueError("Callback ELF, annotation or map differs from the reviewed inputs")

    elf = elf_path.read_bytes()
    for first, last, expected in ELF_SPANS:
        raw = b"".join(struct.pack("<I", read_elf_word(elf, pc)) for pc in range(first, last, 4))
        if sha(raw) != expected:
            raise ValueError(f"Original callback evidence differs at {first:#x}")
    with context.open(encoding="utf-8", newline="") as stream:
        reader = csv.DictReader(stream)
        fields = reader.fieldnames
        rows = list(reader)
    with annotation.open(encoding="utf-8", newline="") as stream:
        entry, = csv.DictReader(stream)
    if (int(entry["Start"], 16), int(entry["End"], 16)) != (START, END):
        raise ValueError("Reviewed annotation has an unexpected range")
    if any(max(START, int(span.split(":")[0], 16)) < min(END, int(span.split(":")[1], 16))
           for row in rows for span in row["BodyRanges"].split(";")):
        raise ValueError("Final callback overlaps the existing range map")
    rows.append(entry)
    after = {str(path): fingerprint(path) for path in inputs}
    if before != after:
        raise ValueError("Inputs changed while constructing the final callback map")

    output.mkdir(parents=True, exist_ok=False)
    mapping = output / "functions.csv"
    with mapping.open("x", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=fields)
        writer.writeheader()
        writer.writerows(sorted(rows, key=lambda row: int(row["Start"], 16)))
    pin = fingerprint(mapping)
    if pin["sha256"] != MAP_SHA:
        raise ValueError("Final callback map differs from the reviewed map")
    return dict(complete=True, inputs_unchanged=True, inputs_before=before, inputs_after=after,
                mapped_entries=len(rows), initializer_targets=parent["initializer_targets"], missing_initializers=[],
                output_map=str(mapping), output_fingerprint=pin, boot_entry=parent["boot_entry"],
                whole_game_coverage_proven=False, errors=[])


def merge(seaside_merge, translation, output):
    files = checked_prefix(seaside_merge)
    stage = read_translation(translation, 148, MAP_SHA)
    if stage.get("configured_entry_points"):
        raise ValueError("The final callback must use the default entry configuration")
    body = checked(stage, translation, BODY_NAME)
    header_name = "ps2_recompiled_functions.h"
    registry_name = "register_functions.cpp"
    partial_header = checked(stage, translation, header_name)
    header = files[header_name]
    registry = files[registry_name]
    decl = re.findall(rb"^void " + SYMBOL + rb"\([^\r\n]+;", partial_header, re.M)
    header_anchor = b"#endif // PS2_RECOMPILED_FUNCTIONS_H"
    if len(decl) != 1 or decl[0] in header or header.count(header_anchor) != 1:
        raise ValueError("Invalid final callback declaration")
    header = header.replace(header_anchor, decl[0] + b"\r\n" + header_anchor, 1)

    partial_registry = checked(stage, translation, registry_name)
    bases = TABLE_BASE.findall(partial_registry)
    if len(bases) != 1 or TABLE_BASE.findall(registry) != [b"0x100000"]:
        raise ValueError("Ambiguous final callback dispatch-table base")
    base = int(bases[0], 16)
    records = [(int(slot), int(pc, 16)) for slot, symbol, pc in REGISTRY_ROW.findall(partial_registry)
               if symbol == SYMBOL]
    registered = {pc for _, pc in records}
    if (len(records) != len(registered) or registered != set(range(START, END, 4))
            or any(base + 4 * slot != pc for slot, pc in records)):
        raise ValueError("Final callback does not own all 14 reviewed addresses")
    anchor = b"    }\r\n};\r\nstatic const GeneratedFunctionTableInitializer"
    if registry.count(anchor) != 1:
        raise ValueError("Missing verified registry anchor")
    added = b"".join(f"        g_ps2RecompiledFunctionTable[{(pc - 0x100000) // 4}] = {SYMBOL.decode()}; // 0x{pc:x}\r\n".encode()
                     for pc in sorted(registered))
    registry = registry.replace(anchor, added + anchor, 1)
    files = {BODY_NAME: body, header_name: header, registry_name: registry,
             "ps2_recompiled_stubs.h": files["ps2_recompiled_stubs.h"]}
    hashes = {name: sha(raw) for name, raw in files.items()}
    total = len(REGISTRY_ROW.findall(registry))
    if total != 387916 or hashes != POSTIMAGES:
        raise ValueError("Final callback or cumulative postimages differ from the reviewed source")

    output.mkdir(parents=True, exist_ok=False)
    for name, raw in files.items():
        (output / name).write_bytes(raw)
    return dict(complete=True, new_registrations=len(registered), total_registrations=total,
                computed_hashes=hashes)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    mapping = commands.add_parser("prepare")
    mapping.add_argument("--elf", type=Path, required=True)
    mapping.add_argument("--seaside-map-report", type=Path, required=True)
    combine = commands.add_parser("merge")
    combine.add_argument("--translation", type=Path, required=True)
    for command in (mapping, combine):
        command.add_argument("--project-root", type=Path, required=True)
        command.add_argument("--seaside-merge", type=Path, required=True)
        command.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    try:
        root, output = args.project_root.resolve(), args.output.resolve()
        local = (root / "local").resolve()
        if output == local or not output.is_relative_to(local):
            raise ValueError("Expected new output under the checkout's local/")
        seaside_merge = args.seaside_merge.resolve()
        if args.action == "prepare":
            result = prepare(root, args.elf.resolve(), args.seaside_map_report.resolve(), seaside_merge, output)
        else:
            result = merge(seaside_merge, args.translation.resolve(), output)
        (output / "report.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8", newline="\n")
        print(f"Verified the final callback {args.action}: {output / 'report.json'}")
    except (OSError, ValueError) as error:
        parser.exit(2, f"{error}\n")


if __name__ == "__main__":
    main()
