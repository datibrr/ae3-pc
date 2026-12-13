"""Inventory local EU IOP payloads without extracting or executing them.

Uses the existing ae3_inspect VFI index, as tools/extract_iop_pad.py does.
Only names, offsets, lengths, hashes and ELF/ROMDIR metadata enter the report.
"""

import argparse
import csv
import hashlib
import io
import json
from pathlib import Path
import struct
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[2]
EXPECTED_ELF_HASH = "aad6ae764e5ed8a2ff5bfcb54f217a39f588a74596319de48aa2c053ae96bf5f"
EXPECTED_IOPRP_HASH = "8e11fc76bbdd5770a47a56549d861c0caebc9f9190a1cf936990dcff9e5a86c5"
EXPECTED_IRX = {
    f"irx/3.0/{name}.irx" for name in (
        "dbcman", "ds1o", "ds2o", "file3", "libsd", "mcman", "mcserv",
        "padman", "sg2iopm1", "sifcmd", "sio2d", "sio2man",
    )
}
EXPECTED_BOOT = {
    "SYSMEM", "LOADCORE", "SIFCMD", "SIFMAN", "THREADMAN", "IOMAN",
    "MODLOAD", "FILEIO", "CDVDMAN", "CDVDFSV", "LOADFILE", "TIMEMANI",
    "ROMDRV", "EESYNC", "SYSCLIB", "STDIO",
}


def fingerprint(path):
    before = path.stat()
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(4 * 1024 * 1024), b""):
            digest.update(block)
    after = path.stat()
    if (before.st_size, before.st_mtime_ns) != (after.st_size, after.st_mtime_ns):
        raise ValueError(f"Input changed while hashing: {path}")
    return {"path": str(path), "bytes": after.st_size, "sha256": digest.hexdigest()}


def elf_metadata(data, elf_reader):
    elf = elf_reader(io.BytesIO(data))
    if elf.elfclass != 32 or not elf.little_endian or elf["e_machine"] != "EM_MIPS":
        raise ValueError("Expected little-endian MIPS ELF32 module")
    return {
        "class_bits": elf.elfclass, "little_endian": elf.little_endian,
        "machine": elf["e_machine"], "type": elf["e_type"],
        "flags": elf["e_flags"], "program_header_count": elf.num_segments(),
        "sections": [
            {"index": index, "name": section.name, "type": section["sh_type"],
             "offset": section["sh_offset"], "bytes": section["sh_size"]}
            for index, section in enumerate(elf.iter_sections())
        ],
    }


def inventory_irx(index_path, data_path, elf_reader):
    # Reuse the existing reader's ordered index; no VFI format reimplementation.
    with index_path.open(encoding="utf-8-sig", newline="") as stream:
        table = csv.DictReader(stream, delimiter="\t")
        if table.fieldnames != ["Path", "Offset", "Bytes"]:
            raise ValueError("Unexpected ae3_inspect VFI index columns")
        entries = list(table)
    modules = []
    paths = set()
    container_bytes = data_path.stat().st_size
    with data_path.open("rb") as stream:
        for index, entry in enumerate(entries):
            offset, length = int(entry["Offset"]), int(entry["Bytes"])
            if offset < 0 or length < 0 or offset + length > container_bytes:
                raise ValueError(f"VFI index entry exceeds DATA.BIN: #{index}")
            name = entry["Path"]
            if not name.lower().endswith(".irx"):
                continue
            if name in paths:
                raise ValueError(f"Duplicate IRX path in VFI index: {name}")
            paths.add(name)
            stream.seek(offset)
            data = stream.read(length)
            if len(data) != length:
                raise ValueError(f"Truncated DATA.BIN module: #{index}")
            modules.append({
                "name": name, "container": str(data_path), "index": index,
                "offset": offset, "bytes": length,
                "sha256": hashlib.sha256(data).hexdigest(),
                "elf": elf_metadata(data, elf_reader),
            })
    if paths != EXPECTED_IRX or len(modules) != 12:
        raise ValueError("VFI index does not contain the expected twelve EU IRX modules")
    return modules, len(entries)


