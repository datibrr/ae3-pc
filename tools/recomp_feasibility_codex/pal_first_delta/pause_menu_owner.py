"""Recompile the PAL gadget menu's original jump tables with their owners."""

import argparse
import csv
import json
from pathlib import Path
import re
import struct
import sys

from first_delta import BASE_MAP, REGISTRY_ROW, TABLE_BASE, checked, read_translation, sha
from halloween_d import POSTIMAGES as LAST_LINK


MODEL_TABLES = {
    0x539900: (0x6F46DC, (0x539908, 0x539AE0, 0x539AF0, 0x539B00, 0x539B10, 0x539B20, 0x539B3C)),
    0x539958: (0x6F46F8, (0x539960, 0x539A80, 0x539A90, 0x539AA0, 0x539AB0, 0x539AC0, 0x539AD0)),
    0x539B94: (0x6F4714, (0x539B9C, 0x539CCC, 0x539CDC, 0x539CEC, 0x539CFC, 0x539D0C, 0x539D28)),
    0x539BEC: (0x6F4730, (0x539BF4, 0x539C6C, 0x539C7C, 0x539C8C, 0x539C9C, 0x539CAC, 0x539CBC)),
}
DRAW_TABLES = {
    0x53A78C: (0x6F4810, (0x53A794, 0x53A82C, 0x53A834, 0x53A83C, 0x53A844,
                           0x53A864, 0x53A84C, 0x53A854, 0x53A85C, 0x53A864)),
}
OWNERS = {
    0x5397B4: (0x539D44, MODEL_TABLES, (), 124),
    0x53A74C: (0x53A86C, DRAW_TABLES, (0x53A824,), 47),
}
OLD_BODY_SHA = {
    "FUN_005397b4_0x5397b4.cpp": "2121a0fbf28705e707298790bd746953e12f42093bcd5bbe9313e6b77aaf057e",
    "FUN_0053a74c_0x53a74c.cpp": "6cc5aedcb985b8171113ec8244b45901aa7870e538d6d210405edf43fbd134ef",
}
MAP_SHA = "8300e27d251108889ab9fa205283193effb414fab6682835e7cee65cccd05f4a"
BASE_DISPATCH_COUNT = 387_916
DISPATCH_COUNT = 388_052
POSTIMAGES = {
    "FUN_005397b4_0x5397b4.cpp": "a27bcd050fbd36426b71ee8a3dacce65c40c2bd9620cac3702b47dc11a70c9d8",
    "FUN_0053a74c_0x53a74c.cpp": "1b6624e637aff9b23bf93e05f5f925cb3e9dcf5194aea569ce010afb385cf670",
    "register_functions.cpp": "0a51b2fc904eedacc8f33a43fe1a81e67bae2d76383037e7f6e5be73335b45a3",
}
TABLE_ENTRIES = sorted({target for _, tables, _, _ in OWNERS.values()
                        for _, targets in tables.values() for target in targets})
DRAW_RESUME_ENTRIES = set(range(0x53A74C, 0x53A794, 4)) | set(range(0x53A808, 0x53A824, 4))
ENTRY_POINTS = sorted(DRAW_RESUME_ENTRIES | set(TABLE_ENTRIES))


def original_cases(start, word_at, existing):
    """Follow missing case instructions to an already translated part of the frame."""
    end, tables, branch_targets, expected_missing = OWNERS[start]
    for pc, (table, targets) in tables.items():
        if (word_at(pc) != 0x01E00008 or word_at(pc + 4)
                or targets != tuple(word_at(table + 4 * index) for index in range(len(targets)))):
            raise ValueError(f"Original jump table differs at {pc:#x}")
    if start == 0x53A74C and (word_at(0x53A750) != 0x2CAF000A or word_at(0x53A7B8) != 0x11E0001A):
        raise ValueError("The PAL gadget draw table guard or branch to 0x53a824 differs")
    visited = set(existing)
    span = set(range(start, end, 4))
    pending = [target for _, targets in tables.values() for target in targets]
    while pending:
        pc = pending.pop()
        while pc not in visited:
            if pc not in span:
                raise ValueError(f"Case crosses its original owner at {pc:#x}")
            word = word_at(pc)
            visited.add(pc)
            opcode = word >> 26
            if opcode in (3, 4, 5, 20):
                if pc + 4 not in span:
                    raise ValueError(f"Missing delay slot at {pc:#x}")
                visited.add(pc + 4)
                # JAL resumes in this owner. Conditional branches also reach their fallthrough.
                if opcode == 3:
                    pc += 8
                else:
                    if (word & 0xFFFF0000) != 0x10000000:
                        pending.append(pc + 8)
                    offset = word & 0xFFFF
                    if offset & 0x8000:
                        offset -= 0x10000
                    pc += 4 + 4 * offset
            elif opcode in (0, 9, 12, 15, 17, 30, 31, 35, 40, 43, 49, 57):
                pc += 4
            else:
                raise ValueError(f"Unreviewed operation in the missing case at {pc:#x}")
    if visited != span or len(visited - existing) != expected_missing or not set(branch_targets) <= visited:
        raise ValueError(f"The original cases do not cover the missing words of {start:#x}")
    return visited - existing


