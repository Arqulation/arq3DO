# Copyright (c) 2026 Magnominus
#
# SPDX-License-Identifier: GPL-2.0-or-later

# make.py: writes data.h: the intro's letters (ARQ3DO and "Open BIOS", 4 bits a pixel, 16 greys), those of the
# messages' headings, the sound DSP's program and the notes; and player.h, the DSP's program for music CDs. Needs
# Pillow and the arqulators submodule's Chakra Petch Bold.
import math, os
from PIL import Image, ImageDraw, ImageFont

here = os.path.dirname(os.path.abspath(__file__))
text, gap, cap, least = 'ARQ3DO', 6, 7, 4
nudge = (0, 0, 0, 0, 0)  # each pair's pixels more or less than that, by eye

# Spaced by eye: the white between each letter and the one before, row by row over the letters' height
# (rows as wide as cap or wider counted as cap, so an open side like A's doesn't count for all of its
# width), comes to the same on average for every pair: what R-Q and Q-3 have gap pixels apart at their
# closest. No two letters come closer than least pixels.
def glyph(font, ch):
    m = Image.new('L', (200, 200), 0)
    ImageDraw.Draw(m).text((50, 50), ch, font=font, fill=255)
    box = m.getbbox()
    return m.crop((box[0], 0, box[2], 200))

def edges(g):
    rows = {y: [x for x in range(g.width) if g.getpixel((x, y)) >= 17] for y in range(g.height)}
    return {y: xs[0] for y, xs in rows.items() if xs}, {y: xs[-1] for y, xs in rows.items() if xs}

def white(prev, nxt, pos, band):
    (px, pright), nleft = prev, nxt
    total = 0
    for y in band:
        if y in pright and y in nleft:
            total += min(cap, pos + nleft[y] - (px + pright[y]) - 1)
        else:
            total += cap
    return total / len(band)

def closest(prev, nleft, pos):
    px, pright = prev
    return min(pos + nleft[y] - (px + max(pright.get(z, -10 ** 6) for z in (y - 1, y, y + 1))) - 1 for y in nleft)

def layout(font):
    glyphs = [glyph(font, ch) for ch in text]
    sides = [edges(g) for g in glyphs]
    band = sorted(set(y for left, _ in sides for y in left))
    # (the white R-Q and Q-3 have at the closest gap: the one every pair gets)
    def atGap(i):
        prev = (0, sides[i - 1][1])
        pos = 0
        while closest(prev, sides[i][0], pos) < gap:
            pos += 1
        return white(prev, sides[i][0], pos, band)
    target = (atGap(2) + atGap(3)) / 2
    placed, prev = [], None
    for i, g in enumerate(glyphs):
        pos = 0
        if prev:
            pos = prev[0] - 200
            while white(prev, sides[i][0], pos, band) < target or closest(prev, sides[i][0], pos) < least:
                pos += 1
            pos += nudge[i - 1]
        placed.append((g, pos))
        prev = (pos, sides[i][1])
    return placed, max(pos + g.width for g, pos in placed)

size = 70
while True:
    font = ImageFont.truetype(os.path.join(here, '../../../arqulators/app/fonts/ChakraPetch-Bold.ttf'), size)
    placed, width = layout(font)
    if width <= 252:
        break
    size -= 1
canvas = Image.new('L', (width, 200), 0)
for g, pos in placed:
    canvas.paste(Image.composite(g, canvas.crop((pos, 0, pos + g.width, 200)), g), (pos, 0))
