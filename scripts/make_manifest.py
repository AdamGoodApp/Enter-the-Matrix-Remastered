"""Writes game/src/common/game_manifest.cpp: path, size and the first 8 bytes of SHA-1 of every file on the disc image.
No game data, only fingerprints: the launcher's integrity check compares a player's copy with them.
Usage: make_manifest.py <xiso.iso> <out.cpp>"""
import hashlib, struct, sys

def main(iso, out):
    f = open(iso, 'rb')
    base = next(b for b in (0, 0x18300000) if (f.seek(b + 0x10000), f.read(20))[1] == b'MICROSOFT*XBOX*MEDIA')
    f.seek(base + 0x10000 + 0x14)
    sector, size = struct.unpack('<II', f.read(8))
    files = []
    def walk(sector, size, prefix):
        if not size: return
        f.seek(base + sector * 2048); t = f.read(size); todo = [0]; seen = set()
        while todo:
            at = todo.pop()
            if at in seen or at + 14 > size: continue
            seen.add(at)
            l, r, s, n, attr, ln = struct.unpack_from('<HHIIBB', t, at)
            if l == 0xFFFF: continue
            if l: todo.append(l * 4)
            if r: todo.append(r * 4)
            name = prefix + t[at + 14:at + 14 + ln].decode('latin-1')
            if attr & 0x10: walk(s, n, name + '\\')
            else: files.append((name, s, n))
    walk(sector, size, '')
    files.sort(key=lambda x: x[1])
    rows, total = [], 0
    for name, s, n in files:
        f.seek(base + s * 2048); h = hashlib.sha1(); left = n
        while left:
            b = f.read(min(left, 4 << 20)); assert b; h.update(b); left -= len(b)
        rows.append('    {"%s", %uu, 0x%sull},' % (name.replace('\\', '\\\\'), n, h.hexdigest()[:16])); total += n
    with open(out, 'w', newline='\n') as o:
        o.write('// Written by scripts/make_manifest.py from Enter the Matrix (USA) (Rev 1), original Xbox, title 49470022.\n'
                '// Fingerprints only (path, size, first 8 bytes of SHA-1), in disc order: %d files, %d bytes.\n'
                '#include "app/game_setup.h"\n\nnamespace app {\n\nextern const DiscFile kDiscFiles[] = {\n' % (len(rows), total)
                + '\n'.join(rows) + '\n};\nextern const size_t kDiscFileCount = sizeof(kDiscFiles) / sizeof(kDiscFiles[0]);\n\n}  // namespace app\n')
    print(len(rows), 'files', total, 'bytes')
main(*sys.argv[1:])
