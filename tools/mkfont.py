#!/usr/bin/env python3
"""Makes driver/text_font_data.c, the letters MintPRINT prints text with:
the outlines of DejaVu Sans Mono for ISO Latin 1, packed small.

  python3 tools/mkfont.py DejaVuSansMono.ttf > driver/text_font_data.c

Each glyph: the number of contours; for each its number of points, a bit per
point (first is the high one) that is set for a point on the outline, then
the points as steps from the one before (from 0,0 at the glyph's start). A
step is a signed byte, or -128 and then two bytes. A unit is 1/512 em; y goes
up from the base line. Points between two on the outline are the control
points of quadratic curves, as in TrueType."""
import struct, sys

def be(d, o, f):
    return struct.unpack_from('>' + f, d, o)

class Font:
    def __init__(self, d):
        self.d = d
        self.t = {d[12 + i * 16:16 + i * 16].decode(): be(d, 20 + i * 16, 'I')[0]
                  for i in range(be(d, 4, 'H')[0])}
        self.em, self.long = be(d, self.t['head'] + 18, 'H')[0], be(d, self.t['head'] + 50, 'h')[0]
        c = self.t['cmap']
        for i in range(be(d, c + 2, 'H')[0]):
            p, e, o = be(d, c + 4 + i * 8, 'HHI')
            if p == 3 and e == 1 and be(d, c + o, 'H')[0] == 4:
                self.sub = c + o

    def gid(self, ch):
        d, s = self.d, self.sub
        n = be(d, s + 6, 'H')[0]
        for i in range(0, n, 2):
            if be(d, s + 14 + i, 'H')[0] >= ch:
                start, delta = be(d, s + 16 + n + i, 'H')[0], be(d, s + 16 + 2 * n + i, 'H')[0]
                at = s + 16 + 3 * n + i
                r = be(d, at, 'H')[0]
                if ch < start:
                    return 0
                g = be(d, at + r + 2 * (ch - start), 'H')[0] if r else ch
                return (g + delta) & 0xffff if g else 0

    def advance(self, g):
        n = be(self.d, self.t['hhea'] + 34, 'H')[0]
        return be(self.d, self.t['hmtx'] + 4 * min(g, n - 1), 'H')[0]

    def outline(self, g):
        d, l = self.d, self.t['loca']
        a, b = be(d, l + 4 * g, 'II') if self.long else [2 * v for v in be(d, l + 2 * g, 'HH')]
        if a == b:
            return []
        p = self.t['glyf'] + a
        n = be(d, p, 'h')[0]
        p += 10
        if n < 0:
            out = []
            while True:
                fl, sub = be(d, p, 'HH')
                p += 4
                if not fl & 2:
                    raise SystemExit('point-matched composite')
                dx, dy = be(d, p, 'hh') if fl & 1 else be(d, p, 'bb')
                p += 4 if fl & 1 else 2
                m = [1, 0, 0, 1]
                if fl & 8:
                    m[0] = m[3] = be(d, p, 'h')[0] / 16384; p += 2
                elif fl & 64:
                    m[0], m[3] = [v / 16384 for v in be(d, p, 'hh')]; p += 4
                elif fl & 128:
                    m = [v / 16384 for v in be(d, p, 'hhhh')]; p += 8
                part = [[(x * m[0] + y * m[2] + dx, x * m[1] + y * m[3] + dy, on) for x, y, on in c]
                        for c in self.outline(sub)]
                if m[0] * m[3] - m[1] * m[2] < 0:       # turned over: keep the winding
                    part = [c[::-1] for c in part]
                out += part
                if not fl & 32:
                    return out
        ends = be(d, p, '%dH' % n)
        p += 2 * n
        p += 2 + be(d, p, 'H')[0]
        fl = []
        while len(fl) <= ends[-1]:
            f = d[p]; p += 1
            fl.append(f)
            if f & 8:
                fl += [f] * d[p]; p += 1
        axes = []
        for short, same in ((2, 16), (4, 32)):
            v, vs = 0, []
            for f in fl:
                if f & short:
                    v += d[p] if f & same else -d[p]; p += 1
                elif not f & same:
                    v += be(d, p, 'h')[0]; p += 2
                vs.append(v)
            axes.append(vs)
        pts = [(x, y, f & 1) for x, y, f in zip(*axes, fl)]
        out, s = [], 0
        for e in ends:
            out.append(pts[s:e + 1]); s = e + 1
        return out

def main():
    f = Font(open(sys.argv[1], 'rb').read())
    q = 512 / f.em
    data, index = bytearray(), []
    for ch in list(range(0x20, 0x7f)) + list(range(0xa0, 0x100)):
        index.append(len(data))
        cs = f.outline(f.gid(ch))
        data.append(len(cs))
        x = y = 0
        for c in cs:
            data.append(len(c))
            for i in range(0, len(c), 8):
                data.append(sum(128 >> k for k, p in enumerate(c[i:i + 8]) if p[2]))
            for px, py, _ in c:
                nx, ny = round(px * q), round(py * q)
                for s in (nx - x, ny - y):
                    data += struct.pack('b', s) if -127 <= s <= 127 else b'\x80' + struct.pack('>h', s)
                x, y = nx, ny
    hi = max(p[1] for c in range(0x41, 0x5b) for k in f.outline(f.gid(c)) for p in k)
    print('/* Made by tools/mkfont.py from DejaVu Sans Mono; do not edit. See\n'
          ' * driver/text_font.h and docs/FONT-LICENSE.txt. */\n\n#include "text_font.h"\n')
    print('const unsigned short mp_font_index[%d] = {' % len(index))
    for i in range(0, len(index), 12):
        print('    ' + ', '.join(map(str, index[i:i + 12])) + ',')
    print('};\n\nconst unsigned char mp_font_outlines[%d] = {' % len(data))
    for i in range(0, len(data), 18):
        print('    ' + ','.join(map(str, data[i:i + 18])) + ',')
    print('};')
    xh = max(p[1] for c in f.outline(f.gid(ord('x'))) for p in c)
    print(len(data), 'bytes; advance %.2f x height %.2f caps %.2f' % (f.advance(f.gid(65)) * q, xh * q, hi * q), file=sys.stderr)

main()
