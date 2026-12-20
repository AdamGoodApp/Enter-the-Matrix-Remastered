r"""verify_hd_pack.py (LOCAL (ETM)): checks textures\\replacement against textures\\dumps.
Every result must be 2x or 4x its source, keep alpha variation when the source had it, and not be all black
(unless the source is). usage: python scripts/verify_hd_pack.py [--dump DIR] [--out DIR]"""
import argparse, os, re, sys
import numpy as np
from PIL import Image
R = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
b = os.path.join(R, "game", "out", "build", "release", "textures")
ap = argparse.ArgumentParser(); ap.add_argument("--dump", default=os.path.join(b, "dumps")); ap.add_argument("--out", default=os.path.join(b, "replacement"))
a = ap.parse_args()
H = re.compile(r"_([0-9a-fA-F]{16})_"); src = {}
for f in os.listdir(a.dump):
    m = H.search(f)
    if m and f.lower().endswith(".png"): src[m.group(1).lower()] = f
bad = n = 0
for f in sorted(os.listdir(a.out)):
    m = H.search(f)
    if not m or not f.lower().endswith(".png"): continue
    n += 1; s = src.get(m.group(1).lower()); errs = []
    if not s: errs.append("no source dump"); 
    else:
        S = Image.open(os.path.join(a.dump, s)).convert("RGBA"); U = Image.open(os.path.join(a.out, f)).convert("RGBA")
        k = U.width / S.width
        if k not in (2, 4) or U.height != S.height * k: errs.append("size %s vs %s" % (U.size, S.size))
        sa, ua = np.array(S)[..., 3], np.array(U)[..., 3]
        if sa.min() != sa.max() and ua.min() == ua.max(): errs.append("alpha lost")
        if sa.min() == sa.max() and ua.min() != ua.max(): errs.append("alpha invented")
        if np.array(S)[..., :3].max() > 8 and np.array(U)[..., :3].max() <= 8: errs.append("all black")
    if errs: bad += 1; print("BAD", f, "; ".join(errs))
print("%d checked, %d bad" % (n, bad)); sys.exit(1 if bad else 0)