logo = canvas.crop(canvas.getbbox())
# (ARQ and 3DO meet between Q and 3)
(m, mpos), (_, ppos) = placed[2], placed[3]
split = (mpos + m.width + ppos) // 2 - canvas.getbbox()[0]
w, h = logo.size
w4 = (w + 7) & ~7
texels = [[(logo.getpixel((x, y)) * 15 + 127) // 255 if x < w else 0 for x in range(w4)] for y in range(h)]

# "Open BIOS", drawn on the pixel grid (as arqGBA's splash has it), below the logo.
SUBTITLE = """
..#######..............................................########.....###....#######......#######..
.#########.............................................#########....###...#########....#########.
###########............................................##########...###..###########..###########
###.....###............................................###....###...###..###.....###..###.....###
###.....###..###.####......######....###.####..........###....###...###..###.....###..###.....###
###.....###..#########....########...#########.........###....###...###..###.....###..###........
###.....###..##########..##########..##########........#########....###..###.....###..#########..
###.....###..###....###..###....###..###....###........##########...###..###.....###...#########.
###.....###..###....###..##########..###....###........###########..###..###.....###....#########
###.....###..###....###..##########..###....###........###.....###..###..###.....###..........###
###.....###..###....###..##########..###....###........###.....###..###..###.....###..###.....###
###.....###..###....###..###.........###....###........###.....###..###..###.....###..###.....###
###########..##########..##########..###....###........###########..###..###########..###########
.#########...#########....#########..###....###........##########...###...#########....#########.
..#######....###.####......########..###....###........#########....###....#######......#######..
.............###.................................................................................
.............###.................................................................................
.............###.................................................................................
.............###.................................................................................
.............###.................................................................................
"""
# At 1.5 times: 3 times, every pixel a 3x3 block, then halved by averaging each 2x2.
grid = SUBTITLE.strip('\n').split('\n')
big = Image.new('L', (len(grid[0]) * 3, len(grid) * 3), 0)
for y, row in enumerate(grid):
    for x, c in enumerate(row):
        if c == '#':
            big.paste(255, (x * 3, y * 3, x * 3 + 3, y * 3 + 3))
small = big.reduce(2)
sub_y, sub_w, sub_h = (h + 7) & ~7, small.size[0], small.size[1]
texels += [[0] * w4 for _ in range(sub_y - h)]
texels += [[(small.getpixel((x, y)) * 15 + 127) // 255 if x < sub_w else 0 for x in range(w4)] for y in range(sub_h)]


# The headings of bios.s's messages: what letters they have, side by side, each from a word on. None goes below the line
heads = ["No disc", "This isn't a 3DO disc", "The disc can't be read"]
head_font = ImageFont.truetype(os.path.join(here, '../../../arqulators/app/fonts/ChakraPetch-Bold.ttf'), 20)
head_letters = ''.join(sorted(set(''.join(heads)) - {' '}))
head_glyphs = []
for ch in head_letters:
    m = Image.new('L', (32, 40), 0)
    ImageDraw.Draw(m).text((0, 0), ch, font=head_font, fill=255)
    head_glyphs.append((m, (m.getbbox()[2] + 7) // 8, round(head_font.getlength(ch))))
head_top = min(m.getbbox()[1] for m, _, _ in head_glyphs)
head_h = max(m.getbbox()[3] for m, _, _ in head_glyphs) - head_top
head_rows = [[(m.getpixel((x, y)) * 15 + 127) // 255 for m, words, _ in head_glyphs for x in range(words * 8)]
             for y in range(head_top, head_top + head_h)]
head_at = [sum(words for _, words, _ in head_glyphs[:i]) for i in range(len(head_glyphs) + 1)]

# --- The sound DSP's program: fourteen voices, each a wave worked out from its phase, and four echoes
#
# What the ARM writes (EI), four words to a voice: its step (32 bits: the phase goes round once a wave) and how loud
# it is left and right. Then how loud everything is.
VOICES, MASTER = 14, 14 * 4
D = lambda i: 0x100 + i                       # the DSP's own memory
HIGH, LOW = lambda v: D(v * 2), lambda v: D(v * 2 + 1)
T, U, LEFT, RIGHT = D(40), D(41), D(42), D(43)
SOFT = lambda v: D(44 + v - 12)               # a pluck, without its edge
ECHO = lambda i: D(48 + i)
IN, OUT = 0xF0, 0x3F0                         # the DMA channels
OUT_LEFT, OUT_RIGHT = 0x3FE, 0x3FF
code = []
def at(a): return 0x8000 | a
def back(a): return 0x8800 | a                # (the result goes there too)
def number(x):                                # -1 to 1
    n = round(x * 32768)
    return 0xC000 | (n & 0x1FFF if -4096 <= n < 4096 else 0x2000 | (n >> 3 & 0x1FFF))
ACC, ONE, TWO, PRODUCT = 0, 1, 2, 3
ADD, CARRY, SUB, PASS = 2, 3, 4, 8            # (PASS: and shifts without the sign)
def op(alu, a, b, *operands, times=0, shift=0):
    # times: how many of the first operands are multiplied (one: by the accumulator)
    n = len(operands)
    assert 1 <= n <= 3
    code.append(n << 13 | (times == 2) << 12 | a << 10 | b << 8 | alu << 4 | (shift & 15))
    code.extend(operands)
def move(a, v): code.extend([0x9800 | a, v])
def square(a, shift, *to): op(PASS, PRODUCT, ACC, at(a), at(a), *to, times=2, shift=shift)

move(LEFT, number(0))
move(RIGHT, number(0))
for v in range(VOICES):
    op(ADD, ONE, TWO, back(LOW(v)), at(v * 4 + 1))
    op(CARRY, ONE, ACC, at(HIGH(v)))
    op(ADD, ACC, TWO, at(v * 4), at(HIGH(v)))
    wave = T
    if v == 0:
        # (1 - x^2)^2: nearly a sine
        square(HIGH(v), -1)
        op(SUB, ACC, TWO, number(0.5), at(T))
        square(T, 1)
        op(SUB, ACC, TWO, number(4 / 15), at(T))
    elif v < 6:
        # x^2: its harmonics are 1/4, 1/9, 1/16...
        square(HIGH(v), -1)
        op(SUB, ACC, TWO, number(1 / 6), at(T))
    elif v < 12:
        # And less some of itself an octave up, which makes the second harmonic 1/2
        op(ADD, ONE, TWO, at(HIGH(v)), at(HIGH(v)), at(U))
        square(HIGH(v), -1, at(T))
        square(U, -3)
        op(SUB, ONE, ACC, back(T))
        op(SUB, ONE, TWO, back(T), number(1 / 8))
    else:
        # x: all of them, the highest taken off
        wave = SOFT(v)
        op(0, ONE, ACC, at(HIGH(v)), at(T), shift=-2)
        op(SUB, ONE, TWO, at(T), at(wave))
        op(ADD, ONE, PRODUCT, number(0.3), back(wave), times=1)
    op(ADD, ONE, PRODUCT, at(wave), at(v * 4 + 2), back(LEFT), times=2)
    op(ADD, ONE, PRODUCT, at(wave), at(v * 4 + 3), back(RIGHT), times=2)
# Four echoes of about a tenth of a second and more, each going round until it has died away in some three seconds, duller
# each time. The memory they go through is the ARM's: what goes out by one channel comes in by another
RATE, DIES = 44100, 3.0
echoes = [round(s * RATE / 2) * 2 for s in (0.0971, 0.1132, 0.1307, 0.1493)]
for i, length in enumerate(echoes):
    op(SUB, ONE, TWO, at(IN + i), at(ECHO(i)))
    op(ADD, ONE, PRODUCT, number(0.55), back(ECHO(i)), times=1)
    op(0, PRODUCT, ACC, at(RIGHT if i & 1 else LEFT), number(0.30), times=2)
    op(ADD, ACC, PRODUCT, at(ECHO(i)), number(10 ** (-3 * length / RATE / DIES)), at(OUT + i), times=2)
for side, to, i in ((LEFT, OUT_LEFT, 0), (RIGHT, OUT_RIGHT, 1)):
    op(ADD, ONE, TWO, at(side), at(ECHO(i)))
    op(ADD, ACC, TWO, at(ECHO(i + 2)), at(T), shift=7)
    op(0, PRODUCT, ACC, at(T), at(MASTER), at(to), times=2)
code.append(0x8380)                           # done until the next sample
assert len(code) <= 512
print('DSP: %d words' % len(code))
code += [0x8380] * (len(code) & 1)

def table(kind, name, values, form='%d', per=12):
    out = ['', 'static const %s %s[%d] = {' % (kind, name, len(values))]
    return out + ['\t' + ', '.join(form % v for v in values[i:i + per]) + ',' for i in range(0, len(values), per)] + ['};']

# --- Everything
lines = ['// Made by intro/make.py: not to be changed by hand', '',
         '#define LOGO_WORDS %d' % (w4 // 8), '#define LOGO_H %d' % h, '#define LOGO_INK %d' % w,
         '#define SUB_Y %d' % sub_y, '#define SUB_W %d' % sub_w, '#define SUB_H %d' % sub_h,
         '#define TEXTURE_H %d' % len(texels), '#define MASTER %d' % MASTER]
# The two halves have their own rows, so that each begins with a word
halves = [[row[:split] + [0] * (-split % 8) for row in texels[:h]],
          [row[split:w] + [0] * (-(w - split) % 8) for row in texels[:h]]]
def packed(rows): return [sum(row[x + i] << (28 - i * 4) for i in range(8)) for row in rows for x in range(0, len(row), 8)]
for name, rows in (('First', halves[0]), ('Second', halves[1]),
                   ('Sub', [row[:sub_w] + [0] * (-sub_w % 8) for row in texels[sub_y:]])):
    lines.append('#define %s_WORDS %d' % (name.upper(), len(rows[0]) // 8))
    lines += table('uint32_t', 'letters' + name, packed(rows), '0x%08x', 10)
lines += ['#define HEAD_WORDS %d' % head_at[-1], '#define HEAD_H %d' % head_h, '#define HEAD_SPACE %d' % round(head_font.getlength(' '))]
lines += table('uint32_t', 'lettersHead', packed(head_rows), '0x%08x', 10)
lines += table('uint8_t', 'headLetters', [ord(ch) for ch in head_letters], '%d', 20)
lines += table('uint8_t', 'headAt', head_at, '%d', 20)
lines += table('uint8_t', 'headWidths', [wide for _, _, wide in head_glyphs], '%d', 20)
lines.insert(3, '#define LOGO_SPLIT %d' % split)
lines += table('uint32_t', 'dspCode', [code[i] << 16 | code[i + 1] for i in range(0, len(code), 2)], '0x%08x', 10)
lines += ['', '#define ECHOES { %s }' % ', '.join(str(n) for n in echoes)]
# Pitches and levels are logarithms to base 2, in 1/256ths: 2^(x/256) for x 0-255, times 4096
lines += table('uint32_t', 'exp2Table', [round(4096 * 2 ** (i / 256)) for i in range(256)], '%d', 16)
def note(hz): return round(256 * math.log2(hz / RATE * 2 ** 20))
notes = {'C1': 32.703, 'C2': 65.406, 'C2_UP': 65.80, 'G2': 97.999, 'C3': 130.81, 'E3': 164.81, 'G3': 196.0,
         'C4': 261.63, 'C4_UP': 262.94, 'E4': 329.63, 'G4': 392.0, 'C5': 523.25, 'F4S': 369.99, 'B4': 493.88}
lines.append('')
lines += ['#define NOTE_%s %d' % (k, note(v)) for k, v in notes.items()]
# The cluster the chord comes out of: 12 pitches spread over 140-260 Hz, in an order that isn't the chord's
cluster = [140 * (260 / 140) ** (((i * 7) % 12) / 11) for i in range(12)]
lines.append('#define CLUSTER { %s }' % ', '.join(str(note(hz)) for hz in cluster))
# A turn of SHAPE_SWING degrees in 128 steps: each step's cosine and sine, times 16384
swing = 22
lines += ['', '#define SHAPE_SWING %d' % swing]
lines += table('int32_t', 'shapeTurn', [f(math.radians(swing * j / 128)) for j in range(129) for f in
               (lambda a: round(16384 * math.cos(a)), lambda a: round(16384 * math.sin(a)))], '%d', 16)
# --- The sound DSP's program for a music CD (player.c): a channel's samples, left and right in turn, as loud as the
# ARM says. How many there are is asked first: that is what fills an empty channel
code.clear()
op(ADD, ONE, TWO, at(0xD0), number(0), at(T))
for to in (OUT_LEFT, OUT_RIGHT):
    op(0, PRODUCT, ACC, at(IN), at(0), at(to), times=2)
code.append(0x8380)
code += [0x8380] * (len(code) & 1)
player = ['// Made by intro/make.py: not to be changed by hand'] + table('uint32_t', 'playerCode',
    [code[i] << 16 | code[i + 1] for i in range(0, len(code), 2)], '0x%08x', 10)
open(os.path.join(here, 'player.h'), 'w').write('\n'.join(player) + '\n')
open(os.path.join(here, 'data.h'), 'w').write('\n'.join(lines) + '\n')
print('letters %dx%d, size %d, split %d; heading %s: %d words, %d high' % (w, h, size, split, head_letters, head_at[-1], head_h))
