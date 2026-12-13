"""Build explicit research function ranges from checked Ghidra exports.

Requires the private range-aware PS2Recomp patch. This map records known bodies
and listed initializer paths; it does not establish whole-game code coverage.
"""

import argparse
from collections import Counter
import csv
import hashlib
import json
from pathlib import Path
import struct
import sys

from translate import ELF_SHA256, fingerprint


def read_table(path):
    with path.open(encoding="utf-8-sig", newline="") as stream:
        return list(csv.DictReader(stream, delimiter="\t"))


def validate_ranges(entry, ranges):
    if not ranges or ranges != sorted(ranges):
        raise ValueError(f"Unsorted or absent ranges at {entry:#x}")
    previous_end = 0
    for begin, end in ranges:
        if begin % 4 or end % 4 or end <= begin or begin < previous_end:
            raise ValueError(f"Invalid or overlapping range at {entry:#x}: {begin:#x}:{end:#x}")
        previous_end = end
    if sum(begin <= entry < end for begin, end in ranges) != 1:
        raise ValueError(f"Callable entry is not in exactly one range: {entry:#x}")


def checked_export(directory, names):
    report_path = directory.parent / "report.json"
    report_data = report_path.read_bytes()
    report = json.loads(report_data)
    if not report["complete"] or not report["inputs_unchanged"]:
        raise ValueError(f"Export was not completed with unchanged inputs: {directory}")
    if report["completion"]["elf_sha256"] != ELF_SHA256:
        raise ValueError("Export has a different executable hash")
    paths = [report_path]
    expected = {str(report_path): {"bytes": len(report_data), "sha256": hashlib.sha256(report_data).hexdigest()}}
    for name in names:
        path = directory / name
        matches = [value for key, value in report["outputs"].items() if Path(key).name == name]
        if len(matches) != 1 or fingerprint(path) != matches[0]:
            raise ValueError(f"Exported file no longer matches its report: {path}")
        paths.append(path)
        expected[str(path)] = matches[0]
    return report, paths, expected


def read_elf_word(data, address):
    if data[:6] != b"\x7fELF\x01\x01" or address % 4:
        raise ValueError("Expected an aligned little-endian ELF32 instruction")
    offset = struct.unpack_from("<I", data, 28)[0]
    size, count = struct.unpack_from("<HH", data, 42)
    segments = [struct.unpack_from("<8I", data, offset + index * size) for index in range(count)]
    matches = [segment for segment in segments if segment[0] == 1 and segment[6] & 1
               and segment[2] <= address and address + 4 <= segment[2] + segment[4]]
    if len(matches) != 1:
        raise ValueError(f"Instruction is not in one executable file-backed segment: {address:#x}")
    segment = matches[0]
    return struct.unpack_from("<I", data, segment[1] + address - segment[2])[0]


