"""Verify the build inputs that belong to a packaged Windows preview."""

from dataclasses import dataclass
import hashlib
import json
from pathlib import PurePosixPath
import re
import stat


BUILD_INPUTS = "ae3-build-inputs.json"
BUILD_ID_FIELD = "package_build_id"
RUNTIME_ID_FIELD = "runtime_build_id"
# Only presentation, input settings UI, and identity validation live here.
# All other sealed files are runtime inputs unless explicitly reviewed.
LAUNCHER_FILES = frozenset({
    "tools/release/beacon-2-5d.svg", "tools/release/beacon.ico", "tools/release/launcher-links.png",
    "tools/release/launcher.py", "tools/release/launcher_input.py", "tools/release/launcher_text.py",
    "tools/release/launcher_updates.py", "tools/release/launcher_windows.py", "tools/release/package_identity.py",
})
# The v0.2.1 installer could only stamp its full package ID. Its runtime
# can cross this one transition, which changes installation metadata only.
LEGACY_RUNTIME_IDS = {
    "69b7d811af6b623260d1dea80f084a3325c40199b920d84bf80870546124e714": "1f9fadcc1cfe7c0dc43f40f44a6d420ec6dfd1d9a573ed53cc4504f6ed4b7027",
}


@dataclass(frozen=True)
class PackageIdentity:
    build_id: str
    runtime_id: str
GROUPED_TEST_MARKER = "AE3-GROUPED-TEST.txt"
PACKAGE_STARTERS = ("AE3.cmd", "Launch Ape Escape 3 PC.cmd")
SHA256 = re.compile(r"[0-9a-f]{64}")


def valid_sha256(value):
    return isinstance(value, str) and SHA256.fullmatch(value) is not None


def build_id_from_files(files):
    canonical = json.dumps(files, sort_keys=True, separators=(",", ":"), ensure_ascii=True)
    return hashlib.sha256(canonical.encode("utf-8")).hexdigest()


def read_package_identity(root, *, verify_files=False):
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
    runtime_files = {name: digest for name, digest in files.items() if name not in LAUNCHER_FILES}
    return PackageIdentity(build_id, build_id_from_files(runtime_files))


def read_build_id(root, *, verify_files=False):
    identity = read_package_identity(root, verify_files=verify_files)
    return identity.build_id if identity else None


def compatible_installation(manifest, identity):
    if not isinstance(manifest, dict) or manifest.get("version") != 1 or manifest.get("region") != "SCES-53642":
        return False
    previous = manifest.get(BUILD_ID_FIELD)
    if not valid_sha256(previous):
        return False
    if previous == identity.build_id:
        return True
    runtime = manifest.get(RUNTIME_ID_FIELD, LEGACY_RUNTIME_IDS.get(previous))
    # v0.2.3 only changes CMake discovery for new builds. Keep the two
    # installer scripts sealed and accept this one reviewed transition.
    if (previous == "3d640abadd965038488b6b74133cdc0cd4bb8fd9df10d761048166b5c67e875d"
            and runtime == "65e1354bb88df266711ed3f9e0d81f788a8dbf8e30784214746e0ef2910a4c90"
            and identity.runtime_id == "2aee97c74b8c69c35aa38628500fe03bee14fd751a590c5161e42d21b3569c4d"):
        return True
    return runtime == identity.runtime_id


def require_installed_identity(manifest, identity):
    if not compatible_installation(manifest, identity):
        require_build_id(manifest, identity.build_id)
        raise ValueError("Das Spielmanifest passt nicht zur europäischen Installation.")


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


def has_backup_card(output):
    """Check all update IDs without opening a card or following directory links."""
    if not output.parent.is_dir():
        return False
    prefix = output.name.casefold() + ".before-"
    for folder in output.parent.iterdir():
        name = folder.name.casefold()
        if (not name.startswith(prefix) or len(name) != len(prefix) + 12
                or any(c not in "0123456789abcdef" for c in name[len(prefix):])):
            continue
        profile = folder / "profile"
        try:
            if is_reparse_point(folder.lstat()) or is_reparse_point(profile.lstat()):
                raise ValueError(f"Unerwarteter Sicherungspfad: {folder}")
            (profile / "slot0.ps2").lstat()
        except FileNotFoundError:
            continue
        return True
    return False


def is_reparse_point(attributes):
    return bool(getattr(attributes, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT)


def require_build_id(manifest, expected):
    if not isinstance(manifest, dict) or manifest.get(BUILD_ID_FIELD) != expected:
        raise ValueError("Die Installation gehört zu einem anderen Paket. "
                         "Bitte die Vorschau in einem neuen Ordner einrichten "
                         "und die Speicherkarte nach Anleitung übernehmen.")
