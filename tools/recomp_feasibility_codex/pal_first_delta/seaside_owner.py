"""Verify the reviewed PAL shared-owner replacement from local translation inputs."""

import argparse
import csv
import json
from pathlib import Path
import re
import struct
import sys

from first_delta import (BASE_MAP, BASE_REGISTRY, COHORTS, MANIFEST, REGISTRY_ROW, TABLE_BASE,
                         check_merge, checked, read_translation, sha)


START, OLD_ENTRY, END = 0x5F6010, 0x5F6774, 0x5F67A8
OWNER = b"FUN_005f6010_0x5f6010"
OLD_OWNER = b"FUN_005f6774_0x5f6774"
OLD_OWNER_SHA = "d7c052f7d60561e61c2ebad206ad06f79af9f35d1a9e43f3291631ca731d6cd9"
MAP_SHA = "408c7189c4b2d37a24f3a110a7b4f74e1ac06186343e9c6b5fe0fdca7d89a508"
CLOSURE_SHA = "7d44b4162ce0c67230389cf04a27f9ff971a4b844842ae7268a4f8e87b280e65"
CALLER_SHA = "b38f43594e42f8125ff2c5e2d4faa5f809116115ef979bfc87afcf0825f5f4a6"
GENERATED_SHA = "9cec7339a68750bb400c63f38cee35fecc3bc107a1c2f9a69fed3d6cfbde71ee"
POSTIMAGES = {
    OWNER.decode() + ".cpp": "8a1270b218db7beac9a1eb572ed127d7f3798cd7fe016994f65d5b438beba8e3",
    "ps2_recompiled_functions.h": "43cee3a014e57a406baf3d9f287adf776f5a095432f180efea17a64d7c35ee5d",
    "ps2_recompiled_stubs.h": "57b7f2b6a58aee9c60d56dcd17065fb2062786d5707026b14825db6c66829a14",
    "register_functions.cpp": "4f1a902e6313850053bebec52b915ef3c6411ec995b8d4ea1453f1b9a1d0e2d3",
}
CASE = re.compile(rb"^        case 0x([0-9a-f]+)u:", re.M)


def verify_owner(registry, old_source, external_targets):
    existing = {int(pc, 16): symbol for _, symbol, pc in REGISTRY_ROW.findall(registry)}
    in_span = {pc for pc in existing if START <= pc < END}
    old_slots = {pc for pc, symbol in existing.items() if symbol == OLD_OWNER}
    old_cases = {int(pc, 16) for pc in CASE.findall(old_source)}
    if (sha(old_source) != OLD_OWNER_SHA or old_slots != in_span or len(old_slots) != 153
            or OLD_ENTRY not in old_slots or old_cases | {OLD_ENTRY} != old_slots
            or not external_targets <= existing.keys()):
        raise ValueError("The reviewed shared-owner entry or an outgoing direct call differs")
    return old_slots, old_cases


def checked_external_targets(elf_path, root):
    sys.path[:0] = [str(root / "tools/recomp_feasibility_codex")]
    from body_map import read_elf_word
    from translate import ELF_SHA256

    raw_elf = elf_path.read_bytes()
    if sha(raw_elf) != ELF_SHA256:
        raise ValueError("The ELF differs from the reviewed inputs")
    words = {pc: read_elf_word(raw_elf, pc) for pc in range(START, END, 4)}
    closure = b"".join(struct.pack("<I", word) for word in words.values())
    caller = b"".join(struct.pack("<I", read_elf_word(raw_elf, pc)) for pc in range(0x4DD99C, 0x4DD9AC, 4))
    if (sha(closure), sha(caller)) != (CLOSURE_SHA, CALLER_SHA):
        raise ValueError("Shared-owner closure or proved call site differs")
    targets = {((pc + 4) & 0xF0000000) | ((word & 0x03FFFFFF) << 2)
               for pc, word in words.items() if word >> 26 in (2, 3)} - words.keys()
    if len(targets) != 26:
        raise ValueError("Shared-owner closure has a different direct-call population")
    return targets


