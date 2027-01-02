#!/usr/bin/env python3
"""The Xbox controller's buttons for the game's prompts (src/xbox/buttons_xbox.cpp): draws them and writes
src/xbox/buttons_art.h, in the GameCube's texture layouts. Nothing in it comes from the game.
    python3 tools/xbox_buttons.py [folder for previews, needs Pillow]"""
import math, os, struct, sys

PI = math.pi


def arc(cx, cy, r, a0, a1, n=14):
    at = lambda i: a0 + (a1 - a0) * i / n
    return [(cx + r * math.cos(at(i)), cy + r * math.sin(at(i)), cx + r * math.cos(at(i + 1)), cy + r * math.sin(at(i + 1))) for i in range(n)]


LETTERS = {  # strokes in a box from -0.5 to 0.5, y down (those of the PC port's src/runtime/gfx/button_icons.cpp)
    'A': [(-.4, .5, 0, -.5), (0, -.5, .4, .5), (-.24, .19, .24, .19)],
    'B': [(-.29, -.5, -.29, .5), (-.29, -.5, .04, -.5), (-.29, -.02, .07, -.02), (-.29, .5, .07, .5)] + arc(.04, -.26, .24, -PI / 2, PI / 2) + arc(.07, .24, .26, -PI / 2, PI / 2),
    'X': [(-.33, -.5, .33, .5), (.33, -.5, -.33, .5)],
    'Y': [(-.34, -.5, 0, .03), (.34, -.5, 0, .03), (0, .03, 0, .5)],
    'R': [(-.29, -.5, -.29, .5), (-.29, -.5, .04, -.5), (-.29, 0, .04, 0), (.02, 0, .32, .5)] + arc(.04, -.25, .25, -PI / 2, PI / 2),
}
COLORS = {'A': (.20, .66, .16), 'B': (.84, .13, .11), 'X': (.14, .42, .98), 'Y': (1.0, .80, .08)}


def distance(x, y, strokes):
    best = 9.
    for x0, y0, x1, y1 in strokes:
        dx, dy = x1 - x0, y1 - y0
        t = max(0., min(1., ((x - x0) * dx + (y - y0) * dy) / (dx * dx + dy * dy)))
        best = min(best, math.hypot(x0 + t * dx - x, y0 + t * dy - y))
    return best


def over(p, c, a):
    o = a + p[3] * (1 - a)
    return p if o <= 0 else tuple((c[i] * a + p[i] * p[3] * (1 - a)) / o for i in range(3)) + (o,)


def face(letter):
    """a round button, x and y from -1 to 1"""
    col, st = COLORS[letter], LETTERS[letter]

    def at(x, y):
        d = math.hypot(x, y)
        if d > .95: return (0, 0, 0, 0)
        k = max(.55, min(1.2, .95 - .2 * y + .15 * (1 - d)))
        if d > .83: k *= .5
        p = tuple(min(1, c * k) for c in col) + (1,)
        g = 1 - (x / .72) ** 2 - ((y + .42) / .38) ** 2
        if g > 0: p = over(p, (1, 1, 1), min(g, 1) * .22)
        if distance((x - .05) / 1.02, (y - .08) / 1.02, st) < .17: p = over(p, tuple(c * .2 for c in col), .75)
        if distance(x / 1.02, y / 1.02, st) < .115: p = (1, 1, 1, 1)
        return p
    return at


def stick(x, y):
    """the right stick from above"""
    d = math.hypot(x, y)
    if d > .95: return (0, 0, 0, 0)
    if d > .78: return (.52, .54, .58, 1)
    if d > .70: return (.08, .08, .09, 1)
    p = (.30 - .1 * y,) * 3 + (1,)
    if d > .62: p = (.62, .64, .68, 1)
    if distance(x / .78, y / .78, LETTERS['R']) < .12: p = (1, 1, 1, 1)
    return p


def disk(x, y):
    """a hard disk with its lid off, for the picture of the memory card (48 x 32, shades of gray)"""
    if abs(x) > .86 or abs(y) > .88: return (0, 0, 0, 1)
    v = .55
    if abs(x) > .80 or abs(y) > .80: v = .95
    px, py = (x + .18) * 1.5, y
    d = math.hypot(px, py)
    if d < .70: v = .85 + .12 * math.cos(2 * math.atan2(py, px) - 1)
    if .70 <= d < .76: v = .25
    if d < .22: v = .35
    if d < .12: v = .9
    ax, ay, bx, by = .66, .58, .12, .12  # the arm
    t = max(0, min(1, ((x - ax) * (bx - ax) + (y - ay) * (by - ay)) / ((bx - ax) ** 2 + (by - ay) ** 2)))
    e = math.hypot((ax + t * (bx - ax) - x) * 1.5, ay + t * (by - ay) - y)
    if e < .17 - .1 * t: v = .12
    if math.hypot((x - ax) * 1.5, y - ay) < .1: v = .8
    return (v, v, v, 1)


def raster(f, w, h, n=6):
    out = []
    for y in range(h):
        row = []
        for x in range(w):
            s = [0., 0., 0., 0.]
            for j in range(n):
                for i in range(n):
                    r, g, b, a = f(2 * (x + (i + .5) / n) / w - 1, 2 * (y + (j + .5) / n) / h - 1)
                    s[0] += r * a; s[1] += g * a; s[2] += b * a; s[3] += a
            a = s[3]
            row.append(tuple(round(255 * c / a) if a else 0 for c in s[:3]) + (round(255 * a / n / n),))
        out.append(row)
    return out


