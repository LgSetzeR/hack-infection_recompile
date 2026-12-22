"""HD version of the game's own font sheet (xasc00, 256x256 4-bit): HP/SP, levels, money, damage numbers.

Every letter there is a few texels of pure ink, so nothing has to be guessed: neighbouring ink texels are joined with
round strokes (a diagonal only where no straight way joins the two, so corners stay corners), drawn 16 times larger and
averaged down to 4 times. Letters with an outline or a shadow (the two sets at the bottom) get it as separate layers:
each darker shade is drawn first, the white on top.

usage: hd_font_sheet.py SHEET.tga OUT.png [--stroke 1.0]
"""
import argparse, os, sys

import cv2
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import hd_upscale as H  # noqa: E402

SCALE, OVER = 4, 4  # final size, and how much larger the strokes are drawn


def strokes(ink, width):
    """Coverage 0..1 at SCALE times the size of a boolean ink mask."""
    f = SCALE * OVER
    h, w = ink.shape
    big = np.zeros((h * f, w * f), np.uint8)
    thick = max(1, int(round(width * f)))
    at = lambda y, x: (x * f + f // 2, y * f + f // 2)
    on = lambda y, x: 0 <= y < h and 0 <= x < w and ink[y, x]
    for y, x in zip(*np.nonzero(ink)):
        cv2.circle(big, at(y, x), thick // 2, 255, -1)
        for dy, dx in ((0, 1), (1, 0), (1, 1), (1, -1)):
            if on(y + dy, x + dx) and not (dy and dx and (on(y + dy, x) or on(y, x + dx))):
                cv2.line(big, at(y, x), at(y + dy, x + dx), 255, thick)
        if on(y, x + 1) and on(y + 1, x) and on(y + 1, x + 1):  # a solid 2x2 block has no hole in it
            cv2.rectangle(big, at(y, x), at(y + 1, x + 1), 255, -1)
    return cv2.resize(big, (w * SCALE, h * SCALE), interpolation=cv2.INTER_AREA).astype(np.float32) / 255


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('sheet')
    ap.add_argument('out')
    ap.add_argument('--stroke', type=float, default=1.0)
    a = ap.parse_args()
    img = H.read_tga(a.sheet)
    rgba = img.astype(np.float32)
    h, w = img.shape[:2]
    out = np.zeros((h * SCALE, w * SCALE, 4), np.float32)  # premultiplied
    shades = sorted({tuple(c) for c in img.reshape(-1, 4) if c[3] > 0}, key=lambda c: int(c[0]) + int(c[1]) + int(c[2]))
    print('shades', shades)
    lum = rgba[..., :3].sum(axis=2)
    for shade in shades:
        # A shade lies under everything brighter: its shape includes them, so no gap shows between the layers.
        ink = (img[..., 3] > 0) & (lum >= sum(map(int, shade[:3])))
        cover = strokes(ink, a.stroke)[..., None]
        colour = np.array([*shade[:3], 255], np.float32) * (shade[3] / 255.0)
        out = out * (1 - cover) + colour * cover
    alpha = out[..., 3:4]
    rgb = np.where(alpha > 0, out[..., :3] * 255.0 / np.maximum(alpha, 1e-3), 255.0 if len(shades) == 1 else 0.0)
    result = np.concatenate([rgb, alpha], axis=2)
    cv2.imwrite(a.out, np.clip(result, 0, 255).round().astype(np.uint8))


if __name__ == '__main__':
    main()
