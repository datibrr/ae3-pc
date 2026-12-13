"""Extract a local PS2 disc and record the exact executable being researched."""

import argparse
import hashlib
import io
import json
from pathlib import Path
import re
import shutil
import sys
import time
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parents[1]
EXPECTED_ELF_HASH = "aad6ae764e5ed8a2ff5bfcb54f217a39f588a74596319de48aa2c053ae96bf5f"
sys.path.insert(0, str(ROOT / "local" / "python"))

import pycdlib


def rename_when_released(source, target, attempts=10):
    """Rename a freshly written folder; virus scanners and the indexer briefly lock new files on Windows."""
    for attempt in range(attempts):
        try:
            source.rename(target)
            return
        except PermissionError:
            if attempt == attempts - 1:
                raise
            time.sleep(0.5 * (attempt + 1))


def iso_member_bytes(iso, name):
    with io.BytesIO() as data:
        iso.get_file_from_iso_fp(data, iso_path=f"/{name};1")
        return data.getvalue()


def read_pal_boot(iso):
    """Read and verify the PAL system file and executable."""
    from recomp_feasibility_codex.boot2 import parse_system_cnf

    system = iso_member_bytes(iso, "SYSTEM.CNF")
    if parse_system_cnf(system) != r"cdrom0:\SCES_536.42;1":
        raise ValueError("Das Paket benötigt BOOT2 für SCES-53642.")
    executable = iso_member_bytes(iso, "SCES_536.42")
    if hashlib.sha256(executable).hexdigest() != EXPECTED_ELF_HASH:
        raise ValueError("Die ELF passt nicht zur geprüften Europa-Version SCES-53642.")
    return system, executable


