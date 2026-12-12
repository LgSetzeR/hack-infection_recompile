"""Extract every texture of .hack//INFECTION's DATA.BIN under the key the HD replacement gives it in game.

DATA.BIN is a run of gzip members, each a CCSF file. A texture chunk (0xCCCC0300) holds 8-bit or 4-bit indices exactly as
the game uploads them; a palette chunk (0xCCCC0400) holds RGBA colours, which the game uploads in CSM1 order (entries
8-15 and 16-23 of every 32 swapped). The key is the FNV-1a hash of each upload mixed as in GSInterface::hd_key_for.

usage: ccs_textures.py DATA.BIN OUT_DIR   -> OUT_DIR/<key>_<file>_psm<p>_<W>x<H>.tga + index.tsv

Character and enemy files (VARIANT_FILES) also get every other palette of their file with the same colour count:
the game recolours NPCs and monsters that way, and those combinations are few (about 250).
"""
import os, re, struct, sys, zlib

VARIANT_FILES = re.compile(r'^(c|e)[a-z0-9]')

M = (1 << 64) - 1


def fnv(b, psm):
    h = 0xcbf29ce484222325
    for x in b:
        h = ((h ^ x) * 0x100000001b3) & M
    h ^= psm << 56
    return h or 1


def mix(tex, clut, csa=0):
    c = clut ^ ((csa * 0x2545f4914f6cdd1d) & M)
    return (tex ^ (((c + 0x9e3779b97f4a7c15) & M) * 0xbf58476d1ce4e5b9 & M)) or 1


def csm1(b):
    e = [b[i * 4:i * 4 + 4] for i in range(len(b) // 4)]
    return b''.join(e[(i & ~0x18) | ((i & 8) << 1) | ((i & 16) >> 1)] for i in range(len(e)))


def members(data):
    pos = 0
    while pos < len(data) - 10:
        if data[pos:pos + 2] != b'\x1f\x8b':
            pos = data.find(b'\x1f\x8b\x08', pos + 1)
            if pos < 0:
                return
            continue
        flg, p, name = data[pos + 3], pos + 10, b''
        if flg & 8:
            e = data.index(b'\0', p)
            name, p = data[p:e], e + 1
        z = zlib.decompressobj(-15)
        raw = z.decompress(data[p:])
        pos = p + len(data) - p - len(z.unused_data) + 8
        yield name.decode('latin1'), raw


def chunks(d, tag):
    p = d.find(tag)
    while p >= 0:
        if p % 4 == 0:
            yield p
        p = d.find(tag, p + 1)


def write_tga(path, w, h, bgra):
    hdr = bytearray(18)
    hdr[2], hdr[12:14], hdr[14:16], hdr[16], hdr[17] = 2, struct.pack('<H', w), struct.pack('<H', h), 32, 0x28
    with open(path, 'wb') as f:
        f.write(bytes(hdr) + bgra)


def main():
    src, out = sys.argv[1], sys.argv[2]
    os.makedirs(out, exist_ok=True)
    seen, rows = set(), []
    for name, d in members(open(src, 'rb').read()):
        if d[8:12] != b'CCSF':
            continue
        cluts = {}
        for p in chunks(d, b'\x00\x04\xcc\xcc'):
            cid, n = struct.unpack_from('<I', d, p + 8)[0], struct.unpack_from('<I', d, p + 24)[0]
            if n in (16, 256) and p + 28 + n * 4 <= len(d):
                cols = d[p + 28:p + 28 + n * 4]
                cluts[cid] = (cols, fnv(csm1(cols) if n == 256 else cols, 0))
        for p in chunks(d, b'\x00\x03\xcc\xcc'):
            tid, cid = struct.unpack_from('<II', d, p + 8)
            psm, wl, hl = d[p + 21], d[p + 24], d[p + 25]
            words = struct.unpack_from('<I', d, p + 32)[0]
            w, h = 1 << wl, 1 << hl
            bpp = 8 if psm == 0x13 else 4 if psm == 0x14 else 0
            px = d[p + 36:p + 36 + words * 4]
            if not bpp or cid not in cluts or len(px) < w * h * bpp // 8:
                continue
            base = os.path.splitext(name)[0]
            tex_hash = fnv(px, psm)
            idx = px[:w * h] if bpp == 8 else bytes(v for b in px[:w * h // 2] for v in (b & 15, b >> 4))
            ncol = len(cluts[cid][0]) // 4
            pids = [cid] + ([c for c in cluts if c != cid and len(cluts[c][0]) // 4 == ncol] if VARIANT_FILES.match(base) else [])
            for pid in pids:
                cols, ch = cluts[pid]
                key = mix(tex_hash, ch)
                if key in seen:
                    continue
                seen.add(key)
                pal = [bytes((c[2], c[1], c[0], min(c[3] * 2, 255))) for c in (cols[i:i + 4] for i in range(0, len(cols), 4))]
                write_tga(os.path.join(out, f'{key:016x}_{base}_psm{psm:x}_{w}x{h}.tga'), w, h,
                          b''.join(pal[i] if i < len(pal) else b'\0\0\0\0' for i in idx))
                rows.append(f'{key:016x}\t{base}\t{tid}\t{pid}\t{psm:x}\t{w}\t{h}')
    with open(os.path.join(out, 'index.tsv'), 'w') as f:
        f.write('\n'.join(rows) + '\n')
    print(len(rows), 'textures ->', out)


if __name__ == '__main__':
    main()
