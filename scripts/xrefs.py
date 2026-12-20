"""Find direct call/jmp rel32 sites and absolute references to an address. Usage: xrefs.py <xbe> <va_hex>"""
import struct, sys
d = open(sys.argv[1], "rb").read(); tgt = int(sys.argv[2], 16)
nsec, secva = struct.unpack_from("<II", d, 0x11C); o = secva - 0x10000
for _ in range(nsec):
    fl, va, vs, ra, rs, nm = struct.unpack_from("<IIIIII", d, o); o += 56
    name = d[nm - 0x10000:nm - 0x10000 + 12].split(b"\0")[0].decode()
    sec = d[ra:ra + rs]
    for i in range(len(sec) - 5):
        if sec[i] in (0xE8, 0xE9) and va + i + 5 + struct.unpack_from("<i", sec, i + 1)[0] == tgt:
            print(f"{name:8} {'call' if sec[i]==0xE8 else 'jmp '} at {va+i:08X}")
    p = struct.pack("<I", tgt); j = sec.find(p)
    while j >= 0:
        print(f"{name:8} abs  at {va+j:08X}"); j = sec.find(p, j + 1)
