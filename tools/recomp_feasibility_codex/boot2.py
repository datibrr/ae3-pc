"""Geprüftes BOOT2-Argument für den Gast (argv[0]).

Der Wert stammt ausschließlich aus dem SYSTEM.CNF des importierten Datenträgers und wird nur zugelassen, wenn die darin
benannte Datei unter dem Importverzeichnis liegt und den gepinnten ELF-SHA256 hat. Hostdateinamen (etwa der Name der privaten
ELF-Kopie) werden nie als argv[0] benutzt. Das Format wird im Runner (boot2_argument.h) identisch geprüft.
"""

import hashlib
from pathlib import Path
import re

MAX_CNF_BYTES = 4096
MAX_ARGUMENT_CHARS = 64
# Gast vergleicht den Präfix case-sensitiv mit "cdrom0:" (Original 0x159c0c); Komponenten wie im Importer, aber streng.
COMPONENT = r"[A-Za-z0-9_.\-]{1,32}"
ARGUMENT = re.compile(r"cdrom0:\\(" + COMPONENT + r"(?:\\" + COMPONENT + r")*);1\Z")
LINE = re.compile(rb"^[ \t]*BOOT2[ \t]*=[ \t]*([^\r\n]*?)[ \t]*\r?$", re.MULTILINE | re.IGNORECASE)


def validate_argument(text):
    """Form cdrom0:\\NAME[\\NAME...];1, Länge <= 64, keine Komponente '.' oder '..'. Gibt den Text unverändert zurück."""
    if not isinstance(text, str) or not text.isascii() or len(text) > MAX_ARGUMENT_CHARS:
        raise ValueError("BOOT2 argument has an invalid length or character set")
    match = ARGUMENT.match(text)
    if not match or any(part in (".", "..") for part in match.group(1).split("\\")):
        raise ValueError("BOOT2 argument does not have the form cdrom0:\\NAME;1")
    return text


def parse_system_cnf(data):
    """Genau ein BOOT2-Eintrag, ASCII, kein Steuerzeichen außer CR/LF/TAB."""
    if len(data) > MAX_CNF_BYTES:
        raise ValueError("SYSTEM.CNF is unexpectedly large")
    if any(byte > 0x7e or (byte < 0x20 and byte not in (9, 10, 13)) for byte in data):
        raise ValueError("SYSTEM.CNF contains non-ASCII or control bytes")
    values = [match.group(1).decode("ascii") for match in LINE.finditer(data)]
    if len(values) != 1:
        raise ValueError("SYSTEM.CNF must contain exactly one BOOT2 entry")
    return validate_argument(values[0])


def sha256_file(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def verified_boot2(cd_root, expected_elf_sha256):
    """Liest cd_root/SYSTEM.CNF, prüft BOOT2 und die benannte Datei. Gibt Argument und Belege zurück."""
    root = cd_root.resolve()
    cnf = root / "SYSTEM.CNF"
    if not cnf.is_file() or cnf.resolve().parent != root:
        raise ValueError("Imported disc directory has no SYSTEM.CNF")
    with cnf.open("rb") as stream:
        data = stream.read(MAX_CNF_BYTES + 1)
    argument = parse_system_cnf(data)
    relative = argument[len("cdrom0:\\"):-len(";1")].replace("\\", "/")
    boot = (root / relative).resolve()
    if not boot.is_relative_to(root) or not boot.is_file():
        raise ValueError("BOOT2 names no regular file inside the imported disc directory")
    actual = sha256_file(boot)
    if actual != expected_elf_sha256:
        raise ValueError("BOOT2 file does not have the pinned ELF SHA256")
    return dict(argument=argument, system_cnf=str(cnf), system_cnf_sha256=hashlib.sha256(data).hexdigest(),
                boot_file=str(boot), boot_sha256=actual)
