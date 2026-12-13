"""Prepare and check the reviewed early PAL EE deltas from a local ELF."""

import argparse
import csv
import hashlib
import json
from pathlib import Path
import re
import struct
import sys


COHORTS = ("7", "8", "9", "12", "catch")
MANIFEST = Path(__file__).with_name("late_cohorts.json")
BASE_MAP = "7c0130d272c7cb362e1974e6462e1c1590cce4706e2c2d83a2fdafece87fcb3b"
BASE_REGISTRY = "39b034dc79ea9da11aeec7ddbb5c5e92a2c49849889e9f17bc56406356123367"
BASE_HEADER = "86d5a26e77d8312de90858fcd5dcadefa46320a42d2a601fe43b4c898ca340a2"
BASE_STUBS = "57b7f2b6a58aee9c60d56dcd17065fb2062786d5707026b14825db6c66829a14"
REGISTRY_ROW = re.compile(rb"g_ps2RecompiledFunctionTable\[(\d+)\] = (\w+); // 0x([0-9a-fA-F]+)")
TABLE_BASE = re.compile(rb"const uint32_t g_ps2RecompiledFunctionTableBase = (0x[0-9a-fA-F]+)u;")


def sha(raw):
    return hashlib.sha256(raw).hexdigest()


def body_ranges(row):
    return [tuple(int(value, 16) for value in span.split(":")) for span in row["ranges"]]


