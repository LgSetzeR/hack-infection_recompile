"""Disassemble a VU1 micro program (for reading what an entry point computes).

usage: python -I vu1dis.py <vu1prog_*.cpp | image.bin> [--from ADDR] [--to ADDR]

Takes the kImage array of a vu1rec.py output file (or a raw micro memory image) and
prints one line per instruction pair: address, upper, lower. Branch targets and the
MSCAL/MSCNT entry points the generated file dispatches on get labels.
"""
import re
import struct
import sys

BC = 'xyzw'


def dest(i):
    d = (i >> 21) & 0xF
    return ''.join(c for c, bit in zip('xyzw', (8, 4, 2, 1)) if d & bit)


def ft(i):
    return (i >> 16) & 0x1F


def fs(i):
    return (i >> 11) & 0x1F


def fd(i):
    return (i >> 6) & 0x1F


UPPER_BC = {0x00: 'ADD', 0x04: 'SUB', 0x08: 'MADD', 0x0C: 'MSUB', 0x10: 'MAX', 0x14: 'MINI', 0x18: 'MUL'}
UPPER_QI = {0x1C: 'MULq', 0x1D: 'MAXi', 0x1E: 'MULi', 0x1F: 'MINIi', 0x20: 'ADDq', 0x21: 'MADDq', 0x22: 'ADDi',
            0x23: 'MADDi', 0x24: 'SUBq', 0x25: 'MSUBq', 0x26: 'SUBi', 0x27: 'MSUBi'}
UPPER_3 = {0x28: 'ADD', 0x29: 'MADD', 0x2A: 'MUL', 0x2B: 'MAX', 0x2C: 'SUB', 0x2D: 'MSUB', 0x2E: 'OPMSUB', 0x2F: 'MINI'}
SPECIAL_BC = {0x00: 'ADDA', 0x04: 'SUBA', 0x08: 'MADDA', 0x0C: 'MSUBA', 0x18: 'MULA'}
SPECIAL_CONV = {0x10: 'ITOF0', 0x11: 'ITOF4', 0x12: 'ITOF12', 0x13: 'ITOF15', 0x14: 'FTOI0', 0x15: 'FTOI4',
                0x16: 'FTOI12', 0x17: 'FTOI15', 0x1D: 'ABS'}
SPECIAL_QI = {0x1C: 'MULAq', 0x1E: 'MULAi', 0x20: 'ADDAq', 0x21: 'MADDAq', 0x22: 'ADDAi', 0x23: 'MADDAi',
              0x24: 'SUBAq', 0x25: 'MSUBAq', 0x26: 'SUBAi', 0x27: 'MSUBAi'}
SPECIAL_3 = {0x28: 'ADDA', 0x29: 'MADDA', 0x2A: 'MULA', 0x2C: 'SUBA', 0x2D: 'MSUBA', 0x2E: 'OPMULA'}


def upper(i):
    flags = ''.join(f for f, bit in (('[I]', 31), ('[E]', 30), ('[M]', 29), ('[D]', 28), ('[T]', 27)) if (i >> bit) & 1)
    op = i & 0x3F
    d = dest(i)
    if op < 0x1C:
        base = op & ~3
        return f'{UPPER_BC[base]}{BC[op & 3]}.{d} vf{fd(i)}, vf{fs(i)}, vf{ft(i)}{BC[op & 3]}', flags
    if op in UPPER_QI:
        name = UPPER_QI[op]
        return f'{name}.{d} vf{fd(i)}, vf{fs(i)}, {name[-1].upper()}', flags
    if op in UPPER_3:
        return f'{UPPER_3[op]}.{d} vf{fd(i)}, vf{fs(i)}, vf{ft(i)}', flags
    if op >= 0x3C:
        sop = ((i >> 6) & 0x1F) << 2 | (i & 3)
        if sop == 0x2F:
            return 'NOP', flags
        if sop == 0x1F:
            return f'CLIPw.xyz vf{fs(i)}, vf{ft(i)}w', flags
        if sop < 0x10 or 0x18 <= sop < 0x1C:
            return f'{SPECIAL_BC[sop & ~3]}{BC[sop & 3]}.{d} ACC, vf{fs(i)}, vf{ft(i)}{BC[sop & 3]}', flags
        if sop in SPECIAL_CONV:
            return f'{SPECIAL_CONV[sop]}.{d} vf{ft(i)}, vf{fs(i)}', flags
        if sop in SPECIAL_QI:
            name = SPECIAL_QI[sop]
            return f'{name}.{d} ACC, vf{fs(i)}, {name[-1].upper()}', flags
        if sop in SPECIAL_3:
            return f'{SPECIAL_3[sop]}.{d} ACC, vf{fs(i)}, vf{ft(i)}', flags
    return f'?upper {i:08x}', flags


