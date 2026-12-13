"""Rebuild just the MPEG member of the Windows host archive for FFmpeg 8.1."""

import argparse
import ctypes
from ctypes import wintypes
import json
import os
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import build_host_archive as host


MPEG = "MPEG.cpp.obj"
ARCHIVE = "ae3_research_runtime.lib"
MEDIA = {
    "avcodec": ("libavcodec/version_major.h", 62),
    "avutil": ("libavutil/version.h", 60),
    "swscale": ("libswscale/version_major.h", 9),
}


# lib.exe /list schreibt Pfade in der OEM-Codepage der Konsole (Umlaute im Paketordner).
LIB_LIST_ENCODING = "oem" if os.name == "nt" else "utf-8"


def stamp(path):
    return {"path": str(path), "sha256": host.sha(path), "bytes": path.stat().st_size}


def response_args(path):
    # The host builder encodes subprocess.list2cmdline as a UTF-16 response.
    # Split with Windows quoting so unquoted paths keep their backslashes.
    data = path.read_text(encoding="utf-16").strip()
    parse = ctypes.WinDLL("shell32", use_last_error=True).CommandLineToArgvW
    parse.argtypes = (wintypes.LPCWSTR, ctypes.POINTER(ctypes.c_int))
    parse.restype = ctypes.POINTER(wintypes.LPWSTR)
    free = ctypes.WinDLL("kernel32", use_last_error=True).LocalFree
    free.argtypes = (wintypes.HLOCAL,)
    free.restype = wintypes.HLOCAL
    size = ctypes.c_int()
    args = parse("msvc " + data, ctypes.byref(size))
    if not args:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        return list(args[:size.value])[1:]
    finally:
        free(ctypes.cast(args, wintypes.HLOCAL))


def response_option(args, prefix):
    positions = [index for index, value in enumerate(args) if value.casefold().startswith(prefix.casefold())]
    if len(positions) != 1:
        raise ValueError(f"Expected one {prefix} option in the host build response")
    return positions[0]


def mpeg_inputs(installed):
    include = installed / "include"
    version = include / "libavutil/ffversion.h"
    if not re.search(r'(?m)^#define\s+FFMPEG_VERSION\s+"8\.1"\s*$', version.read_text(encoding="utf-8")):
        raise ValueError(f"Expected installed FFmpeg 8.1: {version}")
    inputs = [stamp(version)]
    for name, (relative, major) in MEDIA.items():
        header = include / relative
        library = installed / "bin" / f"{name}.lib"
        dll = installed / "bin" / f"{name}-{major}.dll"
        macro = "LIB" + name.upper() + "_VERSION_MAJOR"
        if not re.search(rf"(?m)^#define\s+{macro}\s+{major}\b", header.read_text(encoding="utf-8")):
            raise ValueError(f"Expected FFmpeg ABI major {major}: {header}")
        data = library.read_bytes()
        if not data.startswith(b"!<arch>\n") or dll.name.encode("ascii") + b"\0" not in data:
            raise ValueError(f"The import library does not name {dll.name}: {library}")
        with dll.open("rb") as stream:
            dos = stream.read(64)
            if len(dos) != 64 or dos[:2] != b"MZ":
                raise ValueError(f"Invalid PE executable: {dll}")
            stream.seek(int.from_bytes(dos[60:64], "little"))
            if stream.read(6) != b"PE\0\0\x64\x86":
                raise ValueError(f"Expected x64 PE machine: {dll}")
        inputs.extend(stamp(path) for path in (header, library, dll))
    return inputs


def source_dependencies(path):
    report = json.loads(path.read_bytes())["Data"]
    return Path(report["Source"]).resolve(), {Path(name).resolve() for name in report["Includes"]}


