# SPDX-License-Identifier: GPL-3.0-or-later
"""Prepare the standalone D3D11 GS bridge from pinned source archives."""

import argparse
from hashlib import file_digest, sha256
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import tarfile


HERE = Path(__file__).resolve().parent


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def extract(archive, dest, expected_files):
    with tarfile.open(archive, "r:gz") as reader:
        roots = set()
        written = 0
        for member in reader:
            name = PurePosixPath(member.name)
            if (not name.parts or name.is_absolute() or ".." in name.parts
                    or "\\" in member.name or ":" in member.name):
                raise ValueError(f"Unexpected archive path: {member.name}")
            roots.add(name.parts[0])
            if len(roots) != 1:
                raise ValueError(f"Multiple archive roots: {archive.name}")
            target = dest.joinpath(*name.parts[1:]).resolve()
            if not target.is_relative_to(dest):
                raise ValueError(f"Archive entry points outside its directory: {name}")
            if member.isdir():
                target.mkdir(parents=True, exist_ok=True)
            elif member.isfile() and target != dest:
                target.parent.mkdir(parents=True, exist_ok=True)
                with reader.extractfile(member) as source, target.open("xb") as output:
                    shutil.copyfileobj(source, output)
                written += 1
            else:
                raise ValueError(f"Unexpected archive entry: {name}")
        if written != expected_files:
            raise ValueError(f"Archive file count differs: {archive.name}")


def prepare(archives, output):
    manifest = json.loads((HERE / "manifest.json").read_bytes())
    patch = HERE / "standalone.patch"
    if output.exists():
        raise ValueError(f"Choose a new output directory: {output}")
    if digest(patch) != manifest["patch_sha256"]:
        raise ValueError(f"Standalone GS patch hash differs: {patch}")
    for name, row in manifest["archives"].items():
        if digest(archives / name) != row["sha256"]:
            raise ValueError(f"Source archive hash differs: {name}")

    output.mkdir(parents=True)
    for name, row in manifest["archives"].items():
        extract(archives / name, output / row["directory"], row["files"])
    for target, source in manifest["adapted_source_inputs"].items():
        staged = output / target
        staged.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(output / source, staged)

    apply = ["git", "-c", "core.autocrlf=false", "apply", "--no-index", "--whitespace=nowarn"]
    environment = {key: value for key, value in os.environ.items()
                   if key.upper() not in ("GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE")}
    environment["GIT_CEILING_DIRECTORIES"] = str(output.parent)
    subprocess.run([*apply, "--check", str(patch)], cwd=output, env=environment, check=True)
    subprocess.run([*apply, str(patch)], cwd=output, env=environment, check=True)
    for name, expected in manifest["patched_files"].items():
        target = output / name
        raw = target.read_bytes()
        source = raw.replace(b"\r\n", b"\n")
        if sha256(source).hexdigest() != expected:
            raise ValueError(f"Standalone GS source hash differs: {name}")
        if source != raw:
            target.write_bytes(source)

    (output / "source_receipt.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"GS source ready: {output} ({len(manifest['patched_files'])} verified files)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archives", type=Path, required=True, help="Directory holding the six pinned source archives")
    parser.add_argument("--out", type=Path, required=True, help="New directory for CMake sources")
    args = parser.parse_args()
    prepare(args.archives.resolve(strict=True), args.out.resolve())


if __name__ == "__main__":
    main()