LOWER_SPECIAL = {0x30: 'MOVE', 0x31: 'MR32', 0x34: 'LQI', 0x35: 'SQI', 0x36: 'LQD', 0x37: 'SQD', 0x38: 'DIV',
                 0x39: 'SQRT', 0x3A: 'RSQRT', 0x3B: 'WAITQ', 0x3C: 'MTIR', 0x3D: 'MFIR', 0x3E: 'ILWR', 0x3F: 'ISWR',
                 0x40: 'RNEXT', 0x41: 'RGET', 0x42: 'RINIT', 0x43: 'RXOR', 0x64: 'MFP', 0x68: 'XTOP', 0x69: 'XITOP',
                 0x6C: 'XGKICK', 0x70: 'ESADD', 0x71: 'ERSADD', 0x72: 'ELENG', 0x73: 'ERLENG', 0x74: 'EATANxy',
                 0x75: 'EATANxz', 0x76: 'ESUM', 0x78: 'ESQRT', 0x79: 'ERSQRT', 0x7A: 'ERCPR', 0x7B: 'WAITP',
                 0x7C: 'ESIN', 0x7D: 'EATAN', 0x7E: 'EEXP'}
BRANCH = {0x20: 'B', 0x21: 'BAL', 0x28: 'IBEQ', 0x29: 'IBNE', 0x2C: 'IBLTZ', 0x2D: 'IBGTZ', 0x2E: 'IBLEZ',
          0x2F: 'IBGEZ'}
FLAG_OPS = {0x10: 'FCEQ', 0x11: 'FCSET', 0x12: 'FCAND', 0x13: 'FCOR', 0x14: 'FSEQ', 0x15: 'FSSET', 0x16: 'FSAND',
            0x17: 'FSOR', 0x18: 'FMEQ', 0x1A: 'FMAND', 0x1B: 'FMOR', 0x1C: 'FCGET'}


def simm11(i):
    v = i & 0x7FF
    return v - 0x800 if v & 0x400 else v


