"""HD versions of HUD/window atlases that are safe to draw the way the game draws them.

The game samples these atlases point-sampled, sprite by sprite, and stretches some sprites (a 14x14 window body drawn
406x16). Upscaling the atlas as one picture mixes each sprite with its neighbour (thin lines at sprite edges) and puts
detail inside texels that a stretch turns into bands. So, from the rectangles the game really draws (PS2X_HD_UVLOG log):
  1. every rectangle is upscaled alone, its border padded with its own edge texels, largest first, so small sprites win;
  2. along an axis where a rectangle is drawn more than STRETCH times its size, each texel is made uniform.
Texels no logged rectangle covers keep the whole-atlas upscale.

usage: hd_hud_atlas.py UVLOG DUMP_DIR [DUMP_DIR...] --cats categorias.json --models DIR --out DIR
"""
import argparse, collections, glob, json, os, sys

import cv2
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import hd_upscale as H  # noqa: E402

STRETCH = 1.5
PAD = 4


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('uvlog')
    ap.add_argument('dump', nargs='+')
    ap.add_argument('--cats', required=True)
    ap.add_argument('--models', required=True)
    ap.add_argument('--out', required=True)
    a = ap.parse_args()
    cats = json.load(open(a.cats))
    rects = collections.defaultdict(dict)  # key -> (x0,y0,x1,y1) -> [max stretch x, max stretch y]
    for line in open(a.uvlog):
        p = line.split()
        if len(p) < 9 or p[0] != '[uv]':
            continue
        key, (x0, y0, x1, y1, sw, sh) = p[1], map(int, p[2:8])
        if x1 < x0 or y1 < y0:
            continue
        r = rects[key].setdefault((x0, y0, x1, y1), [0.0, 0.0])
        r[0] = max(r[0], sw / (x1 - x0 + 1))
        r[1] = max(r[1], sh / (y1 - y0 + 1))
    files = {}
    for d in a.dump:
        for f in glob.glob(os.path.join(d, '*.tga')):
            files.setdefault(os.path.basename(f)[:16], f)
    up = H.Upscaler(a.models)
    for key, rs in sorted(rects.items()):
        if cats.get(key) != 'hud' or key not in files:
            continue
        img = H.read_tga(files[key])
        h, w = img.shape[:2]
        s = 4
        out = H.upscale(up, img, 'interface', 'max')
        for (x0, y0, x1, y1), st in sorted(rs.items(), key=lambda kv: -(kv[0][2] - kv[0][0] + 1) * (kv[0][3] - kv[0][1] + 1)):
            x1, y1 = min(x1, w - 1), min(y1, h - 1)
            crop = cv2.copyMakeBorder(np.ascontiguousarray(img[y0:y1 + 1, x0:x1 + 1]), PAD, PAD, PAD, PAD, cv2.BORDER_REPLICATE)
            hd = H.upscale(up, crop, 'interface', 'max')[PAD * s:-PAD * s, PAD * s:-PAD * s]
            out[y0 * s:(y1 + 1) * s, x0 * s:(x1 + 1) * s] = hd
        for (x0, y0, x1, y1), (sx, sy) in rs.items():
            x1, y1 = min(x1, w - 1), min(y1, h - 1)
            reg = out[y0 * s:(y1 + 1) * s, x0 * s:(x1 + 1) * s].astype(np.float32)
            rh, rw = reg.shape[:2]
            if sx > STRETCH:  # each texel column uniform across its s HD columns
                reg = np.repeat(reg.reshape(rh, rw // s, s, 4).mean(axis=2), s, axis=1)
            if sy > STRETCH:
                reg = np.repeat(reg.reshape(rh // s, s, rw, 4).mean(axis=1), s, axis=0)
            out[y0 * s:(y1 + 1) * s, x0 * s:(x1 + 1) * s] = (reg + 0.5).astype(np.uint8)
        dst = os.path.join(a.out, f'{key}_hud.png')
        with open(dst + '.part', 'wb') as fo:
            fo.write(cv2.imencode('.png', out)[1].tobytes())
        os.replace(dst + '.part', dst)
        print(key, len(rs), 'rects,', sum(1 for v in rs.values() if max(v) > STRETCH), 'stretched')


if __name__ == '__main__':
    main()
