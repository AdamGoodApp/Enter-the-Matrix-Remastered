r"""extract_textures.py  (LOCAL (ETM)) - every texture straight from the game's own files, no playing needed.

  python -P scripts/extract_textures.py            save the ones textures\dumps lacks (existing files are never touched)
  python -P scripts/extract_textures.py --aliases  also (re)write textures\replacement\aliases.txt

Names match the dumper's (gpu/texturedumper.cpp Key), so scripts/etm_upscale.py and the pack work unchanged. Local use only:
never commit or release dumps. File layouts: research/texture_extract.md.
"""
import argparse, io, os, re, struct, sys
import numpy as np
from PIL import Image
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ASSETS = os.path.join(ROOT, "game", "assets"); TEX = os.path.join(ROOT, "game", "out", "build", "release", "textures")
FMT = {1: "AL8", 6: "A8R8G8B8", 12: "DXT1", 14: "DXT3", 15: "DXT5"}
P2 = {1 << i for i in range(2, 12)}
JUNK = ("swat_suv_c5", "PPlant_Repairman_lp02")  # leftover models whose texture data is noise on the disc
M = (1 << 64) - 1; K0, K1 = 0x9E3779B97F4A7C15, 0xE7037ED1A0B428DB
SKIP, TAIL_MIN = 16, 128  # kTailSkip, kTailMin

def mix(a, b): r = a * b; return (r & M) ^ (r >> 64)
def fnhash(b, h=1469598103934665603):
    n = len(b); s = h ^ K0; w = struct.unpack("<%dQ" % (n // 16 * 2), b[:n // 16 * 16])
    for i in range(0, len(w), 2): r = (w[i] ^ K1) * (w[i + 1] ^ s); s = (r & M) ^ (r >> 64)
    r = n % 16
    if r:
        t = b[n - r:]
        x, y = (int.from_bytes(t[:8], "little"), int.from_bytes(b[n - 8:], "little")) if r >= 8 else (int.from_bytes(t, "little"), 0)
        s = mix(x ^ K1, y ^ s ^ r)
    return mix(s ^ K0, n ^ K1)
def key(raw, f, w, h): return fnhash(raw, fnhash(struct.pack("<3I", f, w, h))) or 1
def size(f, w, h):
    if f == 1: return w * h
    if f == 6: return w * h * 4
    return ((w + 3) // 4) * ((h + 3) // 4) * (8 if f == 12 else 16)

def level(d):  # .3d2_42: runs of 0x50-byte records (w, h, format, bytes with mips), the pixels right behind the last one
    L = len(d); hit = set()
    for m in re.finditer(rb"[\x01\x06\x0c\x0e\x0f]\0\0\0", d):
        o = q = m.start() - 8; rec = []
        if o < 0 or o in hit: continue
        while q + 16 <= L:
            w, h, f, s = struct.unpack_from("<4I", d, q)
            if not (w in P2 and h in P2 and f in FMT and size(f, w, h) <= s <= size(f, w, h) * 1.4 + 64): break
            rec.append((w, h, f, s)); hit.add(q); q += 0x50
        p = q - 0x50 + 0x38
        if rec and p + sum(r[3] for r in rec) <= L:
            for w, h, f, s in rec: yield p, w, h, f; p += s
def wad(d):    # effects .wad: 0x400 records of 32 bytes at 0x20, pixels from 0x8020
    for i in range(0x400):
        if 0x40 + i * 32 > len(d): break
        o, w, h, _, _, f, s, _ = struct.unpack_from("<8I", d, 0x20 + i * 32)
        if w in P2 and h in P2 and f in FMT and 0x8020 + o + size(f, w, h) <= len(d): yield 0x8020 + o, w, h, f
def dcx(d):    # models: count at 0x2c, 0x40-byte records at 0x60 (name, w, h, 4 = DXT1 / 5 = DXT5, bytes), then the pixels
    n = struct.unpack_from("<I", d, 0x2C)[0]; p = 0x60 + n * 64
    if p > len(d): return
    for i in range(n):
        o = 0x60 + i * 64; w, h = struct.unpack_from("<2I", d, o + 32); f = {4: 12, 5: 15}.get(d[o + 40])
        if w not in P2 or h not in P2 or not f or p + size(f, w, h) > len(d): return
        yield p, w, h, f; p += struct.unpack_from("<I", d, o + 44)[0]

def swizzle(w, h):
    x = np.arange(w)[None, :]; y = np.arange(h)[:, None]; r = np.zeros((h, w), np.int64); p = 0
    for i in range(12):
        if (1 << i) < w: r |= ((x >> i) & 1) << p; p += 1
        if (1 << i) < h: r |= ((y >> i) & 1) << p; p += 1
    return r
def decode(w, h, f, raw):
    if f == 1: l = np.frombuffer(raw, np.uint8)[swizzle(w, h)]; return np.dstack([l, l, l, l])
    if f == 6: return np.frombuffer(raw, np.uint8).reshape(-1, 4)[swizzle(w, h)][:, :, [2, 1, 0, 3]]
    b = bytearray(128); b[:4] = b"DDS "; struct.pack_into("<7I", b, 4, 124, 0x1007, h, w, len(raw), 0, 1)
    struct.pack_into("<II", b, 76, 32, 4); b[84:88] = FMT[f].encode(); struct.pack_into("<I", b, 108, 0x1000)
    return np.array(Image.open(io.BytesIO(bytes(b) + raw)).convert("RGBA"))

def textures():
    """unique (w, h, format, raw)"""
    seen = set()
    for dp, _, fs in os.walk(ASSETS):
        for fn in sorted(fs):
            fun = {"3d2_42": level, "wad": wad, "dcx": dcx}.get(fn.rsplit(".", 1)[-1].lower())
            if not fun or fn == "aunew.WAD" or "Sound" in dp or any(j in fn for j in JUNK): continue
            d = open(os.path.join(dp, fn), "rb").read()
            for o, w, h, f in fun(d):
                t = (w, h, f, d[o:o + size(f, w, h)])
                if t not in seen: seen.add(t); yield t

def main():
    ap = argparse.ArgumentParser(); ap.add_argument("--aliases", action="store_true"); a = ap.parse_args()
    dumps, pack = os.path.join(TEX, "dumps"), os.path.join(TEX, "replacement"); os.makedirs(dumps, exist_ok=True)
    have = {n.split("_")[1].lower() for n in os.listdir(dumps) if n.endswith(".png")}; saved = total = 0; alias = {}
    with open(os.path.join(dumps, "index.csv"), "a", newline="\n") as ix:
        if not ix.tell(): ix.write("hash,w,h,format,mips,first_seen_s,scene\n")
        for w, h, f, raw in textures():
            k = "%016x" % key(raw, f, w, h); total += 1
            if a.aliases and len(raw) >= TAIL_MIN: alias.setdefault("%016x" % fnhash(raw[SKIP:], fnhash(struct.pack("<3I", f, w, h))), k)
            if k in have: continue
            Image.fromarray(decode(w, h, f, raw).copy()).save(os.path.join(dumps, "%dx%d_%s_%s.png" % (w, h, k, FMT[f])))
            ix.write("%s,%d,%d,%s,1,0.0,asset\n" % (k, w, h, FMT[f])); have.add(k); saved += 1
    print("%d textures in the game files, %d new ones saved" % (total, saved))
    if a.aliases:
        with open(os.path.join(pack, "aliases.txt"), "w", newline="\n") as o: o.writelines("%s %s\n" % i for i in sorted(alias.items()))
        print("%d tail keys" % len(alias))
if __name__ == "__main__": main()