def prepare(host_dir, installed, out, manifest):
    receipt_path = host_dir / "receipt.json"
    receipt = json.loads(receipt_path.read_bytes())
    original = host_dir / ARCHIVE
    if not receipt["complete"] or not receipt["archive_order_checked"] or receipt["archive"] != stamp(original):
        raise ValueError("Expected the completed host archive build with its original receipt")
    archive_response = host_dir / "archive.rsp"
    archive_args = response_args(archive_response)
    if len(archive_args) != 62 or archive_args[:2] != ["/nologo", "/machine:x64"]:
        raise ValueError("Unexpected options in the 59-member host archive response")
    positions = list(range(3, len(archive_args)))
    objects = [Path(archive_args[n]).resolve(strict=True) for n in positions]
    members = receipt["objects"]
    if len(objects) != 59 or len(set(objects)) != 59 or len(members) != 59:
        raise ValueError("Expected 59 distinct host archive object paths")
    if any(not obj.is_relative_to(host_dir / "obj") or obj.name != row["member"] or host.sha(obj) != row["sha256"]
           for obj, row in zip(objects, members, strict=True)):
        raise ValueError("The archive response and stamped host object list disagree")
    mpeg, = [index for index, obj in enumerate(objects) if obj.name == MPEG]
    old = objects[mpeg]
    old_rsp, old_dep = old.parent / "compile.rsp", old.parent / "includes.json"
    source, headers = source_dependencies(old_dep)
    unit, = [row for row in manifest["members"] if row["member"] == MPEG]
    name, digest = manifest["files"][unit["source"]]
    if not source.as_posix().endswith(name.split(":", 1)[1]) or host.sha(source) != digest:
        raise ValueError(f"The MPEG source differs from the host build manifest: {source}")

    compile_args = response_args(old_rsp)
    recipe = manifest["recipes"][unit["recipe"]]
    if len(compile_args) != len(recipe) + 5 or any(
            actual != planned if not planned.startswith(("-I{", "/I{")) else
            not (actual.startswith(planned[:2]) and Path(actual[2:]).is_absolute())
            for actual, planned in zip(compile_args[:-5], recipe, strict=True)):
        raise ValueError("The MPEG response does not use the pinned host compile recipe")
    ff, = [n for n, arg in enumerate(compile_args) if arg.startswith(("-I", "/I"))
           and Path(arg[2:]).as_posix().casefold().endswith("/ffmpeg/include")]
    old_headers = Path(compile_args[ff][2:]).resolve()
    new_headers = installed / "include"
    target = out / "obj" / MPEG
    dep = target.with_name("includes.json")
    fo, fd, sd = (response_option(compile_args, opt) for opt in ("/Fo", "/Fd", "/sourceDependencies"))
    if (fo, fd, sd) != tuple(range(len(recipe), len(recipe) + 3)) or (
            compile_args[fo][3:] != str(old) or
            Path(compile_args[fd][3:]).resolve().parent != old.parent or
            compile_args[sd] != "/sourceDependencies" or Path(compile_args[sd + 1]).resolve() != old_dep or
            Path(compile_args[-1]).resolve() != source or
            not any(path.is_relative_to(old_headers) for path in headers)):
        raise ValueError("Unexpected MPEG compilation response for the existing host build")
    lib_out = response_option(archive_args, "/out:")
    if lib_out != 2 or Path(archive_args[lib_out][5:]).resolve() != original:
        raise ValueError("The archive response points to a different source archive")

    media = mpeg_inputs(installed)
    redirected = out / ARCHIVE
    compile_args[ff] = compile_args[ff][:2] + str(new_headers)
    compile_args[fo] = "/Fo" + str(target)
    compile_args[fd] = "/Fd" + str(target.with_name("compile.pdb"))
    compile_args[sd + 1] = str(dep)
    archive_args[positions[mpeg]] = str(target)
    archive_args[lib_out] = "/out:" + str(redirected)
    out.mkdir(parents=True, exist_ok=False)
    target.parent.mkdir()
    new_compile, new_archive = out / "compile.rsp", out / "archive.rsp"
    host.write_response(new_compile, compile_args)
    host.write_response(new_archive, archive_args)

    plan = {"complete": False, "source_host_receipt": stamp(receipt_path), "source_archive": stamp(original),
            "old_compile_response": stamp(old_rsp), "old_archive_response": stamp(archive_response),
            "old_dependencies": stamp(old_dep), "source": stamp(source), "media": media,
            "old_header_root": str(old_headers), "new_header_root": str(new_headers),
            "members_unchanged": 58, "replacement": MPEG, "compile_response": stamp(new_compile),
            "archive_response": stamp(new_archive), "outputs": {"archive": str(redirected), "object": str(target)},
            "ffmpeg_link_flags": ["--ffmpeg", str(installed / "bin"), "--ffmpeg-mpeg2"],
            "compiler_runs": 0, "archive_runs": 0, "game_links": 0, "guest_runs": 0}
    host.write_json(out / "receipt.json", plan)
    return plan, objects, source, headers