def prepare(root, elf_path, base_path, catch_path, output, batches):
    tools = root / "tools/recomp_feasibility_codex"
    sys.path.insert(0, str(tools))
    from translate import fingerprint

    catch = json.loads(catch_path.read_bytes())
    context = Path(catch["output_map"]).resolve(strict=True)
    if (not catch["complete"] or not catch["inputs_unchanged"] or catch["missing_initializers"]
            or catch["mapped_entries"] != 146):
        raise ValueError("A completed catch range map is required")
    generated = base_path.parent / "generated"
    owner_name = OLD_OWNER.decode() + ".cpp"
    inputs = (Path(__file__).resolve(), MANIFEST.resolve(), Path(__file__).with_name("first_delta.py").resolve(),
              tools / "body_map.py", tools / "translate.py", elf_path, catch_path, context, base_path,
              generated / "register_functions.cpp", generated / owner_name)
    before = {str(path): fingerprint(path) for path in inputs}
    if (before[str(context)] != catch["output_fingerprint"]
            or before[str(context)]["sha256"] != batches["catch"]["context_map_sha256"]):
        raise ValueError("The catch context differs from the reviewed inputs")

    external = checked_external_targets(elf_path, root)
    base = read_translation(base_path, 25440, BASE_MAP)
    base_registry = checked(base, base_path, "register_functions.cpp")
    if sha(base_registry) != BASE_REGISTRY:
        raise ValueError("The shared-owner context requires the reviewed seed registry")
    hints, _ = verify_owner(base_registry, checked(base, base_path, owner_name), external)
    with context.open(encoding="utf-8", newline="") as stream:
        reader = csv.DictReader(stream)
        fields = reader.fieldnames
        rows = list(reader)
    if any(max(START, int(span.split(":")[0], 16)) < min(END, int(span.split(":")[1], 16))
           for row in rows for span in row["BodyRanges"].split(";")):
        raise ValueError("Shared owner overlaps a catch map range")
    rows.append(dict(Name="FUN_005f6010", Start=f"0x{START:08x}", End=f"0x{END:08x}",
                     Size=END - START, BodyRanges=f"0x{START:08x}:0x{END:08x}"))
    after = {str(path): fingerprint(path) for path in inputs}
    if before != after:
        raise ValueError("Inputs changed while constructing the shared-owner map")
    output.mkdir(parents=True, exist_ok=False)
    mapping = output / "functions.csv"
    with mapping.open("x", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=fields)
        writer.writeheader()
        writer.writerows(sorted(rows, key=lambda row: int(row["Start"], 16)))
    pin = fingerprint(mapping)
    if pin["sha256"] != MAP_SHA:
        raise ValueError("Reconstructed map differs from the reviewed shared-owner map")
    return dict(complete=True, inputs_unchanged=True, inputs_before=before, inputs_after=after,
                mapped_entries=len(rows), initializer_targets=catch["initializer_targets"], missing_initializers=[],
                entry_points=sorted(hints), output_map=str(mapping), output_fingerprint=pin,
                boot_entry=catch["boot_entry"], whole_game_coverage_proven=False, errors=[])


