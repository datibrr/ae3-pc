"""Verify and continue an interrupted Ninja build of the generated EE objects."""

import argparse
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
from tempfile import mkdtemp
import time

from compile_generated import (
    NINJA, environment_script_text, log_tail, msvc_environment_command,
    parse_msvc_environment, sha, verification_snapshot, without_foreign_flags,
)


RESUME_REBUILD_REQUIRED = 78


class ResumeInputsChanged(ValueError):
    """The recorded objects have different source or compiler inputs."""


def verify_include_tree(root, pins):
    # Even an extensionless file such as "array" can hide a standard header.
    pending = [root]
    while pending:
        path = pending.pop()
        info = path.lstat()
        if getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
            raise ResumeInputsChanged("Linked include path. Start a new build.")
        if stat.S_ISDIR(info.st_mode):
            pending.extend(path.iterdir())
        elif not stat.S_ISREG(info.st_mode) or str(path) not in pins:
            raise ResumeInputsChanged("Unexpected compiler input. Start a new build.")


def verify_inputs(out, report, jobs=None):
    harness = Path(__file__).with_name("compile_generated.py").resolve()
    overlay = Path(report["runtime_macros"]) if report["runtime_macros"] else None
    sources, inputs = verification_snapshot(
        Path(report["generated"]), Path(report["upstream"]), harness, harness.with_suffix(".cmake"), overlay,
        jobs=report.get("parallel", 1) if jobs is None else jobs)
    if sources != report["sources_before"] or inputs != report["inputs_before"]:
        raise ResumeInputsChanged("The generated sources or compiler headers changed. Start a new build.")
    verify_include_tree(Path(report["generated"]), inputs)
    for folder in (out / "runtime_include", out / "headers"):
        if folder.exists():
            verify_include_tree(folder, report["control_inputs"])
    if str(NINJA) not in report["toolchain_inputs_before"]:
        raise ResumeInputsChanged("Missing Ninja fingerprint. Start a new build.")
    for key in ("control_inputs", "toolchain_inputs_before"):
        pins = report[key]
        if not pins or any(sha(Path(path)) != digest for path, digest in pins.items()):
            raise ValueError(f"The build's {key.replace('_', ' ')} changed. Start a new build.")

    cache = dict(line.split("=", 1) for line in (out / "build/CMakeCache.txt").read_text(
        encoding="utf-8").splitlines() if "=" in line and not line.startswith(("#", "//")))
    expected = {
        "CMAKE_HOME_DIRECTORY:INTERNAL": out,
        "CMAKE_MAKE_PROGRAM:FILEPATH": NINJA,
        "CMAKE_CXX_COMPILER:STRING": Path(report["compiler_sdk_paths"]["compiler"]),
    }
    if (cache.get("CMAKE_GENERATOR:INTERNAL") != "Ninja"
            or any(Path(cache[key]).resolve() != path.resolve() for key, path in expected.items())):
        raise ValueError("The CMake cache does not belong to the recorded x64 Ninja build.")


def compiler_environment(out, report):
    # Use the same fixed setup as compile_generated.py. The command's environment
    # output is parsed in memory and never included in the continuation log.
    script = out / "msvc_environment.cmd"
    text = environment_script_text(report.get("vcvars_ver"), report.get("winsdk"))
    expected = text.replace("\n", "\r\n").encode("ascii")
    if script.read_bytes() != expected:
        raise ValueError("The prepared x64 environment command differs.")
    setup = without_foreign_flags(os.environ)
    setup.pop("VSCMD_DEBUG", None)
    setup["VSCMD_SKIP_SENDTELEMETRY"] = "1"
    run = subprocess.run(msvc_environment_command(), cwd=out, env=setup, capture_output=True, check=False)
    if run.returncode:
        raise ValueError(f"MSVC environment exited with status {run.returncode}.")
    env = without_foreign_flags(parse_msvc_environment(run.stdout))
    compiler = shutil.which("cl.exe", path=env.get("PATH", ""))
    paths = report["compiler_sdk_paths"]
    if (env.get("VSCMD_ARG_TGT_ARCH") != "x64" or not compiler
            or Path(compiler).resolve() != Path(paths["compiler"]).resolve()
            or env.get("VCTOOLSINSTALLDIR") != paths["vc_tools_install_dir"]
            or env.get("WINDOWSSDKDIR") != paths["windows_sdk_dir"]
            or env.get("WINDOWSSDKVERSION") != paths["windows_sdk_version"]):
        raise ValueError("The active MSVC toolset or Windows SDK differs from the original build.")
    return env


