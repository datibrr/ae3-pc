"""Prepare explicit Disc FILEIO/CDVDFSV profiles from the pinned local IOPRP.

ROMDIR parsing follows iop_inventory.py: table ordinals are identities, names
are checked data and are never output paths. No BIOS, DATA.BIN or execution.
"""
import hashlib
from pathlib import Path
import struct

from iop_inventory import EXPECTED_BOOT, EXPECTED_IOPRP_HASH


PROFILE = "sces-53642-disc-fileio-0212-heap"
CACHE_NAME = "ioprp_table_index_10.elf"
GUEST_MODULE = "host:" + CACHE_NAME
DEFINITION = "PS2X_RESEARCH_COLD_IOP_BOOT=1"
FEATURE = "cold_iop_disc_fileio_0212_heap_v1"
CDVD_PROFILE = "sces-53642-disc-fileio-0212-cdvd-0226"
CDVD_FEATURE = "cold_iop_disc_fileio_0212_cdvd_0226_v2"
CDVD_DEFINITION = "PS2X_RESEARCH_COLD_IOP_CDVD=1"
CDVD_CACHE_NAME = "ioprp_table_index_12.elf"
CDVD_GUEST_MODULE = "host:" + CDVD_CACHE_NAME
CDVD_MODULE_SHA256 = "7bf9682c1ab36bd060c6785080c6529165d00641454d11366cf9c7eb2db9b23f"
CDVD_MODULE_BYTES = 33429
CDVD_MODULE_OFFSET = 209392
MODULE_SHA256 = "270c6408794d7817c5e016dc7f0fba6df4e93db6cb31058dec480fd8270cdb42"
MODULE_BYTES = 19661
MODULE_OFFSET = 104672


def romdir_records(image):
    """Validate the complete ROMDIR before selecting a numeric member."""
    records = []
    payload_offset = 0
    for table_offset in range(0, len(image) - 15, 16):
        raw_name, extinfo_bytes, length = struct.unpack_from("<10sHI", image, table_offset)
        if raw_name == bytes(10):
            terminator_end = table_offset + 16
            break
        if b"\0" not in raw_name:
            raise ValueError("Unterminated ROMDIR name")
        name = raw_name.split(b"\0", 1)[0].decode("ascii")
        if not name or any(not 32 <= ord(char) < 127 for char in name):
            raise ValueError("Invalid ROMDIR name")
        if payload_offset + length > len(image):
            raise ValueError("ROMDIR payload exceeds IOPRP image")
        records.append(dict(index=len(records), name=name, table_entry_offset=table_offset,
                            offset=payload_offset, bytes=length, extinfo_bytes=extinfo_bytes))
        payload_offset += (length + 15) & ~15
    else:
        raise ValueError("Missing ROMDIR terminator")
    if (len(records) != 19 or [r["name"] for r in records[:3]] != ["RESET", "ROMDIR", "EXTINFO"]
            or records[1]["offset"] != 0 or records[1]["bytes"] != terminator_end
            or {r["name"] for r in records[3:]} != EXPECTED_BOOT):
        raise ValueError("Unexpected pinned IOPRP ROMDIR layout")
    extinfo_offset = records[2]["offset"]
    extinfo_end = extinfo_offset + records[2]["bytes"]
    for record in records:
        extinfo_offset += record["extinfo_bytes"]
        if extinfo_offset > extinfo_end:
            raise ValueError("ROMDIR extension metadata exceeds EXTINFO")
    if extinfo_offset != extinfo_end:
        raise ValueError("Unused ROMDIR extension metadata")
    return records


def indexed_module(image, index):
    members = {10: ("FILEIO", MODULE_OFFSET, MODULE_BYTES, MODULE_SHA256),
               12: ("CDVDFSV", CDVD_MODULE_OFFSET, CDVD_MODULE_BYTES, CDVD_MODULE_SHA256)}
    if index not in members:
        raise ValueError("Unsupported cold-profile member index")
    name, offset, size, digest = members[index]
    record = romdir_records(image)[index]
    if (record["name"] != name or record["offset"] != offset
            or record["bytes"] != size or record["table_entry_offset"] != index * 16):
        raise ValueError("ROMDIR member differs at table index " + str(index))
    payload = image[record["offset"]:record["offset"] + record["bytes"]]
    if hashlib.sha256(payload).hexdigest() != digest:
        raise ValueError("ROMDIR payload SHA256 differs at table index " + str(index))
    if payload[:6] != b"\x7fELF\x01\x01" or struct.unpack_from("<H", payload, 18)[0] != 8:
        raise ValueError("Indexed member is not ELF32LE/MIPS")
    return record, payload


def indexed_fileio(image):
    return indexed_module(image, 10)


def prepare_profile(cd_root, private_host, *, with_cdvd=False):
    cd_root = Path(cd_root).resolve(strict=True)
    private_host = Path(private_host)
    if not private_host.is_absolute() or not private_host.is_dir():
        raise ValueError("Expected an existing absolute private host mount")
    private_host = private_host.resolve(strict=True)
    image_path = (cd_root / "IOPRP300.IMG").resolve(strict=True)
    if (not image_path.is_relative_to(cd_root) or private_host.is_relative_to(cd_root)
            or cd_root.is_relative_to(private_host)):
        raise ValueError("IOPRP input or writable cache overlaps/escapes its intended mount")
    image = image_path.read_bytes()
    image_sha = hashlib.sha256(image).hexdigest()
    if image_sha != EXPECTED_IOPRP_HASH:
        raise ValueError("Unsupported IOPRP300.IMG SHA256")
    selected = [(10, CACHE_NAME, MODULE_SHA256)]
    if with_cdvd:
        selected.append((12, CDVD_CACHE_NAME, CDVD_MODULE_SHA256))
    prepared = []
    # Check all members and destinations before creating the first cache file.
    for index, cache_name, digest in selected:
        record, payload = indexed_module(image, index)
        output = private_host / cache_name
        if output.resolve().parent != private_host:
            raise ValueError("Numeric cache alias escapes the private host mount")
        if output.exists():
            raise FileExistsError(output)
        prepared.append((record, payload, output, digest))
    modules = []
    for record, payload, output, digest in prepared:
        with output.open("xb") as stream:
            stream.write(payload)
        if hashlib.sha256(output.read_bytes()).hexdigest() != digest:
            raise ValueError("Private module payload copy differs")
        modules.append(dict(table_record=record, prepared_path=str(output),
                            module_path="host:" + output.name, module_sha256=digest, module_bytes=len(payload)))
    if hashlib.sha256(image_path.read_bytes()).hexdigest() != image_sha:
        raise ValueError("IOPRP input changed during preparation")
    return dict(modules[0], profile=CDVD_PROFILE if with_cdvd else PROFILE, modules=modules,
                image=str(image_path), image_sha256=image_sha, image_bytes=len(image))
