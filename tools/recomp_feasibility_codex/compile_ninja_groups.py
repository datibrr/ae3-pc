"""Batch a configured MSVC Ninja object build without combining translation units."""
from __future__ import annotations

import ctypes
from ctypes import wintypes
from hashlib import file_digest
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory, mkdtemp


SCRIPT = Path(__file__).resolve()
TARGET = "build ae3_generated: phony "
RULE = "CXX_COMPILER__ae3_generated_unscanned_Release"
STATE = "grouped-state.json"
COMPLETE = "grouped-complete.json"
PCH_OBJECT = "cmake_pch.cxx.obj"
SEPARATE = {"register_functions.cpp", "FUN_005397b4_0x5397b4.cpp", "FUN_0053a74c_0x53a74c.cpp"}


def command(out):
    return [sys.executable, "-B", str(SCRIPT), str(out)]


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def write_json(path, data):
    staged = path.with_suffix(".new")
    staged.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    staged.replace(path)


def output_order(build):
    with (build / "build.ninja").open(encoding="utf-8") as file:
        outputs, = [line.removeprefix(TARGET).split() for line in file if line.startswith(TARGET)]
    paths = [Path(name) for name in outputs]
    if len(set(paths)) != len(paths) or any(
        "$" in name or path.is_absolute() or ".." in path.parts or path.suffix != ".obj"
        for name, path in zip(outputs, paths, strict=True)
    ):
        raise ValueError("Invalid object output in the configured Ninja target")
    return paths


def windows_args(command_line):
    shell = ctypes.windll.shell32.CommandLineToArgvW
    shell.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(ctypes.c_int)]
    shell.restype = ctypes.POINTER(wintypes.LPWSTR)
    free = ctypes.windll.kernel32.LocalFree
    free.argtypes = [wintypes.HLOCAL]
    free.restype = wintypes.HLOCAL
    count = ctypes.c_int()
    parsed = shell(command_line, ctypes.byref(count))
    if not parsed:
        raise ctypes.WinError()
    try:
        return tuple(parsed[:count.value])
    finally:
        free(ctypes.cast(parsed, wintypes.HLOCAL))


def ninja_path(path):
    text = Path(path).as_posix()
    if any(char in text for char in "\t\r\n|"):
        raise ValueError("A Ninja path contains an unsupported character")
    return text.replace("$", "$$").replace(" ", "$ ").replace(":", "$:")


def compiler_groups(rows, report, expected):
    compiler = Path(report["compiler_sdk_paths"]["compiler"]).resolve(strict=True)
    generated = Path(report["generated"])
    pch_rows = []
    sources = []
    checked_compiler_args = set()
    for row in rows:
        source, output = Path(row["file"]), Path(row["output"])
        if source.name == "cmake_pch.cxx":
            pch_rows.append(output)
            continue
        args = windows_args(row["command"])
        program = args[0]
        if program not in checked_compiler_args:
            if Path(program).resolve(strict=True) != compiler:
                raise ValueError("The configured compiler command does not match the grouped build")
            checked_compiler_args.add(program)
        if (not source.is_relative_to(generated) or Path(args[-1]) != source
                or [Path(arg[3:]) for arg in args if arg.lower().startswith("/fo")] != [output]
                or not any(arg.startswith("/Yu") for arg in args)
                or output.name != source.name + ".obj"):
            raise ValueError("The configured compiler command does not match the grouped build")
        flags = tuple(arg for arg in args[:-1] if not arg.lower().startswith(("/fo", "/showincludes")))
        sources.append((source, output, flags))
    if (len(pch_rows) != 1 or [*pch_rows, *(row[1] for row in sources)] != expected
            or {row[0] for row in sources} != set(map(Path, report["sources_before"]))
            or len({row[0].name.casefold() for row in sources}) != len(sources)):
        raise ValueError("The compiler commands and original Ninja target disagree")

    pending = []
    used = 0
    for row in sources:
        source, _, flags = row
        size = source.stat().st_size
        separate = source.name in SEPARATE or size > 512 * 1024
        if pending and (separate or pending[0][2] != flags or len(pending) == 8 or used + size > 512 * 1024):
            yield pending
            pending, used = [], 0
        if separate:
            yield [row]
        else:
            pending.append(row)
            used += size
    if pending:
        yield pending


