"""Upscales the textures extracted with PS2X_TEX_DUMP into a PS2X_HD_TEXTURES folder.

Run it with chaiNNer's Python (it has torch with CUDA, spandrel and OpenCV):
  "%APPDATA%\\chaiNNer\\python\\python\\python.exe" hd_upscale.py --dump <dir> [--dump <dir>...]
      --cats categorias.json --models <dir> --tier sutil|medio|max --out <dir> [--only cenario,rosto] [--limit N]

categorias.json maps a texture key (the 16 hex digits the dump file starts with) to a category, see CATS below.
Each tier keeps the original look to a different degree:
  sutil  2x, the AI result mixed lightly into a plain resize: cleaner edges, same texture.
  medio  4x, lighter models, mixed with the plain resize.
  max    4x, the strongest model for the category, unmixed.
In every tier the colours are pulled back to the original's (the result, scaled down, matches the original), so a
model never shifts hues or contrast, which is most of what makes an upscale look "AI".
"""
import argparse, glob, json, os, sys, time
import numpy as np
import cv2
import torch
from spandrel import ModelLoader

# category -> tier -> (model file, AI weight in the mix, output scale). None: left out (the game keeps its own).
CATS = {
    # Walls, floors, ground: tile, so they are padded with their own opposite edge.
    'cenario':    {'max': ('4x-PBRify_UpscalerV4.pth', 1.0, 4), 'medio': ('4x-PBRify_RPLKSRd_V3.pth', 0.7, 4), 'sutil': ('4x-PBRify_RPLKSRd_V3.pth', 0.45, 2)},
    # Clothes, armour, weapons, props.
    'personagem': {'max': ('4x-UltraSharpV2.safetensors', 1.0, 4), 'medio': ('4x-UltraSharpV2_Lite.safetensors', 0.7, 4), 'sutil': ('4x-UltraSharpV2_Lite.safetensors', 0.45, 2)},
    # Faces and eyes: a model invents the most here, so it is mixed in even at the top tier.
    'rosto':      {'max': ('4x-UltraSharpV2.safetensors', 0.8, 4), 'medio': ('4x-UltraSharpV2_Lite.safetensors', 0.55, 4), 'sutil': ('4x-UltraSharpV2_Lite.safetensors', 0.35, 2)},
    # Sky and big painted backgrounds: smooth gradients, also tile horizontally.
    'ceu':        {'max': ('4x-UltraSharpV2.safetensors', 0.85, 4), 'medio': ('4x-UltraSharpV2_Lite.safetensors', 0.6, 4), 'sutil': ('4x-UltraSharpV2_Lite.safetensors', 0.35, 2)},
    # Menus, windows, portraits, 2D art.
    'interface':  {'max': ('4x-UltraSharpV2.safetensors', 1.0, 4), 'medio': ('4x-UltraSharpV2_Lite.safetensors', 0.7, 4), 'sutil': ('4x-UltraSharpV2_Lite.safetensors', 0.45, 2)},
    # Small icons and pixel-drawn HUD parts: a pixel-art model keeps the hard edges.
    'pixel':      {'max': ('4x-NXbrz.pth', 1.0, 4), 'medio': ('4x-NXbrz.pth', 0.75, 4), 'sutil': ('4x-NXbrz.pth', 0.5, 2)},
    # HUD and map atlases: the game stretches a texel or two of them across windows and frames, so any change inside a
    # texel shows as bands and lines (seen on the dialog box and around the field map). The model is used only where a
    # texel differs from its neighbours (outlines, letters, icons); flat runs keep the game's own bilinear look, which
    # is constant along the run, so a stretched strip stays as it was (see hud_flat).
    'hud':        {'max': ('4x-UltraSharpV2.safetensors', 1.0, 4), 'medio': ('4x-UltraSharpV2_Lite.safetensors', 0.7, 4), 'sutil': ('4x-UltraSharpV2_Lite.safetensors', 0.45, 2)},
    # Glows, particles, gradients, text pages, render targets: left alone.
    'efeito': None, 'texto': None, 'ignorar': None,
}
TILING = {'cenario', 'ceu'}


