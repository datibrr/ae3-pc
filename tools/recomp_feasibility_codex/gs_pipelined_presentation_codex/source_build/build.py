# SPDX-License-Identifier: GPL-3.0-or-later
"""Build the pinned standalone Windows GS bridge and record its DLL origin."""

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess

from prepare import HERE, digest, prepare


DLL = "ae3_pcsx2_gs_raw_stream.dll"


def pin(path):
    return {"bytes": path.stat().st_size, "sha256": digest(path)}


def run(command, log):
    with log.open("xb") as stream:
        code = subprocess.run(command, stdout=stream, stderr=subprocess.STDOUT).returncode
    if code:
        raise ValueError(f"{Path(command[0]).name} exited with status {code}. See {log}")


def check_dll(path):
    with path.open("rb") as stream:
        dos = stream.read(64)
        if len(dos) != 64 or dos[:2] != b"MZ":
            raise ValueError(f"Expected a PE DLL: {path}")
        stream.seek(int.from_bytes(dos[60:64], "little"))
        header = stream.read(24)
    if (len(header) != 24 or header[:6] != b"PE\0\0\x64\x86"
            or not int.from_bytes(header[22:24], "little") & 0x2000):
        raise ValueError(f"Expected a Windows x64 DLL: {path}")


def build(archives, output, jobs):
    if os.environ.get("VSCMD_ARG_TGT_ARCH", "").lower() != "x64":
        raise ValueError("Run the GS build from an x64 Visual Studio Developer Shell")
    tool_names = ("cmake", "ninja", "cl")
    tools = {name: shutil.which(name + ".exe") for name in tool_names}
    if any(path is None for path in tools.values()):
        raise ValueError("The GS build requires cmake.exe, ninja.exe and cl.exe on PATH")
    source, binary = output / "source", output / "build"
    output.mkdir(parents=True, exist_ok=False)
    prepare(archives, source)
    run([tools["cmake"], "-S", str(source), "-B", str(binary), "-G", "Ninja",
         "-DCMAKE_BUILD_TYPE=Release", f"-DCMAKE_MAKE_PROGRAM={tools['ninja']}"],
        output / "configure.log")
    run([tools["cmake"], "--build", str(binary), "--target", "ae3_pcsx2_gs", "--parallel", str(jobs)],
        output / "build.log")
    check_dll(binary / DLL)
    files = ("source/source_receipt.json", "build/build.ninja", f"build/{DLL}")
    recipe = ("manifest.json", "standalone.patch", "prepare.py", Path(__file__).name)
    receipt = {
        "schema": 1,
        "target": "ae3_pcsx2_gs",
        "configuration": "Release",
        "files": {name: pin(output / name) for name in files},
        "recipe": {name: pin(HERE / name) for name in recipe},
        "tools": {name: pin(Path(path)) for name, path in tools.items()},
    }
    with (output / "build_receipt.json").open("x", encoding="utf-8") as stream:
        json.dump(receipt, stream, indent=2)
        stream.write("\n")
    print(f"Built {binary / DLL}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archives", type=Path, required=True, help="Directory holding the six pinned GS archives")
    parser.add_argument("--out", type=Path, required=True, help="New source and build output directory")
    parser.add_argument("--jobs", type=int, default=2, help="Parallel build jobs")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    try:
        build(args.archives.resolve(strict=True), args.out.resolve(), args.jobs)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.exit(2, f"{error}\n")


if __name__ == "__main__":
    main()
