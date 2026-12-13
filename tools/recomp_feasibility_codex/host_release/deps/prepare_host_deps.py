"""Offline: unpack the pinned Windows host dependencies from local archives (CLAUDE2, 03.12.2026).

  python -I -B prepare_host_deps.py --archives DIR --out NEW_DIR [--manifest deps_manifest.json]

DIR holds raylib.zip, imgui.zip, rlimgui.zip and, unless --without-ffmpeg is used, ffmpeg.zip as
fetch_archives.py stored them (URLs, commits and SHA-256 in deps_manifest.json).
No network access, nothing from the archives is executed.
Each archive is checked by size and SHA-256 before it is opened. Only the listed members are extracted, with
the same path and symlink guards as fetch_archives.py, and every extracted byte is hashed against the
manifest. NEW_DIR mirrors the archive layout per component, so it serves directly as the --deps root of
build_host_archive.py (DEPS:ffmpeg/include/..., DEPS:raylib/raylib-<commit>/src/...). The runtime DLLs and
import libraries lie under ffmpeg/bin. A failed check leaves no partial output directory behind.
"""
import argparse
import hashlib
import json
import stat
import sys
import tempfile
import zipfile
from pathlib import Path, PurePosixPath

HERE = Path(__file__).resolve().parent


def sha_file(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def safe_member(name):
    path = PurePosixPath(name)
    if path.is_absolute() or ".." in path.parts or ":" in name or "\\" in name:
        raise SystemExit(f"Unzulässiger Mitgliedspfad im Manifest: {name}")
    return path


def extract(manifest, archives, out):
    by_component = {}
    for row in manifest["members"]:
        by_component.setdefault(row["component"], []).append(row)
    for component, rows in by_component.items():
        pin = manifest["archives"][component]
        filename = safe_member(pin["file"])
        key = safe_member(component)
        if len(filename.parts) != 1 or len(key.parts) != 1:
            raise ValueError(f"Unerwarteter Archivname oder Komponentenordner: {component}")
        archive = archives / filename
        if archive.stat().st_size != pin["bytes"] or sha_file(archive) != pin["sha256"]:
            raise SystemExit(f"Archiv weicht vom Pin ab: {pin['file']}")
        destination = out / component
        with zipfile.ZipFile(archive) as zipped:
            infos = {info.filename: info for info in zipped.infolist()}
            for row in rows:
                info = infos.get(row["member"])
                if info is None or info.is_dir():
                    raise SystemExit(f"Mitglied fehlt in {pin['file']}: {row['member']}")
                if stat.S_ISLNK(info.external_attr >> 16):
                    raise SystemExit(f"Symlink im Archiv: {row['member']}")
                target = (destination / safe_member(row["member"])).resolve()
                if not target.is_relative_to(destination.resolve()):
                    raise SystemExit(f"Mitglied verlässt den Komponentenordner: {row['member']}")
                target.parent.mkdir(parents=True, exist_ok=True)
                digest = hashlib.sha256()
                with zipped.open(info) as source, target.open("xb") as stream:
                    for block in iter(lambda: source.read(1024 * 1024), b""):
                        stream.write(block)
                        digest.update(block)
                if target.stat().st_size != row["bytes"] or digest.hexdigest() != row["sha256"]:
                    raise SystemExit(f"Entpacktes Mitglied weicht ab: {component}/{row['member']}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--archives", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--manifest", type=Path, default=HERE / "deps_manifest.json")
    parser.add_argument("--without-ffmpeg", action="store_true",
                        help="Extract only the UI dependencies for an independent FFmpeg build")
    options = parser.parse_args()
    manifest_bytes = options.manifest.read_bytes()
    manifest = json.loads(manifest_bytes)
    if options.without_ffmpeg:
        manifest["archives"].pop("ffmpeg", None)
        manifest["members"] = [row for row in manifest["members"] if row["component"] != "ffmpeg"]
    out = options.out.resolve()
    if out.exists():
        raise SystemExit("Ausgabeordner existiert bereits")
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="ae3-deps-", dir=out.parent) as temp:
        staging = Path(temp) / "deps"
        staging.mkdir()
        extract(manifest, options.archives.resolve(strict=True), staging)
        roles = {}
        for row in manifest["members"]:
            roles[row["role"]] = roles.get(row["role"], 0) + 1
        receipt = dict(complete=True, manifest_sha256=hashlib.sha256(manifest_bytes).hexdigest(),
                       archives={k: v["sha256"] for k, v in manifest["archives"].items()},
                       members=len(manifest["members"]), roles=roles, network=False, executed_archive_code=False)
        (staging / "deps_receipt.json").write_text(json.dumps(receipt, indent=1) + "\n", encoding="utf-8")
        staging.rename(out)
    print(json.dumps(receipt))


if __name__ == "__main__":
    sys.exit(main())
