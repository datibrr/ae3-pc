"""Extract the pinned PAL VU0 code image from the user's own unpacked ELF."""

import argparse
import hashlib
from pathlib import Path
import struct


ELF_SHA256 = "aad6ae764e5ed8a2ff5bfcb54f217a39f588a74596319de48aa2c053ae96bf5f"
IMAGE_SHA256 = "b5d3a44a1aee876df9fb8f91ef54de8962cdc1efc1394a57678e6692a594259a"
STREAM_START = 0x52DCC4
STREAM_END = 0x52E680
MPG_COUNT = 14


def extract(elf):
    if hashlib.sha256(elf).hexdigest() != ELF_SHA256:
        raise ValueError("Expected the verified SCES_536.42 ELF")

    image = bytearray(4096)
    cursor = STREAM_START
    for index in range(MPG_COUNT):
        command, = struct.unpack_from("<I", elf, cursor)
        target = (command & 0xFFFF) * 8
        size = ((command >> 16) & 0xFF) * 8
        payload = cursor + 4
        cursor = payload + size
        if command >> 24 != 0x4A or not size or target + size > len(image) or cursor > STREAM_END:
            raise ValueError(f"Invalid VU0 MPG command at ELF offset {payload - 4:#x}")
        image[target:target + size] = elf[payload:cursor]

        if index + 1 < MPG_COUNT:
            if elf[cursor:cursor + 4] != bytes(4):
                raise ValueError(f"Expected a VIF NOP at ELF offset {cursor:#x}")
            cursor += 4

    if cursor != STREAM_END or hashlib.sha256(image).hexdigest() != IMAGE_SHA256:
        raise ValueError("Extracted VU0 image differs from the verified capture")
    return image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("output", type=Path, help="New private output file")
    args = parser.parse_args()
    try:
        image = extract(args.elf.read_bytes())
        with args.output.open("xb") as stream:
            stream.write(image)
    except (OSError, ValueError) as error:
        parser.exit(2, f"{error}\n")


if __name__ == "__main__":
    main()