def inventory_boot(image_path, elf_reader):
    data = image_path.read_bytes()
    records = []
    payload_offset = 0
    # This pinned image starts with its ROMDIR; no search for guessed signatures.
    for table_offset in range(0, len(data) - 15, 16):
        raw_name, extinfo_bytes, length = struct.unpack_from("<10sHI", data, table_offset)
        if raw_name == bytes(10):
            terminator_end = table_offset + 16
            break
        if b"\0" not in raw_name:
            raise ValueError("Unterminated ROMDIR name")
        name = raw_name.split(b"\0", 1)[0].decode("ascii")
        if not name or any(not 32 <= ord(char) < 127 for char in name):
            raise ValueError("Invalid ROMDIR name")
        if payload_offset + length > len(data):
            raise ValueError(f"ROMDIR payload exceeds IOPRP image: {name}")
        payload = data[payload_offset:payload_offset + length]
        records.append({
            "name": name, "container": str(image_path), "index": len(records),
            "table_entry_offset": table_offset, "offset": payload_offset,
            "bytes": length, "sha256": hashlib.sha256(payload).hexdigest(),
            "extinfo_bytes": extinfo_bytes,
        })
        payload_offset += (length + 15) & ~15
    else:
        raise ValueError("Missing ROMDIR terminator")
    if [entry["name"] for entry in records[:3]] != ["RESET", "ROMDIR", "EXTINFO"]:
        raise ValueError("Unexpected IOPRP ROMDIR metadata entries")
    if records[1]["offset"] != 0 or records[1]["bytes"] != terminator_end:
        raise ValueError("ROMDIR length does not match its records and terminator")
    boot = records[3:]
    if len(boot) != 16 or {entry["name"] for entry in boot} != EXPECTED_BOOT:
        raise ValueError("IOPRP does not contain the expected sixteen EU boot modules")
    extinfo_offset = records[2]["offset"]
    extinfo_end = extinfo_offset + records[2]["bytes"]
    for entry in records:
        end = extinfo_offset + entry["extinfo_bytes"]
        if end > extinfo_end:
            raise ValueError("ROMDIR extension metadata exceeds EXTINFO")
        entry["extinfo_offset"] = extinfo_offset
        entry["extinfo_sha256"] = hashlib.sha256(data[extinfo_offset:end]).hexdigest()
        extinfo_offset = end
        if entry["index"] >= 3:
            start = entry["offset"]
            entry["elf"] = elf_metadata(data[start:start + entry["bytes"]], elf_reader)
    if extinfo_offset != extinfo_end:
        raise ValueError("Unused bytes in declared EXTINFO metadata")
    return boot, records[:3]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-root", type=Path,
                        help="Main repository containing local/game and local/vfi-native.tsv")
    parser.add_argument("--report", type=Path,
                        default=ROOT / "local/tmp/recomp_feasibility_codex/iop_1/report.json")
    args = parser.parse_args()
    if args.source_root is None:
        common = subprocess.check_output(
            ["git", "-C", str(ROOT), "rev-parse", "--path-format=absolute", "--git-common-dir"],
            text=True,
        ).strip()
        source_root = Path(common).resolve().parent
    else:
        source_root = args.source_root.resolve()
    report_path = args.report.resolve()
    if not report_path.is_relative_to((ROOT / "local").resolve()):
        raise ValueError("Report must stay within this worktree's local directory")
    files = {
        "elf": source_root / "local/game/SCES_536.42",
        "data_bin": source_root / "local/game/DATA.BIN",
        "ioprp": source_root / "local/game/IOPRP300.IMG",
        "vfi_index": source_root / "local/vfi-native.tsv",
        "tool": Path(__file__).resolve(),
        "elf_reader": source_root / "local/python/elftools/elf/elffile.py",
    }
    if report_path in [path.resolve() for path in files.values()]:
        raise ValueError("Report cannot overwrite an input")
    before = {"elf": fingerprint(files["elf"])}
    if before["elf"]["sha256"] != EXPECTED_ELF_HASH:
        raise ValueError("Unsupported ELF: expected EU SCES-53642 SHA256")
    print("EU ELF accepted; hashing inventory inputs", flush=True)
    before.update({key: fingerprint(path) for key, path in files.items() if key != "elf"})
    if before["ioprp"]["sha256"] != EXPECTED_IOPRP_HASH:
        raise ValueError("Unsupported IOPRP300.IMG SHA256")
    sys.path.insert(0, str(source_root / "local/python"))
    sys.dont_write_bytecode = True
    from elftools.elf.elffile import ELFFile

    modules, entry_count = inventory_irx(files["vfi_index"], files["data_bin"], ELFFile)
    boot, metadata = inventory_boot(files["ioprp"], ELFFile)
    print("Inventory read; rehashing all inputs", flush=True)
    after = {key: fingerprint(path) for key, path in files.items()}
    if before != after:
        raise ValueError("Inventory input hashes changed; no report written")
    report = {
        "schema_version": 1, "complete": True, "evidence": "static_container_metadata",
        "elf_sha256_gate": EXPECTED_ELF_HASH, "inputs_before": before,
        "inputs_after": after, "inputs_unchanged": True,
        "index_origin": "Existing ae3_inspect index; tools/verify_vfi.mjs validates its reader",
        "index_convention": "Zero-based container table ordinal; offsets are container-relative bytes",
        "counts": {"vfi_entries": entry_count, "data_bin_irx": len(modules),
                   "ioprp_boot_modules": len(boot), "ioprp_metadata_entries": len(metadata)},
        "data_bin_irx": modules, "ioprp_boot_modules": boot, "ioprp_metadata_entries": metadata,
        "limitations": [
            "Uses the existing VFI index; this run does not regenerate or independently verify it.",
            "ELF identity and stable container hashes do not independently prove disc pairing.",
            "No nested archive or executable-overlay scan, RPC contract, reachability or HLE proof.",
            "No module execution, original bytes, IRX extraction, emulator or build.",
        ],
    }
    report_path.parent.mkdir(parents=True, exist_ok=True)
    report_path.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(f"12 IRX, 16 boot modules, 3 metadata entries; inputs unchanged; {report_path}")


if __name__ == "__main__":
    main()
