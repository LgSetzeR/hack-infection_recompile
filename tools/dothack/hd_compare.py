"""compare.py <out.png> <dump dirs;...> <tiers root> key1 key2 ...  : rows of original | sutil | medio | max at 4x display."""
import sys, os, glob
import numpy as np, cv2
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hd_upscale import read_tga

out, dumps, root, keys = sys.argv[1], sys.argv[2].split(';'), sys.argv[3], sys.argv[4:]
files = {}
for d in dumps:
    for f in glob.glob(os.path.join(d, '*.tga')):
        files.setdefault(os.path.basename(f)[:16], f)
CROP = 96  # source pixels shown per row (384 px wide at 4x)
rows = []
for k in keys:
    o = read_tga(files[k])
    h, w = o.shape[:2]
    cw, ch = min(CROP, w), min(CROP, h)
    # the busiest CROP x CROP window
    g = cv2.cvtColor(o[:, :, :3], cv2.COLOR_BGR2GRAY).astype(np.float32)
    e = cv2.boxFilter(np.abs(cv2.Laplacian(g, cv2.CV_32F)), -1, (cw, ch), normalize=True)
    best, by, bx = -1, 0, 0
    for y in range(0, h - ch + 1, 8):
        for x in range(0, w - cw + 1, 8):
            v = e[min(y + ch // 2, h - 1), min(x + cw // 2, w - 1)]
            if v > best: best, by, bx = v, y, x
    def show(img, s):
        im = img[by * s:(by + ch) * s, bx * s:(bx + cw) * s].astype(np.float32)
        im = cv2.resize(im, (cw * 4, ch * 4), interpolation=cv2.INTER_NEAREST if s < 4 else cv2.INTER_AREA)
        if im.shape[2] == 4:
            chk = ((np.indices(im.shape[:2]).sum(0) // 16) % 2 * 60 + 80).astype(np.float32)[..., None]
            a = im[:, :, 3:4] / 255.0
            im = im[:, :, :3] * a + chk * (1 - a)
        return im.astype(np.uint8)
    cells = [show(o, 1)]
    for t in ('sutil', 'medio', 'max'):
        p = glob.glob(os.path.join(root, t, k + '_*.png'))
        if p:
            im = cv2.imread(p[0], cv2.IMREAD_UNCHANGED)
            cells.append(show(im, im.shape[1] // w))
        else:
            cells.append(np.zeros_like(cells[0]))
    sep = np.full((ch * 4, 6, 3), 20, np.uint8)
    row = np.hstack(sum([[c, sep] for c in cells], [])[:-1])
    rows.append(row)
W = max(r.shape[1] for r in rows)
rows = [np.pad(r, ((0, 0), (0, W - r.shape[1]), (0, 0))) for r in rows]
head = np.full((28, W, 3), 25, np.uint8)
for i, t in enumerate(['original', 'singela', 'intermediaria', 'maxima']):
    cv2.putText(head, t, (10 + i * (CROP * 4 + 6), 20), cv2.FONT_HERSHEY_SIMPLEX, 0.6, (230, 230, 230), 1)
body = np.vstack(sum([[r, np.full((6, W, 3), 20, np.uint8)] for r in rows], []))
cv2.imwrite(out, np.vstack([head, body]))
print(out, len(rows), 'rows')
