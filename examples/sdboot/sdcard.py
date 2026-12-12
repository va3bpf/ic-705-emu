"""Copy files onto an SD card image for the emulator: into the root
directory, or into a directory of the root.

    python3 sdcard.py card.img app/app.bin=BOOT.BIN [more files ...]
    python3 sdcard.py card.img app/app.bin=IC-705/BOOT.BIN

A missing image is created first: a blank FAT32 card made by ic705_emu.py
(--size MiB, a power of two, default 64). The image must hold a FAT32 file
system in its first MBR partition, as ic705_emu.py and SD card makers format
it. NAME is the 8.3 name on the card (default: the file's own name in upper
case), or DIR/NAME for a file in a directory of the root, made if missing;
a file of that name is replaced. No loop mount or root is needed.
"""

import argparse
import datetime
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ic705_emu import make_sd_card                            # noqa: E402

END = 0x0FFFFFFF


class Fat32:
    def __init__(self, f):
        self.f = f
        mbr = self.read(0, 1)
        part = 0
        if mbr[510:512] == b"\x55\xaa" and mbr[82:87] != b"FAT32":
            for i in range(4):
                entry = mbr[446 + 16 * i:462 + 16 * i]
                if entry[4] in (0x0B, 0x0C):
                    part = struct.unpack_from("<I", entry, 8)[0]
                    break
            else:
                raise ValueError("no FAT32 partition in the MBR")
        boot = self.read(part, 1)
        (bps, self.spc, reserved, fats, entries, _, _, fat16_size) = struct.unpack_from(
            "<HBHBHHBH", boot, 11)
        if bps != 512 or entries or fat16_size or boot[82:87] != b"FAT32":
            raise ValueError("not a FAT32 file system with 512-byte sectors")
        total, self.fat_size = struct.unpack_from("<I", boot, 32)[0], struct.unpack_from(
            "<I", boot, 36)[0]
        self.root = struct.unpack_from("<I", boot, 44)[0]
        self.info_lba = part + struct.unpack_from("<H", boot, 48)[0]
        self.fat_lba = [part + reserved + i * self.fat_size for i in range(fats)]
        self.data_lba = part + reserved + fats * self.fat_size
        self.clusters = (total - (self.data_lba - part)) // self.spc
        fat = self.read(self.fat_lba[0], self.fat_size)
        self.fat = list(struct.unpack_from(f"<{self.clusters + 2}I", fat))
        self.dirty = set()

    def read(self, lba, count):
        self.f.seek(lba * 512)
        return self.f.read(count * 512)

    def write(self, lba, data):
        self.f.seek(lba * 512)
        self.f.write(data)

    def cluster_lba(self, c):
        return self.data_lba + (c - 2) * self.spc

    def set(self, c, value):
        self.fat[c] = (self.fat[c] & 0xF0000000) | value
        self.dirty.add(c * 4 // 512)

    def chain(self, c):
        while 2 <= c < self.clusters + 2:
            yield c
            c = self.fat[c] & 0x0FFFFFFF

    def allocate(self, n):
        free = []
        for c in range(2, self.clusters + 2):
            if not self.fat[c] & 0x0FFFFFFF:
                free.append(c)
                if len(free) == n:
                    break
        else:
            raise ValueError("the card is full")
        for a, b in zip(free, free[1:] + [END]):
            self.set(a, b)
        return free

    def find_dir(self, name83):
        """The first cluster of directory name83 in the root, or None."""
        for c in self.chain(self.root):
            block = self.read(self.cluster_lba(c), self.spc)
            for off in range(0, self.spc * 512, 32):
                if block[off] == 0x00:
                    return None
                if block[off:off + 11] == name83 and block[off + 11] & 0x10:
                    return struct.unpack_from("<H", block, off + 20)[0] << 16 |                         struct.unpack_from("<H", block, off + 26)[0]
        return None

    def mkdir(self, name83, when):
        """Directory name83 in the root, made with "." and ".." if missing;
        its first cluster."""
        found = self.find_dir(name83)
        if found is not None:
            return found
        c = self.allocate(1)[0]
        block = bytearray(self.spc * 512)
        block[0:32] = dir_entry(b".          ", 0x10, c, 0, when)
        block[32:64] = dir_entry(b"..         ", 0x10, 0, 0, when)
        self.write(self.cluster_lba(c), bytes(block))
        self.put(name83, b"", when, entry=dir_entry(name83, 0x10, c, 0, when))
        return c

    def put(self, name83, data, when, directory=None, entry=None):
        size = self.spc * 512
        match = free = None             # (cluster, offset) of a directory entry
        for c in self.chain(directory or self.root):
            block = self.read(self.cluster_lba(c), self.spc)
            for off in range(0, size, 32):
                first = block[off]
                if first in (0x00, 0xE5):
                    free = free or (c, off)
                    if first == 0x00:   # end of the directory
                        break
                elif block[off:off + 11] == name83 and not block[off + 11] & 0x18:
                    match = (c, off)    # replace this file: free its clusters
                    old = struct.unpack_from("<H", block, off + 20)[0] << 16 | \
                        struct.unpack_from("<H", block, off + 26)[0]
                    for k in list(self.chain(old)):
                        self.set(k, 0)
            else:
                continue
            break
        slot = match or free
        if slot is None:                # the root directory is full: grow it
            last = list(self.chain(directory or self.root))[-1]
            new = self.allocate(1)[0]
            self.set(last, new)
            self.write(self.cluster_lba(new), bytes(size))
            slot = (new, 0)

        if entry is None:
            clusters = self.allocate(-(-len(data) // size)) if data else []
            for i, c in enumerate(clusters):
                chunk = data[i * size:(i + 1) * size]
                self.write(self.cluster_lba(c), chunk + bytes(-len(chunk) % 512))
            entry = dir_entry(name83, 0x20, clusters[0] if clusters else 0, len(data), when)
        c, off = slot
        block = bytearray(self.read(self.cluster_lba(c), self.spc))
        block[off:off + 32] = entry
        self.write(self.cluster_lba(c), bytes(block))

    def flush(self):
        raw = struct.pack(f"<{len(self.fat)}I", *self.fat)
        for sector in sorted(self.dirty):
            chunk = raw[sector * 512:(sector + 1) * 512]
            chunk += bytes(512 - len(chunk))
            for lba in self.fat_lba:
                self.write(lba + sector, chunk)
        info = bytearray(self.read(self.info_lba, 1))
        if info[0:4] == b"RRaA":        # free count and next free: unknown now
            info[488:496] = b"\xff" * 8
            self.write(self.info_lba, bytes(info))


def dir_entry(name83, attr, first, size, when):
    date = (when.year - 1980) << 9 | when.month << 5 | when.day
    time = when.hour << 11 | when.minute << 5 | when.second // 2
    return struct.pack("<11sBBBHHHHHHHI", name83, attr, 0, 0, time, date, date,
                       first >> 16, time, date, first & 0xFFFF, size)


def name83(name):
    stem, _, ext = name.upper().rpartition(".") if "." in name else (name.upper(), "", "")
    if not stem or len(stem) > 8 or len(ext) > 3 or any(c in stem + ext for c in ' "*+,/:;<=>?[\\]|'):
        raise ValueError(f"{name}: not an 8.3 name")
    return stem.ljust(8).encode("ascii") + ext.ljust(3).encode("ascii")


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("image", type=Path)
    parser.add_argument("files", nargs="*", metavar="FILE[=NAME]")
    parser.add_argument("--size", type=int, default=64, help="MiB, for a new image")
    args = parser.parse_args()
    try:
        if not args.image.exists():
            if args.size < 64 or args.size & (args.size - 1):
                raise ValueError("--size must be a power of two, at least 64")
            make_sd_card(args.image, args.size << 20)
            print(f"created {args.image}, {args.size} MiB FAT32")
        with args.image.open("r+b") as f:
            card = Fat32(f)
            for item in args.files:
                path, _, target = item.partition("=")
                target = (target or Path(path).name).upper()
                data = Path(path).read_bytes()
                now = datetime.datetime.now()
                folder, _, name = target.rpartition("/")
                directory = card.mkdir(name83(folder), now) if folder else None
                card.put(name83(name), data, now, directory)
                print(f"{path} -> {target}, {len(data)} bytes")
            card.flush()
    except (OSError, ValueError) as error:
        sys.exit(f"sdcard: {error}")


if __name__ == "__main__":
    main()
