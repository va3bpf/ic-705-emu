"""Wrap a flat ARM program as BOOT.BIN for the SD-boot hook.

    python3 mkboot.py app.bin BOOT.BIN [--load 0x20100000] [--entry ADDR]

Writes a 512-byte header (magic IC705SDB, version 1, load address, image size,
entry, CRC-32 of the image, CRC-32 of the header) followed by the image. The
hook loads the file to load - 512 and jumps to the entry. Copy the result to
\\IC-705\\BOOT.BIN on the card.
"""
import argparse
import struct
import sys
import zlib
from pathlib import Path


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("image", type=Path)
    ap.add_argument("out", type=Path)
    ap.add_argument("--load", type=lambda s: int(s, 0), default=0x20100000)
    ap.add_argument("--entry", type=lambda s: int(s, 0), help="default: the load address")
    a = ap.parse_args()
    image = a.image.read_bytes()
    entry = a.load if a.entry is None else a.entry
    if a.load % 512 or not 0x20010200 <= a.load or a.load + len(image) > 0x20800000:
        sys.exit("mkboot: load address must be 512-aligned with the image inside 0x20010200..0x20800000")
    if not a.load <= entry < a.load + len(image) or entry % 4:
        sys.exit("mkboot: entry must be word-aligned inside the image")
    head = struct.pack("<8sIIIII", b"IC705SDB", 1, a.load, len(image), entry, zlib.crc32(image))
    head += struct.pack("<I", zlib.crc32(head))
    a.out.write_bytes(head + bytes(512 - len(head)) + image)
    print(f"{a.out}: {len(image)} bytes at {a.load:#x}, entry {entry:#x}")


if __name__ == "__main__":
    main()
