"""Rebuild the Windows IOP archive from the portable host source tree."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import struct
import subprocess


HERE = Path(__file__).resolve().parent
SIO2 = "ps2xIOP/src/emulator/core/iop_sio2.h"
TOOLS = {
    "cl.exe": "f4eba2208e132daf500b7d7bbdf051e930c59dbdc1d87c35e146479427ffeb8d",
    "lib.exe": "2c6c3988eda560b540355cbd468ba1aada7c040a91b9d3d5eb564de1b9d55d8d",
}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def check(data, expected, label):
    if sha(data) != expected:
        raise ValueError(f"Unerwarteter Dateistand: {label}")
    return data


def relative(name):
    path = PurePosixPath(name)
    if path.is_absolute() or ".." in path.parts or ":" in name or "\\" in name:
        raise ValueError(f"Ungültiger relativer Pfad: {name}")
    return path


def git_apply(tree, patch):
    env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(tree))
    for key in ("GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE"):
        env.pop(key, None)
    args = ["git", "-c", "core.autocrlf=false", "-c", "core.eol=lf", "-c", "core.longpaths=true",
            "apply", "--no-index", "--whitespace=nowarn"]
    subprocess.run([*args, "--check", str(patch)], cwd=tree, env=env, check=True, timeout=30)
    subprocess.run([*args, str(patch)], cwd=tree, env=env, check=True, timeout=30)


def write_rsp(path, arguments):
    lines = [f'"{arg}"' if " " in arg else arg for arg in arguments]
    path.write_bytes(("\r\n".join(lines) + "\r\n").encode("utf-8"))


def prepare(base, out, manifest):
    current, legacy = out / "current", out / "legacy_sio2"
    base_pins = manifest["source_files"]
    expected_current = dict(base_pins)
    for name, digest in base_pins.items():
        path = relative(name)
        target = current / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(check((base / path).read_bytes(), digest, path))
    for index, row in enumerate(manifest["patches"]):
        source = HERE / relative(row["name"])
        patch = out / f"overlay-{index}.patch"
        patch.write_bytes(check(source.read_bytes().replace(b"\r\n", b"\n"), row["sha256"], source.name))
        for name, pins in row["files"].items():
            path = current / relative(name)
            data = check(path.read_bytes(), pins["before"], name)
            path.write_bytes(data.replace(b"\r\n", b"\n"))
        git_apply(current, patch)
        for name, pins in row["files"].items():
            path = current / relative(name)
            data = path.read_bytes()
            if pins["crlf_after"]:
                data = data.replace(b"\n", b"\r\n")
                path.write_bytes(data)
            check(data, pins["after"], name)
            expected_current[name] = pins["after"]
    for name, digest in expected_current.items():
        path = relative(name)
        data = check((current / path).read_bytes(), digest, name)
        if name == SIO2:
            data = check((base / path).read_bytes(), base_pins[name], name)
        target = legacy / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)

    (out / "obj").mkdir()
    (out / "rsp").mkdir()
    responses = []
    for row in manifest["members"]:
        tree = {"current": current, "legacy_sio2": legacy}[row["cohort"]]
        member = relative(row["member"])
        if len(member.parts) != 1 or member.suffix != ".obj":
            raise ValueError(f"Ungültiger Objektname: {member}")
        file_pins = row["header_pins"] | {row["source"]: row["source_sha256"]}
        for name, digest in file_pins.items():
            check((tree / relative(name)).read_bytes(), digest, name)
        response = out / "rsp" / (member.name + ".rsp")
        arguments = [arg.format(tree=tree.as_posix(), out=out.as_posix()) for arg in row["arguments"]]
        # Local checkout paths stay out of __FILE__ strings; /d1trimfile does not change generated code.
        trim = [f"/d1trimfile:{path.as_posix()}" for path in (tree, out)]
        write_rsp(response, [*arguments[:1], *trim, *arguments[1:]])
        responses.append(response)
    if len(responses) != 33 or len(set(responses)) != 33:
        raise ValueError("Der IOP-Bauplan muss 33 eindeutige Objekte enthalten.")
    # lib.exe records member names as given. Bare names (run inside obj/) keep the local path out of the archive.
    write_rsp(out / "archive.rsp", ["/nologo", "/machine:x64", f"/OUT:{out / 'ae3_research_iop.lib'}",
                                    *(row["member"] for row in manifest["members"])])
    return responses


def developer_tools():
    if os.environ.get("VSCMD_ARG_TGT_ARCH", "").lower() != "x64":
        raise ValueError("Starte den Bau in der x64 Visual Studio Developer Shell.")
    paths = []
    for name, digest in TOOLS.items():
        found = shutil.which(name)
        if not found:
            raise ValueError(f"In der x64 Developer Shell fehlt {name}.")
        path = Path(found).resolve(strict=True)
        check(path.read_bytes(), digest, name)
        paths.append(path)
    env = {key: value for key, value in os.environ.items()
           if key.upper() not in ("CL", "_CL_", "LINK", "_LINK_")}
    return *paths, env


def execute(tool, response, log, out, env):
    with log.open("wb") as stream:
        subprocess.run([str(tool), f"@{response}"], cwd=out, env=env, stdout=stream, stderr=subprocess.STDOUT,
                       check=True, timeout=180)


def portable_object_name(data, member):
    """Keep the pinned MSVC BigObj's CodeView object name relative."""
    header_size, section_size = 56, 40
    if len(data) < header_size or data[:6] != b"\x00\x00\xff\xff\x02\x00":
        raise ValueError(f"Unerwartetes COFF-Format: {member}")
    sections, = struct.unpack_from("<I", data, 44)
    if header_size + sections * section_size > len(data):
        raise ValueError(f"Unvollständige COFF-Sektionen: {member}")
    names = []
    for section in range(header_size, header_size + sections * section_size, section_size):
        if data[section:section + 8] != b".debug$S":
            continue
        size, start = struct.unpack_from("<II", data, section + 16)
        if size < 20 or start + size > len(data) or data[start:start + 8] != b"\x04\x00\x00\x00\xf1\x00\x00\x00":
            continue
        symbols, record_size, record_type = struct.unpack_from("<IHH", data, start + 8)
        if record_type != 0x1101:  # S_OBJNAME
            continue
        first, end = start + 20, start + 14 + record_size
        if record_size < 7 or end > min(start + 12 + symbols, start + size):
            raise ValueError(f"Ungültiger CodeView-Objektname: {member}")
        last = data.find(b"\0", first, end)
        basename = member.encode("ascii")
        if last == -1 or data[first:last].replace(b"\\", b"/").rsplit(b"/", 1)[-1] != basename:
            raise ValueError(f"CodeView-Objektname weicht ab: {member}")
        names.append((first, last))
    if len(names) != 1:
        raise ValueError(f"Genau ein CodeView-Objektname erwartet: {member}")
    first, last = names[0]
    return data[:first] + basename.ljust(last - first, b"\0") + data[last:]