def lower(i, pc):
    """Returns (text, branch target or None)."""
    op = (i >> 25) & 0x7F
    it, is_, id_ = ft(i), fs(i), fd(i)
    d = dest(i)
    if op == 0x40:
        fn = i & 0x3F
        if fn == 0x30:
            return f'IADD vi{id_}, vi{is_}, vi{it}', None
        if fn == 0x31:
            return f'ISUB vi{id_}, vi{is_}, vi{it}', None
        if fn == 0x32:
            imm = (i >> 6) & 0x1F
            imm = imm - 32 if imm & 0x10 else imm
            return f'IADDI vi{it}, vi{is_}, {imm}', None
        if fn == 0x34:
            return f'IAND vi{id_}, vi{is_}, vi{it}', None
        if fn == 0x35:
            return f'IOR vi{id_}, vi{is_}, vi{it}', None
        if fn >= 0x3C:
            sop = ((i >> 6) & 0x1F) << 2 | (i & 3)
            name = LOWER_SPECIAL.get(sop, f'?lower-special {sop:02x}')
            if name in ('MOVE', 'MR32'):
                return f'{name}.{d} vf{it}, vf{is_}', None
            if name in ('LQI',):
                return f'LQI.{d} vf{it}, (vi{is_}++)', None
            if name in ('SQI',):
                return f'SQI.{d} vf{is_}, (vi{it}++)', None
            if name == 'LQD':
                return f'LQD.{d} vf{it}, (--vi{is_})', None
            if name == 'SQD':
                return f'SQD.{d} vf{is_}, (--vi{it})', None
            if name in ('DIV', 'RSQRT'):
                fsf, ftf = BC[(i >> 21) & 3], BC[(i >> 23) & 3]
                return f'{name} Q, vf{is_}{fsf}, vf{it}{ftf}', None
            if name == 'SQRT':
                return f'SQRT Q, vf{it}{BC[(i >> 23) & 3]}', None
            if name == 'MTIR':
                return f'MTIR vi{it}, vf{is_}{BC[(i >> 21) & 3]}', None
            if name == 'MFIR':
                return f'MFIR.{d} vf{it}, vi{is_}', None
            if name in ('ILWR', 'ISWR'):
                return f'{name}.{d} vi{it}, (vi{is_})', None
            if name in ('XTOP', 'XITOP'):
                return f'{name} vi{it}', None
            if name == 'XGKICK':
                return f'XGKICK vi{is_}', None
            if name == 'MFP':
                return f'MFP.{d} vf{it}, P', None
            if name in ('WAITQ', 'WAITP', 'NOP'):
                return name, None
            if name.startswith('E'):
                return f'{name} P, vf{is_}', None
            return f'{name} vf{it}, vf{is_}', None
        return f'?lower40 {fn:02x}', None
    if op == 0x00:
        return f'LQ.{d} vf{it}, {simm11(i)}(vi{is_})', None
    if op == 0x01:
        return f'SQ.{d} vf{is_}, {simm11(i)}(vi{it})', None
    if op == 0x04:
        return f'ILW.{d} vi{it}, {simm11(i)}(vi{is_})', None
    if op == 0x05:
        return f'ISW.{d} vi{it}, {simm11(i)}(vi{is_})', None
    if op in (0x08, 0x09):
        imm = ((i >> 10) & 0x7800) | (i & 0x7FF)
        return f'{"IADDIU" if op == 0x08 else "ISUBIU"} vi{it}, vi{is_}, 0x{imm:x}', None
    if op in FLAG_OPS:
        name = FLAG_OPS[op]
        if name in ('FSAND', 'FSOR', 'FSEQ', 'FMAND', 'FMOR', 'FMEQ', 'FCGET', 'FCAND', 'FCOR', 'FCEQ'):
            return f'{name} vi{it}, 0x{i & 0xFFFFFF:x}' if name.startswith('FC') else f'{name} vi{it}, vi{is_}', None
        return f'{name} 0x{i & 0xFFFFFF:x}', None
    if op in (0x24, 0x25):
        return (f'JR vi{is_}' if op == 0x24 else f'JALR vi{it}, vi{is_}'), None
    if op in BRANCH:
        target = (pc + 8 + simm11(i) * 8) & 0x3FFF
        name = BRANCH[op]
        if name == 'B':
            return f'B L{target:04x}', target
        if name == 'BAL':
            return f'BAL vi{it}, L{target:04x}', target
        if name in ('IBEQ', 'IBNE'):
            return f'{name} vi{it}, vi{is_}, L{target:04x}', target
        return f'{name} vi{is_}, L{target:04x}', target
    return f'?lower {i:08x}', None


def load(path):
    if path.endswith('.cpp'):
        text = open(path, encoding='utf-8', errors='replace').read()
        m = re.search(r'kImage\[\d+\]\s*=\s*\{(.*?)\};', text, re.S)
        image = bytes(int(b, 16) for b in re.findall(r'0x([0-9a-fA-F]{2})', m.group(1)))
        table = re.search(r'kEntries\[\]\s*=\s*\{(.*?)\n\};', text, re.S)
        entries = sorted({int(e, 16) for e in re.findall(r'^\s*\{0x([0-9a-fA-F]+)u', table.group(1), re.M)}) if table else []
        return image, entries
    return open(path, 'rb').read(), []


def main():
    args = sys.argv[1:]
    lo, hi = 0, None
    if '--from' in args:
        k = args.index('--from')
        lo = int(args[k + 1], 16)
        del args[k:k + 2]
    if '--to' in args:
        k = args.index('--to')
        hi = int(args[k + 1], 16)
        del args[k:k + 2]
    image, entries = load(args[0])
    hi = len(image) if hi is None else hi
    lines, targets = [], set()
    for pc in range(0, len(image) - 7, 8):
        lw, uw = struct.unpack_from('<II', image, pc)
        utext, flags = upper(uw)
        if (uw >> 31) & 1:
            ltext, target = f'LOI {struct.unpack("<f", struct.pack("<I", lw))[0]:g}  (0x{lw:08x})', None
        else:
            ltext, target = lower(lw, pc)
        if target is not None:
            targets.add(target)
        lines.append((pc, utext + (' ' + flags if flags else ''), ltext))
    entry_set = set(entries)
    for pc, utext, ltext in lines:
        if pc < lo or pc >= hi:
            continue
        if pc in entry_set:
            print(f'\n==== ENTRY {pc:04x}')
        elif pc in targets:
            print(f'L{pc:04x}:')
        print(f'  {pc:04x}  {utext:<44} {ltext}')


if __name__ == '__main__':
    main()
