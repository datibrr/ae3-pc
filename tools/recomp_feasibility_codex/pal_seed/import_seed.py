"""Bind the exact reviewed PAL EE address seed to a local disc executable."""

import argparse
import csv
import io
import json
from pathlib import Path
import re
import struct
import sys


SEED_SHA256 = "7c0130d272c7cb362e1974e6462e1c1590cce4706e2c2d83a2fdafece87fcb3b"
FIELDS = ["Name", "Start", "End", "Size", "BodyRanges"]
HEX = r"0x[0-9a-fA-F]{1,8}"
SPAN = rf"{HEX}:{HEX}"


def inspect_seed(raw, elf, validate_ranges):
    reader = csv.DictReader(io.StringIO(raw.decode("ascii"), newline=""))
    if reader.fieldnames != FIELDS:
        raise ValueError("Unexpected body map columns")
    executable = [(segment["p_vaddr"], segment["p_vaddr"] + segment["p_filesz"])
                  for segment in elf.iter_segments() if segment["p_type"] == "PT_LOAD" and segment["p_flags"] & 1]
    entries, spans = set(), []
    for row in reader:
        if (list(row) != FIELDS or any(value is None for value in row.values())
                or not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_.$]*", row["Name"])
                or not all(re.fullmatch(HEX, row[key]) for key in ("Start", "End"))
                or not re.fullmatch(r"[0-9]+", row["Size"])
                or not re.fullmatch(rf"{SPAN}(?:;{SPAN})*", row["BodyRanges"])):
            raise ValueError(f"Invalid address metadata at line {reader.line_num}")
        start, end = (int(row[key], 16) for key in ("Start", "End"))
        ranges = [tuple(int(edge, 16) for edge in span.split(":")) for span in row["BodyRanges"].split(";")]
        validate_ranges(start, ranges)
        if start in entries or end != ranges[-1][1] or int(row["Size"]) != sum(last - first for first, last in ranges):
            raise ValueError(f"Duplicate entry or mismatched range metadata for {start:#x}")
        for first, last in ranges:
            if sum(lo <= first < last <= hi for lo, hi in executable) != 1:
                raise ValueError(f"Range {first:#x}:{last:#x} is outside file-backed executable ELF data")
        entries.add(start)
        spans.extend(ranges)

    active_ends, overlaps = [], 0
    for start, end in sorted(spans):
        active_ends = [last for last in active_ends if last > start]
        overlaps += len(active_ends)
        active_ends.append(end)
    if len(entries) != 25440 or len(spans) != 25888 or overlaps != 8:
        raise ValueError("Body map topology differs from the reviewed PAL seed")
    return entries, len(spans), overlaps


def prepare(root, elf_path, output):
    tools = root / "tools/recomp_feasibility_codex"
    sys.path[:0] = [str(tools), str(root / "local/python")]
    try:
        from elftools.elf.elffile import ELFFile
    except ModuleNotFoundError as error:
        if error.name != "elftools":
            raise
        raise ValueError("pyelftools fehlt. tools/setup.ps1 im gewählten Projektordner ausführen.") from error
    from body_map import validate_ranges
    from translate import ELF_SHA256, fingerprint

    if output == root / "local" or not output.is_relative_to((root / "local").resolve()):
        raise ValueError("Output must be in a new directory under the project local/ directory")
    seed = Path(__file__).with_name("functions.csv").resolve(strict=True)
    paths = (seed, elf_path, Path(__file__).resolve(), tools / "body_map.py", tools / "translate.py")
    before = {str(path): fingerprint(path) for path in paths}
    if before[str(seed)]["sha256"] != SEED_SHA256 or before[str(elf_path)]["sha256"] != ELF_SHA256:
        raise ValueError("Address seed or SCES_536.42 does not match the reviewed PAL input")

    raw = seed.read_bytes()
    with elf_path.open("rb") as stream:
        elf = ELFFile(stream)
        entries, spans, overlaps = inspect_seed(raw, elf, validate_ranges)
        initializers = {target for section in elf.iter_sections() if section.name in (".ctors", ".init_array")
                        for target, in struct.iter_unpack("<I", section.data()) if target not in (0, 0xFFFFFFFF)}
        boot_entry = elf.header["e_entry"]
    missing = sorted(initializers - entries)
    if boot_entry not in entries or len(initializers) != 143 or missing:
        raise ValueError("Body map does not cover the verified ELF boot entry and initializer table")
    after = {str(path): fingerprint(path) for path in paths}
    if before != after:
        raise ValueError("Input changed while preparing the body map")

    output.mkdir(parents=True, exist_ok=False)
    mapped = output / "functions.csv"
    mapped.write_bytes(raw)
    output_pin = fingerprint(mapped)
    if output_pin != before[str(seed)]:
        raise ValueError("Imported map no longer matches the admitted seed")
    report = dict(complete=True, inputs_unchanged=True, inputs_before=before, inputs_after=after,
                  mapped_entries=len(entries), body_ranges=spans, preserved_range_overlaps=overlaps,
                  initializer_targets=len(initializers), missing_initializers=missing, boot_entry=boot_entry,
                  output_map=str(mapped), output_fingerprint=output_pin, legacy_hull_map=False,
                  evidence="exact previously admitted warm142/map1 address metadata revalidated against local ELF",
                  source_flow_regenerated=False, whole_game_coverage_proven=False, errors=[])
    (output / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8", newline="\n")
    print(f"Verified {len(entries)} mapped entries and {len(initializers)} ELF initializers: {output / 'report.json'}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--project-root", type=Path, required=True)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    try:
        prepare(args.project_root.resolve(strict=True), args.elf.resolve(strict=True), args.output.resolve())
    except (OSError, ValueError) as error:
        parser.exit(2, f"{error}\n")


if __name__ == "__main__":
    main()