def prepare(root, elf_path, output):
    tools = root / "tools/recomp_feasibility_codex"
    sys.path[:0] = [str(tools), str(root / "local/python")]
    from elftools.elf.elffile import ELFFile
    from body_map import read_elf_word
    from translate import ELF_SHA256, fingerprint

    seed = tools / "pal_seed/functions.csv"
    inputs = (Path(__file__).resolve(), tools / "body_map.py", tools / "translate.py", elf_path, seed)
    before = {str(path): fingerprint(path) for path in inputs}
    raw = elf_path.read_bytes()
    if sha(raw) != ELF_SHA256 or sha(seed.read_bytes()) != BASE_MAP:
        raise ValueError("Use the reviewed PAL ELF and seed function map")
    with elf_path.open("rb") as stream:
        elf = ELFFile(stream)
        boot = elf.header["e_entry"]
        initializers = {target for section in elf.iter_sections() if section.name in (".ctors", ".init_array")
                        for target, in struct.iter_unpack("<I", section.data()) if target not in (0, 0xFFFFFFFF)}
    context = initializers | {boot}
    if len(initializers) != 143 or len(context) != 144:
        raise ValueError("Unexpected PAL initializer context")
    selected = context | OWNERS.keys()
    with seed.open(encoding="utf-8", newline="") as stream:
        reader = csv.DictReader(stream)
        fields = reader.fieldnames
        rows = [row for row in reader if int(row["Start"], 16) in selected]
    if len(rows) != len(selected):
        raise ValueError("The seed context or gadget-menu owners are missing")
    added = set()
    word_at = lambda pc: read_elf_word(raw, pc)
    for row in rows:
        start = int(row["Start"], 16)
        if start not in OWNERS:
            continue
        end, _, _, _ = OWNERS[start]
        spans = [tuple(int(edge, 16) for edge in span.split(":"))
                 for span in row["BodyRanges"].split(";")]
        existing = {pc for lo, hi in spans for pc in range(lo, hi, 4)}
        added.update(original_cases(start, word_at, existing))
        row.update(End=f"0x{end:08x}", Size=str(end - start), BodyRanges=f"0x{start:08x}:0x{end:08x}")
    after = {str(path): fingerprint(path) for path in inputs}
    if after != before:
        raise ValueError("An input changed while reconstructing the pause-model owner")

    output.mkdir(parents=True, exist_ok=False)
    mapping = output / "functions.csv"
    with mapping.open("x", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=fields)
        writer.writeheader()
        writer.writerows(rows)
    map_pin = fingerprint(mapping)
    if map_pin["sha256"] != MAP_SHA:
        raise ValueError("The reconstructed context differs from its reviewed map")
    return dict(complete=True, inputs_unchanged=True, inputs_before=before, inputs_after=after,
                mapped_entries=len(rows), errors=[],
                missing_initializers=[], initializer_targets=len(initializers), boot_entry=boot,
                output_map=str(mapping), output_fingerprint=map_pin,
                entry_points=ENTRY_POINTS, added_addresses=sorted(added))


