"""Rein lesende Prüfung eines Raw8-Kartenabbilds: Superblock, Verzeichnis und AE3-Spielstände.

Format nach dem öffentlich bekannten PS2-Kartenformat (Superblock, indirekte FAT, 512-Byte-
Verzeichniseinträge); Datenbytes je Seite ohne die 16 Spare-Byte. Spielstand-Gültigkeit wie im
Original-EE (Speicherauftrag 0x52fe5c Schritt 8 und Monitor Zustand 3): Datei 0x2800 Byte,
+4 == 0x334753, +8 != 0, Wort 0 == CRC32 (Tabelle 0x62efa0, Start 0xffffffff, ohne Schlussinversion)
über Byte 4..0x27ff.

Grenzen: feste Geometrie (8 MiB, 512+16, 2 Seiten/Cluster, 16 Seiten/Block, 8192 Cluster), jede
FAT-Kette wird auf Bereich, Zyklen und Länge geprüft, Verzeichnisse auf höchstens 4096 Einträge.
Strukturfehler werden als Befund ausgegeben, nicht als Abbruch. Ausgabe nur Namen, Größen, Cluster,
Hashes und Prüfwerte; keine Spielstandinhalte. Die Eingabe wird nur gelesen; --out schreibt nie über
die Eingabe oder eine vorhandene Datei.

Aufruf: python -I -B card_fs.py KARTE.ps2 [--out neuer_bericht.json]
Rückgabecode: 0 Bericht erstellt, 2 Bedienfehler (--out vorhanden/gleich Eingabe)
"""
import argparse
import hashlib
import json
import struct
import sys
import zlib
from pathlib import Path

PAGE, DATA, PAGES = 528, 512, 16384
GEOMETRY = dict(page_len=512, pages_per_cluster=2, pages_per_block=16, clusters_per_card=8192)
MAGIC = b"Sony PS2 Memory Card Format "
MAX_DIR_ENTRIES = 4096
SAVE_DIR, SAVE_NAME, SAVE_BYTES, SAVE_MAGIC = "BESCES-53642-0", "BESCES-53642-{}", 0x2800, 0x334753


class CardError(Exception):
    """Strukturfehler im Abbild; wird als Befund gemeldet."""