def write_plan(folder, groups, expected, pch):
    plan = folder / "groups.jsonl"
    graph = folder / "build.ninja"
    worker = subprocess.list2cmdline([sys.executable, "-B", str(SCRIPT), "--group", str(plan)]).replace("$", "$$")
    rules = ["builddir = .ae3-grouped", "rule msvc_group", f"  command = {worker} $offset",
             "  description = Compile group $group"]
    with plan.open("xb") as stream:
        for index, group in enumerate(groups, 1):
            sources = [str(row[0]) for row in group]
            outputs = [str(row[1]) for row in group]
            marker = f".ae3-grouped/group-{index:04d}.ok"
            offset = stream.tell()
            record = dict(command=group[0][2], sources=sources, outputs=outputs, marker=marker)
            stream.write((json.dumps(record, separators=(",", ":")) + "\n").encode())
            rules.append(f"build {' '.join(map(ninja_path, [marker, *outputs]))}: msvc_group "
                         + " ".join(map(ninja_path, sources)) + " | "
                         + " ".join(map(ninja_path, [pch, plan, SCRIPT])))
            rules.extend((f"  offset = {offset}", f"  group = {index}/{len(groups)}"))
    rules.extend((TARGET + " ".join(map(ninja_path, expected)), "default ae3_generated"))
    graph.write_bytes(("\n".join(rules) + "\n").encode())
    return graph, plan


def prepare(out, report, ninja, env, includes):
    build = out / "build"
    expected = output_order(build)
    pch_object, = (path for path in expected if path.name == PCH_OBJECT)
    recipes = subprocess.run([str(ninja), "-t", "compdb", RULE], cwd=build, capture_output=True,
                             encoding="utf-8", check=True)
    groups = list(compiler_groups(json.loads(recipes.stdout), report, expected))
    shared = {Path(arg[3:]).resolve() for batch in groups for arg in batch[0][2] if arg.startswith("/Fp")}
    if len(shared) != 1 or not next(iter(shared)).is_relative_to(build):
        raise ValueError("The grouped build requires one configured precompiled header")
    pch, = shared
    pch_build = subprocess.run([str(ninja), "-j", "1", str(pch_object)], cwd=build,
                               env=env, capture_output=True, encoding="utf-8", errors="replace")
    if pch_build.returncode:
        raise ValueError((pch_build.stdout + pch_build.stderr).strip())
    folder = Path(mkdtemp(prefix="grouped-plan-", dir=out))
    graph, plan = write_plan(folder, groups, expected, pch)
    pins = [SCRIPT, ninja, graph, plan, build / pch_object, pch,
            build / "build.ninja", build / "CMakeCache.txt", build / "CMakeFiles/rules.ninja"]
    state = dict(schema=1, graph=str(graph), includes=includes, pins={str(path): digest(path) for path in pins})
    write_json(out / STATE, state)
    return state


def validate_state(out, state):
    graph = Path(state["graph"])
    if state["schema"] != 1 or not graph.resolve(strict=True).is_relative_to(out):
        raise ValueError("The grouped plan belongs to another output directory")
    for path, expected in state["pins"].items():
        if digest(Path(path)) != expected:
            raise ValueError(f"Grouped build input changed: {Path(path).name}")
    return graph


def finish(out):
    build = out / "build"
    files = {path.as_posix(): digest(build / path) for path in output_order(build)}
    return {"state": digest(out / STATE), "objects": files}


def verify_completed(out):
    state = json.loads((out / STATE).read_bytes())
    validate_state(out, state)
    if json.loads((out / COMPLETE).read_bytes()) != finish(out):
        raise ValueError("The grouped object set changed after compilation")