def resume(out, run, jobs=None):
    report_path = out / "report.json"
    original = report_path.read_bytes()
    report = json.loads(original)
    if (Path(report["output"]).resolve() != out or report["generator"] != "Ninja"
            or not report["prepared"] or report["prepare_only"]
            or not report["runs"] or report["runs"][0]["exit_code"] != 0):
        raise ValueError("Choose an existing Ninja object build with completed configuration.")
    cmake = Path(report["commands"][0][0]).resolve(strict=True)
    if report.get("grouped_ninja"):
        from compile_ninja_groups import command
        build = command(out)
    else:
        build = [str(cmake), "--build", str(out / "build"), "--target", "ae3_generated",
                 "--parallel", str(report["parallel"]), "--", "-k", "1"]
    if (type(report["parallel"]) is not int or report["parallel"] not in range(1, 33)
            or report["commands"][1] != build
            or str(cmake) not in report["toolchain_inputs_before"]):
        raise ValueError("The object build command differs from its original configuration.")
    if any(error["stage"] != "compile" for error in report.get("errors", ())):
        raise ValueError("The original build has an unresolved preparation or verification error.")
    if jobs is not None:
        if type(jobs) is not int or jobs not in range(1, 33) or report.get("grouped_ninja"):
            raise ValueError("A job override requires a regular Ninja build and 1 to 32 jobs.")
        # Change only this invocation, after validating the original sealed command.
        build[build.index("--parallel") + 1] = str(jobs)
    try:
        verify_inputs(out, report, jobs)
    except ResumeInputsChanged as error:
        if not run:
            raise
        print(error, flush=True)
        return RESUME_REBUILD_REQUIRED
    env = compiler_environment(out, report)
    if not run:
        print(f"Ninja inputs and x64 toolchain verified: {out}")
        return 0

    attempt = Path(mkdtemp(prefix="resume-", dir=out))
    log = attempt / "compile.log"
    print(f"Continuing the object build. Log: {log}", flush=True)
    start = time.monotonic()
    result = dict(complete=False, input_report=str(report_path), command=build, game_executions=0,
                  linked=False, exit_code=None)
    try:
        with log.open("x", encoding="utf-8") as stream:
            result["exit_code"] = subprocess.call(build, cwd=out, env=env, stdout=stream, stderr=subprocess.STDOUT)
        if result["exit_code"]:
            print(log_tail(log))
            # Keep the rebuild signal exclusive to the pre-build validation.
            return 1 if result["exit_code"] == RESUME_REBUILD_REQUIRED else result["exit_code"]
        verify_inputs(out, report, jobs)
        if not report["complete"] or not report["compiled"]:
            if report_path.read_bytes() != original:
                raise ValueError("The original report changed during this attempt.")
            (attempt / "original_report.json").write_bytes(original)
            report["runs"] = [report["runs"][0], dict(command=build, cwd=str(out), log=str(log),
                                                     exit_code=0, seconds=time.monotonic() - start)]
            report.update(complete=True, compiled=True, inputs_unchanged=True, exit_code=0, errors=[],
                          sources_after=report["sources_before"], inputs_after=report["inputs_before"],
                          toolchain_inputs_after=report["toolchain_inputs_before"],
                          input_changes=dict(added=[], removed=[], changed=[]),
                          control_changes=dict(added=[], removed=[], changed=[]),
                          toolchain_changes=dict(added=[], removed=[], changed=[]))
            for key in ("error", "interrupted"):
                report.pop(key, None)
            ready = attempt / "completed_report.json"
            ready.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
            ready.replace(report_path)
        result["complete"] = True
        print(f"Object build complete: {report_path}", flush=True)
        return 0
    finally:
        result["seconds"] = round(time.monotonic() - start, 3)
        (attempt / "report.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True, help="Existing compile_generated.py output directory")
    parser.add_argument("--run", action="store_true", help="Continue the validated build. By default verify only.")
    parser.add_argument("--jobs", type=int, choices=range(1, 33), metavar="1-32",
                        help="Override the job count for this regular Ninja invocation only.")
    args = parser.parse_args()
    try:
        return resume(args.out.resolve(), args.run, args.jobs)
    except (OSError, KeyError, ValueError, IndexError) as error:
        parser.exit(2, f"{error}\n")


if __name__ == "__main__":
    raise SystemExit(main())
