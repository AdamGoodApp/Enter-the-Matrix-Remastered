"""Disassemble default.xbe at a virtual address.
Usage: python xbe_dis.py (renamed from dis.py 2026-12-17, LOCAL (ETM) QA: it shadowed the stdlib dis module) <xbe> <va_hex> [max_insns=80] [--stop-ret]
"""
import struct
import sys

import capstone


def load(path):
    d = open(path, "rb").read()
    base = struct.unpack_from("<I", d, 0x104)[0]
    nsec, secva = struct.unpack_from("<II", d, 0x11C)
    secs = []
    o = secva - base
    for _ in range(nsec):
        fl, va, vs, ra, rs, nm = struct.unpack_from("<IIIIII", d, o)
        secs.append((va, vs, ra, rs))
        o += 56
    return d, secs


def read(d, secs, va, n):
    for sva, vs, ra, rs in secs:
        if sva <= va < sva + vs:
            off = va - sva
            return d[ra + off: ra + min(rs, off + n)]
    raise SystemExit(f"0x{va:x} not in any section")


def main():
    path, va = sys.argv[1], int(sys.argv[2], 16)
    n = int(sys.argv[3]) if len(sys.argv) > 3 and not sys.argv[3].startswith("-") else 80
    stop = "--stop-ret" in sys.argv
    d, secs = load(path)
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    code = read(d, secs, va, n * 16)
    for i, ins in enumerate(md.disasm(code, va)):
        print(f"{ins.address:08X}  {ins.bytes.hex():<20} {ins.mnemonic} {ins.op_str}")
        if i + 1 >= n or (stop and ins.mnemonic in ("ret", "retn")):
            break


if __name__ == "__main__":
    main()