def prepare(root, seed_report, elf_path, output, cohort, batches):
    tools = root / "tools/recomp_feasibility_codex"
    sys.path[:0] = [str(tools), str(root / "local/python")]
    from elftools.elf.elffile import ELFFile
    from body_map import read_elf_word, validate_ranges
    from translate import ELF_SHA256, fingerprint

    seed = json.loads(seed_report.read_bytes())
    if (not seed["complete"] or not seed["inputs_unchanged"] or seed["missing_initializers"]
            or seed["mapped_entries"] != 25440 or seed["inputs_before"] != seed["inputs_after"]):
        raise ValueError("An admitted PAL seed report is required")
    seed_path = Path(seed["output_map"]).resolve(strict=True)
    recorded = {Path(path).resolve(strict=True): stamp for path, stamp in seed["inputs_before"].items()}
    paths = {*recorded, seed_report, seed_path, elf_path, Path(__file__).resolve(),
             MANIFEST.resolve(), tools / "body_map.py", tools / "translate.py"}
    before = {str(path): fingerprint(path) for path in sorted(paths)}
    if (any(before[str(path)] != stamp for path, stamp in recorded.items())
            or before[str(seed_path)] != seed["output_fingerprint"]
            or before[str(seed_path)]["sha256"] != BASE_MAP or before[str(elf_path)]["sha256"] != ELF_SHA256):
        raise ValueError("Seed or PAL ELF differs from the reviewed inputs")

    with elf_path.open("rb") as stream:
        elf = ELFFile(stream)
        initializers = {target for section in elf.iter_sections() if section.name in (".ctors", ".init_array")
                        for target, in struct.iter_unpack("<I", section.data()) if target not in (0, 0xFFFFFFFF)}
        boot = elf.header["e_entry"]
    context = initializers | {boot}
    if len(initializers) != 143 or len(context) != 144:
        raise ValueError("The PAL initializer or entry-point context differs")
    batch = batches[cohort]
    ranges = [span for row in batch["bodies"] for span in body_ranges(row)]
    through_cohort = sorted(span for label in COHORTS[:COHORTS.index(cohort) + 1]
                            for row in batches[label]["bodies"] for span in body_ranges(row))
    if any(left[1] > right[0] for left, right in zip(through_cohort, through_cohort[1:])):
        raise ValueError("Late cohorts have overlapping function owners")
    raw_elf = elf_path.read_bytes()
    late_bodies = []
    for row in batch["bodies"]:
        entry, end = int(row["entry"], 16), int(row["end"], 16)
        spans = body_ranges(row)
        validate_ranges(entry, spans)
        if spans[-1][1] != end:
            raise ValueError(f"Late body {entry:#x} has an inconsistent end")
        body = b"".join(struct.pack("<I", read_elf_word(raw_elf, pc))
                        for first, last in spans for pc in range(first, last, 4))
        if sha(body) != row["elf_sha256"]:
            raise ValueError(f"Late body {entry:#x} differs from the reviewed ELF range")
        late_bodies.append(dict(entry=entry, end=end, original_word_count=len(body) // 4,
                                body_sha256=row["elf_sha256"]))
    with seed_path.open(encoding="utf-8", newline="") as stream:
        reader = csv.DictReader(stream)
        fields = reader.fieldnames
        rows = []
        for row in reader:
            for span in row["BodyRanges"].split(";"):
                first, last = (int(value, 16) for value in span.split(":"))
                if any(max(first, entry) < min(last, end) for entry, end in ranges):
                    raise ValueError("A late body overlaps a seed function owner")
            if int(row["Start"], 16) in context:
                rows.append(row)
    if {int(row["Start"], 16) for row in rows} != context or len(rows) != len(context):
        raise ValueError("The seed does not uniquely own the full initializer context")
    for row, body in zip(batch["bodies"], late_bodies, strict=True):
        fields_and_values = (f'FUN_{body["entry"]:08x}', row["entry"], row["end"],
                             str(body["original_word_count"] * 4), ";".join(row["ranges"]))
        rows.append(dict(zip(fields, fields_and_values, strict=True)))
    after = {str(path): fingerprint(path) for path in sorted(paths)}
    if before != after:
        raise ValueError("Inputs changed while constructing the late delta context")
    output.mkdir(parents=True, exist_ok=False)
    mapping = output / "functions.csv"
    with mapping.open("x", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=fields)
        writer.writeheader()
        writer.writerows(sorted(rows, key=lambda row: int(row["Start"], 16)))
    pin = fingerprint(mapping)
    if pin["sha256"] != batch["context_map_sha256"]:
        raise ValueError("The reconstructed delta translation context differs from the reviewed map")
    report = dict(complete=True, inputs_unchanged=True, inputs_before=before, inputs_after=after,
                  mapped_entries=len(rows), initializer_targets=len(initializers), missing_initializers=[],
                  boot_entry=boot, output_map=str(mapping), output_fingerprint=pin,
                  existing_context_entries=len(context), whole_game_coverage_proven=False, errors=[])
    if cohort == "7":
        report["late_body"] = late_bodies[0]
    else:
        report.update(cohort=int(cohort) if cohort.isdecimal() else cohort, late_bodies=late_bodies)
    (output / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8", newline="\n")
    print(f"Reconstructed the {len(rows)}-row generation map at {mapping}")


def read_translation(report_path, count, map_hash):
    report = json.loads(report_path.read_bytes())
    if (not report["complete"] or not report["inputs_unchanged"] or not report["generation_finished"]
            or report["mapped_entries"] != count or report["missing_output_entries"]):
        raise ValueError(f"Expected a completed pinned translation: {report_path}")
    if map_hash not in {row["sha256"] for row in report["inputs_before"].values()}:
        raise ValueError(f"Translation did not use its expected map: {report_path}")
    return report


def checked(report, report_path, name):
    raw = (report_path.parent / "generated" / name).read_bytes()
    if report["outputs"][name] != dict(bytes=len(raw), sha256=sha(raw)):
        raise ValueError(f"Translation output no longer matches its report: {name}")
    return raw


def check_merge(base_report, delta_reports, batches):
    base = read_translation(base_report, 25440, BASE_MAP)
    registry = checked(base, base_report, "register_functions.cpp")
    header = checked(base, base_report, "ps2_recompiled_functions.h")
    stubs = checked(base, base_report, "ps2_recompiled_stubs.h")
    if (sha(registry), sha(header), sha(stubs)) != (BASE_REGISTRY, BASE_HEADER, BASE_STUBS):
        raise ValueError("The fresh seed registry or headers differ from the accepted base")
    if TABLE_BASE.findall(registry) != [b"0x100000"]:
        raise ValueError("Unexpected seed dispatch-table index base")
    existing = {int(row[3], 16) for row in REGISTRY_ROW.finditer(registry)}
    if len(existing) != 383591:
        raise ValueError("Unexpected seed dispatch-table population")
    anchor = b"    }\r\n};\r\nstatic const GeneratedFunctionTableInitializer"
    header_end = b"#endif // PS2_RECOMPILED_FUNCTIONS_H"
    steps = []
    for cohort, path in zip(COHORTS[:len(delta_reports)], delta_reports, strict=True):
        batch = batches[cohort]
        reviewed = batch["bodies"]
        report = read_translation(path, 144 + len(reviewed), batch["context_map_sha256"])
        partial_registry = checked(report, path, "register_functions.cpp")
        partial_header = checked(report, path, "ps2_recompiled_functions.h")
        partial_base = TABLE_BASE.findall(partial_registry)
        if len(partial_base) != 1 or header.count(header_end) != 1 or registry.count(anchor) != 1:
            raise ValueError(f"Ambiguous registry or header anchors in Build {cohort}")

        owners, symbols, declarations, hashes = {}, set(), [], {}
        for row in reviewed:
            entry = int(row["entry"], 16)
            symbol = f"FUN_{entry:08x}_0x{entry:x}".encode()
            name = symbol.decode() + ".cpp"
            hashes[name] = sha(checked(report, path, name))
            if hashes[name] != row["cpp_sha256"]:
                raise ValueError(f"Generated body {name} differs from Build {cohort}")
            symbols.add(symbol)
            owners.update((pc, symbol) for first, last in body_ranges(row) for pc in range(first, last, 4))
            found = re.findall(rb"^void " + symbol + rb"\([^\r\n]+;", partial_header, re.M)
            if len(found) != 1 or found[0] in header:
                raise ValueError(f"Expected one distinct declaration for {name}")
            declarations.append(found[0] + b"\r\n")

        registrations = [(int(slot), symbol, int(pc, 16)) for slot, symbol, pc in REGISTRY_ROW.findall(partial_registry)
                         if symbol in symbols]
        local_index_base = int(partial_base[0], 16)
        registered = {pc for _, _, pc in registrations}
        if (len(registrations) != batch["registry_entries"] or len(registrations) != len(registered)
                or not existing.isdisjoint(owners)
                or any(owners.get(pc) != symbol or local_index_base + 4 * slot != pc
                       for slot, symbol, pc in registrations)):
            raise ValueError(f"Build {cohort} did not register the expected new owners")
        records = b"".join(f"        g_ps2RecompiledFunctionTable[{(pc - 0x100000) // 4}] = {symbol.decode()}; // 0x{pc:x}\r\n".encode()
                          for _, symbol, pc in registrations)
        registry = registry.replace(anchor, records + anchor, 1)
        header = header.replace(header_end, b"".join(declarations) + header_end, 1)
        common = {"ps2_recompiled_stubs.h": sha(stubs), "register_functions.cpp": sha(registry),
                  "ps2_recompiled_functions.h": sha(header)}
        if common != batch["headers_and_registry"]:
            raise ValueError(f"Merged registry or headers differ from Build {cohort}")
        existing.update(registered)
        steps.append(dict(cohort=int(cohort) if cohort.isdecimal() else cohort,
                          new_registrations=len(registrations), registry_entries=len(existing),
                          computed_hashes={**hashes, **common}))

    result = dict(complete=True, new_registrations=sum(row["new_registrations"] for row in steps),
                  computed_hashes=steps[-1]["computed_hashes"], compared_generated_outputs_written=0)
    if len(steps) > 1:
        result["cohorts"] = steps
    return result, registry, header, stubs


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    mapping = commands.add_parser("prepare")
    mapping.add_argument("--project-root", type=Path, default=Path.cwd())
    mapping.add_argument("--seed-report", type=Path, required=True)
    mapping.add_argument("--elf", type=Path, required=True)
    mapping.add_argument("--output", type=Path, required=True)
    mapping.add_argument("--cohort", choices=COHORTS, default="7", help="Prepare the reviewed range map for this Build")
    merge = commands.add_parser("check-merge")
    merge.add_argument("--base-translation", type=Path, required=True)
    merge.add_argument("--delta-translation", type=Path, action="append", required=True,
                       help="Completed partial translation, in Build 7, 8, 9, 12, catch order")
    args = parser.parse_args()
    try:
        batches = json.loads(MANIFEST.read_bytes())
        if args.action == "prepare":
            root, output = args.project_root.resolve(), args.output.resolve()
            local = (root / "local").resolve()
            if output == local or not output.is_relative_to(local):
                raise ValueError("Expected a new output directory under this checkout's local/")
            prepare(root, args.seed_report.resolve(), args.elf.resolve(), output, args.cohort, batches)
        else:
            if len(args.delta_translation) > len(COHORTS):
                raise ValueError("Only the reviewed late translations can be merged")
            result, _, _, _ = check_merge(args.base_translation.resolve(),
                                          [path.resolve() for path in args.delta_translation], batches)
            print(json.dumps(result, indent=2))
    except (OSError, ValueError) as error:
        parser.exit(2, f"{error}\n")


if __name__ == "__main__":
    main()