def rgba8(im):
    o = bytearray()
    for ty in range(0, len(im), 4):
        for tx in range(0, len(im[0]), 4):
            t = [im[ty + y][tx + x] for y in range(4) for x in range(4)]
            for p in t: o += bytes((p[3], p[0]))
            for p in t: o += bytes((p[1], p[2]))
    return bytes(o)


def i8(im):
    return bytes(im[ty + y][tx + x][0] for ty in range(0, len(im), 4) for tx in range(0, len(im[0]), 8) for y in range(4) for x in range(8))


def cmpr_block(t):
    """16 colors to a block: the ends of their longest axis"""
    to565 = lambda c: (round(c[0] * 31 / 255) << 11) | (round(c[1] * 63 / 255) << 5) | round(c[2] * 31 / 255)
    un = lambda v: ((v >> 11) * 255 / 31, (v >> 5 & 63) * 255 / 63, (v & 31) * 255 / 31)
    err = lambda a, b: sum((i - j) ** 2 for i, j in zip(a, b))
    best = None
    u = list({c for c in t})
    for a in u:
        for b in u:
            p, q = to565(a), to565(b)
            if p < q: continue
            A, B = un(p), un(q)
            pal = [A, B] + ([tuple((2 * i + j) / 3 for i, j in zip(A, B)), tuple((i + 2 * j) / 3 for i, j in zip(A, B))] if p > q else [])
            e = 0; bits = 0
            for c in t:
                k = min(range(len(pal)), key=lambda k: err(c, pal[k])); e += err(c, pal[k]); bits = bits << 2 | k
            if best is None or e < best[0]: best = (e, p, q, bits)
    return struct.pack('>HHI', *best[1:])


def main():
    faces = {c: raster(face(c), 32, 32) for c in 'ABXY'}
    hd = raster(disk, 48, 32)
    # SELECT CRAFT's bottom row, 608 x 48: the game shows it 1.25 times wider, so these are narrower
    bar = [[(0, 0, 0)] * 608 for _ in range(48)]
    places = [(face('X'), 14, 17, 22, 27, (12, 16, 44, 44)), (stick, 541, 18, 18, 22, (540, 16, 560, 44))]
    for f, x0, y0, w, h, _ in places:
        for y, row in enumerate(raster(f, w, h)):
            for x, p in enumerate(row): bar[y0 + y][x0 + x] = tuple(c * p[3] // 255 for c in p[:3])
    blocks = []  # (number in the texture, its 8 bytes): a tile of 8 x 8 holds four
    for *_, (x0, y0, x1, y1) in places:
        for y in range(y0, y1, 4):
            for x in range(x0, x1, 4):
                n = (y // 8 * 76 + x // 8) * 4 + (y // 4 & 1) * 2 + (x // 4 & 1)
                blocks.append((n, cmpr_block([bar[y + j][x + i] for j in range(4) for i in range(4)])))
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    with open(os.path.join(root, 'src', 'xbox', 'buttons_art.h'), 'w', newline='\n') as o:
        o.write('// Made by tools/xbox_buttons.py: the Xbox buttons, in the GameCube\'s texture layouts.\n#pragma once\n#include "../runtime/ctx.h"\n\nnamespace rt {\n')

        def words(name, b):
            b += bytes(-len(b) % 4)
            w = struct.unpack('<%dI' % (len(b) // 4), b)
            o.write(f'alignas(32) inline constexpr u32 {name}[{len(w)}] = {{\n')
            for i in range(0, len(w), 12): o.write('    ' + ' '.join(f'{v:#x},' for v in w[i:i + 12]) + '\n')
            o.write('};\n')
        for c in 'ABXY': words('kArtButton' + c, rgba8(faces[c]))
        words('kArtDisk', i8(hd))
        o.write('struct ArtBlock {\n    u16 at;\n    u32 a, b;\n};\n// (blocks of the bar below the craft in the hangar)\ninline constexpr ArtBlock kArtBar[] = {\n')
        for n, b in blocks: o.write('    {%d, %#x, %#x},\n' % ((n,) + struct.unpack('<II', b)))
        o.write('};\n}  // namespace rt\n')
    if len(sys.argv) > 1:
        from PIL import Image
        S = Image.new('RGB', (900, 420), (40, 44, 60))
        for i, c in enumerate('ABXY'):
            im = Image.new('RGBA', (32, 32)); im.putdata([p for r in faces[c] for p in r]); big = im.resize((128, 128), 0)
            S.paste(big, (i * 140, 4), big); S.paste(im, (i * 140, 140), im)
        im = Image.new('RGBA', (48, 32)); im.putdata([p for r in hd for p in r]); S.paste(im.resize((240, 160), 0), (600, 4)); S.paste(im, (600, 180))
        im = Image.new('RGB', (608, 48)); im.putdata([p for r in bar for p in r]); S.paste(im.resize((760, 48)), (0, 230)); S.paste(im.crop((0, 0, 60, 48)).resize((300, 192)), (0, 290)); S.paste(im.crop((530, 0, 590, 48)).resize((300, 192)), (400, 290))
        S.save(os.path.join(sys.argv[1], 'buttons.png'))


main()
