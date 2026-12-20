"""Extract an Xbox XDVDFS image (xiso or full redump ISO) to a folder.
Usage: python extract_xiso.py <image.iso> <out_dir> [--list]
"""
import os
import struct
import sys

SECTOR = 2048
MAGIC = b"MICROSOFT*XBOX*MEDIA"
PARTITION_OFFSETS = [0, 0x18300000, 0x0FD90000, 0x02080000]


def find_base(f):
    for base in PARTITION_OFFSETS:
        f.seek(base + 32 * SECTOR)
        if f.read(20) == MAGIC:
            return base
    raise SystemExit("no XDVDFS header found")


def walk(f, base, dir_sector, dir_size, path, out, list_only, stats):
    if dir_size == 0:
        return
    f.seek(base + dir_sector * SECTOR)
    data = f.read(dir_size)
    seen = set()
    stack = [0]
    while stack:
        off = stack.pop()
        if off in seen or off + 14 > len(data):
            continue
        seen.add(off)
        left, right, sector, size, attr, nlen = struct.unpack_from("<HHIIBB", data, off)
        if left == 0xFFFF and right == 0xFFFF and sector == 0xFFFFFFFF:
            continue
        name = data[off + 14: off + 14 + nlen].decode("latin-1")
        if left:
            stack.append(left * 4)
        if right:
            stack.append(right * 4)
        if "/" in name or "\\" in name or name in ("", ".", ".."):
            print("skip bad name", repr(name))
            continue
        rel = os.path.join(path, name)
        if attr & 0x10:
            if not list_only:
                os.makedirs(os.path.join(out, rel), exist_ok=True)
            walk(f, base, sector, size, rel, out, list_only, stats)
        else:
            stats[0] += 1
            stats[1] += size
            if list_only:
                print(f"{size:12d}  {rel}")
                continue
            dst = os.path.join(out, rel)
            pos = f.tell()
            f.seek(base + sector * SECTOR)
            remaining = size
            with open(dst, "wb") as o:
                while remaining:
                    chunk = f.read(min(remaining, 8 << 20))
                    if not chunk:
                        raise SystemExit("short read on " + rel)
                    o.write(chunk)
                    remaining -= len(chunk)
            f.seek(pos)


def main():
    img, out = sys.argv[1], sys.argv[2]
    list_only = "--list" in sys.argv
    with open(img, "rb") as f:
        base = find_base(f)
        f.seek(base + 32 * SECTOR + 20)
        root_sector, root_size = struct.unpack("<II", f.read(8))
        print(f"partition base 0x{base:x}, root sector {root_sector}, size {root_size}")
        os.makedirs(out, exist_ok=True)
        stats = [0, 0]
        walk(f, base, root_sector, root_size, "", out, list_only, stats)
        print(f"{stats[0]} files, {stats[1] / 1e9:.2f} GB")


if __name__ == "__main__":
    main()
