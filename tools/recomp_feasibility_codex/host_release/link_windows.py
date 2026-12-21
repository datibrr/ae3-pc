"""Link the PAL Windows runner from a completed Ninja EE build and local libraries."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys


MENU_OBJECTS = (
    "FUN_005397b4_0x5397b4.cpp.obj",
    "FUN_0053a74c_0x53a74c.cpp.obj",
    "register_functions.cpp.obj",
)
WHITE_BOSS = Path(__file__).resolve().parents[1] / "pal_first_delta/white_boss.json"
STUDIO_F = WHITE_BOSS.with_name("studio_f.json")
LATE_BOSSES = WHITE_BOSS.with_name("late_bosses.json")
FFMPEG_LIBRARIES = ("avcodec", "avformat", "avutil", "swresample", "swscale")
MPEG2_LIBRARIES = ("avcodec", "avutil", "swscale")
SYSTEM_LIBRARIES = (
    "bcrypt", "secur32", "ws2_32", "user32", "advapi32", "ole32", "shell32",
    "winmm", "gdi32", "opengl32", "kernel32", "user32", "gdi32", "winspool",
    "shell32", "ole32", "oleaut32", "uuid", "comdlg32", "advapi32",
)


def stamp(path):
    with path.open("rb") as stream:
        return {"path": str(path), "sha256": hashlib.file_digest(stream, "sha256").hexdigest(),
                "bytes": path.stat().st_size}


def campaign_contract(include_studio_f, include_late_bosses=False):
    groups = [WHITE_BOSS]
    if include_studio_f:
        groups.append(STUDIO_F)
    if include_late_bosses:
        groups.append(LATE_BOSSES)
    bodies = {}
    for path in groups:
        manifest = json.loads(path.read_bytes())
        bodies.update({name: (manifest["postimages"][name], addresses)
                       for name, addresses in manifest["dispatch"].items()})
    return bodies


def campaign_sources(report, include_studio_f=False, include_late_bosses=False):
    registry_name = "register_functions.cpp"
    bodies = campaign_contract(include_studio_f, include_late_bosses)
    required = set(bodies) | {registry_name}
    source_files = {Path(path).name for path in report["sources_after"]}
    checked = {}
    for path, digest in report["inputs_after"].items():
        name = Path(path).name
        if name in required:
            if name in checked:
                raise ValueError(f"Ambiguous Windows campaign source: {name}")
            checked[name] = Path(path), digest
    if (checked.keys() != required or not required <= source_files
            or any(checked[name][1] != expected for name, (expected, _) in bodies.items())):
        options = "--white-boss-sources and --studio-f-sources" if include_studio_f else "--white-boss-sources"
        if include_late_bosses:
            options += " and --late-bosses-sources"
        raise ValueError(f"Windows build lacks the verified campaign inputs. Assemble again with {options}.")

    registry_path, registry_sha = checked[registry_name]
    registry = registry_path.read_bytes()
    base = 0x100000
    if (hashlib.sha256(registry).hexdigest() != registry_sha
            or not re.search(rb"g_ps2RecompiledFunctionTableBase = 0x100000u;", registry)):
        raise ValueError("The compiled Windows dispatch registry has changed")
    expected = {int(pc, 16): Path(name).stem.encode("ascii") for name, (_, pcs) in bodies.items() for pc in pcs}
    entries = re.finditer(rb"g_ps2RecompiledFunctionTable\[(\d+)\] = (\w+); // 0x([0-9a-fA-F]+)", registry)
    found = {}
    for row in entries:
        address = base + 4 * int(row[1])
        if address in expected:
            if address in found or int(row[3], 16) != address:
                raise ValueError(f"Invalid campaign dispatch slot: {address:#x}")
            found[address] = row[2]
    if found != expected:
        raise ValueError("The compiled Windows registry lacks the required campaign dispatch slots")
    return {f"{name}.obj" for name in required}


def ee_objects(root, include_studio_f=False, include_late_bosses=False):
    report_path = root / "report.json"
    report = json.loads(report_path.read_bytes())
    if not (report["complete"] and report["compiled"] and report["inputs_unchanged"] and report["generator"] == "Ninja"
            and Path(report["output"]).resolve() == root):
        raise ValueError("Use a completed, unchanged Ninja build of the assembled EE sources")
    if report.get("grouped_ninja"):
        sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
        from compile_ninja_groups import verify_completed
        verify_completed(root)
    required = campaign_sources(report, include_studio_f, include_late_bosses)
    build = root / "build"
    ninja = build / "build.ninja"
    prefix = "build ae3_generated: phony "
    with ninja.open(encoding="utf-8") as stream:
        targets = [line[len(prefix):].split() for line in stream if line.startswith(prefix)]
    if len(targets) != 1:
        raise ValueError("The Ninja build must define exactly one ae3_generated target")
    paths = []
    for name in targets[0]:
        path = (build / name).resolve(strict=True)
        if "$" in name or not path.is_relative_to(build) or path.suffix != ".obj":
            raise ValueError(f"Unexpected EE object in the Ninja target: {name}")
        paths.append(path)
    if len(paths) != len(report["sources_after"]) + int(report["pch"]) or len(set(paths)) != len(paths):
        raise ValueError("The Ninja target and compiled EE source list disagree")
    found = [path.name for path in paths if path.name in required]
    if len(found) != len(required) or set(found) != required:
        raise ValueError("The Ninja target omits or duplicates a checked campaign object")
    ordered = {}
    regular = []
    for path in paths:
        if path.name in MENU_OBJECTS:
            if path.name in ordered:
                raise ValueError(f"Ambiguous menu or registry object: {path.name}")
            ordered[path.name] = path
        else:
            regular.append(path)
    if ordered.keys() != set(MENU_OBJECTS):
        raise ValueError("The EE build lacks PAL menu or registry objects")
    return [ordered[name] for name in MENU_OBJECTS], regular, stamp(report_path), stamp(ninja)


def verify_campaign_symbols(path, include_studio_f=False, include_late_bosses=False):
    names = {Path(name).stem.encode("ascii") for name in campaign_contract(include_studio_f, include_late_bosses)}
    with path.open("rb") as stream:
        found = {match[1] for line in stream if
                 (match := re.search(rb"\s\?([A-Za-z0-9_]+)@@", line)) and match[1] in names}
    if found != names:
        raise ValueError("The linked Windows runner lacks a checked campaign symbol")


def export_free_exe(path):
    with path.open("rb") as source:
        header = source.read(64)
        if len(header) < 64 or header[:2] != b"MZ":
            return False
        source.seek(struct.unpack_from("<I", header, 60)[0])
        pe = source.read(144)
        return (len(pe) == 144 and pe[:6] == b"PE\0\0\x64\x86" and pe[24:26] == b"\x0b\x02"
                and struct.unpack_from("<II", pe, 136) == (0, 0))


def compile_icon(out):
    """GLFW loads GLFW_ICON from the executable when registering its Win32 window class."""
    icon = Path(__file__).resolve().parents[2] / "release/beacon.ico"
    compiler = shutil.which("rc.exe")
    if not compiler:
        raise ValueError("The Windows SDK resource compiler (rc.exe) was not found")
    source = out / "beacon.rc"
    resource = out / "beacon.res"
    source.write_text('GLFW_ICON ICON "beacon.ico"\n', encoding="ascii")
    subprocess.run([compiler, "/nologo", "/fo", resource, source], cwd=icon.parent, check=True)
    return {"icon": stamp(icon), "compiler": stamp(Path(compiler)), "resource": stamp(resource)}


def achievement_libraries(source, build):
    cmake = shutil.which("cmake")
    if not cmake:
        raise ValueError("CMake missing from VS environment")
    subprocess.run([cmake, "-S", str(source), "-B", str(build), "-G", "Ninja",
                    "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_TRY_COMPILE_CONFIGURATION=Release",
                    f"-DRL_ACH_ROOT={source / 'upstream'}"], check=True)
    subprocess.run([cmake, "--build", str(build), "--target", "ae3_achievements", "--parallel", "4"],
                   check=True)
    return [build / "ae3_achievements.lib", build / "sdk/rl_achievements.lib"]


def optimized_objects(ee, hot, host, early, regular):
    root = Path(__file__).resolve()
    sys.path[:0] = [str(root.parents[2] / "release"), str(root.parent / "runtime")]
    import ee_hot
    from build_host_archive import OPTIMIZED_UNITS

    if hot != ee.parent / "ee-hot" or host != ee.parent / "host/ae3_research_runtime.lib":
        raise ValueError("The optimized inputs must belong to this build")
    report = ee_hot.checked_report(ee)
    compiler = Path(report["compiler_sdk_paths"]["compiler"])
    linker = shutil.which("link.exe")
    if not linker:
        raise ValueError("The optimizer needs the x64 MSVC linker")
    archive = json.loads(host.with_name("receipt.json").read_bytes())
    if (archive.get("complete") is not True or archive.get("archive_order_checked") is not True
            or archive.get("optimized_host") != sorted(OPTIMIZED_UNITS)
            or archive.get("toolset") != ee_hot.toolset(compiler)
            or archive.get("archive") != stamp(host)):
        raise ValueError("Rebuild the optimized host archive with the same compiler")
    objects = ee_hot.verified(ee, hot, report, Path(linker))
    return ee_hot.substitutions(early, regular, hot, objects)


def main(args):
    out = args.out.resolve()
    exe = out / "ae3_research_runner.exe"
    late_bosses = getattr(args, "late_bosses", False) is True
    early, regular, report, ninja = ee_objects(args.ee_build.resolve(strict=True), args.studio_f, late_bosses)
    hot = getattr(args, "hot", None)
    if hot:
        early, regular = optimized_objects(args.ee_build.resolve(strict=True), hot.resolve(strict=True),
                                           args.host.resolve(strict=True), early, regular)
    entry = args.entry_objects.resolve(strict=True)
    ffi = args.ffmpeg.resolve(strict=True)
    media = MPEG2_LIBRARIES if args.ffmpeg_mpeg2 else FFMPEG_LIBRARIES
    components = [
        entry / "ps2_log_fast.cpp.obj", entry / "research_main.cpp.obj", entry / "ps2_debug_panel.cpp.obj",
        args.host, args.iop, args.raylib, args.imgui, args.rlimgui,
        *(ffi / f"{name}.lib" for name in media),
    ]
    out.mkdir(parents=True, exist_ok=False)
    achievements = Path(__file__).resolve().parents[2] / "recomp_achievements"
    if (achievements / "upstream/SOURCE.txt").is_file() and not args.prepare_only:
        components.extend(achievement_libraries(achievements, out / "achievements"))
    components = [path.resolve(strict=True) for path in components]
    fast_log, main_object, debug_panel, *lib = components
    inputs = [
        "/nologo", fast_log, *early, *regular, main_object, debug_panel, *lib,
        *(name + ".lib" for name in SYSTEM_LIBRARIES),
        f"/out:{exe}", f"/pdb:{exe.with_suffix('.pdb')}", "/PDBALTPATH:%_PDB%", "/version:0.0", "/machine:x64",
        *(["/LTCG"] if hot else []), "/INCREMENTAL:NO", "/subsystem:console", f"/map:{exe.with_suffix('.map')}",
        "/MANIFEST:EMBED,ID=1", "/OPT:NOICF", "/OPT:REF", "/DEBUG:FULL",
    ]
    icon = None
    if not args.prepare_only:
        icon = compile_icon(out)
        inputs.append(out / "beacon.res")
    response = out / "link.rsp"
    response.write_text("\n".join(subprocess.list2cmdline([str(arg)]) for arg in inputs) + "\n", encoding="utf-16")
    receipt = {"complete": False, "ee_build": report, "ninja": ninja, "ee_objects": len(early) + len(regular),
               "components": [stamp(path) for path in components], "response": stamp(response), "guest_runs": 0}
    if hot:
        receipt["optimized_ee"] = stamp(hot / "receipt.json")
    if not args.prepare_only:
        linker = shutil.which("link.exe")
        if not linker or os.environ.get("VSCMD_ARG_TGT_ARCH", "").lower() != "x64":
            raise ValueError("Link in an x64 Visual Studio Developer Shell")
        env = {key: value for key, value in os.environ.items() if key.upper() not in ("LINK", "_LINK_")}
        log = out / "link.log"
        with log.open("xb") as stream:
            status = subprocess.run([linker, "@" + str(response)], cwd=out, env=env,
                                    stdout=stream, stderr=subprocess.STDOUT).returncode
        if status:
            raise ValueError(f"Link failed with status {status}. See {log}")
        if not export_free_exe(exe):
            raise ValueError("Expected a Windows x64 runner without research exports")
        verify_campaign_symbols(exe.with_suffix(".map"), args.studio_f, late_bosses)
        receipt.update(complete=True, executable=stamp(exe), linker=stamp(Path(linker)),
                       window_icon=icon, exact_exports=0)
    (out / "receipt.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    print(f"{'Linked' if receipt['complete'] else 'Prepared'} Windows runner with {receipt['ee_objects']} EE objects.")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--ee-build", type=Path, required=True, help="Completed compile_generated.py output")
    cli.add_argument("--hot", type=Path, help="Selected optimized EE objects from this build")
    cli.add_argument("--entry-objects", type=Path, required=True, help="Folder with the three host entry objects")
    for option in ("host", "iop", "raylib", "imgui", "rlimgui"):
        cli.add_argument("--" + option, type=Path, required=True, help="The locally built " + option + " archive")
    cli.add_argument("--ffmpeg", type=Path, required=True, help="Folder with the FFmpeg import libraries")
    cli.add_argument("--ffmpeg-mpeg2", action="store_true", help="Link avcodec, avutil and swscale only")
    cli.add_argument("--studio-f", action="store_true", help="Require the tested Studio F robot entry")
    cli.add_argument("--late-bosses", action="store_true", help="Require the checked late boss entries")
    cli.add_argument("--out", type=Path, required=True, help="Fresh output directory")
    cli.add_argument("--prepare-only", action="store_true", help="Write the response file without linking")
    try:
        main(cli.parse_args())
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        cli.exit(2, f"{error}\n")