def prepare_disc(iso, output, *, additional_bytes=0):
    """Prepare only the six private inputs for the PAL Windows package."""
    sys.path.insert(0, str(Path(__file__).resolve().with_name("recomp_feasibility_codex")))
    from cold_iop import EXPECTED_IOPRP_HASH, prepare_profile

    if output.exists() or output.is_symlink():
        raise FileExistsError(output)
    output = output.resolve()
    system, executable = read_pal_boot(iso)
    image = iso_member_bytes(iso, "IOPRP300.IMG")
    if hashlib.sha256(image).hexdigest() != EXPECTED_IOPRP_HASH:
        raise ValueError("IOPRP300.IMG passt nicht zur geprüften Europa-Version.")

    data_path = "/DATA.BIN;1"
    record = iso.get_record(iso_path=data_path)
    data_size = 0
    while record is not None:
        data_size += record.data_length
        record = record.data_continuation
    if data_size == 0:
        raise ValueError("DATA.BIN ist leer.")

    output.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix="ae3-disc-", dir=output.parent) as temporary:
        staging = Path(temporary) / "inputs"
        disc = staging / "disc"
        host = staging / "session/host"
        disc.mkdir(parents=True)
        host.mkdir(parents=True)
        entries = {}
        for name, payload in (("SYSTEM.CNF", system), ("SCES_536.42", executable), ("IOPRP300.IMG", image)):
            (disc / name).write_bytes(payload)
            entries[f"disc/{name}"] = dict(bytes=len(payload), sha256=hashlib.sha256(payload).hexdigest())
        for module in prepare_profile(disc, host, with_cdvd=True)["modules"]:
            name = Path(module["prepared_path"]).name
            entries[f"session/host/{name}"] = dict(bytes=module["module_bytes"], sha256=module["module_sha256"])

        required = data_size + additional_bytes
        available = shutil.disk_usage(staging).free
        if available < required:
            gibibyte = 1024 ** 3
            raise ValueError(f"Zu wenig freier Speicherplatz auf dem Ziellaufwerk. "
                             f"Benötigt {required / gibibyte:.2f} GiB, frei {available / gibibyte:.2f} GiB.")

        print(f"DATA.BIN lokal extrahieren ({data_size:,} Byte).", flush=True)
        data = disc / "DATA.BIN"
        with data.open("xb") as stream:
            iso.get_file_from_iso_fp(stream, iso_path=data_path)
        if data.stat().st_size != data_size:
            raise ValueError("DATA.BIN wurde nicht vollständig extrahiert.")
        entries["disc/DATA.BIN"] = dict(bytes=data_size, sha256=None)
        fragment = dict(version=1, region="SCES-53642", files=entries)
        (staging / "disc-inputs.json").write_text(json.dumps(fragment, indent=2) + "\n", encoding="utf-8")
        if output.exists() or output.is_symlink():
            raise FileExistsError(output)
        rename_when_released(staging, output)
    return output / "disc-inputs.json"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iso", type=Path)
    destinations = parser.add_mutually_exclusive_group()
    destinations.add_argument("--output", type=Path, default=ROOT / "local" / "game")
    destinations.add_argument("--package-output", type=Path, metavar="NEUER_ORDNER",
                              help="Nur die privaten Disc- und IOP-Paketdateien lokal vorbereiten.")
    args = parser.parse_args()
    if args.package_output is None:
        from elftools.elf.elffile import ELFFile
        from elftools.elf.sections import SymbolTableSection

    output = args.output.resolve()
    iso = pycdlib.PyCdlib()
    iso.open(str(args.iso.resolve()))
    try:
        if args.package_output is not None:
            print(prepare_disc(iso, args.package_output))
            return
        system_data = io.BytesIO()
        iso.get_file_from_iso_fp(system_data, iso_path="/SYSTEM.CNF;1")
        system = system_data.getvalue().decode("ascii")
        boot = re.search(r"^BOOT2\s*=\s*cdrom0:\\([^;\r\n]+);1", system, re.MULTILINE | re.IGNORECASE)
        if not boot:
            raise ValueError("SYSTEM.CNF does not contain a recognized BOOT2 entry")
        boot_path = boot[1].replace("\\", "/")
        boot2_argument = "cdrom0:\\" + boot[1] + ";1"
        executable = (output / boot_path).resolve()
        if not executable.is_relative_to(output):
            raise ValueError("BOOT2 points outside the extracted disc")
        boot_data = io.BytesIO()
        iso.get_file_from_iso_fp(boot_data, iso_path="/" + boot_path + ";1")
        actual_hash = hashlib.sha256(boot_data.getvalue()).hexdigest()
        if actual_hash != EXPECTED_ELF_HASH:
            raise ValueError(f"This importer requires the EU SCES-53642 ELF SHA256 "
                             f"{EXPECTED_ELF_HASH}; found {actual_hash}")

        output.mkdir(parents=True, exist_ok=True)
        inventory = []
        for directory, _, files in iso.walk(iso_path="/"):
            for name in sorted(files):
                iso_path = directory.rstrip("/") + "/" + name
                record = iso.get_record(iso_path=iso_path)
                relative = Path(iso_path.lstrip("/").split(";")[0])
                destination = (output / relative).resolve()
                if not destination.is_relative_to(output):
                    raise ValueError(f"Unsafe ISO path: {iso_path}")
                inventory.append({"path": relative.as_posix(), "bytes": record.data_length,
                                  "lba": record.extent_location()})
                destination.parent.mkdir(parents=True, exist_ok=True)
                print(f"Extracting {relative}: {record.data_length:,} bytes", flush=True)
                iso.get_file_from_iso(str(destination), iso_path=iso_path)
    finally:
        iso.close()

    data = executable.read_bytes()
    if hashlib.sha256(data).hexdigest() != EXPECTED_ELF_HASH:
        raise ValueError("Extracted ELF differs from the verified ISO executable")
    elf = ELFFile(io.BytesIO(data))
    if elf.elfclass != 32 or not elf.little_endian or elf["e_machine"] != "EM_MIPS":
        raise ValueError("Expected a little-endian MIPS ELF32 executable")
    symbols = []
    for section in elf.iter_sections():
        if isinstance(section, SymbolTableSection):
            symbols.extend({"name": symbol.name, "address": symbol["st_value"],
                            "size": symbol["st_size"], "type": symbol["st_info"]["type"]}
                           for symbol in section.iter_symbols() if symbol.name)
    report = {
        "boot_elf": executable.relative_to(output).as_posix(),
        "boot2": boot2_argument,
        "elf_sha256": hashlib.sha256(data).hexdigest(),
        "elf_bytes": len(data), "entry": f"0x{elf['e_entry']:08x}",
        "machine": elf["e_machine"], "flags": f"0x{elf['e_flags']:08x}",
        "segments": [{"type": segment["p_type"], "offset": segment["p_offset"],
                      "address": f"0x{segment['p_vaddr']:08x}",
                      "file_bytes": segment["p_filesz"], "memory_bytes": segment["p_memsz"],
                      "flags": segment["p_flags"]} for segment in elf.iter_segments()],
        "sections": [{"name": section.name, "type": section["sh_type"],
                      "address": f"0x{section['sh_addr']:08x}", "bytes": section["sh_size"]}
                     for section in elf.iter_sections()],
        "symbol_count": len(symbols),
        "function_symbol_count": sum(s["type"] == "STT_FUNC" for s in symbols),
        "disc_files": inventory,
    }
    (output.parent / "disc-report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    (output.parent / "symbols.json").write_text(json.dumps(symbols, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({key: report[key] for key in ("boot_elf", "elf_sha256", "entry",
                                                "symbol_count", "function_symbol_count")}, indent=2))


if __name__ == "__main__":
    main()