def read_tga(path):
    with open(path, 'rb') as f:
        d = f.read()
    w, h = d[12] | d[13] << 8, d[14] | d[15] << 8
    px = np.frombuffer(d, np.uint8, w * h * 4, 18 + d[0]).reshape(h, w, 4)  # B G R A, top-left origin
    if not (d[17] & 0x20):
        px = px[::-1]
    return np.ascontiguousarray(px)


class Upscaler:
    def __init__(self, model_dir):
        self.dir, self.models = model_dir, {}

    def model(self, name):
        if name not in self.models:
            m = ModelLoader().load_from_file(os.path.join(self.dir, name)).cuda().eval()
            if m.supports_half:
                m.model.half()
            self.models[name] = m
        return self.models[name]

    @torch.no_grad()
    def run(self, name, rgb, tile=192, overlap=16):
        """rgb float32 HxWx3 in 0..1 -> 4x, tiled so big textures fit in 8 GB."""
        m = self.model(name)
        dt = torch.half if m.supports_half else torch.float32
        h, w = rgb.shape[:2]
        s = m.scale
        out = np.zeros((h * s, w * s, 3), np.float32)
        x = torch.from_numpy(rgb).permute(2, 0, 1)[None].cuda().to(dt)
        step = tile - 2 * overlap
        for y0 in range(0, h, step):
            for x0 in range(0, w, step):
                ya, xa = max(y0 - overlap, 0), max(x0 - overlap, 0)
                yb, xb = min(y0 + step + overlap, h), min(x0 + step + overlap, w)
                y = m(x[:, :, ya:yb, xa:xb]).float().clamp(0, 1)[0].permute(1, 2, 0).cpu().numpy()
                cy, cx = (y0 - ya) * s, (x0 - xa) * s
                ch, cw = (min(y0 + step, h) - y0) * s, (min(x0 + step, w) - x0) * s
                out[y0 * s:y0 * s + ch, x0 * s:x0 * s + cw] = y[cy:cy + ch, cx:cx + cw]
        return out


def fill_transparent(rgb, alpha):
    """Colour under fully transparent pixels taken from their neighbours, so no dark fringe bleeds in when scaled."""
    hole = (alpha < 8).astype(np.uint8)
    if not hole.any() or hole.all():
        return rgb
    return cv2.inpaint(rgb, hole, 3, cv2.INPAINT_TELEA)


def hud_flat(img, scale, tol=2):
    """HD-size mask of texels equal (RGBA, within tol) to both neighbours along x or along y: a run the game may stretch."""
    a = img.astype(np.int16)
    p = np.pad(a, ((1, 1), (1, 1), (0, 0)), mode='edge')
    same = lambda b: (np.abs(a - b).max(axis=2) <= tol)
    run_x = same(p[1:-1, :-2]) & same(p[1:-1, 2:])
    run_y = same(p[:-2, 1:-1]) & same(p[2:, 1:-1])
    m = (run_x | run_y).astype(np.uint8)
    return cv2.resize(m, (img.shape[1] * scale, img.shape[0] * scale), interpolation=cv2.INTER_NEAREST).astype(bool)


