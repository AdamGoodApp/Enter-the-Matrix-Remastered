"""Copies default.xbe out of an xiso disc image (the game's code, which the Apple build recompiles and links in).
Usage: extract_xbe.py <xiso.iso> <out.xbe>"""
import hashlib, struct, sys

EXPECTED_SHA1 = 'b0c5a9feebef7268e97ba7a32a2b3723785be690'


def find_xbe(f):
    base = next((b for b in (0, 0x18300000) if (f.seek(b + 0x10000), f.read(20))[1] == b'MICROSOFT*XBOX*MEDIA'), None)
    if base is None:
        sys.exit('error: not an xiso disc image (no XDVDFS volume)')
    f.seek(base + 0x10000 + 0x14)
    sector, size = struct.unpack('<II', f.read(8))
    f.seek(base + sector * 2048)
    table = f.read(size)
    todo, seen = [0], set()
    while todo:
        at = todo.pop()
        if at in seen or at + 14 > size:
            continue
        seen.add(at)
        left, right, start, length, attr, name_len = struct.unpack_from('<HHIIBB', table, at)
        if left == 0xFFFF:
            continue
        if left:
            todo.append(left * 4)
        if right:
            todo.append(right * 4)
        name = table[at + 14:at + 14 + name_len].decode('latin-1')
        if not attr & 0x10 and name.lower() == 'default.xbe':
            return base + start * 2048, length
    sys.exit('error: the disc image has no default.xbe in its root folder')


def main(iso, out):
    with open(iso, 'rb') as f:
        offset, length = find_xbe(f)
        f.seek(offset)
        data = f.read(length)
    if len(data) != length:
        sys.exit('error: the disc image ends inside default.xbe')
    sha1 = hashlib.sha1(data).hexdigest()
    if sha1 != EXPECTED_SHA1:
        sys.exit('error: default.xbe has SHA-1 %s, expected %s (Enter the Matrix (USA) (Rev 1))' % (sha1, EXPECTED_SHA1))
    with open(out, 'wb') as o:
        o.write(data)
    print('default.xbe', length, 'bytes, SHA-1', sha1)


if __name__ == '__main__':
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(*sys.argv[1:])
