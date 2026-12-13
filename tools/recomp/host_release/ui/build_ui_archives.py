"""Build the Windows raylib, ImGui and rlImGui archives from pinned local ZIPs."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import zipfile


HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "runtime"))
from build_host_archive import developer_tools, execute, relative, resolve, sha, write_json, write_response


# lib.exe /list schreibt Pfade in der OEM-Codepage der Konsole (Umlaute im Paketordner).
LIB_LIST_ENCODING = "oem" if os.name == "nt" else "utf-8"


def unpack_sources(archives, output):
    pins = json.loads((HERE.parent / "deps/deps_manifest.json").read_bytes())["archives"]
    for component in ("raylib", "imgui", "rlimgui"):
        expected = pins[component]
        archive = archives / relative(expected["file"])
        if archive.stat().st_size != expected["bytes"] or sha(archive) != expected["sha256"]:
            raise ValueError(f"Local archive does not match the repository pin: {archive.name}")
        with zipfile.ZipFile(archive) as source:
            for entry in source.infolist():
                if entry.is_dir():
                    continue
                name = relative(entry.filename)
                parts = name.parts
                if component == "raylib":
                    selected = len(parts) >= 3 and parts[1] == "src"
                else:
                    selected = ((len(parts) == 2 and name.suffix in (".h", ".cpp"))
                                or (component == "rlimgui" and len(parts) == 3 and parts[1] == "extras"
                                    and name.suffix == ".h"))
                if not selected:
                    continue
                if stat.S_ISLNK(entry.external_attr >> 16):
                    raise ValueError(f"Unexpected source symlink in {archive.name}: {name}")
                dest = output / component / name
                dest.parent.mkdir(parents=True, exist_ok=True)
                with source.open(entry) as src, dest.open("xb") as stream:
                    shutil.copyfileobj(src, stream)


def patch_audio(source, patch, row, stage, env):
    lines = patch.read_bytes().replace(b"\r\n", b"\n")
    if hashlib.sha256(lines).hexdigest() != row["patch_sha256_lf"]:
        raise ValueError("The raylib audio-close patch differs from the manifest")
    audio = stage / "src/raudio.c"
    audio.parent.mkdir(parents=True)
    audio.write_bytes(source.read_bytes())
    applied_patch = stage / patch.name
    applied_patch.write_bytes(lines)
    patch_env = {key: value for key, value in env.items() if key not in ("GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE")}
    patch_env["GIT_CEILING_DIRECTORIES"] = str(stage)
    subprocess.run(["git", "-c", "core.autocrlf=false", "apply", "--no-index", "--whitespace=nowarn",
                    str(applied_patch)], cwd=stage, env=patch_env, check=True, timeout=30)
    if sha(audio) != row["patched_source_sha256"]:
        raise ValueError("The patched audio source differs from the active release source")
    return audio


def build(archives, out, patch, manifest, jobs):
    compiler, librarian, env, sdk = developer_tools(manifest)
    vendor = out / "vendor"
    unpack_sources(archives, vendor)
    projection = out / "audio"
    roots = {"DEPS": vendor}

    def compile_member(item):
        lib, row = item
        name = relative(row["member"])
        if len(name.parts) != 1 or name.suffix != ".obj":
            raise ValueError(f"Invalid UI archive member: {name}")
        source = resolve(roots, "DEPS:" + row["source"])
        if sha(source) != row["source_sha256"]:
            raise ValueError(f"Source from pinned UI archive differs from the manifest: {source}")
        if "patch_sha256_lf" in row:
            source = patch_audio(source, patch, row, projection, env)
        folder = out / "obj" / lib / name
        folder.mkdir(parents=True)
        obj = folder / name
        args = []
        for arg in row["arguments"]:
            prefix, sep, key = arg.partition("{")
            args.append(prefix + str(resolve(roots, key.removesuffix("}"))) if sep else arg)
        rsp, includes = folder / "compile.rsp", folder / "includes.json"
        write_response(rsp, [*args, "/nologo", "/c", f"/Fo{obj}", f"/Fd{folder / 'compile.pdb'}",
                             "/sourceDependencies", str(includes), str(source)])
        execute(compiler, [f"@{rsp}"], folder, folder / "compile.log", env)
        actual = json.loads(includes.read_bytes())["Data"]
        if (Path(actual["Source"]).resolve() != source.resolve()
                or any(not any(Path(path).resolve().is_relative_to(root) for root in (vendor, *sdk))
                       for path in actual["Includes"])):
            raise ValueError(f"UI source loaded an unpinned include: {includes}")
        return obj

    members = manifest["archive_members"]
    order = [(relative(name), row) for name, rows in members.items() for row in rows]
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        objects = list(pool.map(compile_member, order))
    receipt = {}
    for lib, rows in members.items():
        archive = out / relative(lib)
        build_members = [obj for (name, _), obj in zip(order, objects, strict=True) if str(name) == lib]
        argv = out / (archive.name + ".rsp")
        write_response(argv, ["/nologo", "/machine:x64", f"/out:{archive}", *(str(path) for path in build_members)])
        execute(librarian, [f"@{argv}"], out, out / (archive.name + ".log"), env)
        listing = subprocess.run([str(librarian), "/nologo", "/list", str(archive)], cwd=out, env=env,
                                 capture_output=True, encoding=LIB_LIST_ENCODING, timeout=30, check=True).stdout.splitlines()
        if [Path(s.strip().strip('"')).name for s in listing if s.strip()] != [row["member"] for row in rows]:
            raise ValueError(f"Unexpected UI archive member order: {archive.name}")
        receipt[lib] = {"sha256": sha(archive), "members": len(rows)}
    write_json(out / "receipt.json", {"complete": True, "archives": receipt, "game_links": 0, "guest_runs": 0})
    print(f"Built three Windows UI archives from {len(objects)} local source files: {out}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archives", required=True, type=Path, help="Directory with the three pinned local UI ZIPs")
    parser.add_argument("--out", required=True, type=Path, help="Fresh output directory outside the archive directory")
    parser.add_argument("--audio-patch", type=Path, default=HERE.parents[1] / "host_raylib_audio_close.patch")
    parser.add_argument("--jobs", type=int, choices=(1, 2), default=2)
    args = parser.parse_args()
    try:
        archives, out = args.archives.resolve(strict=True), args.out.resolve()
        if out.exists() or out.is_relative_to(archives):
            raise ValueError("Choose a fresh output directory outside the local archive directory")
        manifest = json.loads((HERE / "manifest.json").read_bytes())
        expected = {"ae3_imgui.lib": 5, "ae3_rlimgui.lib": 1, "raylib.lib": 28}
        if manifest["schema"] != 1 or {k: len(v) for k, v in manifest["archive_members"].items()} != expected:
            raise ValueError("Unsupported UI archive manifest")
        build(archives, out, args.audio_patch.resolve(strict=True), manifest, args.jobs)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.exit(2, f"{error}\n")