def build(out, manifest, responses, tools):
    compiler, librarian, env = tools
    log_dir = out / "logs"
    log_dir.mkdir()

    def compile_member(pair):
        row, response = pair
        member = row["member"]
        log = log_dir / (member + ".log")
        execute(compiler, response, log, out, env)
        tree = out / row["cohort"]
        captured = {}
        for line in log.read_text(encoding="utf-8", errors="replace").splitlines():
            if not line.startswith(("Hinweis: Einlesen der Datei:", "Note: including file:")):
                continue
            path = Path(line.split(": ", 2)[-1].strip()).resolve()
            if path.is_relative_to(tree):
                captured[path.relative_to(tree).as_posix()] = sha(path.read_bytes())
            elif any(part in ("ps2xIOP", "ps2xRuntime") for part in path.parts):
                raise ValueError(f"IOP-Header aus fremdem Quellbaum geladen: {path}")
        if captured != row["header_pins"]:
            raise ValueError(f"Include-Liste weicht ab: {member}. Siehe {log}")
        target = out / "obj" / member
        data = portable_object_name(target.read_bytes(), member)
        target.write_bytes(data)
        return {"object": "obj/" + member, "sha256": sha(data)}

    with ThreadPoolExecutor(max_workers=2) as pool:
        objects = list(pool.map(compile_member, zip(manifest["members"], responses, strict=True)))
    execute(librarian, out / "archive.rsp", log_dir / "archive.log", out / "obj", env)
    archive = out / "ae3_research_iop.lib"
    report = {"complete": True, "archive": archive.name, "archive_sha256": sha(archive.read_bytes()),
              "objects": objects, "tool_sha256": TOOLS, "guest_runs": 0}
    (out / "build_receipt.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"33 IOP-Objekte frisch gebaut: {archive}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", required=True, type=Path, help="Local portable host source tree")
    parser.add_argument("--out", required=True, type=Path, help="New output directory")
    parser.add_argument("--prepare-only", action="store_true", help="Verify sources and prepare responses without MSVC")
    args = parser.parse_args()
    try:
        base, out = args.base.resolve(strict=True), args.out.resolve()
        if out.exists() or out.is_relative_to(base):
            raise ValueError("Wähle einen neuen Ausgabeordner außerhalb des Quellbaums.")
        tools = None if args.prepare_only else developer_tools()
        manifest = json.loads((HERE / "manifest.json").read_text(encoding="utf-8"))
        if manifest["schema"] != 1:
            raise ValueError("Nicht unterstützte IOP-Bauplanversion.")
        responses = prepare(base, out, manifest)
        if tools:
            build(out, manifest, responses, tools)
        else:
            print(f"33 IOP-Compilerantworten vorbereitet: {out}")
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.exit(2, f"{error}\n")
