"""upscale_textures.py  (LOCAL (ETM))

Turns dumped game textures into HD replacements. Local use only: dumps and replacements are game data and must never be
committed or released.

  python scripts/upscale_textures.py --dump <exe dir>/textures/dumps --out <exe dir>/textures/replacement
         [--esrgan C:/tools/realesrgan-ncnn-vulkan.exe] [--model realesrgan-x4plus] [--scale 4] [--ui-scale 2]

Input : PNGs written by the game (name WxH_<16 hex hash>_<FMT>.png) and dumps/index.csv. Use PNG dump format.
Output: same file names in --out (the game finds the 16 hex digit hash in the name). Alpha is kept (RGB is upscaled,
        alpha is resized separately). Files already in --out are skipped, so re-runs only do new textures.
Modes : category (index.csv "category" column if present, else guessed from size/format/scene):
        ui/font -> Lanczos only (ESRGAN smears pixel art and glyphs), world -> ESRGAN if --esrgan, else Lanczos+sharpen.
Needs : Pillow (pip install pillow). ESRGAN is optional.
"""
import argparse, csv, os, subprocess, sys, tempfile
from PIL import Image, ImageFilter

def guess_category(name, row):
    if row:
        c = (row.get('category') or '').lower()
        if c in ('ui', 'font', 'world', 'movie'): return c
        scene = (row.get('scene') or '').lower()
        if any(k in scene for k in ('menu', 'hack', 'hud', 'logo', 'intro')): return 'ui'
    w, h = (int(x) for x in name.split('_')[0].split('x'))
    fmt = name.rsplit('_', 1)[-1].rsplit('.', 1)[0].upper()
    if max(w, h) <= 64: return 'ui'  # guess: glyphs, icons, small HUD pieces
    return 'world'

def lanczos(img, s):
    rgba = img.convert('RGBA')
    big = rgba.resize((rgba.width * s, rgba.height * s), Image.LANCZOS)
    return big

def sharp(img):
    r, g, b, a = img.split()
    rgb = Image.merge('RGB', (r, g, b)).filter(ImageFilter.UnsharpMask(radius=1.2, percent=60, threshold=2))
    return Image.merge('RGBA', (*rgb.split(), a))

def esrgan(exe, model, scale, src):
    img = Image.open(src).convert('RGBA')
    with tempfile.TemporaryDirectory() as t:
        rgb, out = os.path.join(t, 'rgb.png'), os.path.join(t, 'out.png')
        img.convert('RGB').save(rgb)
        subprocess.run([exe, '-i', rgb, '-o', out, '-n', model, '-s', str(scale)], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        big = Image.open(out).convert('RGB')
    a = img.getchannel('A').resize(big.size, Image.LANCZOS)
    big.putalpha(a)
    return big

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--dump', required=True); ap.add_argument('--out', required=True)
    ap.add_argument('--esrgan'); ap.add_argument('--model', default='realesrgan-x4plus')
    ap.add_argument('--scale', type=int, default=4); ap.add_argument('--ui-scale', type=int, default=2)
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    rows = {}
    idx = os.path.join(a.dump, 'index.csv')
    if os.path.exists(idx):
        for r in csv.DictReader(open(idx, newline='')): rows[r['hash'].lower()] = r
    done = skipped = 0
    for n in sorted(os.listdir(a.dump)):
        if not n.lower().endswith('.png'): continue
        dst = os.path.join(a.out, n)
        if os.path.exists(dst): skipped += 1; continue
        parts = n.split('_')
        key = next((p for p in parts if len(p) == 16 and all(c in '0123456789abcdefABCDEF' for c in p)), '')
        cat = guess_category(n, rows.get(key.lower()))
        src = os.path.join(a.dump, n)
        try:
            if cat in ('ui', 'font', 'movie') or not a.esrgan:
                out = lanczos(Image.open(src), a.ui_scale if cat != 'world' else a.scale)
                if cat == 'world': out = sharp(out)
            else:
                out = esrgan(a.esrgan, a.model, a.scale, src)
            out.save(dst + '.tmp.png'); os.replace(dst + '.tmp.png', dst); done += 1
        except Exception as e:
            print('fail', n, e, file=sys.stderr)
    print(f'done {done}, skipped {skipped}')

if __name__ == '__main__': main()
