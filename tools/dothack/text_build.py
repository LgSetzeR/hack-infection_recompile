"""Builds legendas/<language>.tsv (the port's subtitle file) from translation work files, and checks them.

usage: python text_build.py <work folder> <language> <output .tsv> [--report]
  <work folder>/en/*.json        from text_extract.py (English, stays on your disk)
  <work folder>/<language>/*.json {"<id>": ["line", ...], ...} or {"<id>": null} to mark a message as not to translate
Checks every translation: same number of lines as the English, the same colour codes (#W #Y ...) and symbol bytes
(\\xHH), no sign the port uses for accents (` \\ { } ^ ~ < _ | [ ] = $), and lines not much longer than the English
(the game wraps nothing itself: a line too long runs out of its window). --report lists what is left per file.

The output has only hashes and Portuguese: B<message hash> lines... and L<line hash> line (an English line that always
gets the same translation, for text the game copies before showing it).
"""
import glob
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(__file__))
from text_extract import fnv  # noqa: E402

SIGNS = set('`\\{}^~<_|[]=$')
CODE = re.compile(r'#[A-Z0-9]|%[0-9A-Z%#]|\\x[0-9A-Fa-f]{2}')


def raw(line: str) -> bytes:
    """A work-file line (\\xHH, \\\\) as the game's bytes."""
    out = bytearray()
    i = 0
    while i < len(line):
        c = line[i]
        if c == '\\' and i + 1 < len(line):
            if line[i + 1] == 'x':
                out.append(int(line[i + 2:i + 4], 16))
                i += 4
                continue
            out.append(ord(line[i + 1]))
            i += 2
            continue
        out.append(ord(c))
        i += 1
    return bytes(out)


# A two-byte symbol (button icons and the like): lead 0x81-0x84, then any byte, written raw or as \xHH.
SYMBOL = re.compile(r'\\x8[1-4](?:\\x[0-9A-Fa-f]{2}|.)')


# Shift-JIS single quotes, used as an apostrophe (\x81eTis): Portuguese may drop them.
QUOTE = re.compile(r'\\x81[ef]')


def glyphs(line: str) -> int:
    """Letters the game shows for a line (colour codes are not drawn; a symbol is one letter)."""
    t = re.sub(r'#[A-Z0-9]', '', line)
    t = SYMBOL.sub('S', t)
    t = re.sub(r'%[0-9A-Z%#]', 'S', t)
    return len(t.replace('\\\\', '\\'))


def check(mid, en, pt, problems):
    if len(pt) != len(en):
        problems.append('%s: %d lines, the English has %d' % (mid, len(pt), len(en)))
        return False
    ok = True
    codes_en, codes_pt = (sorted(CODE.findall(QUOTE.sub('', ''.join(t)))) for t in (en, pt))
    if codes_en != codes_pt:
        problems.append('%s: colour/symbol codes differ: %s -> %s' % (mid, codes_en, codes_pt))
        ok = False
    widest = max(glyphs(e) for e in en)
    for e, p in zip(en, pt):
        plain = CODE.sub('', SYMBOL.sub('', p)).replace('\\\\', '')
        # A line kept as in the English (a texture name next to a title) is left alone.
        bad = SIGNS & set(plain) if p != e else set()
        if bad:
            problems.append('%s: uses %s (reserved for accents): %r' % (mid, ''.join(sorted(bad)), p))
            ok = False
        ge, gp = glyphs(e), glyphs(p)
        if len(en) == 1 and ge <= 16 and gp > 16 and '#' not in e and not re.search(r'[.!?]$', e.strip()):
            # Menu items are padded into 16-letter cells (ccKanjiStrcat): longer is cut.
            problems.append('%s: menu item over 16 letters (%d): %r' % (mid, gp, p))
        elif gp > max(widest + 4, 34):
            # Text windows fit the widest English line of the message, and dialogue boxes about 34 letters.
            problems.append('%s: line too long (%d letters, English %d): %r' % (mid, gp, ge, p))
    return ok


