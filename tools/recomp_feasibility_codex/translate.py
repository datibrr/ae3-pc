"""Run a bounded PS2Recomp research translation of the pinned AE3 ELF.

The old function CSV cannot describe disjoint Ghidra bodies. A full run refuses
those ambiguous ranges; an explicit pilot entry additionally needs an exact,
contiguous focused instruction listing. Neither mode proves game execution.
Generated game code and logs must stay under the invoking worktree's local/.
"""

import argparse
import csv
import hashlib
import json
from os.path import relpath
from pathlib import Path
import re
import subprocess
import sys
import time


ELF_SHA256 = "aad6ae764e5ed8a2ff5bfcb54f217a39f588a74596319de48aa2c053ae96bf5f"
TOOL_COMMIT = "2c5fbb9389e11dd95693385969490c9e8e6f57b4"


def recompiler_config_path(path, cwd):
    """Keep the Windows worktree prefix out of the CLI's narrow file paths."""
    if path.drive.casefold() == cwd.drive.casefold():
        return Path(relpath(path, cwd)).as_posix()
    return path.as_posix()


def fingerprint(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return {"bytes": path.stat().st_size, "sha256": digest.hexdigest()}


def snapshot_inputs(paths):
    hashes, errors = {}, {}
    for path in sorted(set(paths)):
        try:
            hashes[str(path)] = fingerprint(path)
        except OSError as error:
            errors[str(path)] = {"type": type(error).__name__, "message": str(error)}
    return hashes, errors


def manifest_changes(before, after):
    return {
        "added": sorted(after.keys() - before.keys()),
        "removed": sorted(before.keys() - after.keys()),
        "changed": sorted(path for path in before.keys() & after.keys()
                          if before[path] != after[path]),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--project-root", type=Path, required=True,
                        help="Main checkout containing local/analysis and the upstream tools")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--entry", type=lambda value: int(value, 0), nargs="+",
                        help="Explicit limited pilot; each entry requires a focused TSV")
    parser.add_argument("--timeout", type=float, default=180)
    args = parser.parse_args()
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    root = args.project_root.resolve()
    local = Path(__file__).resolve().parents[2] / "local"
    output = args.output.resolve()
    if not output.is_relative_to(local.resolve()) or output == local.resolve():
        parser.error("Output must be a new directory inside this worktree's local/")
    output.mkdir(parents=True, exist_ok=False)

    upstream = root / "external/PS2Recomp"
    executable = root / "local/build/toolchain/ps2xRecomp/Release/ps2_recomp.exe"
    elf = root / "local/game/SCES_536.42"
    function_csv = root / "local/analysis/functions-final.csv"
    paths = [elf, executable, function_csv, Path(__file__).resolve()]
    report = {
        "scope": "explicit contiguous pilot" if args.entry else "full-map preflight",
        "full_game_translation": False,
        "game_executed": False,
        "complete": False,
        "status": "checking inputs",
        "exit_code": None,
        "timed_out": False,
        "elapsed_seconds": None,
        "inputs_before": {},
        "input_errors_before": {},
        "errors": [],
        "outputs": {},
        "generated_function_entries": [],
        "runtime_throw_sites": [],
        "todo_named_sites": [],
        "generated_bytes": 0,
        "executable_provenance": {
            "path": str(executable),
            "kind": "existing cached executable",
            "build_commit_verified": False,
            "limitation": "A clean upstream commit and executable hash are not proof that this binary was built from that commit.",
        },
        "configuration": {"stubs": [], "skip": [], "instruction_patches": []},
    }
    tool_exit_code, translation_valid = 1, False
    phase = "input preflight"
    try:
        before, input_errors = snapshot_inputs(paths)
        report.update(inputs_before=before, input_errors_before=input_errors)
        if input_errors:
            raise ValueError("Required inputs are unavailable; see input_errors_before")
        if before[str(elf)]["sha256"] != ELF_SHA256:
            raise ValueError("ELF does not match SCES-53642")
        # safe.directory=* nur für diesen Aufruf: ein vom anderen Konto entpacktes oder auf FAT/exFAT/Netz liegendes
        # Paket meldet sonst "detected dubious ownership". Die Quelle ist hier das mitgelieferte Paket.
        commit = subprocess.check_output(
            ["git", "-c", "safe.directory=*", "-C", str(upstream), "rev-parse", "HEAD"], text=True).strip()
        report["upstream_commit"] = commit
        if commit != TOOL_COMMIT:
            raise ValueError("Unexpected upstream tool commit")
        if subprocess.check_output(
                ["git", "-c", "safe.directory=*", "-C", str(upstream), "status", "--porcelain"], text=True).strip():
            raise ValueError("Upstream tool source tree has changes")

        phase = "function map preflight"
        with function_csv.open(encoding="utf-8-sig", newline="") as stream:
            rows = list(csv.DictReader(stream))
        functions, ambiguous = {}, []
        for row in rows:
            start, end, size = int(row["Start"], 0), int(row["End"], 0), int(row["Size"])
            if start in functions or start % 4 or end % 4 or end <= start:
                raise ValueError(f"Invalid or duplicate function range at {start:#x}")
            functions[start] = row
            if size != end - start:
                ambiguous.append({"entry": start, "end": end, "body_bytes": size,
                                  "hull_bytes": end - start, "name": row["Name"]})
        if not functions:
            raise ValueError("Function map is empty")
        report["function_map"] = {
            "functions": len(functions), "body_bytes_sum": sum(int(r["Size"]) for r in rows),
            "hull_bytes_sum": sum(int(r["End"], 0) - int(r["Start"], 0) for r in rows),
            "ambiguous_bodies": ambiguous,
        }
        if not args.entry and ambiguous:
            report["status"] = "refused: CSV does not represent disjoint function bodies"
            tool_exit_code = 2
        else:
            selected = list(dict.fromkeys(args.entry)) if args.entry else list(functions)
            report["selected_entries"] = selected
            for entry in selected:
                row = functions[entry]
                start, end, size = int(row["Start"], 0), int(row["End"], 0), int(row["Size"])
                if end - start != size:
                    raise ValueError(f"Ambiguous body selected at {entry:#x}")
                if args.entry:
                    listing = root / f"local/analysis/focused/{entry:08x}.tsv"
                    paths.append(listing)
                    extra, errors = snapshot_inputs([listing])
                    before.update(extra)
                    input_errors.update(errors)
                    if errors:
                        raise ValueError(f"Focused listing unavailable at {entry:#x}")
                    with listing.open(encoding="utf-8-sig", newline="") as stream:
                        addresses = [int(r["Address"], 16) for r in csv.DictReader(stream, delimiter="\t")]
                    if addresses != list(range(start, end, 4)):
                        raise ValueError(f"Focused listing is not contiguous/exact at {entry:#x}")
            map_path = output / "functions.csv"
            with map_path.open("x", encoding="utf-8", newline="") as stream:
                writer = csv.DictWriter(stream, fieldnames=["Name", "Start", "End", "Size"])
                writer.writeheader()
                writer.writerows(functions[entry] for entry in selected)
            generated = output / "generated"
            config_path = output / "config.toml"
            config = (
                "[general]\n"
                f"input = {json.dumps(elf.as_posix())}\n"
                f"ghidra_output = {json.dumps(map_path.as_posix())}\n"
                f"output = {json.dumps(generated.as_posix())}\n"
                "single_file_output = false\n"
                "output_worker_threads = 2\n"
                "patch_syscalls = false\npatch_cop0 = false\npatch_cache = false\n"
                "stubs = []\nskip = []\nentry_points = []\n"
            )
            with config_path.open("x", encoding="utf-8") as stream:
                stream.write(config)
            paths.extend([map_path, config_path])
            extra, errors = snapshot_inputs([map_path, config_path])
            before.update(extra)
            input_errors.update(errors)
            if errors:
                raise ValueError("Prepared translator inputs are unavailable")
            command = [str(executable), str(config_path)]
            report.update(command=command, cwd=str(output), status="starting translator")
            (output / "inputs.json").write_text(
                json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
            phase = "translator process"
            started = time.monotonic()
            try:
                with (output / "stdout.log").open("xb") as stdout, (output / "stderr.log").open("xb") as stderr:
                    process = subprocess.run(command, cwd=output, stdout=stdout, stderr=stderr,
                                             timeout=args.timeout, check=False)
                    report["exit_code"] = process.returncode
            except subprocess.TimeoutExpired:
                report["timed_out"] = True
            finally:
                report["elapsed_seconds"] = time.monotonic() - started

            phase = "translator output inspection"
            outputs = report["outputs"]
            addresses = report["generated_function_entries"]
            for path in sorted(generated.glob("*")):
                if not path.is_file():
                    continue
                outputs[path.name] = fingerprint(path)
                if path.suffix != ".cpp":
                    continue
                with path.open(encoding="utf-8", errors="strict") as stream:
                    for number, line in enumerate(stream, 1):
                        match = re.match(r"// Address: 0x([0-9a-fA-F]+) -", line)
                        if match:
                            addresses.append(int(match[1], 16))
                        site = {"file": path.name, "line": number, "text": line.strip()}
                        if "throw " in line:
                            report["runtime_throw_sites"].append(site)
                        if "TODO_NAMED" in line:
                            report["todo_named_sites"].append(site)
            translation_valid = report["exit_code"] == 0 and set(selected).issubset(addresses)
            report["status"] = ("translator timed out" if report["timed_out"] else
                                "translation output checked" if translation_valid else "translator failed or output incomplete")
    except Exception as error:
        report["errors"].append({"phase": phase, "type": type(error).__name__, "message": str(error)})
        report["status"] = f"failed: {phase}"
    except KeyboardInterrupt:
        report["errors"].append({"phase": phase, "type": "KeyboardInterrupt", "message": "Interrupted"})
        report["status"] = "interrupted"
        tool_exit_code = 130
    finally:
        after, errors_after = snapshot_inputs(paths)
        report.update(inputs_after=after, input_errors_after=errors_after,
                      expected_input_paths=[str(path) for path in paths],
                      input_changes=manifest_changes(report["inputs_before"], after))
        report["inputs_unchanged"] = (not report["input_errors_before"] and not errors_after
                                      and report["inputs_before"] == after)
        report["generated_bytes"] = sum(item["bytes"] for item in report["outputs"].values())
        report["complete"] = translation_valid and report["inputs_unchanged"] and not report["errors"]
        if report["complete"]:
            tool_exit_code = 0
            report["status"] = "completed limited translation" if args.entry else "completed map translation"
        elif not report["inputs_unchanged"]:
            report["status"] = "failed: inputs changed or unavailable"
        report["tool_exit_code"] = tool_exit_code
        (output / "report.json").write_text(
            json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({key: report[key] for key in
                      ("complete", "exit_code", "timed_out", "elapsed_seconds", "generated_bytes")}))
    print(json.dumps({"status": report["status"], "requested_entries": len(report.get("selected_entries", [])),
                      "generated_functions": len(report["generated_function_entries"]),
                      "throw_sites": len(report["runtime_throw_sites"]), "todo_sites": len(report["todo_named_sites"])}))
    return tool_exit_code


if __name__ == "__main__":
    sys.exit(main())
