"""Build the selected Windows EE units without modifying the ordinary Ninja build."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
from pathlib import Path
import re
import stat
import subprocess
import sys

HERE = Path(__file__).resolve().parent
RECIPE = HERE / "ee_hot.json"
SCALAR = HERE / "ee_scalar.inc"
ROUTES = HERE / "ee_routes.inc"
TARGET = Path("build/CMakeFiles/ae3_generated.dir")
DEFINES = "-DPS2X_ENABLE_IOP_RPC_TRACE=1 -DPS2X_STRICT_RETURN_DIAGNOSTICS=0"
RELEASE = "/DWIN32 /D_WINDOWS /EHsc /O2 /Ob2 /DNDEBUG -std:c++20 -MD /EHsc /utf-8 /bigobj /fp:strict"


def check(ok, reason):
    if not ok:
        raise ValueError(reason)


def sha(path):
    info = path.lstat()
    check(stat.S_ISREG(info.st_mode) and not getattr(info, "st_file_attributes", 0) &
          stat.FILE_ATTRIBUTE_REPARSE_POINT, "Expected a regular file: " + path.name)
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def read(path):
    return json.loads(path.read_bytes())


def selection(report):
    # The first hash selects the unit that creates the PCH. Never pass a manifest value as a path.
    pins = read(RECIPE)
    check(isinstance(pins, list) and len(pins) == len(set(pins)) == 200 and
          all(re.fullmatch(r"[a-f0-9]{64}", s) for s in pins), "Invalid optimization list")
    wanted = set(pins)
    names = {}
    for source in report["sources_after"]:
        digest = report["inputs_before"][source]
        if digest in wanted:
            name = Path(source).name
            check(digest not in names and re.fullmatch(r"[a-zA-Z0-9_]+\.cpp", name),
                  "Ambiguous optimized source")
            names[digest] = name
    check(names.keys() == wanted and len({name.casefold() for name in names.values()}) == len(wanted),
          "This generated build does not match the optimization list")
    return {names[digest]: digest for digest in pins}


def checked_report(ee):
    report = read(ee / "report.json")
    check(report["complete"] is True and report["compiled"] is True and report["inputs_unchanged"] is True
          and not report["errors"] and not report.get("grouped_ninja") and Path(report["output"]) == ee
          and report["generator"] == "Ninja" and report["pch"] and not report["runtime_logs"]
          and report["inputs_before"] == report["inputs_after"]
          and report["sources_before"] == report["sources_after"], "Expected a completed neutral EE build")
    return report


def graph_flags(ee, generated, keys):
    # Compare against a closed set of options. Never execute arbitrary text extracted from Ninja.
    inc = [ee / "runtime_include", generated, ee / "headers/ps2xRuntime/include",
           ee / "headers/ps2xRuntime/src/lib/Kernel", ee / "headers/ps2xIOP/include"]
    includes = " ".join('-I"' + str(p) + '"' if " " in str(p) else "-I" + str(p) for p in inc)
    base = (ee / TARGET).as_posix()
    switches = ["/Yu" + base + "/cmake_pch.hxx", "/Fp" + base + "/./cmake_pch.cxx.pch",
                "/FI" + base + "/cmake_pch.hxx"]
    required = dict(FLAGS=RELEASE + " " + subprocess.list2cmdline(switches),
                    DEFINES=DEFINES, INCLUDES=includes)
    found = set()
    with (ee / "build/build.ninja").open(encoding="utf-8") as lines:
        for line in lines:
            if ".obj: CXX_COMPILER__ae3_generated_unscanned_Release " not in line:
                continue
            name = Path(line.partition(".obj: ")[0]).name
            if name not in keys:
                continue
            options = dict(next(lines, "").strip().split(" = ", 1) for _ in range(3))
            check(name not in found and options == required, "Incompatible MSVC options for " + name)
            found.add(name)
    check(found == set(keys), "Incomplete EE selection in the Ninja build")
    return "/nologo /TP " + DEFINES + " " + includes + " " + RELEASE.replace("/Ob2", "/GL /Ob3 /arch:AVX2")


def ram_sources(ee, report, keys):
    import ee_ram
    check(Path(ee_ram.__file__).resolve() == HERE / "ee_ram.py", "Unexpected RAM transformer")
    generated = ee.parent / "ee-sources/final/generated"
    check(Path(report["generated"]) == generated and generated.resolve(strict=True) == generated,
          "The generated folder has moved")
    executable = ee.parent / "ee-sources/disc-input/local/game/SCES_536.42"
    check(executable.resolve(strict=True) == executable and sha(executable) == ee_ram.PAL,
          "Unexpected PAL executable")
    sources = {}
    for name, pin in keys.items():
        src = generated / name
        check(sha(src) == pin, "The selected source changed: " + name)
        sources[name] = src.read_bytes()
    return ee_ram.apply(executable.read_bytes(), sources, SCALAR.read_bytes(), ROUTES.read_bytes())


def commands(ee, out, report, keys, ram):
    generated = Path(report["generated"])
    check(generated == ee.parent / "ee-sources/final/generated" and generated.resolve(strict=True) == generated,
          "The generated folder has moved")
    prefix = graph_flags(ee, generated, keys)
    header = (ee / TARGET / "cmake_pch.hxx").as_posix()
    sources = set(report["sources_after"])
    result = {}
    for name, pin in keys.items():
        src = generated / name
        check(str(src) in sources and report["inputs_before"].get(str(src)) == pin and sha(src) == pin,
              "The selected source changed: " + name)
        if name in ram:
            src = out / name
        option = "Yc" if name == next(iter(keys)) else "Yu"
        result[name] = (prefix + f' "/{option}{header}" "/Fp{out / "common.pch"}" "/FI{header}"'
                        + f' /Fo"{out / (name + ".obj")}" /Fd"{out / "compile.pdb"}" /FS'
                        + f' /sourceDependencies "{out / (name + ".json")}" -c "{src}"\n')
    return result


def toolset(compiler):
    # /GL stores intermediate code. A driver version alone does not identify its producer.
    return {name: sha(compiler.with_name(name)) for name in ("cl.exe", "c1xx.dll", "c2.dll", "link.exe")}


def inputs(ee, report, compiler, linker):
    check(compiler == Path(report["compiler_sdk_paths"]["compiler"])
          and sha(compiler) == report["toolchain_inputs_before"][str(compiler)]
          and linker == compiler.with_name("link.exe"), "Use the same x64 MSVC toolset for all stages")
    # VsDevCmd and CMake can differ in the case of the same toolset directory.
    files = [ee / "report.json", ee / "build/build.ninja", ee / TARGET / "cmake_pch.hxx",
             Path(__file__), RECIPE, HERE / "ee_ram.py", SCALAR, ROUTES,
             ee.parent / "ee-sources/disc-input/local/game/SCES_536.42"]
    for k, pin in {**report["inputs_before"], **report["control_inputs"]}.items():
        if Path(k).suffix.lower() in (".h", ".hpp", ".hh", ".hxx", ".inc", ".inl"):
            check(sha(Path(k)) == pin, "Changed header: " + Path(k).name)
    return {str(p): sha(p) for p in files} | {"toolset": toolset(compiler)}


def unit(out, name, request, src, creator):
    rsp = out / (name + ".rsp")
    check(rsp.read_text(encoding="utf-16") == request, "Changed compile command for " + name)
    dep = out / (name + ".json")
    data = read(dep)["Data"]
    if name == creator:
        check("PCH" not in data, "The creator must not consume a previous PCH")
    else:
        check(Path(data.get("PCH", "")) == out / "common.pch", "Unexpected PCH for " + name)
    check(Path(data["Source"]) == src and not any(data.get(k) for k in
          ("ProvidedModule", "ImportedModules", "ImportedHeaderUnits")), "Unexpected dependency for " + name)
    return dict(sha=sha(out / (name + ".obj")), rsp=sha(rsp), dep=sha(dep), includes=len(set(data["Includes"])))


def substitutions(early, regular, out, objects):
    # Keep every position, including the menu prefix and neutral PCH object.
    paths = early + regular
    hot = {name + ".obj": out / (name + ".obj") for name in objects}
    replacements = [hot.get(p.name, p) for p in paths]
    check(len(paths) == len(set(replacements)) and len({p.name.lower() for p in paths}) == len(paths)
          and {p for p in replacements if p.parent == out} == set(hot.values())
          and sum(a != b for a, b in zip(paths, replacements)) == len(hot),
          "Each optimized object must replace exactly one original")
    return replacements[:len(early)], replacements[len(early):]


def checked_objects(ee, out, report, requests, ram):
    objects = {}
    paths = report["compiler_sdk_paths"]
    system = [Path(paths["vc_tools_install_dir"]) / "include",
              Path(paths["vc_tools_install_dir"]).parents[2] / "Auxiliary/VS/include",
              Path(paths["windows_sdk_dir"]) / "Include" / report["winsdk"]]
    local = {Path(p) for p in (*report["inputs_before"], *report["control_inputs"])}
    local.add(ee / TARGET / "cmake_pch.hxx")
    creator = next(iter(requests))
    for name in requests:
        if name in ram:
            source = out / name
            check(sha(source) == hashlib.sha256(ram[name]).hexdigest(), "Changed optimized source: " + name)
        else:
            source = Path(report["generated"]) / name
        objects[name] = unit(out, name, requests[name], source, creator)
        deps = {Path(p) for p in read(out / (name + ".json"))["Data"]["Includes"]}
        check(deps and all(p in local or any(p.is_relative_to(folder) for folder in system) for p in deps),
              "Untracked include in " + name)
        if name == creator:
            check(ee / TARGET / "cmake_pch.hxx" in deps, "The compiler skipped the required header")
    return objects


def compile_units(compiler, env, out, requests, jobs, ram):
    check(1 <= jobs <= 4, "Expected between one and four MSVC workers")
    out.mkdir(parents=False, exist_ok=False)
    for name, content in ram.items():
        with (out / name).open("xb") as f:
            f.write(content)

    def invoke(name):
        response = out / (name + ".rsp")
        with response.open("x", encoding="utf-16") as f:
            f.write(requests[name])
        log = out / (name + ".log")
        with log.open("xb") as stream:
            p = subprocess.run([compiler, "@" + str(response)], cwd=out, env=env, stdout=stream,
                               stderr=subprocess.STDOUT, creationflags=subprocess.BELOW_NORMAL_PRIORITY_CLASS)
        diagnostics = log.read_text(encoding="utf-8", errors="replace")
        if p.returncode or re.search(r"\b(?:C(?:1\d{3}|28\d\d|46\d\d|47\d\d)|D[89]\d{3})\b", diagnostics):
            raise ValueError(f"MSVC failed on {name}. See {log.name}. {diagnostics[-450:]}")

    creator = next(iter(requests))
    invoke(creator)
    pch = out / "common.pch"
    check(pch.stat().st_size > 0, "MSVC did not produce the private header")
    original = sha(pch)
    others = sorted(requests.keys() - {creator})
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        for i in range(0, len(others), 25):
            list(pool.map(invoke, others[i:i + 25]))
            print(f"Optimized {1 + min(i + 25, len(others))}/{len(requests)}", flush=True)
    check(sha(pch) == original, "The precompiled header changed while compiling")
    return original


def build(ee, report, out, env, jobs):
    compiler = Path(report["compiler_sdk_paths"]["compiler"])
    linker = compiler.with_name("link.exe")
    options = {k.upper(): v for k, v in env.items()}
    check(not any(options.get(k) for k in ("CL", "_CL_", "LINK", "_LINK_", "VCPROFILE_PATH"))
          and options.get("VSCMD_ARG_TGT_ARCH") == "x64", "Use a clean x64 build environment")
    check(out.resolve() == out and not out.is_relative_to(ee), "A separate output directory is required")
    before = inputs(ee, report, compiler, linker)
    keys = selection(report)
    ram = ram_sources(ee, report, keys)
    requests = commands(ee, out, report, keys, ram)
    pch = compile_units(compiler, env, out, requests, min(4, jobs), ram)
    objects = checked_objects(ee, out, report, requests, ram)
    check(before == inputs(ee, report, compiler, linker) and requests == commands(ee, out, report, keys, ram),
          "Inputs changed during optimization")
    receipt = dict(complete=True, creator=next(iter(keys)), inputs=before, objects=objects, pch=pch,
                   neutral_compiled=report["compiled"], output=str(out))
    with (out / "receipt.json").open("x", encoding="utf-8") as f:
        json.dump(receipt, f, indent=2)
    return receipt


def verified(ee, out, report, linker):
    keys = selection(report)
    receipt = read(out / "receipt.json")
    compiler = Path(report["compiler_sdk_paths"]["compiler"])
    check(receipt["complete"] is True and receipt["output"] == str(out)
          and receipt["neutral_compiled"] is report["compiled"]
          and receipt["creator"] == next(iter(keys)) and receipt["pch"] == sha(out / "common.pch")
          and receipt["inputs"] == inputs(ee, report, compiler, linker), "Incompatible optimized build")
    ram = ram_sources(ee, report, keys)
    requests = commands(ee, out, report, keys, ram)
    check(receipt["objects"] == checked_objects(ee, out, report, requests, ram), "Optimized outputs changed")
    return receipt["objects"]


def main(args):
    # Resolve both packages explicitly, including on an isolated embedded interpreter.
    sys.path[:0] = [str(HERE), str(HERE.parent / "recomp_feasibility_codex")]
    from resume_generated import compiler_environment
    from memory_jobs import available_memory, memory_jobs

    ee = args.ee_build.resolve(strict=True)
    report = checked_report(ee)
    check(args.out.resolve() == ee.parent / "ee-hot", "Choose the current build's separate ee-hot folder")
    jobs, _ = memory_jobs(args.jobs, available_memory())
    print(f"Optimizing game code with {jobs} compiler process(es).", flush=True)
    build(ee, report, args.out.resolve(), compiler_environment(ee, report), jobs)


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--ee-build", type=Path, required=True)
    cli.add_argument("--out", type=Path, required=True)
    cli.add_argument("--jobs", type=int, required=True)
    try:
        main(cli.parse_args())
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as error:
        cli.exit(2, f"{error}\n")
