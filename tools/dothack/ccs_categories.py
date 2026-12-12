"""Category for every texture extracted by ccs_textures.py, from the file it came from and simple image statistics.

Keys already in CATS_JSON keep their category (hand-checked ones win). usage: ccs_categories.py EXTRACT_DIR CATS_JSON
"""
import glob, json, os, re, sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hd_upscale import read_tga  # noqa: E402

RULES = [  # (file name pattern, category), first match wins
    (r'^(xwin|xasc|xcontrol|xallow|xnote|framebuf|xnoize)', 'hud'),  # window/font atlases: stretched texel by texel
    (r'^xddn_', 'interface'),  # desktop news pages: UltraSharp keeps the small print clean
    (r'^(particle|field_eff|xeffect|drain|over|wat)', 'efeito'),
    (r'^bg_', 'ceu'),
    (r'^(sd|se\d|town|field|xg|cthb|t\d)', 'cenario'),
    (r'^(c|e|aur|inu)', 'personagem'),
    (r'', 'interface'),
]


def main():
    src, cats_path = sys.argv[1], sys.argv[2]
    cats = json.load(open(cats_path))
    added = {}
    for line in open(os.path.join(src, 'index.tsv')):
        if not line.strip():
            continue
        key, base = line.split('\t')[:2]
        if key in cats:
            continue
        f = glob.glob(os.path.join(src, key + '_*.tga'))[0]
        im = read_tga(f)
        a = im[:, :, 3]
        h, w = a.shape
        soft = float(((a > 8) & (a < 247)).mean())
        if w <= 16 or h <= 16 or float(im[:, :, :3].std()) < 4:
            cat = 'ignorar'
        elif soft > 0.25:
            cat = 'efeito'
        else:
            cat = next(c for p, c in RULES if re.match(p, base))
        cats[key] = added[key] = cat
    json.dump(cats, open(cats_path, 'w'), indent=1)
    count = {}
    for c in added.values():
        count[c] = count.get(c, 0) + 1
    print(len(added), 'new keys:', count)


if __name__ == '__main__':
    main()