def merge(root, elf_path, base_path, delta_paths, stage_path, output, batches):
    if len(delta_paths) != len(COHORTS):
        raise ValueError("The complete verified prefix through the catch cohort is required")
    _, registry, header, stubs = check_merge(base_path, delta_paths, batches)
    base = read_translation(base_path, 25440, BASE_MAP)
    old_source = checked(base, base_path, OLD_OWNER.decode() + ".cpp")
    external = checked_external_targets(elf_path, root)
    hints, old_cases = verify_owner(registry, old_source, external)

    stage = read_translation(stage_path, 147, MAP_SHA)
    if stage.get("configured_entry_points") != [f"0x{pc:08x}" for pc in sorted(hints)]:
        raise ValueError("Translation did not use all proved shared-owner entry hints")
    owner_name = OWNER.decode() + ".cpp"
    body = checked(stage, stage_path, owner_name)
    if (sha(body) != GENERATED_SHA or not hints <= {int(pc, 16) for pc in CASE.findall(body)}
            or b"label_5f6774:" not in body or b"ctx->pc = 0x5f6774u;" not in body):
        raise ValueError("The new shared body differs or cannot enter the old ABI address")
    alias_cases = "\n".join(f"    case 0x{pc:x}u:" for pc in sorted(old_cases))
    alias = f"""
void {OLD_OWNER.decode()}(uint8_t* rdram, R5900Context* ctx, PS2Runtime* runtime) {{
    switch (ctx->pc) {{
{alias_cases}
        break;
    default:
        ctx->pc = 0x{OLD_ENTRY:x}u;
        break;
    }}
    {OWNER.decode()}(rdram, ctx, runtime);
}}
"""
    new_header = checked(stage, stage_path, "ps2_recompiled_functions.h")
    decl = re.findall(rb"^void " + OWNER + rb"\([^\r\n]+;", new_header, re.M)
    header_anchor = b"#endif // PS2_RECOMPILED_FUNCTIONS_H"
    if (len(decl) != 1 or decl[0] in header or header.count(header_anchor) != 1
            or len(re.findall(rb"^void " + OLD_OWNER + rb"\([^\r\n]+;", header, re.M)) != 1):
        raise ValueError("Missing new or existing ABI declaration for shared owner")
    header = header.replace(header_anchor, decl[0] + b"\r\n" + header_anchor, 1)

    partial_registry = checked(stage, stage_path, "register_functions.cpp")
    bases = TABLE_BASE.findall(partial_registry)
    if len(bases) != 1 or TABLE_BASE.findall(registry) != [b"0x100000"]:
        raise ValueError("Ambiguous shared-owner dispatch-table base")
    base_index = int(bases[0], 16)
    records = [(int(slot), int(pc, 16)) for slot, symbol, pc in REGISTRY_ROW.findall(partial_registry)
               if symbol == OWNER]
    new_slots = {pc for _, pc in records}
    if (len(records) != len(new_slots) or new_slots != set(range(START, END, 4))
            or any(base_index + 4 * slot != pc for slot, pc in records) or registry.count(OLD_OWNER) != len(hints)):
        raise ValueError("Unexpected shared-owner registry entries")
    anchor = b"    }\r\n};\r\nstatic const GeneratedFunctionTableInitializer"
    if registry.count(anchor) != 1:
        raise ValueError("Missing verified registry anchor")
    added = b"".join(f"        g_ps2RecompiledFunctionTable[{(pc - 0x100000) // 4}] = {OWNER.decode()}; // 0x{pc:x}\r\n".encode()
                     for pc in sorted(new_slots - hints))
    registry = registry.replace(OLD_OWNER, OWNER).replace(anchor, added + anchor, 1)
    files = {owner_name: body + alias.encode("ascii"), "ps2_recompiled_functions.h": header,
             "ps2_recompiled_stubs.h": stubs, "register_functions.cpp": registry}
    hashes = {name: sha(raw) for name, raw in files.items()}
    if hashes != POSTIMAGES:
        raise ValueError("Shared-owner ABI alias or merged source differs from the reviewed postimage")

    output.mkdir(parents=True, exist_ok=False)
    for name, raw in files.items():
        (output / name).write_bytes(raw)
    return dict(complete=True, original_words=(END - START) // 4, kept_abi_symbol=OLD_OWNER.decode(),
                replaced_source=OLD_OWNER.decode() + ".cpp", preserved_entry_points=len(hints),
                original_external_calls=len(external), new_registrations=len(new_slots - hints),
                total_registrations=len(REGISTRY_ROW.findall(registry)), computed_hashes=hashes)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    mapping = commands.add_parser("prepare")
    mapping.add_argument("--catch-map-report", type=Path, required=True)
    combine = commands.add_parser("merge")
    combine.add_argument("--delta-translation", type=Path, action="append", required=True)
    combine.add_argument("--seaside-translation", type=Path, required=True)
    for command in (mapping, combine):
        command.add_argument("--project-root", type=Path, required=True)
        command.add_argument("--elf", type=Path, required=True)
        command.add_argument("--base-translation", type=Path, required=True)
        command.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    try:
        root, output = args.project_root.resolve(), args.output.resolve()
        local = (root / "local").resolve()
        if output == local or not output.is_relative_to(local):
            raise ValueError("Expected new output under the checkout's local/")
        base = args.base_translation.resolve()
        batches = json.loads(MANIFEST.read_bytes())
        if args.action == "prepare":
            result = prepare(root, args.elf.resolve(), base, args.catch_map_report.resolve(), output, batches)
        else:
            result = merge(root, args.elf.resolve(), base, [path.resolve() for path in args.delta_translation],
                           args.seaside_translation.resolve(), output, batches)
        (output / "report.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8", newline="\n")
        print(f"Verified the shared-owner {args.action}: {output / 'report.json'}")
    except (OSError, ValueError) as error:
        parser.exit(2, f"{error}\n")


if __name__ == "__main__":
    main()
