"""Verify the PS2Recomp source snapshot included with the Windows installer."""

from hashlib import file_digest
import json
from pathlib import Path
import stat


MARKER = ".ae3-source-snapshot.json"
PINNED_COMMIT = "2c5fbb9389e11dd95693385969490c9e8e6f57b4"

# These modules are used by the upstream Vita target. Keep their fingerprints
# so the Windows source bundle can still verify the original full-tree pins.
VITA_MODULES = {
    "ps2xRuntime/vita/module/libGL.suprx": {
        "bytes": 1325945,
        "sha256": "3d62433c540206d4474b84b1d1e043744fe1c0a99283fae470ce42987831f29e",
    },
    "ps2xRuntime/vita/module/libGLESv2.suprx": {
        "bytes": 1995561,
        "sha256": "bd987c769ead55ed0529623416cd0987b4db59435d0efb579c96073df17fe0bf",
    },
    "ps2xRuntime/vita/module/libIMGEGL.suprx": {
        "bytes": 97629,
        "sha256": "14e7dbb5cb60fb680e14f85b36f7ee91fe34d30678097405582dfd75d0dbcd00",
    },
    "ps2xRuntime/vita/module/libgpu_es4_ext.suprx": {
        "bytes": 39821,
        "sha256": "5006e74c20d77d77f0823aca78e7d39fc63b6005771a53a6fd0311743f433e59",
    },
    "ps2xRuntime/vita/module/libpvrPSP2_WSEGL.suprx": {
        "bytes": 17869,
        "sha256": "313a70eb749a0dbc4bc8cc19072e0b0ec289b4993f8edcc68c09df572fcdc962",
    },
}


def marker(commit):
    if commit != PINNED_COMMIT:
        raise ValueError("The Windows PS2Recomp source snapshot has no recipe for this commit")
    return {"schema": 1, "upstream_commit": commit}


def snapshot_files(root: Path, commit):
    """Fingerprint the real files and reject any embedded Git or Vita modules."""
    expected = marker(commit)
    files = {}
    seen = set()
    for path in root.rglob("*"):
        name = path.relative_to(root).as_posix()
        info = path.lstat()
        if (stat.S_ISLNK(info.st_mode)
                or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT
                or path.name.casefold() == ".git"
                or path.suffix.casefold() == ".suprx"
                or name.casefold() in seen):
            raise ValueError(f"Unexpected Windows PS2Recomp snapshot entry: {name}")
        seen.add(name.casefold())
        if stat.S_ISDIR(info.st_mode):
            continue
        if not stat.S_ISREG(info.st_mode):
            raise ValueError(f"Unexpected Windows PS2Recomp snapshot entry: {name}")
        if name == MARKER:
            continue
        with path.open("rb") as stream:
            files[name] = {"bytes": info.st_size, "sha256": file_digest(stream, "sha256").hexdigest()}
    if json.loads((root / MARKER).read_bytes()) != expected:
        raise ValueError("The Windows PS2Recomp source snapshot marker does not match the pinned commit")
    return files
