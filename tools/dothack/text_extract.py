"""Extracts the messages of .hack//INFECTION (USA, SLUS-20267) for translation.

The game's text is plain ASCII (plus two-byte symbol codes with 0x81-0x84 leads) in SLUS_202.67 and the overlays
DATA/GCMN.PRG, DESKTOP.PRG, TOPPAGE.PRG and DEMO.PRG. A message is a run of lines (C strings) with one zero between
lines; it is found the way the port's subtitle hook finds it at run time (games/dothack/dothack_subtitles.cpp), so the
hashes written here are the ones the game looks up.

usage: python text_extract.py <folder with SLUS_202.67 and DATA/> <output folder>
Writes <output>/en/<file>.json: [{"id": "<hash>", "off": <file offset>, "lines": [...]}...] in file order. Bytes of
0x80 and above are written \\xHH and a backslash \\\\ (the subtitle file's syntax). The English text stays on your disk:
only translations keyed by hash go into the repository (text_build.py).
"""
import json
import os
import re
import struct
import sys


def fnv(data: bytes) -> int:
    h = 1469598103934665603
    for c in data:
        h ^= c
        h = (h * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h


def text_byte(c: int) -> bool:
    return c >= 0x20 and c != 0x7F


def message_at(b: bytes, p: int):
    """The message around line start p (same steps as translate() in dothack_subtitles.cpp), or None."""
    if p < 3 or not text_byte(b[p]) or b[p - 1] != 0:
        return None
    start = p
    for _ in range(2048):
        if start <= 2:
            break
        a, c = b[start - 1], b[start - 2]
        if a != 0 or c == 0 or not text_byte(c):
            break
        q = start - 2
        n = 0
        while q > 0 and n < 512 and text_byte(b[q - 1]):
            q -= 1
            n += 1
        if n >= 512 or q == 0 or b[q - 1] != 0:
            break
        start = q
    lines = [bytearray()]
    raw = bytearray()
    a = start
    while len(raw) < 8192 and a < len(b):
        c = b[a]
        if c == 0:
            if not lines[-1]:
                lines.pop()
                if raw:
                    raw.pop()
                break
            raw.append(0)
            lines.append(bytearray())
        elif not text_byte(c):
            return None
        else:
            raw.append(c)
            lines[-1].append(c)
        a += 1
    if not lines:
        return None
    return start, bytes(raw), [bytes(l) for l in lines]


def esc(line: bytes) -> str:
    out = []
    for c in line:
        if c == 0x5C:
            out.append('\\\\')
        elif c >= 0x80:
            out.append('\\x%02X' % c)
        else:
            out.append(chr(c))
    return ''.join(out)


WORD = re.compile(r"[A-Za-z][a-z']+")
JUNK = re.compile(r"^(ANM|MDL|OBJ|CMP|LGT|EFF|CLT|BG|SE\d|X[A-Z]|str\d)|\.(CCS|ccs|BIN|bin|PRG|prg|IRX|irx|tm2|pss|PSS)\b|::|__")


SHORT_OK = {'OK', 'NO', 'Ok', 'No', 'HP', 'SP', 'Lv.', 'Lv', 'EX', 'Yes', 'YES', 'On', 'Off', 'ON', 'OFF', 'PC'}


def plausible(l: bytes) -> bool:
    """A line a player could read: ASCII words (symbol codes allowed), not data that happens to be printable."""
    i = 0
    while i < len(l):
        c = l[i]
        if 0x81 <= c <= 0x84 and i + 1 < len(l) and l[i + 1] >= 0x40:
            i += 2
            continue
        if c >= 0x80:
            return False
        i += 1
    t = re.sub(rb'[\x81-\x84].', b' ', l).decode('latin1')
    t = re.sub(r'#[A-Z0-9]|%[0-9A-Z%#]', '', t)
    if not t.strip():
        return True  # spaces only: padding inside a message
    if t.strip() in SHORT_OK:
        return True
    if JUNK.search(t):
        return False
    words = re.findall(r"[A-Za-z][A-Za-z']*", t)
    if not any(len(w) >= 3 for w in words):
        return re.fullmatch(r'[\s\d.,:/%+\-()!?*]+', t) is not None and any(ch.isdigit() for ch in t) and False
    letters = sum(ch.isalpha() for ch in t)
    if letters < 0.5 * len(t.replace(' ', '')):
        return False
    # mixed-case noise like "XAj" or "bdW"
    for w in words:
        if len(w) <= 4 and re.fullmatch(r'[a-z]+[A-Z][A-Za-z]*|[A-Z]{2}[a-z]', w):
            return False
    return True


def readable(l: bytes) -> bool:
    """ASCII and symbol codes only, and not a file name: a line that may sit beside a sentence ("me. :-)", "to go!", ">")."""
    t = l.decode('latin1')
    return not JUNK.search(t) and not any(ord(c) >= 0x80 for c in re.sub(r'[\x81-\x84].', ' ', t))


def sentence(l: bytes) -> bool:
    """A line that is surely language: two words, or one ending in . ! ?"""
    t = re.sub(r'#[A-Z0-9]|%[0-9A-Z%#]', '', re.sub(r'[\x81-\x84].', ' ', l.decode('latin1')))
    words = re.findall(r"[A-Za-z][A-Za-z']*", t)
    if not words or not re.search('[a-z]', t) or sum(c.isalpha() for c in t) < 0.5 * len(t.replace(' ', '')):
        return False
    if any(len(w) <= 4 and re.fullmatch(r'[a-z]+[A-Z][A-Za-z]*|[A-Z]{2}[a-z]', w) for w in words):
        return False
    return (len(words) >= 2 and any(len(w) >= 2 for w in words)) or re.search(r'[a-z]{2,}[.!?]+$', t.strip()) is not None \
        or re.fullmatch(r'[A-Z][a-z]+ing ', t) is not None  # "Buying " + a number and a name


def is_text(lines) -> bool:
    """A message a player could see: every line readable, at least one real word."""
    if not all(plausible(l) for l in lines):
        # One short line ("to me.") must not throw away the message around it.
        return all(readable(l) for l in lines) and any(sentence(l) for l in lines)
    return any(l.strip() and (l.decode('latin1').strip() in SHORT_OK or re.search(r'[A-Za-z]{3}', l.decode('latin1')) or sentence(l)) for l in lines)


def main_section(path):
    b = open(path, 'rb').read()
    shoff = struct.unpack_from('<I', b, 0x20)[0]
    shentsize, shnum, shstrndx = struct.unpack_from('<HHH', b, 0x2E)
    secs = [struct.unpack_from('<IIIIIIIIII', b, shoff + i * shentsize) for i in range(shnum)]
    names = secs[shstrndx][4]
    for s in secs:
        name = b[names + s[0]:b.index(b'\0', names + s[0])].decode()
        if name == 'main':
            return b, s[4], s[4] + s[5]
    return b, 0, len(b)


def extract(path, lo=0, hi=None, data=None):
    b = data if data is not None else open(path, 'rb').read()
    hi = len(b) if hi is None else hi
    seen = set()
    out = []
    for p in range(max(lo, 3), hi):
        if b[p - 1] != 0 or not text_byte(b[p]):
            continue
        m = message_at(b, p)
        if not m or m[0] in seen:
            continue
        start, raw, lines = m
        seen.add(start)
        if start < lo or not is_text(lines):
            continue
        out.append({'id': '%016x' % fnv(raw), 'off': start, 'lines': [esc(l) for l in lines]})
    return out


def run(game, dest):
    os.makedirs(os.path.join(dest, 'en'), exist_ok=True)
    jobs = []
    b, lo, hi = main_section(os.path.join(game, 'SLUS_202.67'))
    jobs.append(('SLUS_202.67', extract(None, lo, hi, b)))
    for name in ('GCMN.PRG', 'DESKTOP.PRG', 'TOPPAGE.PRG', 'DEMO.PRG'):
        path = os.path.join(game, 'DATA', name)
        if os.path.exists(path):
            jobs.append((name, extract(path)))
    for name, msgs in jobs:
        with open(os.path.join(dest, 'en', name + '.json'), 'w', encoding='utf-8') as f:
            json.dump(msgs, f, ensure_ascii=False, indent=0)
        words = sum(len(WORD.findall(l)) for m in msgs for l in m['lines'])
        print('%-12s %6d messages %7d words' % (name, len(msgs), words))


if __name__ == '__main__':
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    run(sys.argv[1], sys.argv[2])