def build(out, tools, plan, objects, source, headers):
    compiler, librarian, env, _ = tools
    target = Path(plan["outputs"]["object"])
    archive = Path(plan["outputs"]["archive"])
    host.execute(compiler, [f"@{out / 'compile.rsp'}"], target.parent, out / "compile.log", env)
    effective_source, effective_headers = source_dependencies(target.with_name("includes.json"))
    old_root = Path(plan["old_header_root"])
    new_root = Path(plan["new_header_root"])
    old_nonmedia = {path for path in headers if not path.is_relative_to(old_root)}
    new_media = {path.relative_to(new_root).as_posix().casefold()
                 for path in effective_headers if path.is_relative_to(new_root)}
    observed_nonmedia = {path for path in effective_headers if not path.is_relative_to(new_root)}
    if (effective_source != source or old_nonmedia != observed_nonmedia or
            not {"libavcodec/avcodec.h", "libavutil/error.h", "libavutil/log.h", "libswscale/swscale.h"} <= new_media):
        raise ValueError("Unexpected MPEG compiler include set in the replacement build")

    host.execute(librarian, [f"@{out / 'archive.rsp'}"], out, out / "archive.log", env)
    listed = subprocess.run([str(librarian), "/nologo", "/list", str(archive)], cwd=out, env=env,
                            capture_output=True, encoding=LIB_LIST_ENCODING, timeout=30, check=True).stdout.splitlines()
    listed_names = [Path(line.strip().strip('"')).name for line in listed if line.strip()]
    if listed_names != [path.name for path in objects]:
        raise ValueError("The replacement host archive member order differs from the original build")
    inputs = json.loads(Path(plan["source_host_receipt"]["path"]).read_bytes())["objects"]
    if any(host.sha(path) != row["sha256"] for path, row in zip(objects, inputs, strict=True)):
        raise ValueError("An existing host object changed during the MPEG replacement")
    plan.update(complete=True, compiler_runs=1, archive_runs=1, archive_order_checked=True,
                archive=stamp(archive), object=stamp(target), other_headers_verified=len(old_nonmedia))
    host.write_json(out / "receipt.json", plan)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", type=Path, required=True, help="Completed build_host_archive.py output directory")
    parser.add_argument("--ffmpeg", type=Path, required=True, help="The installed directory from build_mpeg2_msvc.sh")
    parser.add_argument("--out", type=Path, required=True, help="New output directory for the MPEG object and archive")
    parser.add_argument("--prepare-only", action="store_true", help="Validate inputs and write responses without running MSVC")
    args = parser.parse_args()
    try:
        host_dir, installed = (path.resolve(strict=True) for path in (args.host, args.ffmpeg))
        out = args.out.resolve()
        if out.exists() or any(out.is_relative_to(path) for path in (host_dir, installed)):
            raise ValueError("Choose a fresh output directory outside both input directories")
        manifest = json.loads((host.HERE / "manifest.json").read_bytes())
        tools = None if args.prepare_only else host.developer_tools(manifest)
        plan, objects, source, headers = prepare(host_dir, installed, out, manifest)
        if tools:
            build(out, tools, plan, objects, source, headers)
        print(f"{'Prepared' if args.prepare_only else 'Built'} MPEG-only host archive replacement: {out}")
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.exit(2, f"{error}\n")


if __name__ == "__main__":
    main()