class Card:
    def __init__(self, data):
        if len(data) != PAGE * PAGES:
            raise CardError(f"Abbildgröße {len(data)} statt {PAGE * PAGES}")
        self.data = data
        sb = self.page(0)
        if not sb.startswith(MAGIC):
            raise CardError("kein Superblock auf Seite 0")
        u16 = lambda o: struct.unpack_from("<H", sb, o)[0]
        u32 = lambda o: struct.unpack_from("<I", sb, o)[0]
        ifc = list(struct.unpack_from("<32I", sb, 0x50))
        self.sb = dict(version=sb[0x1C:0x28].split(b"\0")[0].decode("ascii", "replace"),
                       page_len=u16(0x28), pages_per_cluster=u16(0x2A), pages_per_block=u16(0x2C),
                       clusters_per_card=u32(0x30), alloc_offset=u32(0x34), alloc_end=u32(0x38),
                       rootdir_cluster=u32(0x3C), backup_block1=u32(0x40), backup_block2=u32(0x44),
                       ifc_list=[c for c in ifc if c not in (0, 0xFFFFFFFF)], card_type=sb[0x150], card_flags=sb[0x151])
        for key, expected in GEOMETRY.items():
            if self.sb[key] != expected:
                raise CardError(f"Geometrie {key}={self.sb[key]} statt {expected}")
        clusters = self.sb["clusters_per_card"]
        if not 0 < self.sb["alloc_offset"] < clusters or not 0 < self.sb["alloc_end"] <= clusters - self.sb["alloc_offset"]:
            raise CardError("alloc_offset/alloc_end außerhalb der Karte")
        if self.sb["rootdir_cluster"] >= self.sb["alloc_end"]:
            raise CardError("rootdir_cluster außerhalb des Belegungsbereichs")
        if not self.sb["ifc_list"] or any(c >= clusters for c in self.sb["ifc_list"]):
            raise CardError("indirekte FAT-Liste leer oder außerhalb der Karte")
        self.ppc = self.sb["pages_per_cluster"]
        self.cluster_bytes = DATA * self.ppc

    def page(self, n):
        return self.data[n * PAGE:n * PAGE + DATA]

    def cluster(self, absolute):
        if not 0 <= absolute < self.sb["clusters_per_card"]:
            raise CardError(f"Cluster {absolute} außerhalb der Karte")
        return b"".join(self.page(absolute * self.ppc + i) for i in range(self.ppc))

    def fat(self, relative):
        if not 0 <= relative < self.sb["alloc_end"]:
            raise CardError(f"FAT-Index {relative} außerhalb 0..alloc_end")
        per = self.cluster_bytes // 4
        fat_index, entry = divmod(relative, per)
        ifc_index, slot = divmod(fat_index, per)
        if ifc_index >= len(self.sb["ifc_list"]):
            raise CardError(f"FAT-Index {relative} ohne indirekten Cluster")
        fat_cluster = struct.unpack_from("<I", self.cluster(self.sb["ifc_list"][ifc_index]), slot * 4)[0]
        return struct.unpack_from("<I", self.cluster(fat_cluster), entry * 4)[0]

    def chain(self, relative, stop_after):
        """Kette ab relative bis zum Ende oder bis stop_after Cluster gesammelt sind."""
        out, seen = [], set()
        while True:
            if relative in seen:
                raise CardError(f"FAT-Zyklus bei Cluster {relative}")
            if len(seen) >= self.sb["alloc_end"]:
                raise CardError("FAT-Kette länger als der Belegungsbereich")
            seen.add(relative)
            out.append(relative)
            nxt = self.fat(relative)  # auch für den zuletzt benötigten Cluster: muss belegt sein
            if nxt == 0xFFFFFFFF:
                return out
            if not nxt & 0x80000000:
                raise CardError(f"Cluster {relative} in der Kette ist laut FAT frei")
            if (nxt & 0x7FFFFFFF) >= self.sb["alloc_end"]:
                raise CardError(f"Nachfolger von Cluster {relative} außerhalb alloc_end")
            if len(out) >= stop_after:
                return out
            relative = nxt & 0x7FFFFFFF

    def read(self, relative, length):
        need = max(1, -(-length // self.cluster_bytes))
        chain = self.chain(relative, need)
        if len(chain) < need:
            raise CardError(f"Kette mit {len(chain)} Clustern zu kurz für {length} Byte")
        return b"".join(self.cluster(self.sb["alloc_offset"] + c) for c in chain)[:length]

    def entries(self, relative, count):
        if not 0 < count <= MAX_DIR_ENTRIES:
            raise CardError(f"Verzeichnislänge {count} außerhalb 1..{MAX_DIR_ENTRIES}")
        raw = self.read(relative, count * 512)
        out = []
        for i in range(count):
            e = raw[i * 512:(i + 1) * 512]
            mode = struct.unpack_from("<H", e, 0)[0]
            length, cluster = struct.unpack_from("<I", e, 4)[0], struct.unpack_from("<I", e, 0x10)[0]
            name = e[0x40:0x60].split(b"\0")[0].decode("ascii", "replace")
            out.append(dict(name=name, mode=hex(mode), exists=bool(mode & 0x8000), directory=bool(mode & 0x20),
                            file=bool(mode & 0x10), length=length, cluster=cluster))
        return out


def save_check(blob):
    base = dict(bytes=len(blob), sha256=hashlib.sha256(blob).hexdigest())
    if len(blob) < SAVE_BYTES:  # echter Teilstand: angelegt, aber nicht vollständig geschrieben
        return dict(base, magic_ok=None, nonzero_flag=None, crc_ok=None, valid=False, partial=True)
    word0, magic, flag = struct.unpack_from("<III", blob, 0)
    crc = (~zlib.crc32(blob[4:SAVE_BYTES])) & 0xFFFFFFFF
    return dict(base, magic_ok=magic == SAVE_MAGIC, nonzero_flag=flag != 0, crc_ok=word0 == crc,
                valid=len(blob) == SAVE_BYTES and magic == SAVE_MAGIC and flag != 0 and word0 == crc)


def inspect_bytes(data):
    report = dict(schema=2, image_sha256=hashlib.sha256(data).hexdigest(), errors=[])
    try:
        card = Card(data)
    except CardError as error:
        report.update(status="no_filesystem", errors=[str(error)],
                      all_ff=data.count(0xFF) == len(data))
        return report
    report["superblock"] = card.sb
    try:
        root_first = card.entries(card.sb["rootdir_cluster"], 1)[0]
        root = card.entries(card.sb["rootdir_cluster"], root_first["length"])
    except CardError as error:
        report.update(status="bad_root", errors=[str(error)])
        return report
    report["root"] = [e for e in root if e["exists"]]
    save_dir = next((e for e in root if e["exists"] and e["directory"] and e["name"] == SAVE_DIR), None)
    if save_dir is None:
        report.update(status="formatted_without_save_dir", save_dir=None)
        return report
    try:
        files = card.entries(save_dir["cluster"], save_dir["length"])
    except CardError as error:
        report.update(status="bad_save_dir", errors=[str(error)])
        return report
    report["save_dir"] = dict(name=SAVE_DIR, entries=[e for e in files if e["exists"]])
    slots = {}
    for slot in range(6):
        entry = next((e for e in files if e["exists"] and e["file"] and e["name"] == SAVE_NAME.format(slot)), None)
        if entry is None:
            slots[slot] = dict(present=False, valid=False)
            continue
        if entry["length"] == 0:
            slots[slot] = dict(present=True, length=0, **save_check(b""))
            continue
        try:
            blob = card.read(entry["cluster"], min(entry["length"], SAVE_BYTES))
        except CardError as error:  # defekter Eintrag: Cluster/Kette passt nicht
            slots[slot] = dict(present=True, length=entry["length"], valid=False, partial=True, read_error=str(error))
            report["errors"].append(f"Slot {slot}: {error}")
            continue
        slots[slot] = dict(present=True, length=entry["length"], **save_check(blob))
        if entry["length"] != SAVE_BYTES:  # Original zählt nur Einträge mit genau 0x2800 Byte
            slots[slot].update(length_mismatch=True, valid=False)
    report["slots"] = slots
    report["valid_slots"] = [s for s, v in slots.items() if v.get("valid")]
    report["status"] = "ok" if not report["errors"] else "ok_with_errors"
    return report


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("card")
    parser.add_argument("--out")
    args = parser.parse_args(argv)
    source = Path(args.card).resolve()
    if args.out:
        out = Path(args.out).resolve()
        if out == source or out.exists():
            print(f"--out {out} existiert bereits oder ist die Eingabe; nichts geschrieben", file=sys.stderr)
            return 2
    text = json.dumps(inspect_bytes(source.read_bytes()), ensure_ascii=False, indent=1)
    if args.out:
        with open(out, "x", encoding="utf-8") as stream:  # 'x': nie überschreiben
            stream.write(text + "\n")
    print(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
