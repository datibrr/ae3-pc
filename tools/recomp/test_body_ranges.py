"""Check a private recompiler CLI using tiny synthetic MIPS ELFs and body maps.

Each case has a new directory, exact command/exit status, logs, and file hashes.
Only the recompiler runs. Generated C++ is neither compiled nor executed, and no
original game data or decompiler is used.
"""

import argparse
import csv
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import time


def fingerprint(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return {"bytes": path.stat().st_size, "sha256": digest.hexdigest()}


def synthetic_elf(entry, words):
    # ELF32 little endian, ET_EXEC/EM_MIPS, one executable PT_LOAD, and exactly
    # three section headers: null, .text, .shstrtab. No symbols or .ctors exist.
    base, text_offset = 0x1000, 0x100
    text = b"".join(struct.pack("<I", words[address])
                    for address in range(base, max(words) + 4, 4))
    names = b"\0.text\0.shstrtab\0"
    names_offset = text_offset + len(text)
    sections_offset = (names_offset + len(names) + 3) & ~3
    data = bytearray(sections_offset + 3 * 40)
    ident = b"\x7fELF" + bytes((1, 1, 1, 0, 0)) + bytes(7)
    struct.pack_into("<16sHHIIIIIHHHHHH", data, 0, ident, 2, 8, 1, entry,
                     52, sections_offset, 0, 52, 32, 1, 40, 3, 2)
    struct.pack_into("<IIIIIIII", data, 52, 1, text_offset, base, base,
                     len(text), len(text), 5, 0x100)
    data[text_offset:text_offset + len(text)] = text
    data[names_offset:names_offset + len(names)] = names
    struct.pack_into("<IIIIIIIIII", data, sections_offset + 40,
                     1, 1, 6, base, text_offset, len(text), 0, 0, 4, 0)
    struct.pack_into("<IIIIIIIIII", data, sections_offset + 80,
                     7, 3, 0, 0, names_offset, len(names), 0, 0, 1, 0)
    return bytes(data)


def cases():
    # Callable 0x1010 jumps backwards to the other owned fragment. The actual
    # delay slots modify v0/v1, so they are not replaceable by guessed NOPs.
    words = {0x1000: 0x03E00008, 0x1004: 0x24020007,
             0x1008: 0xDEADBEEF, 0x100C: 0xCAFEBABE,
             0x1010: 0x08000400, 0x1014: 0x24030003}
    normal = ["range_probe", "0x1010", "0x1018", "16", "0x1000:0x1008;0x1010:0x1018"]
    definitions = [
        dict(name="explicit_before_entry", rows=[normal], entry=0x1010,
             expected_addresses=[0x1000, 0x1004, 0x1010, 0x1014], success=True),
        dict(name="missing_delay_slot", entry=0x1010, success=False,
             rows=[["range_probe", "0x1010", "0x1018", "12", "0x1000:0x1004;0x1010:0x1018"]],
             diagnostic="Explicit body omits delay slot"),
        dict(name="entry_outside_union", entry=0x1008, success=False,
             rows=[["range_probe", "0x1008", "0x1018", "16", normal[4]]],
             diagnostic="Exactly one body range must contain the callable entry"),
        dict(name="unsorted_ranges", entry=0x1010, success=False,
             rows=[["range_probe", "0x1010", "0x1018", "16", "0x1010:0x1018;0x1000:0x1008"]],
             diagnostic="Body ranges must be sorted and nonoverlapping"),
        dict(name="overlapping_ranges", entry=0x1010, success=False,
             rows=[["range_probe", "0x1010", "0x1018", "28", "0x1000:0x1014;0x1010:0x1018"]],
             diagnostic="Body ranges must be sorted and nonoverlapping"),
        dict(name="size_mismatch", entry=0x1010, success=False,
             rows=[["range_probe", "0x1010", "0x1018", "20", normal[4]]],
             diagnostic="Body range byte sum does not match Size"),
        dict(name="end_mismatch", entry=0x1010, success=False,
             rows=[["range_probe", "0x1010", "0x101c", "16", normal[4]]],
             diagnostic="End must equal the maximum exclusive body range end"),
        dict(name="conflicting_duplicate_starts", entry=0x1010, success=False,
             rows=[normal, ["other_probe", "0x1010", "0x1018", "12", "0x1004:0x1008;0x1010:0x1018"]],
             diagnostic="Conflicting explicit BodyRanges for callable entry"),
    ]
    for definition in definitions:
        definition.update(words=words, explicit=True)
    definitions.append(dict(name="legacy_four_columns", entry=0x1000, explicit=False,
                            rows=[["legacy_probe", "0x1000", "0x1008", "8"]],
                            words={0x1000: 0x03E00008, 0x1004: 0x2402000B},
                            expected_addresses=[0x1000, 0x1004], success=True))
    definitions.extend([
        dict(name="callable_delay_slot", entry=0x1004, explicit=True, success=True,
             rows=[["slot_probe", "0x1004", "0x1010", "16", "0x1000:0x1010"]],
             # BEQ $zero,$zero,-1 loops at 1000. Direct entry at 1004 is an
             # ordinary ADDIU, then JR $ra with its own real ADDIU delay slot.
             words={0x1000: 0x1000FFFF, 0x1004: 0x24020009,
                    0x1008: 0x03E00008, 0x100C: 0x24030005},
             expected_addresses=[0x1000, 0x1004, 0x1008, 0x100C], flow_kind="slot",
             expected_flows=[
                 dict(entry=0x1004, trace=[0x1004, 0x1008, 0x100C], next_pc=0x2000,
                      registers={2: 9, 3: 5}),
                 dict(entry=0x1000, limit=4, trace=[0x1000, 0x1004, 0x1000, 0x1004],
                      next_pc=0x1000, registers={2: 9, 3: 0}),
             ]),
        dict(name="ordinary_fallthrough_gap", entry=0x1000, explicit=True, success=True,
             rows=[["gap_probe", "0x1000", "0x1018", "12", "0x1000:0x1004;0x1010:0x1018"]],
             # ADDIU falls through to 1004, not the next stored fragment 1010.
             words={0x1000: 0x2402000B, 0x1004: 0xDEADBEEF,
                    0x1008: 0xCAFEBABE, 0x100C: 0xDEADBEEF,
                    0x1010: 0x03E00008, 0x1014: 0x24030006},
             expected_addresses=[0x1000, 0x1010, 0x1014], flow_kind="ordinary_gap",
             expected_flows=[dict(entry=0x1000, trace=[0x1000], next_pc=0x1004,
                                  registers={2: 11, 3: 0})]),
        dict(name="conditional_fallthrough_gap", entry=0x1000, explicit=True, success=True,
             rows=[["conditional_probe", "0x1000", "0x1018", "16", "0x1000:0x1008;0x1010:0x1018"]],
             # BEQ $a0,$zero,+3 targets 1010. Its ordinary (not likely) delay
             # slot runs on BOTH paths. The untaken successor is 1000+8=1008.
             words={0x1000: 0x10800003, 0x1004: 0x2402000D,
                    0x1008: 0xDEADBEEF, 0x100C: 0xCAFEBABE,
                    0x1010: 0x03E00008, 0x1014: 0x24030011},
             expected_addresses=[0x1000, 0x1004, 0x1010, 0x1014], flow_kind="conditional_gap",
             expected_flows=[
                 dict(entry=0x1000, initial={4: 0}, trace=[0x1000, 0x1004, 0x1010, 0x1014],
                      next_pc=0x2000, registers={2: 13, 3: 17}),
                 dict(entry=0x1000, initial={4: 1}, trace=[0x1000, 0x1004],
                      next_pc=0x1008, registers={2: 13, 3: 0}),
             ]),
        dict(name="implicit_name_stubs_opt_out", entry=0x1000, explicit=True, success=True,
             rows=[["sceSifStopDma", "0x1000", "0x1008", "8", "0x1000:0x1008"]],
             words={0x1000: 0x03E00008, 0x1004: 0x24020015},
             expected_addresses=[0x1000, 0x1004],
             config_extra="implicit_name_stubs = false\n", check_implicit_name_opt_out=True),
    ])
    return definitions


def reference_flow(definition, expected):
    """Only ADDIU/BEQ/J/JR for these fixtures; independent of generated C++."""
    registers = {0: 0, 2: 0, 3: 0, 31: 0x2000, **expected.get("initial", {})}
    pc, trace = expected["entry"], []
    owned = set(definition["expected_addresses"])
    limit = expected.get("limit", 12)

    def addiu(word):
        if word >> 26 != 9:
            raise ValueError("Synthetic reference only permits ADDIU in these delay slots")
        rs, rt = (word >> 21) & 31, (word >> 16) & 31
        immediate = (word & 0xFFFF) - (0x10000 if word & 0x8000 else 0)
        if rt:
            value = (registers.get(rs, 0) + immediate) & 0xFFFFFFFF
            registers[rt] = value - (0x100000000 if value & 0x80000000 else 0)

    while pc in owned and len(trace) < limit:
        word = definition["words"][pc]
        opcode, rs, rt = word >> 26, (word >> 21) & 31, (word >> 16) & 31
        trace.append(pc)
        if opcode == 9:
            addiu(word)
            pc += 4
            continue
        if opcode == 4:
            displacement = (word & 0xFFFF) - (0x10000 if word & 0x8000 else 0)
            target = pc + 4 + 4 * displacement if registers.get(rs, 0) == registers.get(rt, 0) else pc + 8
        elif opcode == 2:
            target = ((pc + 4) & 0xF0000000) | ((word & 0x03FFFFFF) << 2)
        elif opcode == 0 and word & 63 == 8:
            target = registers.get(rs, 0)
        else:
            raise ValueError("Unsupported opcode in the deliberately tiny synthetic reference")
        if pc + 4 not in owned:
            raise ValueError("Synthetic reference branch lacks its actual delay slot")
        trace.append(pc + 4)
        addiu(definition["words"][pc + 4])
        pc = target
    observed = dict(trace=trace, next_pc=pc,
                    registers={reg: registers.get(reg, 0) for reg in expected["registers"]})
    if any(observed[key] != expected[key] for key in observed):
        raise ValueError(f"Synthetic opcode semantics disagree with the hand-written expected flow: {observed}")
    return observed


def braced_body(code, opening):
    # These controlled snippets have no brace-bearing strings/comments. This
    # only finds lexical blocks; it does not interpret arbitrary generated C++.
    depth = 0
    for index in range(opening, len(code)):
        if code[index] == "{":
            depth += 1
        elif code[index] == "}":
            depth -= 1
            if depth == 0:
                return code[opening + 1:index], index + 1
    raise ValueError("Unclosed generated block")


def label_body(code, address):
    matches = list(re.finditer(rf"(?m)^\s*label_{address:x}:\s*\{{", code))
    if len(matches) != 1:
        raise ValueError(f"Expected exactly one definition of label_{address:x}")
    return braced_body(code, matches[0].end() - 1)[0]


def check_addiu(block, word):
    rs, rt = (word >> 21) & 31, (word >> 16) & 31
    immediate = (word & 0xFFFF) - (0x10000 if word & 0x8000 else 0)
    assignments = re.findall(
        r"SET_GPR_S32\(ctx,\s*(\d+),\s*\(int32_t\)ADD32\(GPR_U32\(ctx,\s*(\d+)\),\s*(-?\d+)\)\);", block)
    if (str(rt), str(rs), str(immediate)) not in assignments:
        raise ValueError("Generated ADDIU effect does not match its source register/immediate fields")


def check_gap_dispatch(block, target, source):
    matches = list(re.finditer(
        r"runtime->dispatchGuestBranch\(rdram,\s*ctx,\s*(0x[0-9a-fA-F]+u?),\s*"
        r"(0x[0-9a-fA-F]+u?),\s*(0u?|0x0u?),\s*PS2Runtime::GuestBranchKind::(DirectJump|IndirectJump),[^;]*\);", block))
    if len(matches) != 1:
        raise ValueError("Expected one noncall jump dispatch on the original sequential edge")
    match = matches[0]
    if int(match[1].rstrip("u"), 0) != target or int(match[2].rstrip("u"), 0) != source:
        raise ValueError("Gap dispatch uses the wrong original target/source PC")
    if not re.match(r"\s*return\s*;", block[match.end():]):
        raise ValueError("Gap dispatch is not followed by an unconditional return")
    return match.start()


def check_flow_edges(definition, code, result):
    kind = definition.get("flow_kind")
    if not kind:
        return
    result["source_expected_flows"] = [reference_flow(definition, flow) for flow in definition["expected_flows"]]
    if kind == "slot":
        slot = label_body(code, 0x1004)
        check_addiu(slot, definition["words"][0x1004])
        comments = [int(match[1], 16) for match in re.finditer(r"// 0x([0-9a-fA-F]+):", slot)]
        if comments and comments != [0x1004]:
            raise ValueError("Standalone slot entry contains predecessor/other instruction semantics")
        if any(token in slot for token in ("branch_taken", "in_delay_slot", "branch_pc", "dispatchGuestBranch")):
            raise ValueError("Standalone slot entry retained predecessor branch/delay-state handling")
        if not re.search(r"goto label_1008;", slot) or "goto label_1000;" in slot:
            raise ValueError("Standalone slot entry does not continue at its own PC+4")
        branch = label_body(code, 0x1000)
        check_addiu(branch, definition["words"][0x1004])
        if "goto label_1000;" not in branch:
            raise ValueError("The source BEQ self-loop lost its taken internal edge")
        following = label_body(code, 0x1008)
        check_addiu(following, definition["words"][0x100C])
        result["standalone_slot_and_inline_delay_checked"] = True
    else:
        block = label_body(code, 0x1000)
        if kind == "ordinary_gap":
            check_addiu(block, definition["words"][0x1000])
            check_gap_dispatch(block, 0x1004, 0x1000)
            if "goto label_1010;" in block:
                raise ValueError("Ordinary fallthrough wrongly targets the next stored fragment")
        else:
            check_addiu(block, definition["words"][0x1004])
            condition = re.search(r"const bool (\w+)\s*=\s*\(GPR_U64\(ctx,\s*4\)\s*==\s*GPR_U64\(ctx,\s*0\)\);", block)
            if not condition:
                raise ValueError("Generated conditional does not test the original BEQ registers")
            taken_if = re.search(rf"if\s*\({re.escape(condition[1])}\)\s*\{{", block[condition.end():])
            if not taken_if:
                raise ValueError("Taken conditional path has no separate block")
            opening = condition.end() + taken_if.end() - 1
            taken, after_taken = braced_body(block, opening)
            if "goto label_1010;" not in taken:
                raise ValueError("Taken BEQ path lost its internal source target")
            if not re.search(r"ctx->pc\s*=\s*0x1010u;", taken):
                raise ValueError("Taken BEQ path does not publish the source target PC")
            dispatch = check_gap_dispatch(block, 0x1008, 0x1000)
            if dispatch < after_taken:
                raise ValueError("Untaken-edge dispatch occurs before/outside the taken branch exit")
            check_addiu(block[:opening], definition["words"][0x1004])
        result["original_sequential_edge_dispatch_checked"] = True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--recompiler", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    recompiler = args.recompiler.resolve(strict=True)
    if not recompiler.is_file():
        parser.error("--recompiler must be a file")
    output = args.output.resolve()
    local = Path(__file__).resolve().parents[2] / "local"
    if output == local.resolve() or not output.is_relative_to(local.resolve()):
        parser.error("--output must be a new directory inside this worktree's local/")
    output.mkdir(parents=True, exist_ok=False)
    shared_inputs = {str(path): fingerprint(path) for path in (recompiler, Path(__file__).resolve())}
    summary = dict(complete=False, scope="synthetic body-range CLI tests", cases=[],
                   original_game_data_used=False, generated_code_compiled=False,
                   generated_code_executed=False, inputs_before=shared_inputs)
    report_path = output / "report.json"
    for definition in cases():
        case_dir = output / definition["name"]
        case_dir.mkdir(exist_ok=False)
        elf, mapping, config = (case_dir / name for name in ("synthetic.elf", "functions.csv", "config.toml"))
        generated = case_dir / "generated"
        with elf.open("xb") as stream:
            stream.write(synthetic_elf(definition["entry"], definition["words"]))
        with mapping.open("x", encoding="utf-8", newline="") as stream:
            writer = csv.writer(stream)
            writer.writerow(["Name", "Start", "End", "Size"] + (["BodyRanges"] if definition["explicit"] else []))
            writer.writerows(definition["rows"])
        with config.open("x", encoding="utf-8") as stream:
            stream.write("[general]\n"
                         f"input = {json.dumps(elf.as_posix())}\n"
                         f"ghidra_output = {json.dumps(mapping.as_posix())}\n"
                         f"output = {json.dumps(generated.as_posix())}\n"
                         "single_file_output = false\noutput_worker_threads = 1\n"
                         "patch_syscalls = false\npatch_cop0 = false\npatch_cache = false\n"
                         "stubs = []\nskip = []\nentry_points = []\n" + definition.get("config_extra", ""))
        definition_path = case_dir / "definition.json"
        with definition_path.open("x", encoding="utf-8") as stream:
            json.dump(definition, stream, indent=2)
            stream.write("\n")
        inputs = {**shared_inputs, **{str(path): fingerprint(path) for path in (elf, mapping, config, definition_path)}}
        command = [str(recompiler), str(config)]
        result = dict(name=definition["name"], expected_success=definition["success"],
                      command=command, cwd=str(case_dir), exit_code=None, passed=False,
                      inputs_before=inputs, errors=[], outputs={})
        started = time.monotonic()
        try:
            stdout_path, stderr_path = case_dir / "stdout.log", case_dir / "stderr.log"
            with stdout_path.open("xb") as stdout, stderr_path.open("xb") as stderr:
                process = subprocess.run(command, cwd=case_dir, stdout=stdout, stderr=stderr, check=False)
            result["exit_code"] = process.returncode
            text = stdout_path.read_text(encoding="utf-8", errors="replace") + "\n" + stderr_path.read_text(encoding="utf-8", errors="replace")
            cpp_paths = sorted(generated.rglob("*.cpp"))
            result["generated_cpp_files"] = [str(path.relative_to(case_dir)) for path in cpp_paths]
            if definition["success"]:
                if process.returncode != 0:
                    raise ValueError("Positive case was rejected by the recompiler CLI")
                emitted, code, comments = {}, "", []
                for path in cpp_paths:
                    source = path.read_text(encoding="utf-8")
                    code += source + "\n"
                    for match in re.finditer(r"(?m)^\s*// 0x([0-9a-fA-F]+): 0x([0-9a-fA-F]+)", source):
                        address, word = (int(value, 16) for value in match.groups())
                        comments.append(dict(file=str(path.relative_to(case_dir)), address=address, word=word))
                        if address in emitted and emitted[address] != word:
                            raise ValueError(f"Conflicting emitted instruction words at {address:#x}")
                        emitted[address] = word
                result["emitted_instruction_comments"] = comments
                result["emitted_instruction_addresses"] = sorted(emitted)
                if sorted(emitted) != definition["expected_addresses"]:
                    raise ValueError("Emitted address set differs from the synthetic body; missing or foreign gap bytes")
                if any(word != definition["words"][address] for address, word in emitted.items()):
                    raise ValueError("Emitted instruction word differs from the synthetic definition")
                if "throw " in code or "TODO_NAMED" in code:
                    raise ValueError("Positive case contains a runtime throw or TODO wrapper")
                entry = definition["entry"]
                expected_prologue = rf"ctx->pc\s*=\s*0x{entry:x}u;\s*goto label_{entry:x};"
                first_instruction = re.search(r"(?m)^\s*// 0x[0-9a-fA-F]+: 0x", code)
                if not first_instruction or not re.search(expected_prologue, code[:first_instruction.start()]):
                    raise ValueError("Callable entry is not explicitly selected before the first emitted instruction")
                if not re.search(rf"(?m)^\s*label_{entry:x}:\s*\{{", code):
                    raise ValueError("Callable entry label is absent")
                required = (generated / "ps2_recompiled_functions.h", generated / "ps2_recompiled_stubs.h",
                            generated / "register_functions.cpp")
                if not all(path.is_file() for path in required):
                    raise ValueError("Successful CLI did not write the complete expected output files")
                result["callable_entry_goto_checked"] = True
                check_flow_edges(definition, code, result)
                if definition.get("check_implicit_name_opt_out"):
                    counts = re.findall(
                        r"Functions processed:\s*\d+,\s*recompiled:\s*(\d+),\s*stubs:\s*(\d+),\s*"
                        r"skipped:\s*(\d+),\s*decode failures:\s*(\d+)", text)
                    if not counts or any(tuple(map(int, count)) != (1, 0, 0, 0) for count in counts):
                        raise ValueError("Implicit-name opt-out did not report exactly one real function and zero stubs/skips/decode failures")
                    if re.search(r"(?:ps2_stubs|ps2_syscalls)::sceSifStopDma\s*\(", code):
                        raise ValueError("Implicit-name opt-out still calls a runtime name handler")
                    result["implicit_name_opt_out_summary"] = dict(recompiled=1, stubs=0, skipped=0, decode_failures=0)
            else:
                result["expected_diagnostic"] = definition["diagnostic"]
                result["diagnostic_found"] = definition["diagnostic"] in text
                if process.returncode == 0:
                    raise ValueError("Negative case unexpectedly exited successfully")
                if not result["diagnostic_found"]:
                    raise ValueError("Negative case failed for a different reason than the intended gate")
                if cpp_paths:
                    raise ValueError("Rejected metadata/decode case still wrote generated C++")
            result["passed"] = True
        except Exception as error:
            result["errors"].append(dict(type=type(error).__name__, message=str(error)))
        finally:
            result["elapsed_seconds"] = time.monotonic() - started
            after, unavailable = {}, {}
            for path in inputs:
                try:
                    after[path] = fingerprint(Path(path))
                except OSError as error:
                    unavailable[path] = str(error)
            result.update(inputs_after=after, input_errors_after=unavailable,
                          inputs_unchanged=not unavailable and inputs == after)
            if not result["inputs_unchanged"]:
                result["passed"] = False
            for path in sorted(case_dir.rglob("*")):
                if path.is_file() and path.name != "report.json":
                    result["outputs"][str(path.relative_to(case_dir))] = fingerprint(path)
            with (case_dir / "report.json").open("x", encoding="utf-8") as stream:
                json.dump(result, stream, indent=2)
                stream.write("\n")
            summary["cases"].append(result)
            report_path.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
        print(f'{definition["name"]}: {"PASS" if result["passed"] else "FAIL"}, CLI exit {result["exit_code"]}', flush=True)
    summary["complete"] = all(result["passed"] for result in summary["cases"])
    summary["recompiler_cli_attempts"] = len(summary["cases"])
    summary["recompiler_cli_exits"] = sum(result["exit_code"] is not None for result in summary["cases"])
    report_path.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    print(f'{sum(result["passed"] for result in summary["cases"])}/{len(summary["cases"])} CLI checks passed; {report_path}', flush=True)
    return 0 if summary["complete"] else 1


if __name__ == "__main__":
    sys.exit(main())
