"""hd_sheet.py <out dir> <dump dir>...: contact sheets (numbered) of the dumped textures not sorted automatically, index.txt
and auto.json (text pages, tiny/flat ones, soft-alpha effects), to write categorias.json for hd_upscale.py."""
import sys, os, glob, json
import numpy as np, cv2
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hd_upscale import read_tga

out_dir = sys.argv[1]
dumps = sys.argv[2:]
files = {}
for d in dumps:
    for f in sorted(glob.glob(os.path.join(d, '*.tga')), key=os.path.getmtime):
        files.setdefault(os.path.basename(f)[:16], f)
os.makedirs(out_dir, exist_ok=True)
info, auto = [], {}
for i, (k, f) in enumerate(files.items()):
    im = read_tga(f)
    h, w = im.shape[:2]
    a = im[:, :, 3]
    name = os.path.basename(f)
    tbp = int(name.split('_tbp')[1].split('_')[0]); psm = name.split('_psm')[1].split('_')[0]
    transp = float((a < 250).mean()); soft = float(((a > 8) & (a < 247)).mean())
    std = float(im[:, :, :3].std())
    cat = None
    if psm == '14' and tbp == 12288 and w == 128 and h == 128: cat = 'texto'
    elif w <= 16 or h <= 16 or std < 4: cat = 'ignorar'
    elif soft > 0.25: cat = 'efeito'
    if cat: auto[k] = cat
    info.append((i, k, f, w, h, psm, tbp, transp, soft, std, cat))
json.dump(auto, open(os.path.join(out_dir, 'auto.json'), 'w'), indent=1)
with open(os.path.join(out_dir, 'index.txt'), 'w') as fo:
    for r in info:
        fo.write('%d %s %dx%d psm%s tbp%d transp%.2f soft%.2f std%.0f %s\n' % (r[0], r[1], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10] or '-'))
# sheets of the ones not decided, 6x5 cells of 200px
todo = [r for r in info if not r[10]]
C, R, S = 6, 5, 200
for p in range(0, len(todo), C * R):
    sheet = np.full((R * (S + 18), C * S, 3), 30, np.uint8)
    for j, r in enumerate(todo[p:p + C * R]):
        im = read_tga(r[2]).astype(np.float32)
        h, w = im.shape[:2]
        sc = S / max(w, h)
        t = cv2.resize(im, (max(1, int(w * sc)), max(1, int(h * sc))), interpolation=cv2.INTER_NEAREST if sc >= 1 else cv2.INTER_AREA)
        chk = ((np.indices(t.shape[:2]).sum(0) // 8) % 2 * 60 + 80).astype(np.float32)[..., None]
        al = t[:, :, 3:4] / 255.0
        t = (t[:, :, :3] * al + chk * (1 - al)).astype(np.uint8)
        y, x = (j // C) * (S + 18), (j % C) * S
        sheet[y + 18:y + 18 + t.shape[0], x:x + t.shape[1]] = t
        cv2.putText(sheet, '%d %dx%d' % (r[0], r[3], r[4]), (x + 2, y + 13), cv2.FONT_HERSHEY_SIMPLEX, 0.42, (0, 255, 255), 1)
    cv2.imwrite(os.path.join(out_dir, 'sheet_%02d.png' % (p // (C * R))), sheet)
print(len(info), 'textures,', len(auto), 'auto,', len(todo), 'to look at')
