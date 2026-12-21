"""Build the Windows host runtime archive from the portable local sources."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import sys


HERE = Path(__file__).resolve().parent
SIO2_HEADER = "ps2xIOP/src/emulator/core/iop_sio2.h"
SIO2_LAYERS = "ae3_objects/ps2_runtime"
PROJECTION = "PROJECTION:ps2_sio2_host.h"
MICROVU_HEADERS = "BASE:ae3_objects/ps2_vu1_core/d07/include/"
MICROVU_BINDINGS = {
    "primary": ("ae3_microvu.dll", "ae3_microvu_config.h", b"AE3_MICROVU_DLL_"),
    "secondary": ("ae3_microvu_exact_c20_madd.dll", "ps2_vu1_microvu_shadow.inc", b"AE3_MUL_SECONDARY_DLL_"),
}


# lib.exe /list schreibt Pfade in der OEM-Codepage der Konsole (Umlaute im Paketordner).
LIB_LIST_ENCODING = "oem" if os.name == "nt" else "utf-8"


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")


def write_response(path, args):
    path.write_text(subprocess.list2cmdline(args) + "\n", encoding="utf-16")


def relative(name):
    path = PurePosixPath(name)
    if path.is_absolute() or ".." in path.parts or ":" in name or "\\" in name:
        raise ValueError(f"Invalid local path in the build manifest: {name}")
    return path


def resolve(roots, name):
    key, _, part = name.partition(":")
    root = roots[key]
    path = (root / relative(part)).resolve()
    if not path.is_relative_to(root):
        raise ValueError(f"Input escapes its declared root: {name}")
    return path


def check_inputs(paths, manifest):
    for path, (name, expected) in zip(paths, manifest["files"], strict=True):
        if expected is None and name == PROJECTION:
            continue
        if sha(path) != expected:
            raise ValueError(f"Source or header does not match the manifest: {name}")


def bind_late_bosses_header(manifest):
    header = "ps2_recompiled_functions.h"
    key = f"EE:{header}"
    recipe = HERE.parents[1] / "pal_first_delta/late_bosses.json"
    bosses = json.loads(recipe.read_bytes())
    matches = [(index, digest) for index, (name, digest) in enumerate(manifest["files"]) if name == key]
    if len(matches) != 1 or matches[0][1] != bosses["preimages"][header]:
        raise ValueError("The host archive must start from the checked Studio F header pin")
    manifest["files"][matches[0][0]] = (key, bosses["postimages"][header])


def bind_ffmpeg_headers(roots, manifest, installed):
    roots["FFMPEG"] = installed.resolve(strict=True)
    pins = json.loads((HERE / "ffmpeg81_header_pins.json").read_bytes())["files"]
    prefix = "DEPS:ffmpeg/include/"
    prior = {name.removeprefix(prefix) for name, _ in manifest["files"] if name.startswith(prefix)}
    if prior != pins.keys():
        raise ValueError("The FFmpeg 8.1 pins must cover the existing MPEG header inputs")
    manifest["files"] = [
        (f"FFMPEG:include/{name.removeprefix(prefix)}", pins[name.removeprefix(prefix)])
        if name.startswith(prefix) else (name, digest)
        for name, digest in manifest["files"]
    ]
    manifest["recipes"] = [
        [arg.replace("{DEPS:ffmpeg/include}", "{FFMPEG:include}") for arg in recipe]
        for recipe in manifest["recipes"]
    ]


def bind_microvu(roots, kind, dll):
    dll_name, header_name, macro = MICROVU_BINDINGS[kind]
    size = dll.stat().st_size
    if dll.name != dll_name or size == 0:
        raise ValueError(f"Expected a built {dll_name}")
    receipt = {"path": str(dll), "bytes": size, "sha256": sha(dll)}
    source = resolve(roots, MICROVU_HEADERS + header_name)
    data = source.read_bytes()
    replacements = (
        (b"BYTES", rb"[0-9]+u", f'{receipt["bytes"]}u'),
        (b"SHA256", rb'"[a-f0-9]{64}"', f'"{receipt["sha256"]}"'),
    )
    for name, old_value, value in replacements:
        prefix = b"#define " + macro + name + b" "
        pattern = rb"^" + prefix + old_value
        data, matches = re.subn(pattern, prefix + value.encode("ascii"), data, flags=re.MULTILINE)
        if matches != 1:
            raise ValueError("The pinned microVU header does not have the expected binary identity")
    header = roots["PROJECTION"] / source.name
    header.write_bytes(data)
    return source, header, receipt


OPTIMIZED_UNITS = {
    "ps2_memory.obj", "ps2_runtime.obj", "ps2_vu1_core.obj",
    "ps2_vu1_upper.cpp.obj", "ps2_vu1_lower.cpp.obj", "EeScheduler.obj",
    "ps2_vu0_fmac.cpp.obj", "research_vu_boundaries.cpp.obj",
}


def optimized_manifest(manifest):
    # A recipe can also be used by unselected units. Only redirect the selected members.
    # Unrelated EE/IOP modules intentionally share four basenames.
    names = [m["member"] for m in manifest["members"]]
    if len(names) != 59 or any(names.count(name) != 1 for name in OPTIMIZED_UNITS):
        raise ValueError("Unexpected host archive layout")
    replacements = {}
    for member in manifest["members"]:
        if member["member"] not in OPTIMIZED_UNITS:
            continue
        index = member["recipe"]
        if index not in replacements:
            flags = manifest["recipes"][index].copy()
            if (any(flags.count(k) != 1 for k in ("/O2", "/Ob2", "/fp:strict")) or
                    any(k.startswith(("/GL", "/arch:", "/fp:fast", "/fp:contract")) for k in flags)):
                raise ValueError("Unexpected floating-point or optimization mode")
            pos = flags.index("/Ob2")
            flags[pos:pos + 1] = ["/GL", "/Ob3", "/arch:AVX2"]
            replacements[index] = len(manifest["recipes"])
            manifest["recipes"].append(flags)
        member["recipe"] = replacements[index]
    manifest["optimized_host"] = sorted(OPTIMIZED_UNITS)


def prepare(roots, out, manifest, engines):
    files = [resolve(roots, name) for name, _ in manifest["files"]]
    check_inputs(files, manifest)
    out.mkdir(parents=True, exist_ok=False)
    # This overlay and the base use identical SIO2 declarations. MSVC applies
    # #pragma once by physical file, so both includes must select the same path.
    base = roots["BASE"]
    current_sio2 = base / SIO2_LAYERS / "d06" / SIO2_HEADER
    if current_sio2.read_bytes() != (base / SIO2_HEADER).read_bytes():
        raise ValueError("The two SIO2 header reads disagree")
    source = (base / SIO2_LAYERS / "d08/ps2_sio2_host.h").read_bytes()
    original = f'#include "../../../{SIO2_HEADER}"'.encode("ascii")
    if source.count(original) != 1:
        raise ValueError("The pinned SIO2 host header has an unexpected include")
    alias = resolve(roots, PROJECTION)
    alias.parent.mkdir()
    include = (Path(os.path.relpath(current_sio2, alias.parent)).as_posix()
               if current_sio2.drive.casefold() == alias.drive.casefold() else current_sio2.as_posix())
    alias.write_bytes(source.replace(original, f'#include "{include}"'.encode("utf-8")))
    projections = {alias: sha(alias)}
    engine_receipts = {}
    replacements = {}
    for kind, dll in engines.items():
        source, header, engine_receipts[kind] = bind_microvu(roots, kind, dll)
        projections[header] = sha(header)
        replacements[source] = header
    if "primary" in engines:
        # The API includes the config by relative name before compiler include paths.
        source = resolve(roots, MICROVU_HEADERS + "ae3_microvu_api.h")
        header = roots["PROJECTION"] / source.name
        shutil.copyfile(source, header)
        projections[header] = sha(header)
        replacements[source] = header
    users = 0

    units = []
    for i, member in enumerate(manifest["members"]):
        name = relative(member["member"])
        if len(name.parts) != 1 or name.suffix != ".obj":
            raise ValueError(f"Invalid archive member name: {name}")
        source = files[member["source"]]
        flags = []
        for arg in manifest["recipes"][member["recipe"]]:
            if arg.startswith(("/I{", "-I{")) and arg.endswith("}"):
                arg = arg[:2] + str(resolve(roots, arg[3:-1]))
            flags.append(arg)
        headers = {files[j] for j in member["headers"]}
        bound = headers & replacements.keys()
        if bound:
            if bound != replacements.keys():
                raise ValueError("The microVU DLL bindings must belong to the same compilation unit")
            flags.insert(0, f"/I{roots['PROJECTION']}")
            headers = (headers - bound) | {replacements[source] for source in bound}
            users += 1
        folder = out / "obj" / f"{i:02}"
        folder.mkdir(parents=True)
        response = folder / "compile.rsp"
        target = folder / name
        includes = folder / "includes.json"
        write_response(response, [*flags, f"/Fo{target}", f"/Fd{folder / 'compile.pdb'}",
                                  "/sourceDependencies", str(includes), str(source)])
        units.append(dict(prior_member=member["member"], source=source, response=response, target=target,
                          includes=includes, headers=headers))
    if engines and users != 1:
        raise ValueError("Expected one compilation unit for the microVU engines")
    if len(units) != 59:
        raise ValueError("The host runtime must contain 59 archive members")
    archive = out / "ae3_research_runtime.lib"
    write_response(out / "archive.rsp", ["/nologo", "/machine:x64", f"/out:{archive}",
                                        *(str(unit["target"]) for unit in units),
                                        *(["/LTCG"] if manifest.get("optimized_host") else [])])
    write_json(out / "plan.json", {"ordered_units": [{"prior_member": unit["prior_member"]} for unit in units]})
    return files, units, projections, engine_receipts


# Toolset-Linie MSVC 14.44: cl meldet 19.44, lib 14.44. Neuere Patchstände (winget installiert den
# aktuellen) erzeugen anderen Objektcode, aber dieselbe Sprache und ABI; der exakte Hash aus dem Manifest
# gilt nur noch als bekannter Stand, nicht als Bedingung.
MSVC_VERSION_LINE = {"cl": (19, 44), "lib": (14, 44)}


def tool_version(executable):
    """Liest die Versionsnummer aus dem Kopf, den cl bzw. lib ohne Argumente ausgeben (OEM-Codepage)."""
    # CL/_CL_/LINK können /nologo enthalten und den Kopf mit der Versionszeile unterdrücken.
    quiet = {name for name in os.environ if name.upper() in ("CL", "_CL_", "LINK", "_LINK_")}
    env = {name: value for name, value in os.environ.items() if name not in quiet}
    result = subprocess.run([str(executable)], capture_output=True, timeout=30, stdin=subprocess.DEVNULL, env=env)
    text = (result.stdout + result.stderr).decode("oem" if os.name == "nt" else "utf-8", errors="replace")
    match = re.search(r"\b(\d+)\.(\d+)\.(\d+)(?:\.\d+)?\b", text)
    return tuple(int(part) for part in match.groups()) if match else None


def developer_tools(manifest):
    if os.environ.get("VSCMD_ARG_TGT_ARCH", "").lower() != "x64":
        raise ValueError("Build in an x64 Visual Studio Developer Shell")
    tools = []
    for name in ("cl", "lib"):
        found = shutil.which(name + ".exe")
        if not found:
            raise ValueError(f"The MSVC executable is missing: {name}.exe")
        if sha(Path(found)) != manifest[name + "_sha256"]:
            version = tool_version(found)
            if version is None or version[:2] != MSVC_VERSION_LINE[name]:
                wanted = ".".join(map(str, MSVC_VERSION_LINE[name]))
                raise ValueError(f"{name}.exe has version {'.'.join(map(str, version)) if version else 'unknown'}; "
                                 f"the build needs the MSVC 14.44 toolset ({name} {wanted}.x)")
        tools.append(Path(found).resolve())
    env = {key: value for key, value in os.environ.items()
           if key.upper() not in ("CL", "_CL_", "LINK", "_LINK_")}
    lookup = {name.upper(): value for name, value in env.items()}
    sdk = [Path(lookup[name]).resolve() for name in ("VCTOOLSINSTALLDIR", "WINDOWSSDKDIR")]
    return *tools, env, sdk


def execute(tool, args, folder, log, env):
    with log.open("xb") as stream:
        result = subprocess.run([str(tool), *args], cwd=folder, env=env, stdout=stream,
                                stderr=subprocess.STDOUT, timeout=180)
    if result.returncode:
        raise ValueError(f"{tool.name} failed with status {result.returncode}. See {log}")


def build(roots, out, manifest, prepared, tools, jobs):
    files, units, projections, engines = prepared
    compiler, librarian, env, sdk = tools
    toolset = None
    if manifest.get("optimized_host"):
        sys.path.insert(0, str(HERE.parents[2] / "release"))
        import ee_hot
        toolset = ee_hot.toolset(compiler)

    def compile_member(unit):
        folder = unit["target"].parent
        execute(compiler, [f'@{unit["response"]}'], folder, folder / "compile.log", env)
        includes = json.loads(unit["includes"].read_bytes())["Data"]
        captured = {Path(path).resolve() for path in includes["Includes"]}
        captured = {path for path in captured if not any(path.is_relative_to(root) for root in sdk)}
        if Path(includes["Source"]).resolve() != unit["source"] or captured != unit["headers"]:
            raise ValueError(f'Effective includes differ for {unit["prior_member"]}. See {unit["includes"]}')
        return {"member": unit["prior_member"], "sha256": sha(unit["target"])}

    with ThreadPoolExecutor(max_workers=jobs) as pool:
        objects = list(pool.map(compile_member, units))
    check_inputs(files, manifest)
    if any(sha(header) != digest for header, digest in projections.items()):
        raise ValueError("A projected build header changed during compilation")
    if any(sha(Path(pin["path"])) != pin["sha256"] for pin in engines.values()):
        raise ValueError("A bound microVU DLL changed during compilation")
    archive = out / "ae3_research_runtime.lib"
    execute(librarian, [f'@{out / "archive.rsp"}'], out, out / "archive.log", env)
    members = subprocess.run([str(librarian), "/nologo", "/list", str(archive)], cwd=out, env=env,
                             capture_output=True, encoding=LIB_LIST_ENCODING, timeout=30, check=True).stdout.splitlines()
    if [Path(line.strip().strip('"')).name for line in members if line.strip()] != [
            unit["prior_member"] for unit in units]:
        raise ValueError("Archive member order differs from the host build manifest")
    if toolset and ee_hot.toolset(compiler) != toolset:
        raise ValueError("The MSVC toolset changed while building the host archive")
    write_json(out / "receipt.json", {"complete": True, "archive": {"path": str(archive),
               "sha256": sha(archive), "bytes": archive.stat().st_size}, "objects": objects,
               "archive_order_checked": True, "optimized_host": manifest.get("optimized_host", []),
               "toolset": toolset, "microvu_primary": engines.get("primary"),
               "microvu_secondary": engines.get("secondary"),
               "ffmpeg": "8.1" if "FFMPEG" in roots else "7.1", "guest_runs": 0, "game_links": 0})
    print(f"Built the 59-member source archive: {archive}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", required=True, type=Path, help="Portable host tree with mapped controller and without static VU1")
    parser.add_argument("--generated-vu0", required=True, type=Path, help="Verified outputs of prepare_vu0.py")
    parser.add_argument("--lookups", required=True, type=Path, help="Root of the three locally generated lookup sources")
    parser.add_argument("--generated-ee", required=True, type=Path, help="Final generated EE header directory used by the lookups")
    parser.add_argument("--deps", required=True, type=Path, help="Root of the pinned Windows dependency headers")
    parser.add_argument("--ffmpeg-mpeg2", type=Path,
                        help="Use the pinned headers from the local minimal FFmpeg 8.1 installation")
    parser.add_argument("--microvu-primary", type=Path,
                        help="Bind a freshly built microVU primary DLL instead of the historical binary")
    parser.add_argument("--microvu-secondary", type=Path,
                        help="Bind a freshly built microVU secondary DLL instead of the historical binary")
    parser.add_argument("--late-bosses", action="store_true", help="Use the checked header with the late boss entries")
    parser.add_argument("--out", required=True, type=Path, help="Fresh output directory outside the input roots")
    parser.add_argument("--prepare-only", action="store_true", help="Check the source inputs without running MSVC")
    parser.add_argument("--jobs", type=int, choices=(1, 2), default=2)
    parser.add_argument("--optimize-host", action="store_true")
    args = parser.parse_args()
    try:
        roots = {name: path.resolve(strict=True) for name, path in
                 (("BASE", args.base), ("VU0", args.generated_vu0), ("LOOKUPS", args.lookups),
                  ("EE", args.generated_ee), ("DEPS", args.deps))}
        manifest = json.loads((HERE / "manifest.json").read_bytes())
        if manifest["schema"] != 1:
            raise ValueError("Unsupported host runtime build manifest version")
        if args.late_bosses:
            bind_late_bosses_header(manifest)
        if args.ffmpeg_mpeg2 is not None:
            bind_ffmpeg_headers(roots, manifest, args.ffmpeg_mpeg2)
        if args.optimize_host:
            optimized_manifest(manifest)
        out = args.out.resolve()
        if out.exists() or any(out.is_relative_to(root) for root in roots.values()):
            raise ValueError("Choose a fresh output directory outside the host source inputs")
        roots["PROJECTION"] = out / "include"
        tools = None if args.prepare_only else developer_tools(manifest)
        engines = {kind: path.resolve(strict=True) for kind, path in
                   (("primary", args.microvu_primary), ("secondary", args.microvu_secondary)) if path is not None}
        prepared = prepare(roots, out, manifest, engines)
        if tools:
            build(roots, out, manifest, prepared, tools, args.jobs)
        else:
            print(f"Checked the source inputs for the 59-member archive: {out}")
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.exit(2, f"{error}\n")