def upscale(up, img, cat, tier):
    model, weight, scale = CATS[cat][tier]
    bgr, alpha = img[:, :, :3], img[:, :, 3]
    opaque = alpha.min() >= 250
    if not opaque:
        bgr = fill_transparent(np.ascontiguousarray(bgr), alpha)
    h, w = bgr.shape[:2]
    pad = min(8, h // 2, w // 2)
    mode = cv2.BORDER_WRAP if cat in TILING else cv2.BORDER_REFLECT_101
    src = cv2.copyMakeBorder(bgr, pad, pad, pad, pad, mode)
    rgb = cv2.cvtColor(src, cv2.COLOR_BGR2RGB).astype(np.float32) / 255.0
    ai = up.run(model, rgb)[pad * 4:(pad + h) * 4, pad * 4:(pad + w) * 4]
    ai = cv2.cvtColor(ai, cv2.COLOR_RGB2BGR)
    W, H = w * scale, h * scale
    if scale != 4:
        ai = cv2.resize(ai, (W, H), interpolation=cv2.INTER_AREA)
    plain = cv2.resize(cv2.copyMakeBorder(bgr, pad, pad, pad, pad, mode).astype(np.float32) / 255.0,
                       ((w + 2 * pad) * scale, (h + 2 * pad) * scale), interpolation=cv2.INTER_LANCZOS4)
    plain = plain[pad * scale:(pad + h) * scale, pad * scale:(pad + w) * scale]
    out = weight * ai + (1.0 - weight) * plain
    # Colours back to the original's: whatever the result, scaled down, differs from the original is put back
    # (spread smoothly), which keeps the details the model added but not its hue or contrast drift.
    orig = bgr.astype(np.float32) / 255.0
    diff = orig - cv2.resize(out, (w, h), interpolation=cv2.INTER_AREA)
    out = np.clip(out + cv2.resize(diff, (W, H), interpolation=cv2.INTER_LINEAR), 0, 1)
    # Atlases pack sprites edge to edge, and black is "nothing" for additive sprites: wherever the original, sampled
    # the way the game samples it (bilinear), is black or transparent, the new texture must be too, or the neighbour's
    # edge shows up as thin lines around HUD frames and windows.
    lin = cv2.resize(orig, (W, H), interpolation=cv2.INTER_LINEAR)
    dark = lin.max(axis=2) < 6.0 / 255.0
    out[dark] = lin[dark]
    if cat == 'hud':
        flat = hud_flat(img, scale)
        out[flat] = lin[flat]
    out = (out * 255.0 + 0.5).astype(np.uint8)
    if opaque:
        a = np.full((H, W), 255, np.uint8)
    else:
        a = cv2.resize(alpha, (W, H), interpolation=cv2.INTER_CUBIC)
        vals = np.unique(alpha)
        if len(vals) <= 2:  # cut-out (on/off): keep it on/off, now with a smooth outline
            a = np.where(a >= (int(vals.min()) + int(vals.max())) // 2, vals.max(), vals.min()).astype(np.uint8)
        a = np.minimum(a, cv2.resize(alpha, (W, H), interpolation=cv2.INTER_LINEAR))
        out[a == 0] = (lin[a == 0] * 255.0 + 0.5).astype(np.uint8)
    return np.dstack([out, a])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--dump', action='append', required=True)
    ap.add_argument('--cats', required=True)
    ap.add_argument('--models', required=True)
    ap.add_argument('--tier', choices=['sutil', 'medio', 'max'], required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--only', default='')
    ap.add_argument('--keys', default='', help='comma-separated keys to do (default: all categorised)')
    ap.add_argument('--skip-existing', action='store_true', help='leave keys that already have a PNG in --out')
    a = ap.parse_args()
    cats = json.load(open(a.cats, encoding='utf-8'))
    only = set(filter(None, a.only.split(',')))
    keys = set(filter(None, a.keys.split(',')))
    files = {}
    for d in a.dump:
        for f in glob.glob(os.path.join(d, '*.tga')):
            files.setdefault(os.path.basename(f)[:16], f)
    os.makedirs(a.out, exist_ok=True)
    up, n, t0 = Upscaler(a.models), 0, time.time()
    done = {os.path.basename(f)[:16] for f in glob.glob(os.path.join(a.out, '*.png'))} if a.skip_existing else set()
    for key, f in sorted(files.items()):
        cat = cats.get(key)
        if key in done:
            continue
        if not cat or CATS.get(cat) is None or (only and cat not in only) or (keys and key not in keys):
            continue
        res = upscale(up, read_tga(f), cat, a.tier)
        dst = os.path.join(a.out, f'{key}_{cat}.png')
        with open(dst + '.part', 'wb') as fo:  # whole file or none: a cut write would be a broken PNG
            fo.write(cv2.imencode('.png', res)[1].tobytes())
        os.replace(dst + '.part', dst)
        n += 1
        if n % 50 == 0:
            print(f'{n} done ({time.time() - t0:.0f}s)', flush=True)
    print(f'{a.tier}: {n} textures in {time.time() - t0:.0f}s -> {a.out}')


if __name__ == '__main__':
    main()