def build_group(plan, offset):
    build = Path.cwd().resolve()
    if not plan.resolve(strict=True).is_relative_to(build.parent):
        raise ValueError("The group plan belongs to another build")
    with plan.open("rb") as stream:
        stream.seek(offset)
        group = json.loads(stream.readline())
    marker = build / group["marker"]
    outputs = [build / name for name in group["outputs"]]
    if any(not path.resolve().is_relative_to(build) for path in [marker, *outputs]):
        raise ValueError("An output escapes the build directory")
    marker.unlink(missing_ok=True)
    with TemporaryDirectory(prefix="msvc-", dir=marker.parent) as temp:
        directory = Path(temp)
        compiler, *flags = group["command"]
        response = directory / "compile.rsp"
        args = [*flags, f"/Fo{directory}{os.sep}", *group["sources"]]
        response.write_text(subprocess.list2cmdline(args) + "\n", encoding="utf-16")
        compiled = subprocess.run([compiler, f"@{response}"], check=False)
        if compiled.returncode:
            return compiled.returncode
        objects = [directory / Path(source).with_suffix(".obj").name for source in group["sources"]]
        if not all(path.is_file() for path in objects):
            raise ValueError("MSVC omitted an object from the completed group")
        for obj, target in zip(objects, outputs, strict=True):
            target.parent.mkdir(parents=True, exist_ok=True)
            obj.replace(target)
        marker.touch()
    return 0


def build(out):
    from compile_generated import NINJA
    from resume_generated import verify_inputs

    report = json.loads((out / "report.json").read_bytes())
    if (Path(report["output"]).resolve() != out or report["generator"] != "Ninja"
            or not report["pch"] or not report.get("grouped_ninja") or report["commands"][1] != command(out)
            or not report["runs"] or report["runs"][0]["exit_code"] != 0
            or type(report["parallel"]) is not int or report["parallel"] not in range(1, 33)):
        raise ValueError("The report does not select a configured grouped Ninja build")
    verify_inputs(out, report)
    env = {key: value for key, value in os.environ.items() if key.upper() not in ("CL", "_CL_", "NINJA_STATUS")}
    current = {name.upper(): value for name, value in env.items()}
    compiler = shutil.which("cl.exe", path=current.get("PATH", ""))
    sdk = report["compiler_sdk_paths"]
    if (not compiler or Path(compiler).resolve() != Path(sdk["compiler"]).resolve()
            or current.get("VSCMD_ARG_TGT_ARCH") != "x64"
            or current.get("VCTOOLSINSTALLDIR") != sdk["vc_tools_install_dir"]
            or current.get("WINDOWSSDKDIR") != sdk["windows_sdk_dir"]
            or current.get("WINDOWSSDKVERSION") != sdk["windows_sdk_version"]):
        raise ValueError("The active MSVC toolset or Windows SDK differs from the original build")
    env["NINJA_STATUS"] = "[%f/%t] "
    if (out / STATE).is_file():
        state = json.loads((out / STATE).read_bytes())
    else:
        state = prepare(out, report, NINJA, env, current["INCLUDE"])
    if current.get("INCLUDE") != state["includes"]:
        raise ValueError("The active compiler include paths differ from the original grouped build")
    graph = validate_state(out, state)
    (out / COMPLETE).unlink(missing_ok=True)
    status = subprocess.run([str(NINJA), "-f", str(graph), "-j", str(report["parallel"]), "-k", "1", "ae3_generated"],
                            cwd=out / "build", env=env, check=False)
    if status.returncode == 0:
        validate_state(out, state)
        verify_inputs(out, report)
        write_json(out / COMPLETE, finish(out))
    return status.returncode


if __name__ == "__main__":
    try:
        if sys.argv[1] == "--group":
            raise SystemExit(build_group(Path(sys.argv[2]), int(sys.argv[3])))
        raise SystemExit(build(Path(sys.argv[1]).resolve()))
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as error:
        print(f"Grouped Ninja build: {error}", file=sys.stderr)
        raise SystemExit(2)