def main(work, language, out_path, report=False):
    english = {}
    order = []
    for path in sorted(glob.glob(os.path.join(work, 'en', '*.json'))):
        name = os.path.basename(path)[:-5]
        for m in json.load(open(path, encoding='utf-8')):
            if m['id'] not in english:
                english[m['id']] = m['lines']
                order.append((name, m['id']))
    done = {}
    skipped = set()
    problems_early = []
    for path in sorted(glob.glob(os.path.join(work, language, '*.json'))):
        for mid, lines in json.load(open(path, encoding='utf-8')).items():
            if lines is None:
                skipped.add(mid)
            else:
                done[mid] = lines
    # Plain-text work files: "<id> <line> ¦ <line>..." per message ("<id> -" = not to translate).
    for path in sorted(glob.glob(os.path.join(work, language, '*.txt'))):
        for n, text in enumerate(open(path, encoding='utf-8').read().splitlines(), 1):
            text = text.rstrip('\r')
            if not text.strip() or text.startswith('//'):
                continue
            mid, _, rest = text.partition(' ')
            if len(mid) != 16:
                problems_early.append('%s:%d: no message id' % (os.path.basename(path), n))
                continue
            if rest.strip() == '-':
                skipped.add(mid)
            else:
                done[mid] = rest.split(' ¦ ')
    # Line glossary (<language>/_linhas.gl): repeated lines (skill and item descriptions) translated once.
    #   EN ⇒ PT        a whole line
    #   w:EN ⇒ PT      a word or name, used by @N in rules
    #   re:REGEX ⇒ PT  a pattern; \\1 keeps a group, @1 translates it through the w: entries
    lines_gl, words_gl, rules_gl = {}, {}, []
    gpath = os.path.join(work, language, '_linhas.gl')
    if os.path.exists(gpath):
        for n, text in enumerate(open(gpath, encoding='utf-8').read().splitlines(), 1):
            if not text.strip() or text.startswith('//'):
                continue
            if ' ⇒ ' not in text:
                problems_early.append('_linhas.gl:%d: no ⇒' % n)
                continue
            left, right = text.split(' ⇒ ', 1)
            if left.startswith('w:'):
                words_gl[left[2:]] = right
            elif left.startswith('re:'):
                rules_gl.append((re.compile(left[3:] + '$'), right))
            else:
                lines_gl[left] = right

    def gloss(line):
        core = line.strip(' ')
        if core != line and core:
            # Keep the English spacing around a glossary line (fields are often padded).
            t = gloss(core)
            return None if t is None else line[:len(line) - len(line.lstrip(' '))] + t + line[len(line.rstrip(' ')):]
        if line in lines_gl:
            return lines_gl[line]
        for rx, rep in rules_gl:
            m = rx.match(line)
            if m:
                out = re.sub(r'@(\d)', lambda g: words_gl.get(m.group(int(g.group(1))), m.group(int(g.group(1)))), rep)
                return re.sub(r'\\(\d)', lambda g: m.group(int(g.group(1))), out)
        return None

    by_gloss = 0
    for mid, en in english.items():
        if mid in done or mid in skipped or not (lines_gl or rules_gl):
            continue
        pt = [gloss(e) for e in en]
        if all(x is not None for x in pt):
            done[mid] = pt
            by_gloss += 1
    if by_gloss:
        print('glossary: %d messages' % by_gloss)
    problems = list(problems_early)
    entries = []
    line_map = {}
    for mid, pt in done.items():
        en = english.get(mid)
        if en is None:
            problems.append('%s: not an extracted message' % mid)
            continue
        if not check(mid, en, pt, problems):
            continue
        if len(en) == 1:
            # A piece the game joins to a name or a number ("Discard " + "2 Health Drink"): its spaces at the ends stay.
            e, p = en[0], pt[0]
            if len(e) >= 16 and len(e) % 16 == 0:
                p = p.ljust(len(e)) if e.endswith(' ') else p
            elif e.endswith(' ') and not p.endswith(' '):
                p += ' '
            if e.startswith(' ') and not p.startswith(' '):
                p = ' ' + p
            pt = [p]
        entries.append('B%s\t%s' % (mid, '\t'.join(pt)))
        for e, p in zip(en, pt):
            line_map.setdefault(e, set()).add(p)
    # Tables of 16-letter cells in one line ("Physical:       Magical:        ..."): each cell alone too, as the game copies it.
    cells = {}
    for e, ps in line_map.items():
        p = next(iter(ps))
        if len(ps) != 1 or len(e) < 32 or len(e) % 16 or len(p) != len(e) or '\\' in e or '\\' in p or '#' in e:
            continue
        if any(len(s) != 16 or s != s.lstrip() for s in (e[i:i + 16] for i in range(0, len(e), 16))):
            continue
        for i in range(0, len(e), 16):
            for a, b in ((e[i:i + 16], p[i:i + 16]), (e[i:i + 16].rstrip(), p[i:i + 16].rstrip())):
                if len(a) > 1:
                    cells.setdefault(a, set()).add(b)
    for a, bs in cells.items():
        if len(bs) == 1 and a not in line_map:
            line_map[a] = bs
    # Whole glossary lines too: some lines are not among the extracted messages (a line the game ends with a name, one word
    # of a row).
    for e, p in lines_gl.items():
        line_map.setdefault(e, {p})
    for e, ps in line_map.items():
        if len(ps) == 1 and len(e) > 1 and next(iter(ps)) != e:
            entries.append('L%016x\t%s' % (fnv(raw(e)), next(iter(ps))))
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, 'w', encoding='utf-8', newline='\n') as f:
        f.write('# .hack//INFECTION subtitles: %s (tools/dothack/text_build.py; hashes of the English, see '
                'games/dothack/dothack_subtitles.cpp)\n' % language)
        for e in sorted(entries):
            f.write(e + '\n')
    with open(os.path.join(work, '_feitos_%s.txt' % language), 'w', encoding='utf-8') as f:
        f.write('\n'.join(sorted(set(done) | skipped)) + '\n')
    for p in problems:
        print('!', p)
    total = len(english)
    print('%s: %d of %d messages translated, %d marked as not to translate, %d problems -> %s' % (
        language, len(done), total, len(skipped), len(problems), out_path))
    if report:
        per = {}
        for name, mid in order:
            t = per.setdefault(name, [0, 0])
            t[0] += 1
            t[1] += mid in done or mid in skipped
        for name, (n, d) in per.items():
            print('  %-12s %5d / %5d' % (name, d, n))


if __name__ == '__main__':
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    if len(args) != 3:
        sys.exit(__doc__)
    main(args[0], args[1], args[2], '--report' in sys.argv)
