"""Prüft einen Paketordner oder ein ZIP, ohne das ZIP zu entpacken."""

from __future__ import annotations

import argparse
import fnmatch
import hashlib
import io
import json
import re
import stat
import struct
import sys
import zipfile
import zlib
from collections.abc import Callable, Iterable, Iterator, Sequence
from dataclasses import asdict, dataclass, field
from pathlib import Path, PurePosixPath
from typing import BinaryIO

MIB = 1024 * 1024
CONTENT_LIMIT = 50 * MIB
DEFAULT_PE_LIMIT = 64 * MIB
FORBIDDEN_EXTENSIONS = frozenset(
    ".iso .bin .img .elf .irx .ps2 .mcd .raw8 .sav .pck .pak .vag .pss "
    ".obj .pdb .ilk .exp".split()
)
FORBIDDEN_NAMES = ("sces_*", "scus_*", "sles_*", "*.elf")
FORBIDDEN_DIRS = frozenset(("local", "recomp_source", "generated"))

_HASH = re.compile(r"[0-9a-fA-F]{64}")
# Author addresses that third-party license notices must keep (libmpeg2 tables in the
# PCSX2/PS2Recomp IPU code). Every other address is still reported.
LICENSE_NOTICE_EMAILS = frozenset({"aholtzma@ess.engr.uvic.ca", "walken@zoy.org"})
_TOKEN = re.compile(r"(?<![A-Za-z0-9_-])(?:sk-[A-Za-z0-9_-]{20,}|(?:ghp_|github_pat_)[A-Za-z0-9_]+)")
_PRIVATE_KEY = re.compile(r"\bBEGIN[ \t]+(?:[A-Z0-9_-]+[ \t]+)*PRIVATE[ \t]+KEY\b")
_USER_PATH = re.compile(
    r"""(?:[a-z]:[/\\]+users[/\\]+|(?<![\w.~-])/+home/+)[^/\\\s"'<>:\x00]+""",
    re.IGNORECASE,
)
# "Name <user@host.(ohne Domain)>"-Form aus Git-Reflogs: kein gültiger E-Mail-Treffer, verrät aber Benutzer- und Rechnernamen.
_GIT_IDENTITY = re.compile(r"<[^<>\s]+@[^<>\s]*\(none\)>")
GIT_PRIVATE_DIRS = frozenset(("logs", "hooks"))
_EMAIL_LOCAL = r"A-Za-z0-9.!#$%&'*+/=?^_`{|}~-"
_EMAIL = re.compile(
    rf"(?<![{_EMAIL_LOCAL}])([{_EMAIL_LOCAL}]{{1,64}})@"
    r"(?:[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?\.)+"
    r"[A-Za-z]{2,63}(?![A-Za-z0-9-])"
)
_CONTENT_MESSAGES = {
    "token": "Mögliches API- oder GitHub-Zugriffstoken.",
    "private-key": "Kopfzeile eines privaten Schlüssels.",
    "user-path": "Absoluter Benutzerpfad.",
    "email": "E-Mail-Adresse außerhalb der noreply-Ausnahme.",
    "git-identity": "Git-Identität mit Benutzer- und Rechnernamen.",
}
_READ_ERRORS = (
    OSError, EOFError, RuntimeError, NotImplementedError, ValueError,
    zipfile.BadZipFile, zlib.error,
)


@dataclass
class Finding:
    path: str
    rule: str
    message: str


@dataclass
class PEInfo:
    path: str
    size: int
    imports: list[str] | None = None


@dataclass
class AuditReport:
    findings: list[Finding] = field(default_factory=list)
    pe_files: list[PEInfo] = field(default_factory=list)

    @property
    def ok(self) -> bool:
        return not self.findings

    def as_json(self) -> dict:
        return {"ok": self.ok, **asdict(self)}


class PEError(ValueError):
    """Ungültige oder nicht unterstützte PE-Struktur."""