def validate_computed_calls(root, instructions, edges, read_word, *, enabled=False):
    if not enabled or root["Status"] != "OPEN" or root["LimitReached"] != "false":
        raise ValueError("Entry-flow export has unresolved listing paths")
    entry, index = int(root["Entry"], 0), root["RootIndex"]
    by_role = {}
    for row in instructions:
        address, role = int(row["Address"], 0), row["Role"]
        if (row["RootIndex"] != index or row["RootSpace"] != "ram" or int(row["Root"], 0) != entry or row["AddressSpace"] != "ram"
                or int(row["Length"]) != 4 or address % 4 or role not in ("NORMAL", "DELAY_SLOT")
                or (address, role) in by_role):
            raise ValueError("Computed-call root contains an invalid instruction record")
        by_role[address, role] = row
    addresses = {address for address, role in by_role}
    if (len(addresses) != int(root["UniqueInstructions"]) or len(instructions) != int(root["InstructionVisits"])
            or (entry, "NORMAL") not in by_role or root["EntrySpace"] != "ram"):
        raise ValueError("Computed-call root instruction count differs")
    for field, origin in (("ListedInstructionVisits", "LISTED"), ("PseudoInstructionVisits", "PSEUDO")):
        if field in root and int(root[field]) != sum(row.get("Origin", "LISTED") == origin for row in instructions):
            raise ValueError("Computed-call root origin count differs")
    opened = [edge for edge in edges if edge["Kind"].startswith("OPEN")]
    if (not opened or len(opened) != int(root["OpenRecords"])
            or any(edge["Kind"] != "OPEN_CALL_TARGET" or edge["Target"] for edge in opened)
            or len({int(edge["Source"], 0) for edge in opened}) != len(opened)):
        raise ValueError("Computed-call opt-in cannot admit a decode, branch, limit or other open path")
    boundary_edges = [edge for edge in edges if edge["Kind"] == "FUNCTION_BOUNDARY"]
    if any(edge["TargetSpace"] != "ram" or not edge.get("TargetFunctionAt") for edge in boundary_edges):
        raise ValueError("Computed-call root has an unverified function boundary")
    boundaries = {int(edge["Target"], 0) for edge in boundary_edges}
    if len(boundaries) != int(root["Boundaries"]):
        raise ValueError("Computed-call root boundary count differs")
    edges_by_source = {}
    for edge in edges:
        source = int(edge["Source"], 0)
        if (edge["RootIndex"] != index or edge["RootSpace"] != "ram" or int(edge["Root"], 0) != entry or edge["SourceSpace"] != "ram"
                or (source, "NORMAL") not in by_role or edge["Kind"] not in {
                    "OPEN_CALL_TARGET", "CALL_TARGET_NOT_TRAVERSED", "FUNCTION_BOUNDARY",
                    "DIRECT_FLOW", "FALL_THROUGH", "DELAY_SLOT", "TERMINAL"}):
            raise ValueError("Computed-call root contains an unsupported edge")
        if edge["Kind"] in ("DIRECT_FLOW", "FALL_THROUGH", "DELAY_SLOT"):
            target = int(edge["Target"], 0)
            role = "DELAY_SLOT" if edge["Kind"] == "DELAY_SLOT" else "NORMAL"
            if edge["TargetSpace"] != "ram" or (target, role) not in by_role and target not in boundaries:
                raise ValueError("Computed-call root has an unrecovered local successor")
        edges_by_source.setdefault(source, {}).setdefault(edge["Kind"], []).append(edge)

    def flow_targets(value):
        targets = []
        for item in value.split(";") if value else []:
            space, separator, address = item.partition(":")
            if not separator or not space or not address:
                raise ValueError("Computed-call root has a malformed declared flow")
            target = int(address, 0)
            if target < 0 or space == "ram" and target % 4:
                raise ValueError("Computed-call root has an invalid declared target")
            targets.append((space, target))
        if len(set(targets)) != len(targets):
            raise ValueError("Computed-call root repeats a declared flow")
        return targets

    call_targets = terminals = 0
    for (address, role), row in by_role.items():
        if role != "NORMAL":
            continue
        if any(row[key] not in ("true", "false") for key in ("IsCall", "IsJump", "IsComputed", "IsConditional", "IsTerminal")):
            raise ValueError("Computed-call root has invalid normal flow flags")
        source_edges = edges_by_source.get(address, {})
        listed, decoded = flow_targets(row["ListedFlows"]), flow_targets(row["DecodedFlows"])
        origin = row.get("Origin", "LISTED")
        if (origin == "LISTED" and Counter(listed) != Counter(decoded)
                or origin == "PSEUDO" and listed or origin not in ("LISTED", "PSEUDO")):
            raise ValueError("Computed-call root has inconsistent listed/decoded flows")
        declared = decoded if origin == "PSEUDO" else listed
        expected_flows = Counter(declared)
        is_call, is_terminal = row["IsCall"] == "true", row["IsTerminal"] == "true"
        flow_kind = "CALL_TARGET_NOT_TRAVERSED" if is_call else "DIRECT_FLOW"
        for kind in ("DIRECT_FLOW", "CALL_TARGET_NOT_TRAVERSED"):
            expected = expected_flows if kind == flow_kind else Counter()
            actual = Counter((edge["TargetSpace"], int(edge["Target"], 0)) for edge in source_edges.get(kind, []))
            if actual != expected:
                raise ValueError("Computed-call root is missing or contradicts a declared direct/call flow")
        if len(source_edges.get("TERMINAL", [])) != int(is_terminal) or any(
                edge["Target"] or edge["TargetSpace"] for edge in source_edges.get("TERMINAL", [])):
            raise ValueError("Computed-call root has inconsistent terminal source metadata")
        expected_open = is_call and (row["IsComputed"] == "true" or not declared)
        if len(source_edges.get("OPEN_CALL_TARGET", [])) != int(expected_open):
            raise ValueError("Computed-call root has inconsistent open-call source metadata")
        call_targets += len(declared) if is_call else 0
        terminals += int(is_terminal)
        fall_through = [(row["FallThroughSpace"], int(row["FallThrough"], 0))] if row["FallThrough"] else []
        if (Counter((edge["TargetSpace"], int(edge["Target"], 0)) for edge in source_edges.get("FALL_THROUGH", []))
                != Counter(fall_through) or fall_through and row["FallThroughSpace"] != "ram"):
            raise ValueError("Computed-call root has a missing or contradictory fall-through")
        depth = int(row["DelaySlotDepth"])
        delay = [("ram", address + 4)] if depth else []
        if (depth not in (0, 1) or Counter((edge["TargetSpace"], int(edge["Target"], 0))
                for edge in source_edges.get("DELAY_SLOT", [])) != Counter(delay)):
            raise ValueError("Computed-call root has inconsistent delay-slot edges")
        if depth:
            slot = by_role.get((address + 4, "DELAY_SLOT"), {})
            if slot.get("IsInDelaySlot") != "true" or slot.get("DelaySlotDepth") != "0":
                raise ValueError("Computed-call root has a missing declared delay slot")
        if any((edge["TargetSpace"], int(edge["Target"], 0)) not in
               ([] if is_call else declared) + fall_through for edge in source_edges.get("FUNCTION_BOUNDARY", [])):
            raise ValueError("Computed-call root has an undeclared function-boundary path")
        if row["IsComputed"] == "true" and row["IsCall"] != "true" and row["IsTerminal"] != "true":
            raise ValueError("Computed-call root contains an unresolved computed branch")
        if (row["IsJump"] == "true" and row["IsComputed"] == "false" and not declared
                or not is_call and row["IsJump"] == "false" and not is_terminal and not declared and not fall_through):
            raise ValueError("Computed-call root has an unresolved normal successor")
    if (int(root.get("CallTargets", -1)) != call_targets or int(root.get("Terminals", -1)) != terminals
            or call_targets != sum(edge["Kind"] == "CALL_TARGET_NOT_TRAVERSED" for edge in edges)
            or terminals != sum(edge["Kind"] == "TERMINAL" for edge in edges)):
        raise ValueError("Computed-call root call/terminal counts differ from normal sources and edges")
    calls = []
    for edge in opened:
        address = int(edge["Source"], 0)
        call = by_role.get((address, "NORMAL"), {})
        if any(call.get(key) != value for key, value in {
                "Mnemonic": "jalr", "FlowType": "COMPUTED_CALL", "IsCall": "true", "IsComputed": "true",
                "IsJump": "false", "IsConditional": "false", "IsTerminal": "false", "DelaySlotDepth": "1",
                "IsInDelaySlot": "false", "ListedFlows": "", "DecodedFlows": "", "Origin": "LISTED",
                "FallThroughSpace": "ram"}.items()) or int(call["FallThrough"], 0) != address + 8:
            raise ValueError("Open call lacks supported JALR and PC+8 listing metadata")
        word = read_word(address)
        if word >> 26 or word & 63 != 9 or word >> 11 & 31 != 31 or word >> 16 & 31 or word >> 6 & 31:
            raise ValueError("Open call is not an original JALR with the RA link register")
        slot = by_role.get((address + 4, "DELAY_SLOT"), {})
        resume = by_role.get((address + 8, "NORMAL"), {})
        if (any(slot.get(key) != value for key, value in {
                "Origin": "LISTED", "IsInDelaySlot": "true", "DelaySlotDepth": "0", "IsCall": "false",
                "IsJump": "false", "IsComputed": "false", "IsTerminal": "false"}.items())
                or resume.get("Origin") != "LISTED"):
            raise ValueError("Open call lacks a listed safe delay slot or normal resume")
        slot_word = read_word(address + 4)
        opcode, rs = slot_word >> 26, slot_word >> 21 & 31
        if (opcode in {1, 2, 3, 4, 5, 6, 7, 20, 21, 22, 23}
                or opcode == 0 and slot_word & 63 in {8, 9, 12, 13}
                or opcode in {16, 17, 18} and rs == 8 or slot_word == 0x42000018):
            raise ValueError("Control flow or a system transfer in the call delay slot is unsupported")
        for kind, target in (("DELAY_SLOT", address + 4), ("FALL_THROUGH", address + 8)):
            matching = [item for item in edges if item["Kind"] == kind and int(item["Source"], 0) == address]
            if len(matching) != 1 or int(matching[0]["Target"], 0) != target:
                raise ValueError("Open call has missing or ambiguous delay/fall-through edges")
        calls.append({"callsite": hex(address), "raw_word": f"0x{word:08x}",
                      "delay_slot": hex(address + 4), "delay_raw_word": f"0x{slot_word:08x}",
                      "fall_through": hex(address + 8), "fall_through_raw_word": f"0x{read_word(address + 8):08x}",
                      "callee_unknown": True, "runtime_target_membership_proven": False})
    return {"entry": hex(entry), "original_status": root["Status"], "original_open_records": len(opened),
            "local_body_admitted": True, "callee_unknown": True, "calls": calls}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--project-root", type=Path, required=True)
    parser.add_argument("--bodies", type=Path, required=True, help="Completed bodyrange export directory")
    parser.add_argument("--entries", type=Path, required=True, help="Completed entry-flow export directory")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--allow-pseudo-entries", action="store_true",
                        help="Explicitly accept closed, read-only pseudo-decoded entry flows")
    parser.add_argument("--allow-computed-calls", action="store_true",
                        help="Admit only validated local bodies with unresolved listed JALR callees; retain OPEN evidence")
    args = parser.parse_args()
    root, bodies, entries = (path.resolve() for path in (args.project_root, args.bodies, args.entries))
    output = args.output.resolve()
    local = Path(__file__).resolve().parents[2] / "local"
    if not output.is_relative_to(local.resolve()) or output == local.resolve():
        parser.error("Output must be inside this worktree's local/")
    output.mkdir(parents=True, exist_ok=False)
    report = {"complete": False, "game_executions": 0, "whole_game_coverage_proven": False,
              "errors": [], "inputs_before": {}, "computed_calls_explicitly_allowed": args.allow_computed_calls,
              "computed_call_roots": []}
    try:
        body_report, paths, expected = checked_export(bodies, ("functions.tsv", "ranges.tsv", "ranges-complete.txt"))
        entry_report, entry_paths, entry_expected = checked_export(entries, ("roots.tsv", "instructions.tsv", "edges.tsv", "entries-complete.txt"))
        paths.extend(entry_paths)
        expected.update(entry_expected)
        elf = root / "local/game/SCES_536.42"
        paths.extend((elf, Path(__file__).resolve(), Path(__file__).with_name("translate.py")))
        before = {str(path): fingerprint(path) for path in paths}
        report["inputs_before"] = before
        if any(before.get(path) != value for path, value in expected.items()):
            raise ValueError("Export changed between validation and the recorded snapshot")
        if before[str(elf)]["sha256"] != ELF_SHA256:
            raise ValueError("ELF does not match SCES-53642")

        functions = read_table(bodies / "functions.tsv")
        rows = read_table(bodies / "ranges.tsv")
        if len(functions) != int(body_report["completion"]["functions"]):
            raise ValueError("Function table count differs from completion marker")
        ranges_by_index = {}
        for row in rows:
            if row["RangeSpace"] != "ram" or row["EntrySpace"] != "ram":
                raise ValueError("Expected EE RAM code ranges")
            if any(int(row[key]) for key in ("MissingListingBytes", "Non4ByteInstructionCount",
                                            "UnalignedInstructionCount", "CrossingRangeInstructionCount")):
                raise ValueError("Bodyrange contains an unverified listing boundary")
            ranges_by_index.setdefault(int(row["FunctionIndex"]), []).append(
                (int(row["Start"], 0), int(row["EndExclusive"], 0)))
        mapped = {}
        for row in functions:
            entry = int(row["Entry"], 0)
            ranges = ranges_by_index[int(row["FunctionIndex"])]
            validate_ranges(entry, ranges)
            if sum(end - begin for begin, end in ranges) != int(row["BodyBytes"]):
                raise ValueError(f"Body byte count differs at {entry:#x}")
            if entry in mapped:
                raise ValueError(f"Duplicate callable entry: {entry:#x}")
            mapped[entry] = (row["Name"], ranges)

        roots = read_table(entries / "roots.tsv")
        if len(roots) != int(entry_report["completion"]["roots"]):
            raise ValueError("Root table count differs from completion marker")
        instructions_by_root = {}
        instruction_rows_by_root = {}
        origins = Counter()
        for row in read_table(entries / "instructions.tsv"):
            if row["AddressSpace"] != "ram" or int(row["Length"]) != 4:
                raise ValueError("Expected aligned EE instructions")
            origin = row.get("Origin", "LISTED")
            if origin not in ("LISTED", "PSEUDO") or origin == "PSEUDO" and not args.allow_pseudo_entries:
                raise ValueError("Unapproved instruction origin in entry-flow export")
            if origin == "PSEUDO" and row["Role"] == "DELAY_SLOT" and (
                    row["IsInDelaySlot"] != "true" or row["DecodeContext"] != "OWNER_BLOCK_DELAY_SLOT"):
                raise ValueError("Pseudo delay slot lacks decoded owner context")
            origins[origin] += 1
            instructions_by_root.setdefault(int(row["RootIndex"]), set()).add(int(row["Address"], 0))
            instruction_rows_by_root.setdefault(int(row["RootIndex"]), []).append(row)
        if origins["PSEUDO"] and entry_report["completion"].get("decode_unlisted") != "true":
            raise ValueError("Pseudo instructions lack an explicit decoder-enabled export")
        added = []
        edges_by_root = {}
        if args.allow_computed_calls:
            for edge in read_table(entries / "edges.tsv"):
                edges_by_root.setdefault(int(edge["RootIndex"]), []).append(edge)
        elf_data = elf.read_bytes() if args.allow_computed_calls else b""
        for row in roots:
            closed = {"CLOSED_LISTING_WITH_CALLS_UNTRAVERSED"}
            if args.allow_pseudo_entries:
                closed.add("CLOSED_DECODED_WITH_CALLS_UNTRAVERSED")
            if row["Status"] not in closed:
                evidence = validate_computed_calls(row, instruction_rows_by_root.get(int(row["RootIndex"]), []),
                    edges_by_root.get(int(row["RootIndex"]), []), lambda address: read_elf_word(elf_data, address),
                    enabled=args.allow_computed_calls)
                report["computed_call_roots"].append(evidence)
            entry = int(row["Entry"], 0)
            if entry in mapped:
                raise ValueError(f"Supplemental entry already exists in body map: {entry:#x}")
            addresses = sorted(instructions_by_root[int(row["RootIndex"])])
            if len(addresses) != int(row["UniqueInstructions"]):
                raise ValueError("Entry instruction count differs")
            ranges = []
            for address in addresses:
                if ranges and ranges[-1][1] == address:
                    ranges[-1] = (ranges[-1][0], address + 4)
                else:
                    ranges.append((address, address + 4))
            validate_ranges(entry, ranges)
            mapped[entry] = (f"FUN_{entry:08x}", ranges)
            added.append(entry)

        sys.path.insert(0, str(root / "local/python"))
        from elftools.elf.elffile import ELFFile
        ctor_targets = set()
        with elf.open("rb") as stream:
            parsed = ELFFile(stream)
            for section in parsed.iter_sections():
                if section.name in (".ctors", ".init_array"):
                    ctor_targets.update(value for (value,) in struct.iter_unpack("<I", section.data())
                                        if value not in (0, 0xFFFFFFFF))
        missing_ctors = sorted(ctor_targets - mapped.keys())
        if missing_ctors:
            raise ValueError(f"Missing initializer entries: {[hex(value) for value in missing_ctors]}")
        map_path = output / "functions.csv"
        with map_path.open("x", encoding="utf-8", newline="") as stream:
            writer = csv.writer(stream)
            writer.writerow(("Name", "Start", "End", "Size", "BodyRanges"))
            for entry, (name, ranges) in sorted(mapped.items()):
                if any(character in name for character in ",\r\n"):
                    raise ValueError("Function name needs unsupported upstream CSV escaping")
                writer.writerow((name, f"0x{entry:08x}", f"0x{ranges[-1][1]:08x}",
                                 sum(end - begin for begin, end in ranges),
                                 ";".join(f"0x{begin:08x}:0x{end:08x}" for begin, end in ranges)))
        after = {str(path): fingerprint(path) for path in paths}
        report.update(inputs_after=after, inputs_unchanged=before == after,
                      base_functions=len(functions), supplemental_entries=added,
                      mapped_entries=len(mapped), initializer_targets=len(ctor_targets), missing_initializers=[],
                      output_map=str(map_path), output_fingerprint=fingerprint(map_path),
                      pseudo_entries_explicitly_allowed=args.allow_pseudo_entries,
                      entry_instruction_origins=dict(origins),
                      calls_traversed=False, legacy_hull_map=False)
        report["complete"] = before == after
    except Exception as error:
        report["errors"].append({"type": type(error).__name__, "message": str(error)})
    (output / "report.json").write_text(
        json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({key: value for key, value in report.items()
                      if key in ("complete", "mapped_entries", "base_functions", "initializer_targets", "errors")}))
    return 0 if report["complete"] else 1


if __name__ == "__main__":
    sys.exit(main())