def merge(assembled, translation, mapping_report, output, *, base_translation=None, preceding_merge=None):
    mapping = json.loads(mapping_report.read_bytes())
    map_sha = mapping["output_fingerprint"]["sha256"]
    if (not mapping["complete"] or map_sha != MAP_SHA
            or mapping["entry_points"] != ENTRY_POINTS):
        raise ValueError("Expected the checked gadget-menu context map")
    translation_report = read_translation(translation, 144 + len(OWNERS), map_sha)
    if translation_report.get("configured_entry_points") != [f"0x{pc:08x}" for pc in ENTRY_POINTS]:
        raise ValueError("The translation did not receive the original table and resume entries")

    name = "register_functions.cpp"
    if assembled is None:
        # The full final assembly checks every source. This intermediate merge
        # only consumes the preceding registry and the two old seed bodies.
        if base_translation is None or preceding_merge is None:
            raise ValueError("Supply the checked seed translation and preceding merge")
        seed = read_translation(base_translation, 25_440, BASE_MAP)
        preceding = json.loads(preceding_merge.read_bytes())
        if not preceding["complete"] or preceding["computed_hashes"][name] != LAST_LINK[name]:
            raise ValueError("Expected the preceding verified PAL registry")
        registry = (preceding_merge.parent / name).read_bytes()
        old_bodies = {filename: checked(seed, base_translation, filename) for filename in OLD_BODY_SHA}
    else:
        registry = (assembled / name).read_bytes()
        old_bodies = {filename: (assembled / filename).read_bytes() for filename in OLD_BODY_SHA}
    if sha(registry) != LAST_LINK[name] or any(
            sha(old_bodies[filename]) != pin for filename, pin in OLD_BODY_SHA.items()):
        raise ValueError("The existing gadget-menu owners or dispatch table differ from the accepted link")
    owners = {int(pc, 16): symbol for _, symbol, pc in REGISTRY_ROW.findall(registry)}
    partial_registry = checked(translation_report, translation, name)
    bases = TABLE_BASE.findall(partial_registry)
    if len(bases) != 1:
        raise ValueError("The translated dispatch table has no unique base")
    generated_rows = [(int(slot), symbol, int(pc, 16))
                      for slot, symbol, pc in REGISTRY_ROW.findall(partial_registry)]
    new, discovered, files = {}, set(), {}
    for start, (end, tables, branch_targets, expected_missing) in OWNERS.items():
        symbol = f"FUN_{start:08x}_0x{start:x}"
        filename = symbol + ".cpp"
        body = checked(translation_report, translation, filename)
        labels = {int(pc, 16) for pc in re.findall(rb"^label_([0-9a-f]+):", body, re.M)}
        entries = set(branch_targets).union(target for _, targets in tables.values() for target in targets)
        if not entries <= labels:
            raise ValueError(f"An original gadget-menu target has no generated block in {symbol}")
        files[filename] = body
        expected = set(range(start, end, 4))
        existing = {pc for pc, owner in owners.items() if owner == symbol.encode()}
        missing = expected - existing
        registrations = [(slot, pc) for slot, owner, pc in generated_rows if owner == symbol.encode()]
        registered = {pc for _, pc in registrations}
        required_entries = entries - set(branch_targets)
        if (len(missing) != expected_missing or not existing <= expected
                or len(registrations) != len(registered)
                or not (existing | required_entries) <= registered <= expected
                or any(int(bases[0], 16) + 4 * slot != pc for slot, pc in registrations)):
            raise ValueError(f"The translation did not register the complete gadget-menu owner {symbol}")
        new.update(dict.fromkeys(registered - existing, symbol))
        discovered.update(missing)
    if (len(owners) != BASE_DISPATCH_COUNT or len(new) != DISPATCH_COUNT - BASE_DISPATCH_COUNT
            or discovered != set(mapping["added_addresses"]) or discovered & owners.keys()):
        raise ValueError("The new gadget-menu addresses overlap the original dispatch table")
    anchor = b"    }\r\n};\r\nstatic const GeneratedFunctionTableInitializer"
    if TABLE_BASE.findall(registry) != [b"0x100000"] or registry.count(anchor) != 1:
        raise ValueError("The existing registry insertion point differs")
    additions = b"".join(f"        g_ps2RecompiledFunctionTable[{(pc - 0x100000) // 4}] = "
                         f"{symbol}; // 0x{pc:x}\r\n".encode() for pc, symbol in sorted(new.items()))
    files[name] = registry.replace(anchor, additions + anchor, 1)
    hashes = {filename: sha(raw) for filename, raw in files.items()}
    if hashes != POSTIMAGES:
        raise ValueError("The generated bodies or merged registry differ from their reviewed source")
    output.mkdir(parents=True, exist_ok=False)
    for filename, raw in files.items():
        (output / filename).write_bytes(raw)
    return dict(complete=True, total_registrations=DISPATCH_COUNT,
                new_registrations=len(new), computed_hashes=hashes)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--project-root", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    commands = parser.add_subparsers(dest="action", required=True)
    prepare_args = commands.add_parser("prepare")
    prepare_args.add_argument("--elf", type=Path, required=True)
    merge_args = commands.add_parser("merge")
    preceding = merge_args.add_mutually_exclusive_group(required=True)
    preceding.add_argument("--assembled", type=Path)
    preceding.add_argument("--base-translation", type=Path)
    merge_args.add_argument("--preceding-merge", type=Path)
    for arg in ("translation", "mapping-report"):
        merge_args.add_argument(f"--{arg}", type=Path, required=True)
    args = parser.parse_args()
    root, output = args.project_root.resolve(), args.output.resolve()
    local = (root / "local").resolve()
    if output == local or not output.is_relative_to(local):
        parser.error("Choose a new private output under local/")
    try:
        if args.action == "prepare":
            report = prepare(root, args.elf.resolve(), output)
        else:
            if (args.base_translation is None) != (args.preceding_merge is None):
                parser.error("--base-translation and --preceding-merge must be supplied together")
            report = merge(args.assembled.resolve() if args.assembled else None, args.translation.resolve(),
                           args.mapping_report.resolve(), output, base_translation=args.base_translation,
                           preceding_merge=args.preceding_merge)
        (output / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8", newline="\n")
        print(f"Checked PAL gadget menu {args.action}: {output / 'report.json'}")
    except (OSError, ValueError, KeyError) as error:
        parser.exit(2, f"{error}\n")


if __name__ == "__main__":
    main()