def pe_imports(stream: BinaryIO, size: int) -> list[str]:
    """Liest die reguläre Importtabelle eines PE32- oder PE32+-Abbilds."""
    def read_at(offset: int, count: int) -> bytes:
        if offset < 0 or count < 0 or offset + count > size:
            raise PEError("Eine PE-Struktur liegt außerhalb der Datei.")
        stream.seek(offset)
        data = stream.read(count)
        if len(data) != count:
            raise PEError("Die PE-Datei ist abgeschnitten.")
        return data

    dos = read_at(0, 64)
    if dos[:2] != b"MZ":
        raise PEError("Die MZ-Signatur fehlt.")
    pe_offset = struct.unpack_from("<I", dos, 0x3C)[0]
    if pe_offset < 64:
        raise PEError("Ungültiger PE-Headeroffset.")
    coff = read_at(pe_offset, 24)
    if coff[:4] != b"PE\0\0":
        raise PEError("Die PE-Signatur fehlt.")
    section_count = struct.unpack_from("<H", coff, 6)[0]
    optional_size = struct.unpack_from("<H", coff, 20)[0]
    if section_count > 96:
        raise PEError("Zu viele PE-Sektionen.")
    optional = read_at(pe_offset + 24, optional_size)
    if len(optional) < 2:
        raise PEError("Der optionale PE-Header fehlt.")
    magic = struct.unpack_from("<H", optional)[0]
    if magic == 0x10B:
        directory_start = 96
    elif magic == 0x20B:
        directory_start = 112
    else:
        raise PEError("Unbekanntes Format des optionalen PE-Headers.")
    if len(optional) < directory_start:
        raise PEError("Der optionale PE-Header ist abgeschnitten.")

    header_size = struct.unpack_from("<I", optional, 60)[0]
    directory_count = struct.unpack_from("<I", optional, directory_start - 4)[0]
    if directory_count > (optional_size - directory_start) // 8:
        raise PEError("Das PE-Datenverzeichnis ist abgeschnitten.")
    section_start = pe_offset + 24 + optional_size
    headers = read_at(section_start, section_count * 40)
    if not section_start + len(headers) <= header_size <= size:
        raise PEError("Die Größe der PE-Header ist ungültig.")

    sections: list[tuple[int, int, int, int]] = []
    for offset in range(0, len(headers), 40):
        virtual_size, rva, raw_size, raw_offset = struct.unpack_from("<IIII", headers, offset + 8)
        if raw_size and (raw_offset < header_size or raw_offset + raw_size > size):
            raise PEError("Eine PE-Sektion verweist auf einen ungültigen Dateibereich.")
        sections.append((rva, max(virtual_size, raw_size), raw_offset, raw_size))

    def file_span(rva: int) -> tuple[int, int]:
        if 0 < rva < header_size:
            return rva, header_size - rva
        for start, length, raw_offset, raw_size in sections:
            delta = rva - start
            if 0 <= delta < length and delta < raw_size:
                return raw_offset + delta, raw_size - delta
        raise PEError("Eine Importadresse verweist nicht auf gespeicherte PE-Daten.")

    if directory_count < 2:
        return []
    import_rva, import_size = struct.unpack_from("<II", optional, directory_start + 8)
    if not import_rva and not import_size:
        return []
    if not import_rva or import_size < 20 or import_rva + import_size > 1 << 32:
        raise PEError("Das PE-Importverzeichnis hat eine ungültige Adresse oder Größe.")

    imports: list[str] = []
    # Die Tabelle besteht aus 20-Byte-Einträgen und endet mit einem Nulleintrag.
    for index in range(min(import_size // 20, 4096)):
        offset, available = file_span(import_rva + index * 20)
        if available < 20:
            raise PEError("Ein PE-Importeintrag überschreitet seinen Dateibereich.")
        descriptor = read_at(offset, 20)
        if descriptor == b"\0" * 20:
            return imports
        name_rva = struct.unpack_from("<I", descriptor, 12)[0]
        name_offset, available = file_span(name_rva)
        name, terminator, _ = read_at(name_offset, min(available, 4096)).partition(b"\0")
        if not terminator or not name or any(byte < 32 or byte > 126 for byte in name):
            raise PEError("Ein importierter DLL-Name ist ungültig.")
        imports.append(name.decode("ascii"))
    raise PEError("Der Abschluss der Importtabelle fehlt oder sie enthält zu viele Einträge.")


def _text_views(data: bytes) -> Iterator[str]:
    yield data.decode("utf-8", errors="replace")
    if b"\0" in data:
        # Auch eingebettete Windows-Zeichenketten ohne BOM und auf ungeradem Offset.
        for offset in (0, 1):
            for encoding in ("utf-16-le", "utf-16-be"):
                yield data[offset:].decode(encoding, errors="replace")


def _content_rules(data: bytes) -> Iterator[str]:
    found: set[str] = set()
    for text in _text_views(data):
        if (
            "token" not in found
            and any(prefix in text for prefix in ("sk-", "ghp_", "github_pat_"))
            and _TOKEN.search(text)
        ):
            found.add("token")
        if "private-key" not in found and "BEGIN" in text and _PRIVATE_KEY.search(text):
            found.add("private-key")
        if "user-path" not in found and (":" in text or "/" in text) and _USER_PATH.search(text):
            found.add("user-path")
        if "email" not in found and "@" in text and any(
            match[1].casefold() != "noreply" and match[0].casefold() not in LICENSE_NOTICE_EMAILS
            for match in _EMAIL.finditer(text)
        ):
            found.add("email")
        if "git-identity" not in found and "(none)" in text and _GIT_IDENTITY.search(text):
            found.add("git-identity")
        if len(found) == len(_CONTENT_MESSAGES):
            break
    yield from (rule for rule in _CONTENT_MESSAGES if rule in found)


def _safe_relative_name(path: str) -> bool:
    return all(
        part not in ("", ".", "..")
        and not part.endswith((" ", "."))
        and not any(c in '\\:' or ord(c) < 32 for c in part)
        for part in path.split("/")
    )


def _is_link(info) -> bool:
    return stat.S_ISLNK(info.st_mode) or bool(
        getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT
    )


class _Auditor:
    def __init__(self, allowlist: Iterable[str], hashes: frozenset[str], pe_limit: int,
                 email_allowlist: Iterable[str] = ()):
        self.allowlist = tuple(glob.replace("\\", "/").casefold() for glob in allowlist)
        self.email_allowlist = tuple(glob.replace("\\", "/").casefold() for glob in email_allowlist)
        self.hashes = hashes
        self.pe_limit = pe_limit
        self.report = AuditReport()
        self.seen_dirs: set[str] = set()

    def add(self, path: str, rule: str, message: str) -> None:
        self.report.findings.append(Finding(path, rule, message))

    def names(self, path: str, is_dir: bool) -> None:
        parts = path.split("/")
        dirs = parts if is_dir else parts[:-1]
        for end, name in enumerate(dirs, 1):
            relative = "/".join(parts[:end])
            if relative in self.seen_dirs:
                continue
            self.seen_dirs.add(relative)
            if name.casefold() in FORBIDDEN_DIRS:
                self.add(relative, "directory", "Verbotener Ordnername.")
            if end > 1 and parts[end - 2].casefold() == ".git" and name.casefold() in GIT_PRIVATE_DIRS:
                self.add(relative, "git-metadata", "Git-Reflogs und Hooks können lokale Identitäten enthalten.")
            self.name_pattern(relative, name)
        if not is_dir:
            self.name_pattern(path, parts[-1])

    def name_pattern(self, path: str, name: str) -> None:
        if any(fnmatch.fnmatchcase(name.casefold(), pattern) for pattern in FORBIDDEN_NAMES):
            self.add(path, "name", "Verbotenes Namensmuster.")

    def scan_file(self, path: str, size: int, opener: Callable[[], BinaryIO]) -> None:
        self.names(path, is_dir=False)
        name = PurePosixPath(path).name.casefold()
        extension = PurePosixPath(name).suffix
        if extension in FORBIDDEN_EXTENSIONS or name in FORBIDDEN_EXTENSIONS:
            reason = "Verbotene Dateiendung."
        elif not extension and size > MIB:
            reason = "Datei ohne Endung ist größer als 1 MiB."
        else:
            reason = None
        if reason and not any(
            fnmatch.fnmatchcase(path.casefold(), glob) for glob in self.allowlist
        ):
            self.add(path, "extension", reason)

        pe = None
        if extension in (".exe", ".dll"):
            pe = PEInfo(path, size)
            self.report.pe_files.append(pe)
            if size > self.pe_limit:
                self.add(
                    path, "pe-size",
                    f"PE-Datei ist zu groß: {size} Byte, Grenze {self.pe_limit} Byte.",
                )

        if size >= CONTENT_LIMIT and not self.hashes and pe is None:
            return
        try:
            with opener() as stream:
                if size < CONTENT_LIMIT:
                    data = stream.read(size + 1)
                    if len(data) != size:
                        raise OSError("Dateigröße stimmt nicht mit der Eingabe überein.")
                    for rule in _content_rules(data):
                        if rule == "email" and any(
                            fnmatch.fnmatchcase(path.casefold(), glob) for glob in self.email_allowlist
                        ):
                            continue  # Urheberhinweise in gebündelten Drittkomponenten
                        self.add(path, rule, _CONTENT_MESSAGES[rule])
                    if self.hashes:
                        self.compare_hash(path, hashlib.sha256(data).hexdigest())
                    if pe is not None:
                        pe.imports = pe_imports(io.BytesIO(data), size)
                else:
                    if self.hashes:
                        self.compare_hash(path, hashlib.file_digest(stream, "sha256").hexdigest())
                    if pe is not None:
                        pe.imports = pe_imports(stream, size)
        except PEError as exc:
            self.add(path, "pe-format", str(exc))
        except _READ_ERRORS:
            self.add(path, "read", "Die Datei konnte nicht vollständig geprüft werden.")

    def compare_hash(self, path: str, digest: str) -> None:
        if digest in self.hashes:
            self.add(path, "hash", "SHA-256 stimmt mit einem verbotenen Hash überein.")

    def folder(self, root: Path) -> None:
        pending = [(root, "")]
        while pending:
            directory, prefix = pending.pop()
            try:
                entries = sorted(directory.iterdir(), key=lambda p: (p.name.casefold(), p.name))
            except OSError:
                self.add(prefix or ".", "read", "Der Ordner konnte nicht gelesen werden.")
                continue
            subdirs = []
            for entry in entries:
                relative = f"{prefix}/{entry.name}" if prefix else entry.name
                if not _safe_relative_name(relative):
                    self.add(relative, "path", "Ungültiger relativer Paketpfad.")
                    continue
                try:
                    info = entry.lstat()
                except OSError:
                    self.add(relative, "read", "Der Eintrag konnte nicht geprüft werden.")
                    continue
                if _is_link(info):
                    self.add(relative, "link", "Verknüpfungen und Reparse-Punkte sind nicht zulässig.")
                elif stat.S_ISDIR(info.st_mode):
                    self.names(relative, is_dir=True)
                    subdirs.append((entry, relative))
                elif stat.S_ISREG(info.st_mode):
                    self.scan_file(relative, info.st_size, lambda: entry.open("rb"))
                else:
                    self.add(relative, "type", "Der Eintrag ist keine reguläre Datei und kein Ordner.")
            pending.extend(reversed(subdirs))

    def archive(self, source: Path) -> None:
        try:
            with zipfile.ZipFile(source) as archive:
                entries = sorted(archive.infolist(), key=lambda e: (e.filename.casefold(), e.filename))
                for entry in entries:
                    # orig_filename enthält auch Zeichen, die ZipInfo ggf. abgeschnitten hat.
                    is_dir = entry.orig_filename.endswith("/")
                    relative = entry.orig_filename.removesuffix("/") if is_dir else entry.orig_filename
                    if not _safe_relative_name(relative):
                        self.add(relative, "path", "Ungültiger relativer Pfad im ZIP.")
                        continue
                    unix_type = stat.S_IFMT(entry.external_attr >> 16) if entry.create_system == 3 else 0
                    expected_type = stat.S_IFDIR if is_dir else stat.S_IFREG
                    if unix_type not in (0, expected_type):
                        self.add(relative, "type", "Unzulässiger Dateityp im ZIP.")
                    elif entry.flag_bits & 1:
                        self.add(relative, "read", "Verschlüsselte ZIP-Einträge sind nicht prüfbar.")
                    elif is_dir:
                        self.names(relative, is_dir=True)
                    else:
                        self.scan_file(relative, entry.file_size, lambda: archive.open(entry))
        except _READ_ERRORS:
            self.add(".", "archive", "Das Paket konnte nicht als ZIP gelesen werden.")


def audit_package(
    package: str | Path,
    *,
    allowlist: Iterable[str] = (),
    forbidden_hashes: Iterable[str] = (),
    pe_limit: int = DEFAULT_PE_LIMIT,
    email_allowlist: Iterable[str] = (),
) -> AuditReport:
    """Prüft die Eingabe und liefert Funde sowie PE-Importlisten."""
    hashes = frozenset(digest.lower() for digest in forbidden_hashes)
    if any(not _HASH.fullmatch(digest) for digest in hashes):
        raise ValueError("Die Hash-Liste enthält keinen gültigen SHA-256-Wert pro Eintrag.")
    if pe_limit < 0:
        raise ValueError("Die PE-Größengrenze darf nicht negativ sein.")

    auditor = _Auditor(allowlist, hashes, pe_limit, email_allowlist)
    source = Path(package)
    try:
        info = source.lstat()
    except (OSError, ValueError):
        auditor.add(".", "read", "Das Paket konnte nicht geöffnet werden.")
        return auditor.report
    if _is_link(info):
        auditor.add(".", "link", "Das Paket selbst darf keine Verknüpfung sein.")
    elif stat.S_ISDIR(info.st_mode):
        auditor.folder(source)
    elif stat.S_ISREG(info.st_mode):
        auditor.archive(source)
    else:
        auditor.add(".", "type", "Das Paket muss ein Ordner oder eine ZIP-Datei sein.")
    return auditor.report


class _HelpFormatter(argparse.HelpFormatter):
    def add_usage(self, usage, actions, groups, prefix=None):
        super().add_usage(usage, actions, groups, prefix="Aufruf: ")


class _Parser(argparse.ArgumentParser):
    def error(self, message):
        self.print_usage(sys.stderr)
        self.exit(1, "Ungültige Argumente. Hinweise zur Bedienung: --help\n")


def _read_list(path: Path | None) -> list[str]:
    if path is None:
        return []
    return [line for raw in path.read_text(encoding="utf-8-sig").splitlines() if (line := raw.strip())]


def _display(report: AuditReport) -> None:
    for finding in report.findings:
        print(f"Fund [{finding.rule}] {json.dumps(finding.path, ensure_ascii=False)}: {finding.message}")
    for pe in report.pe_files:
        if pe.imports is None:
            imports = "nicht ermittelbar"
        elif not pe.imports:
            imports = "keine"
        else:
            imports = ", ".join(json.dumps(name) for name in pe.imports)
        print(f"PE {json.dumps(pe.path, ensure_ascii=False)} ({pe.size} Byte), DLL-Importe: {imports}")
    print(f"{len(report.findings)} Funde." if report.findings else "Keine Funde.")


def main(argv: Sequence[str] | None = None) -> int:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(errors="backslashreplace")
    parser = _Parser(
        description="Prüft ein Veröffentlichungspaket.",
        formatter_class=_HelpFormatter,
        add_help=False,
    )
    options = parser.add_argument_group("Paket und Optionen")
    options.add_argument("-h", "--help", action="help", help="Zeigt diese Hilfe an.")
    options.add_argument("package", type=Path, metavar="PAKET", help="Paketordner oder ZIP-Datei.")
    options.add_argument(
        "--allowlist", type=Path, metavar="DATEI",
        help="Endungs- und Größenausnahmen: ein Glob für den relativen Paketpfad je Zeile.",
    )
    options.add_argument(
        "--forbidden-hashes", type=Path, metavar="DATEI",
        help="Verbotene SHA-256-Werte, einer je Zeile.",
    )
    options.add_argument(
        "--pe-limit-mib", type=int, default=DEFAULT_PE_LIMIT // MIB, metavar="MiB",
        help="Maximalgröße pro EXE oder DLL in MiB (Standard: 64).",
    )
    options.add_argument("--json", type=Path, metavar="BERICHT", help="Schreibt zusätzlich einen JSON-Bericht.")
    args = parser.parse_args(argv)

    try:
        allowlist = _read_list(args.allowlist)
        hashes = _read_list(args.forbidden_hashes)
    except (OSError, UnicodeError, ValueError):
        report = AuditReport([Finding(".", "config", "Eine Prüfliste ist nicht als UTF-8 lesbar.")])
    else:
        try:
            report = audit_package(
                args.package, allowlist=allowlist, forbidden_hashes=hashes,
                pe_limit=args.pe_limit_mib * MIB,
            )
        except ValueError as exc:
            report = AuditReport([Finding(".", "config", str(exc))])

    _display(report)
    if args.json is not None:
        try:
            if args.json.resolve() == args.package.resolve() or (
                args.json.exists() and args.package.exists() and args.json.samefile(args.package)
            ):
                print("Der JSON-Bericht darf das Eingabepaket nicht überschreiben.", file=sys.stderr)
                return 1
            args.json.write_text(
                json.dumps(report.as_json(), ensure_ascii=False, indent=2) + "\n",
                encoding="utf-8",
            )
        except (OSError, ValueError, RuntimeError):
            print("Der JSON-Bericht konnte nicht geschrieben werden.", file=sys.stderr)
            return 1
    return 0 if report.ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
