"""Verify the build inputs that belong to a packaged Windows preview."""

import hashlib
import json
from pathlib import PurePosixPath
import re
import stat


BUILD_INPUTS = "ae3-build-inputs.json"
BUILD_ID_FIELD = "package_build_id"
GROUPED_TEST_MARKER = "AE3-GROUPED-TEST.txt"
PACKAGE_STARTERS = ("AE3.cmd", "Launch Ape Escape 3 PC.cmd")
SHA256 = re.compile(r"[0-9a-f]{64}")


def valid_sha256(value):
    return isinstance(value, str) and SHA256.fullmatch(value) is not None


def build_id_from_files(files):
    canonical = json.dumps(files, sort_keys=True, separators=(",", ":"), ensure_ascii=True)
    return hashlib.sha256(canonical.encode("utf-8")).hexdigest()


def read_build_id(root, *, verify_files=False):
    root = root.resolve()
    try:
        manifest = json.loads((root / BUILD_INPUTS).read_bytes())
    except FileNotFoundError:
        if any((root / name).is_file() for name in PACKAGE_STARTERS):
            raise ValueError(f"{BUILD_INPUTS} fehlt. Bitte das vollständige Paket in einem neuen Ordner entpacken.") from None
        return None
    if not isinstance(manifest, dict) or manifest.get("schema") != 1:
        raise ValueError("Die Bau-Eingabeliste hat ein unbekanntes Format.")
    files = manifest.get("files")
    if not isinstance(files, dict) or not files:
        raise ValueError("Die Bau-Eingabeliste ist leer oder ungültig.")
    for name, digest in files.items():
        relative = PurePosixPath(name)
        if (relative.is_absolute() or relative.as_posix() != name or not relative.parts
                or ".." in relative.parts or ":" in name or "\\" in name
                or name == BUILD_INPUTS or not valid_sha256(digest)):
            raise ValueError(f"Ungültiger Eintrag in der Bau-Eingabeliste: {name}")
    build_id = build_id_from_files(files)
    if build_id != manifest.get("build_id"):
        raise ValueError("Die Bau-Eingabeliste passt nicht zu ihrer Paketkennung.")
    if (root / GROUPED_TEST_MARKER).is_file() != (GROUPED_TEST_MARKER in files):
        raise ValueError(f"{GROUPED_TEST_MARKER} passt nicht zu den Bau-Eingaben des Pakets.")
    if verify_files:
        for name, digest in files.items():
            path = (root / name).resolve(strict=True)
            if not path.is_relative_to(root):
                raise ValueError(f"Datei liegt außerhalb des Pakets: {name}")
            with path.open("rb") as stream:
                if hashlib.file_digest(stream, "sha256").hexdigest() != digest:
                    raise ValueError(f"Datei passt nicht zu den Bau-Eingaben des Pakets: {name}")
    return build_id


def update_backup(output, expected):
    return output.with_name(f"{output.name}.before-{expected[:12]}")


def outdated_installation(output, manifest_name, expected):
    """Recognize a PAL installation or an interrupted replacement of that installation."""
    if expected is None:
        return None
    candidate = output if output.exists() or output.is_symlink() else update_backup(output, expected)
    try:
        folder = candidate.lstat()
        if not stat.S_ISDIR(folder.st_mode) or is_reparse_point(folder):
            return None
        marker = candidate / manifest_name
        attributes = marker.lstat()
        if not stat.S_ISREG(attributes.st_mode) or is_reparse_point(attributes):
            return None
        manifest = json.loads(marker.read_bytes())
    except (OSError, ValueError):
        return None
    if not isinstance(manifest, dict) or manifest.get("version") != 1 or manifest.get("region") != "SCES-53642":
        return None
    previous = manifest.get(BUILD_ID_FIELD)
    if BUILD_ID_FIELD not in manifest or (valid_sha256(previous) and previous != expected):
        return candidate
    return None


def is_reparse_point(attributes):
    return bool(getattr(attributes, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT)


def require_build_id(manifest, expected):
    if not isinstance(manifest, dict) or manifest.get(BUILD_ID_FIELD) != expected:
        raise ValueError("Die Installation gehört zu einem anderen Paket. "
                         "Bitte die Vorschau in einem neuen Ordner einrichten "
                         "und die Speicherkarte nach Anleitung übernehmen.")
