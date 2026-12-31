/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// MADAM's cel engine. It walks a list of cel control blocks. For each it decodes rows of source pixels, sends
// every pixel to the four-sided shape it covers in the frame buffer (its corners step along by the block's
// deltas), and mixes it there through the pixel processor.
//
// The ARM stands still while cels are drawn. Costs are a guess for milestone 4. What else isn't settled:
//   - a slanted edge's exact pixels: the corners are whole pixels and a line is filled up to its right end but
//     not with it, but how the edge gets from one line to the next is a guess
//   - a colour that sets its own multiplier and divider: its upper three bits and its lower two,
//     which could be the other way round
//   - whether the step along a row stays changed for the next cel, as the place where a cel ended does
//   - the "Maria" flag, which does nothing here (super-clipping only saves the engine time)

#include "tdo.h"

#include <stdlib.h>
#include <string.h>

enum {
	REG_CONTROL = 0x110, REG_PIXC = 0x120, REG_MODULO = 0x130, REG_CLIP = 0x134, REG_READ_BASE = 0x138,
	REG_WRITE_BASE = 0x13C,
};
#define CCB_SKIP (1u << 31)
#define CCB_LAST (1u << 30)
#define CCB_NEXT_ABSOLUTE (1u << 29)
#define CCB_SOURCE_ABSOLUTE (1u << 28)
#define CCB_PLUT_ABSOLUTE (1u << 27)
#define CCB_LOAD_SIZE (1u << 26)
#define CCB_LOAD_PERSPECTIVE (1u << 25)
#define CCB_LOAD_PIXC (1u << 24)
#define CCB_LOAD_PLUT (1u << 23)
#define CCB_PREAMBLE (1u << 22)
#define CCB_LOAD_POSITION (1u << 21)
#define CCB_CLOCKWISE (1u << 18)
#define CCB_COUNTERCLOCKWISE (1u << 17)
#define CCB_WRONG_WAY_ENDS (1u << 16)
#define CCB_XOR (1u << 11)
#define CCB_AV_IS_CONTROL (1u << 10)
#define CCB_PACKED (1u << 9)
#define CCB_OWN_POSITION (1u << 6)
#define CCB_BACKGROUND (1u << 5)      // a source pixel of 0 is drawn, too
#define CCB_NO_BLACK (1u << 4)        // a result of 0 is written as it is
enum { CONTROL_SWAP = 1 << 27, CONTROL_POSITION_THERE = 1 << 24 };
// Ticks for a control block, a row of the source, a pixel of it, and one drawn; more where it mixes with what is
// there. A run of plain pixels can't go faster than one a tick.
enum { COST_BLOCK = 44, COST_ROW = 8, COST_SOURCE = 1, COST_WRITE = 1, COST_READ = 2, SLICE = 1600 };

// A pixel from the decoder: RGB555, with the bit that picks its half of the pixel processor's control on top
struct Pixel {
	uint16_t color;
	uint16_t multipliers;         // three bits each for red, green and blue
	uint16_t position;            // the bits 15 and 0 that may go out in the place of the colour's
	uint16_t mixed;               // what is written, if that doesn't depend on what is there
	bool clear;
};
struct Source {
	uint32_t at;                  // in bits, from the start of the memory
};

static inline uint32_t load(struct Tdo* t, uint32_t address) { return *tdoRam(t, address); }

static inline uint32_t bits(struct Tdo* t, struct Source* s, int count) {
	uint32_t const word = load(t, s->at >> 3);
	uint32_t const shift = s->at & 31;
	uint64_t both = (uint64_t) word << 32;
	if (shift + count > 32) {
		both |= load(t, (s->at >> 3) + 4);
	}
	s->at += count;
	return (uint32_t) (both << shift >> (64 - count));
}

static const uint8_t depths[8] = { 1, 1, 2, 4, 6, 8, 16, 16 };

// A colour with its lowest blue bit chosen: 0, itself, the highest blue bit or the lowest green one
static uint16_t lowBlue(uint32_t color, uint32_t choice) {
	static const uint8_t from[4] = { 0, 0, 4, 5 };
	choice &= 3;
	return (uint16_t) ((color & ~1u) | (choice ? color >> from[choice] & 1 : 0));
}

static struct Pixel decode(struct Tdo* t, uint32_t v) {
	struct TdoCels* const c = &t->cels;
	bool const uncoded = c->pre0 & 0x10;
	int const depth = depths[c->pre0 & 7];
	struct Pixel p = { 0 };
	if (uncoded && depth == 16) {
		p.color = (uint16_t) v;
	} else if (uncoded && depth == 8) {
		// Three bits of red, three of green, two of blue; the missing ones are copies, or zeros
		int const r = v >> 5, g = v >> 2 & 7, b = v & 3;
		bool const copy = c->pre0 & 8;
		p.color = (uint16_t) ((r << 2 | (copy ? r >> 1 : 0)) << 10 | (g << 2 | (copy ? g >> 1 : 0)) << 5 |
			(b << 3 | (copy ? b << 1 | b >> 1 : 0)) | (c->plut[v & 31] & 0x8000));
	} else {
		// The flags' low bits stand in for the bits that a shallow pixel lacks
		uint32_t index = v & 31;
		if (depth < 5) {
			index = v | (c->flags << 1 & 0x1E & ~((1u << depth) - 1));
		}
		p.color = c->plut[index];
		if (depth == 6 || depth == 16) {
			p.color = (uint16_t) ((p.color & 0x7FFF) | (depth == 6 ? v >> 5 & 1 : v >> 15 & 1) << 15);
		}
	}
	if (depth == 8) {
		p.multipliers = (uint16_t) ((v >> 5) * 0x49);
	} else if (depth == 16) {
		p.multipliers = v >> 5 & 0x1FF;
	}
	p.clear = !(p.color & 0x7FFF) && !(c->flags & CCB_BACKGROUND);
	// The position bits are the pixel's own, or for all the halves of a pixel that the cel starts at
	uint32_t const control = t->madam.regs[REG_CONTROL / 4];
	bool const packed = c->flags & CCB_PACKED;
	p.position = c->flags & CCB_OWN_POSITION ? p.color & 0x8001 : (uint16_t) ((c->y & 0x8000) | (c->x >> 15 & 1));
	if (control & CONTROL_SWAP && (packed || !(c->pre1 & 0x4000))) {
		p.position = (uint16_t) (p.position << 15 | p.position >> 15);
	}
	p.color = lowBlue(p.color, packed ? control >> 20 : c->pre1 >> 12);
	return p;
}

// --- The pixel processor

struct Mixer {
	uint32_t half[2];             // the control for each value of the pixel's top bit
	uint32_t readBase, writeBase;
	int readPitch, writePitch;
	int right, bottom;            // the last column and line that may be drawn
	bool reads[2];
	// A 16-bit colour of its own that nothing is done to but this: its lowest bit chosen, each of its three parts looked up
	// (if there is a table for that), then bits cleared and set
	bool straight;
	const uint8_t* shade[2];
	uint16_t keep, set, own;      // (own: bits that go out as they came in)
	uint8_t blueFrom, blueKeep;   // the lowest bit: from which one it comes, and whether it is there at all
	uint16_t black;               // what a result of 0 becomes
	bool all;                     // a source pixel of 0 is drawn, too
};

static int pitch(uint32_t code) {
	static const uint16_t first[16] = { [1] = 32, [2] = 512, [4] = 256, [8] = 1024 }, second[16] = { [1] = 64, [2] = 128, [8] = 1024 };
	return first[code & 15] + second[code >> 4 & 15];
}

// Times two, four or eight, divided by the same and nothing added: the colour itself, whatever the flags are
static inline bool leavesAlone(uint32_t control) {
	return !(control & 0xE0C1) && (control >> 10 & 7) + 1 == 1u << (control >> 8 & 3) && control >> 8 & 3;
}

// What becomes of each value of red, green or blue, where that depends on nothing else. The tables are kept from cel to cel
static uint16_t mix(struct Tdo* t, const struct Mixer* m, struct Pixel p, uint32_t there);

static const uint8_t* shades(struct Tdo* t, const struct Mixer* m, unsigned half) {
	static struct { uint32_t key; uint8_t to[32]; } kept[16];
	uint32_t const key = 1u << 31 | (t->cels.flags & (CCB_XOR | CCB_AV_IS_CONTROL)) << 8 | m->half[half];
	unsigned const at = (key ^ key >> 4 ^ key >> 8 ^ key >> 12) & 15;
	if (kept[at].key != key) {
		for (uint32_t v = 0; v < 32; v++) {
			struct Pixel const grey = { .color = (uint16_t) (half << 15 | v * 0x421) };
			kept[at].to[v] = mix(t, m, grey, 0) >> 5 & 31;
		}
		kept[at].key = key;
	}
	return kept[at].to;
}

static struct Mixer mixer(struct Tdo* t) {
	const uint32_t* const r = t->madam.regs;
	struct TdoCels const* const c = &t->cels;
	struct Mixer m = {
		.half = { c->pixc & 0xFFFF, c->pixc >> 16 },
		.readBase = r[REG_READ_BASE / 4], .writeBase = r[REG_WRITE_BASE / 4],
		.readPitch = pitch(r[REG_MODULO / 4]), .writePitch = pitch(r[REG_MODULO / 4] >> 8),
		.right = r[REG_CLIP / 4] & 0x7FF, .bottom = r[REG_CLIP / 4] >> 16 & 0x7FF,
	};
	// The flags may choose one half for all
	if (c->flags & 0x100) {
		m.half[0] = m.half[1] = m.half[c->flags >> 7 & 1];
	}
	for (int i = 0; i < 2; i++) {
		m.reads[i] = m.half[i] & 0x8000 || (m.half[i] >> 6 & 3) == 2;
	}
	uint32_t const cobs = r[REG_CONTROL / 4];
	unsigned const top = cobs >> 30, low = cobs >> 28 & 3;
	// The bits 15 and 0 may be the position: the pixel's own, or the same for the whole cel
	uint16_t const chosen = (uint16_t) ((top == 3 ? 0x8000 : 0) | (low == 3));
	bool const swapped = cobs & CONTROL_SWAP && (c->flags & CCB_PACKED || !(c->pre1 & 0x4000));
	m.straight = c->pre0 & 0x10 && depths[c->pre0 & 7] == 16 && !(chosen && swapped);
	for (unsigned i = 0; i < 2 && m.straight; i++) {
		if (!leavesAlone(m.half[i])) {
			m.straight = !m.reads[i] && (m.half[i] >> 13 & 3) != 1;
			m.shade[i] = m.straight ? shades(t, &m, i) : NULL;
		}
	}
	m.keep = (uint16_t) ((top ? 0xFFFF : 0x7FFF) & (low ? 0xFFFF : 0xFFFE) & ~chosen);
	m.set = (uint16_t) ((top == 1 ? 0x8000 : 0) | (low == 1));
	if (c->flags & CCB_OWN_POSITION) {
		m.own = chosen;
	} else {
		m.set |= ((c->y & 0x8000) | (c->x >> 15 & 1)) & chosen;
	}
	unsigned const blue = (c->flags & CCB_PACKED ? cobs >> 20 : c->pre1 >> 12) & 3;
	m.blueFrom = blue < 2 ? 0 : blue + 2;
	m.blueKeep = blue > 0;
	m.black = c->flags & CCB_NO_BLACK ? 0 : 0x0400;
	m.all = c->flags & CCB_BACKGROUND;
	return m;
}

static int channel(uint32_t color, int i) { return color >> (10 - i * 5) & 31; }

// The three parts of a colour, apart: blue at bit 0, red at 10, green at 21. Each has room for eight bits
enum { PART_ONE = 1 | 1 << 10 | 1 << 21, PART_COLOR = PART_ONE * 31, PART_ALL = PART_ONE * 255 };
static inline uint32_t apart(uint32_t color) { return (color | color << 16) & PART_COLOR; }

// The plain sums, all three parts at once: a colour times and over something, plus another, perhaps halved, at most 31.
// The multipliers are the control's or the pixel's own (its bits 13 and 14: 0 or 1), and the flags change nothing
static inline uint32_t plainSum(uint32_t control, uint32_t own, uint32_t there, uint32_t multipliers) {
	uint32_t const first = control & 0x8000 ? there : own;
	unsigned const over = control >> 8 & 3 ? control >> 8 & 3 : 4;
	uint32_t sum;
	if (control >> 13 & 1) {
		sum = (first & 31) * ((multipliers & 7) + 1) | (first >> 10 & 31) * ((multipliers >> 6 & 7) + 1) << 10 |
			(first >> 5 & 31) * ((multipliers >> 3 & 7) + 1) << 21;
	} else {
		sum = apart(first) * ((control >> 10 & 7) + 1);
	}
	sum = sum >> over & PART_ONE * (255u >> over);
	switch (control >> 6 & 3) {
	case 1: sum += (control >> 1 & 31) * PART_ONE; break;
	case 2: sum += apart(there); break;
	case 3: sum += apart(own); break;
	}
	sum = sum >> (control & 1) & PART_ALL;
	sum = (sum | ((sum >> 5 | sum >> 6 | sum >> 7) & PART_ONE) * 31) & PART_COLOR;
	return (sum | sum >> 16) & 0x7FFF;
}

// What the pixel processor makes of a pixel and of what is there
static uint16_t mix(struct Tdo* t, const struct Mixer* m, struct Pixel p, uint32_t there) {
	uint32_t const flags = t->cels.flags;
	uint32_t const control = m->half[p.color >> 15];
	uint32_t const cobs = t->madam.regs[REG_CONTROL / 4];
	uint32_t out = p.color, position = p.position;
	if (!leavesAlone(control)) {
		if (m->reads[p.color >> 15] && cobs & CONTROL_POSITION_THERE) {
			position = there & 0x8001;
		}
		there = lowBlue(there, cobs >> 22);
		uint32_t const first = control & 0x8000 ? there : p.color;
		int const av = control >> 1 & 31;
		bool const steered = flags & CCB_AV_IS_CONTROL;
		out = p.color & 0x8000;
		bool const plain = !(control & 0x4000) && !(flags & (CCB_XOR | CCB_AV_IS_CONTROL));
		if (plain) {
			out |= plainSum(control, p.color, there, p.multipliers);
		}
		for (int i = plain ? 3 : 0; i < 3; i++) {
			int const own = channel(p.color, i);
			int by = control >> 10 & 7, over = control >> 8 & 3;
			switch (control >> 13 & 3) {
			case 1:
				by = p.multipliers >> (6 - i * 3) & 7;
				break;
			case 2:
				by = own >> 2;
				over = own & 3 ? own & 3 : over;
				break;
			case 3:
				by = own >> 2;
				break;
			}
			int const a = channel(first, i) * (by + 1) >> (over ? over : 4);
			int b = 0;
			switch (control >> 6 & 3) {
			case 1: b = steered ? 0 : av; break;
			case 2: b = channel(there, i); break;
			case 3: b = own; break;
			}
			int sum;
			if (steered) {
				int const less = av >> 3 & 3;
				b >>= less == 3 ? own & 3 : less;
			}
			if (flags & CCB_XOR) {
				sum = a ^ b;
			} else if (steered) {
				if (av & 2) {
					b = (b ^ 16) - 16;    // its top bit is a sign
				}
				sum = av & 1 ? a - b : a + b;
			} else {
				sum = a + b;
			}
			sum >>= control & 1;
			if (steered && av & 4) {
				sum &= 31;
			}
			out |= (uint32_t) (sum < 0 ? 0 : sum > 31 ? 31 : sum) << (10 - i * 5);
		}
	}
	if (!(out & 0x7FFF) && !(flags & CCB_NO_BLACK)) {
		out |= 0x0400;
	}
	switch (cobs >> 30) {
	case 0: out &= 0x7FFF; break;
	case 1: out |= 0x8000; break;
	case 3: out = (out & 0x7FFF) | (position & 0x8000); break;
	}
	switch (cobs >> 28 & 3) {
	case 0: out &= ~1u; break;
	case 1: out |= 1; break;
	case 3: out = (out & ~1u) | (position & 1); break;
	}
	return (uint16_t) out;
}

// The pixels of one line from left up to right, but not right itself, as far as they are inside the clip window
static inline void span(struct Tdo* t, const struct Mixer* m, struct Pixel p, int left, int right, int y) {
	bool const reads = m->reads[p.color >> 15];
	unsigned const half = y & 1 ? 0 : 16;
	left = left < 0 ? 0 : left;
	right = right > m->right ? m->right + 1 : right;
	for (int x = left; x < right; x++) {
		uint32_t out = p.mixed;
		if (reads) {
			out = mix(t, m, p, load(t, m->readBase + (uint32_t) ((y >> 1) * m->readPitch + x) * 4) >> half & 0xFFFF);
		}
		uint32_t* const word = tdoRam(t, m->writeBase + (uint32_t) ((y >> 1) * m->writePitch + x) * 4);
		*word = (*word & 0xFFFF0000u >> half) | out << half;
	}
	if (left < right) {
		t->cels.cost += (right - left) * (COST_WRITE + (reads ? COST_READ : 0));
	}
}

// --- The shape

static int whole(int64_t v) {
	v >>= 16;
	return v < -0x8000 ? -0x8000 : v > 0x7FFF ? 0x7FFF : (int) v;
}

// The whole pixel so many steps (12.20) from a place (16.16). Up to column near 32 bits hold the sum in 12.20.
static inline int place(int64_t at, int64_t step, int column, int near) {
	if (column <= near) {
		return (int32_t) (((uint32_t) at << 4) + (uint32_t) step * (uint32_t) column) >> 20;
	}
	return whole(at + (step * column >> 4));
}

enum Facing { NOTHING, DRAWN, WRONG_WAY };

// Where the shape's edges cross a line, from left to right, and which of them go up when one goes round it clockwise
static int crossings(const int x[4], const int y[4], int row, int cross[4], bool up[4]) {
	int count = 0;
	for (int i = 0; i < 4; i++) {
		int a = i, b = (i + 1) & 3;
		bool const rises = y[a] > y[b];
		if (rises) {
			int const swap = a;
			a = b;
			b = swap;
		}
		if (row < y[a] || row >= y[b]) {
			continue;
		}
		int at = x[a];
		if (x[b] != at && row != y[a]) {
			// Rounded down, so that two shapes agree on the edge they share
			int64_t const over = (int64_t) (x[b] - x[a]) * (row - y[a]);
			int const high = y[b] - y[a];
			at += (int) (over >= 0 ? over / high : -((-over + high - 1) / high));
		}
		int k = count++;
		for (; k && cross[k - 1] > at; k--) {
			cross[k] = cross[k - 1];
			up[k] = up[k - 1];
		}
		cross[k] = at;
		up[k] = rises;
	}
	return count;
}

// The pixels of a turned cel are a few small shapes over and over. Those met last are kept as the pieces of lines they
// cover, counted from their first corner.
enum { SMALL = 4, PIECES = 8, KEPT = 256 };
struct Outline {
	uint32_t key;                 // the other three corners, with a bit on top so that none is 0
	uint8_t count;                // more than PIECES: it doesn't fit
	struct { int8_t row, left, right; bool up; } piece[PIECES];
};
static struct Outline outlines[KEPT];

static inline const struct Outline* outline(const int x[4], const int y[4]) {
	uint32_t key = 1u << 18, all = 0;
	for (int i = 1; i < 4; i++) {
		uint32_t const dx = (uint32_t) x[i] - (uint32_t) x[0] + SMALL, dy = (uint32_t) y[i] - (uint32_t) y[0] + SMALL;
		all |= dx | dy;
		key |= (dx | dy << 3) << (i - 1) * 6;
	}
	if (all >= SMALL * 2) {
		return NULL;
	}
	struct Outline* const o = &outlines[key * 0x9E3779B1u >> 24];
	if (o->key != key) {
		int const cx[4] = { 0, x[1] - x[0], x[2] - x[0], x[3] - x[0] }, cy[4] = { 0, y[1] - y[0], y[2] - y[0], y[3] - y[0] };
		o->key = key;
		o->count = 0;
		for (int row = -SMALL; row < SMALL; row++) {
			int cross[4];
			bool up[4];
			int const count = crossings(cx, cy, row, cross, up);
			for (int i = 0; i + 1 < count; i += 2) {
				if (cross[i] == cross[i + 1]) {
					continue;
				}
				if (o->count < PIECES) {
					o->piece[o->count].row = (int8_t) row;
					o->piece[o->count].left = (int8_t) cross[i];
					o->piece[o->count].right = (int8_t) cross[i + 1];
					o->piece[o->count].up = up[i];
				}
				o->count++;
			}
		}
	}
	return o->count <= PIECES ? o : NULL;
}

// One piece of a line, if its side may be seen
static inline enum Facing piece(struct Tdo* t, const struct Mixer* m, struct Pixel p, int left, int right, int row, bool up,
		enum Facing before) {
	if (!(t->cels.flags & (up ? CCB_CLOCKWISE : CCB_COUNTERCLOCKWISE))) {
		return before == NOTHING ? WRONG_WAY : before;
	}
	span(t, m, p, left, right, row);
	return before == NOTHING ? DRAWN : before;
}

// Draws the four-sided shape. Which way it faces is found on each line, from the edge on the left: going round
// clockwise that one goes up. So a twisted shape can have one half drawn and the other left out.
// o: what outline() has for it
static inline enum Facing shape(struct Tdo* t, const struct Mixer* m, struct Pixel p, const int x[4], const int y[4],
		const struct Outline* o) {
	uint32_t const flags = t->cels.flags;
	enum Facing result = NOTHING;
	if (o) {
		for (int i = 0; i < o->count; i++) {
			int const row = y[0] + o->piece[i].row;
			if (row >= 0 && row <= m->bottom) {
				result = piece(t, m, p, x[0] + o->piece[i].left, x[0] + o->piece[i].right, row, o->piece[i].up, result);
			}
		}
		return result;
	}
	if (y[0] == y[1] && x[1] == x[2] && y[2] == y[3] && x[3] == x[0]) {
		if (x[0] == x[1] || y[0] == y[3]) {
			return NOTHING;
		}
		if (!(flags & ((x[0] < x[1]) == (y[0] < y[3]) ? CCB_CLOCKWISE : CCB_COUNTERCLOCKWISE))) {
			return WRONG_WAY;
		}
		int const left = x[0] < x[1] ? x[0] : x[1], right = x[0] < x[1] ? x[1] : x[0];
		int const top = y[0] < y[3] ? y[0] : y[3], bottom = y[0] < y[3] ? y[3] : y[0];
		for (int row = top < 0 ? 0 : top; row < bottom && row <= m->bottom; row++) {
			span(t, m, p, left, right, row);
		}
		return DRAWN;
	}
	int top = y[0], bottom = y[0];
	for (int i = 1; i < 4; i++) {
		top = y[i] < top ? y[i] : top;
		bottom = y[i] > bottom ? y[i] : bottom;
	}
	for (int row = top < 0 ? 0 : top; row < bottom && row <= m->bottom; row++) {
		int cross[4];
		bool up[4];
		int const count = crossings(x, y, row, cross, up);
		for (int i = 0; i + 1 < count; i += 2) {
			if (cross[i] != cross[i + 1]) {
				result = piece(t, m, p, cross[i], cross[i + 1], row, up[i], result);
			}
		}
	}
	return result;
}

// --- The control block

struct Row {
	int64_t x, y;                 // where the row starts, 16.16
	int64_t hdx, hdy;             // from one pixel to the next, 12.20, on this row's top edge
	int64_t hdxNext, hdyNext;     // and on its bottom edge
	int32_t at[4], by[4];         // where the next pixel starts, 12.20, and its step: x and y on the top edge and on the bottom one
	int cornerX[4], cornerY[4];   // a pixel's corners as whole pixels, clockwise from the top left
	bool empty;                   // none of its pixels covers anything
	bool first;                   // no pixel of the cel has been drawn yet
	int skip;                     // so many of its first pixels aren't there
	int column;                   // the next pixel
	int near;                     // up to this column 32 bits hold those
	int from, to;                 // no pixel before from, nor to or any after it, can be on the screen
};

static inline void rightCorners(struct Row* r) {
	r->cornerX[1] = r->at[0] >> 20;
	r->cornerY[1] = r->at[1] >> 20;
	r->cornerX[2] = r->at[2] >> 20;
	r->cornerY[2] = r->at[3] >> 20;
}

// Goes along the row by so many pixels, to where the right corners of the last one are
static inline void along(const struct TdoCels* c, struct Row* r, int count) {
	r->column += count;
	if (r->column <= r->near) {
		for (int i = 0; i < 4; i++) {
			r->at[i] = (int32_t) ((uint32_t) r->at[i] + (uint32_t) r->by[i] * (uint32_t) count);
		}
		rightCorners(r);
		return;
	}
	r->cornerX[1] = place(r->x, r->hdx, r->column, -1);
	r->cornerY[1] = place(r->y, r->hdy, r->column, -1);
	r->cornerX[2] = place(r->x + c->vdx, r->hdxNext, r->column, -1);
	r->cornerY[2] = place(r->y + c->vdy, r->hdyNext, r->column, -1);
}

// Sets out at the row's start. likely: a column that few rows go past
static void setOut(const struct TdoCels* c, struct Row* r, int likely) {
	int64_t const at[4] = { r->x * 16, r->y * 16, (r->x + c->vdx) * 16, (r->y + c->vdy) * 16 };
	int64_t const by[4] = { r->hdx, r->hdy, r->hdxNext, r->hdyNext };
	r->near = likely;
	for (int i = 0; i < 4; i++) {
		int64_t const end = at[i] + by[i] * likely;
		r->at[i] = (int32_t) at[i];
		r->by[i] = (int32_t) by[i];
		if (at[i] != r->at[i] || by[i] != r->by[i]) {
			r->near = -1;
		} else if (end != (int32_t) end) {
			// (It leaves the 2048 pixels on either side of the screen's corner)
			uint32_t const room = by[i] > 0 ? (uint32_t) INT32_MAX - (uint32_t) r->at[i] : (uint32_t) r->at[i] + 0x80000000u;
			int const most = (int) (room / (by[i] > 0 ? (uint32_t) r->by[i] : 0u - (uint32_t) r->by[i]));
			r->near = most < r->near ? most : r->near;
		}
	}
}

// The next pixel's corners: its left ones are the last one's right ones. False if those are the same, so that it
// covers nothing: most pixels of a cel that is made much smaller are like that.
static inline bool step(const struct TdoCels* c, struct Row* r) {
	int* const x = r->cornerX;
	int* const y = r->cornerY;
	x[0] = x[1];
	y[0] = y[1];
	x[3] = x[2];
	y[3] = y[2];
	if (r->column < r->near) {
		r->column++;
		for (int i = 0; i < 4; i++) {
			r->at[i] += r->by[i];
		}
		rightCorners(r);
	} else {
		along(c, r, 1);
	}
	return ((x[0] ^ x[1]) | (y[0] ^ y[1]) | (x[2] ^ x[3]) | (y[2] ^ y[3])) != 0;
}

static void startRow(const struct TdoCels* c, struct Row* r, int width) {
	int* const x = r->cornerX;
	int* const y = r->cornerY;
	r->hdxNext = r->hdx + c->hddx;
	r->hdyNext = r->hdy + c->hddy;
	r->skip = c->pre0 >> 24 & 15;
	r->column = 0;
	r->near = -1;
	along(c, r, width);
	x[0] = x[1];
	y[0] = y[1];
	x[3] = x[2];
	y[3] = y[2];
	r->column = 0;
	setOut(c, r, width > 512 ? 512 : width);
	along(c, r, 0);
	// If its ends are in one column or on one line, so is all between them
	r->empty = (x[0] == x[1] && x[1] == x[2] && x[2] == x[3]) || (y[0] == y[1] && y[1] == y[2] && y[2] == y[3]);
}

// Narrows from and to down to the pixels that may be between 0 and last on one axis, with a few to spare. Both of the
// row's edges go by d (12.20) from one pixel to the next, and start at a and b (16.16)
static void clip(struct Row* r, int64_t a, int64_t b, int64_t d, int last) {
	int64_t const low = (a < b ? a : b) * 16, high = (a < b ? b : a) * 16;
	int64_t const past = low - ((int64_t) (last + 2) << 20), before = -high - (1 << 20);  // above 0: outside
	int64_t from = 0, to = r->to;
	if (!d) {
		to = past > 0 || before > 0 ? 0 : to;
	} else {
		from = (d > 0 ? before / d : past / -d) - 2;
		to = (d > 0 ? -past / d : -before / -d) + 3;
	}
	r->from = from > r->from ? (int) (from < r->to ? from : r->to) : r->from;
	r->to = to < r->to ? (int) (to > 0 ? to : 0) : r->to;
}

static void clipRow(const struct TdoCels* c, const struct Mixer* m, struct Row* r, int width) {
	r->from = 0;
	r->to = width;
	// (Which way the first one faces may end the cel, even one off the screen. And edges that aren't parallel
	// could leave the screen and come back)
	if (!(r->first && c->flags & CCB_WRONG_WAY_ENDS) && !c->hddx && !c->hddy) {
		clip(r, r->x, r->x + c->vdx, r->hdx, m->right);
		clip(r, r->y, r->y + c->vdy, r->hdy, m->bottom);
	}
}

// How many of the next pixels are certainly off the screen
static inline int offScreen(const struct Row* r, int count) {
	if (r->column >= r->from && r->column < r->to) {
		return 0;
	}
	int const until = r->column < r->from && r->from < r->to ? r->from - r->column : count;
	return until < count ? until : count;
}

// Whether a part of the cel may face a way that is drawn: one of its corners does. A bent one, such as a tile of a
// hilly ground, can face away at its first corner alone
static bool cornerSeen(const struct TdoCels* c) {
	int64_t const lines = ((c->pre0 >> 6 & 0x3FF) + 1) << (!(c->flags & CCB_PACKED) && (c->pre0 & 7) == 6 && c->pre1 & 0x800);
	// (Of a packed cel only the longest row could tell its width: it is taken for wide)
	int64_t const width = c->flags & CCB_PACKED ? 1024 : (c->pre1 & 0x7FF) + 1;
	// Along the top and the bottom, and down the left and the right side, in 12.20
	int64_t side[4][2] = {
		{ c->hdx * width, c->hdy * width },
		{ (c->hdx + c->hddx * lines) * width, (c->hdy + c->hddy * lines) * width },
		{ c->vdx * lines * 16, c->vdy * lines * 16 },
	};
	uint64_t all = 0;
	for (int i = 0; i < 2; i++) {
		side[3][i] = side[2][i] + side[1][i] - side[0][i];
		for (int k = 0; k < 4; k++) {
			all |= (uint64_t) (side[k][i] < 0 ? -side[k][i] : side[k][i]);
		}
	}
	// (Large ones less exactly, so that a product fits)
	int const less = all >> 30 ? 34 - __builtin_clzll(all) : 0;
	int64_t turns[4];
	for (int i = 0; i < 4; i++) {
		int64_t const *const along = side[i >> 1], *const down = side[2 + (i & 1)];
		turns[i] = (along[0] >> less) * (down[1] >> less) - (along[1] >> less) * (down[0] >> less);
	}
	for (int i = 0; i < 4; i++) {
		if ((turns[i] > 0 && c->flags & CCB_CLOCKWISE) || (turns[i] < 0 && c->flags & CCB_COUNTERCLOCKWISE)) {
			return true;
		}
	}
	return false;
}

// Draws the pixel that step came to. The first one that would be drawn may end the whole cel, if it faces the wrong
// way: then it returns false
static inline bool draw(struct Tdo* t, const struct Mixer* m, struct Row* r, struct Pixel p, const struct Outline* o) {
	enum Facing const facing = shape(t, m, p, r->cornerX, r->cornerY, o);
	if (facing == WRONG_WAY && r->first && t->cels.flags & CCB_WRONG_WAY_ENDS && !cornerSeen(&t->cels)) {
		return false;
	}
	r->first = r->first && facing == NOTHING;
	return true;
}

// The pixels of a cel by their value, worked out when they first come up
struct Known {
	struct Pixel pixel[256];
	bool have[256];
};

// What is written for a source pixel where the mixer is straight
static inline uint16_t straightColor(const struct Mixer* m, uint32_t v) {
	return (uint16_t) ((v & 0xFFFE) | (v >> m->blueFrom & m->blueKeep));
}

static inline uint32_t straightOut(const struct Mixer* m, uint32_t v, uint32_t out) {
	return ((out | (out & 0x7FFF ? 0 : m->black)) & m->keep) | m->set | (v & m->own);
}

static inline uint32_t straight(const struct Mixer* m, uint32_t v) {
	uint32_t const color = straightColor(m, v);
	const uint8_t* const shade = m->shade[color >> 15];
	return straightOut(m, v, !shade ? color :
		(color & 0x8000u) | (uint32_t) shade[color >> 10 & 31] << 10 | (uint32_t) shade[color >> 5 & 31] << 5 | shade[color & 31]);
}

// So many words of memory in one piece, or NULL
static inline uint32_t* piece32(struct Tdo* t, uint32_t address, int count) {
	uint32_t* const first = tdoRam(t, address);
	return tdoRam(t, address + (uint32_t) (count - 1) * 4) - first == count - 1 ? first : NULL;
}

static inline struct Pixel known(struct Tdo* t, const struct Mixer* m, struct Known* k, uint32_t v, int depth) {
	if (depth <= 8 && k->have[v]) {
		return k->pixel[v];
	}
	if (m->straight) {
		return (struct Pixel) { .color = straightColor(m, v), .mixed = (uint16_t) straight(m, v), .clear = !(v & 0x7FFF) && !m->all };
	}
	struct Pixel p = decode(t, v);
	if (!m->reads[p.color >> 15]) {
		p.mixed = mix(t, m, p, 0);
	}
	if (depth <= 8) {
		k->have[v] = true;
		k->pixel[v] = p;
	}
	return p;
}

// Where the pixels of a stretch of a row come from: so many bits each, or a word if the source is laid out as a frame buffer
struct Stretch {
	uint32_t at;                  // in bits, or the address of a word
	bool framed, same;            // (same: they are all the one pixel)
	int half, depth;
};

typedef int32_t Four __attribute__((vector_size(16)));
typedef int16_t Corners __attribute__((vector_size(8)));      // x and y of a pixel's upper right corner, then of its lower right one
union Pairs { Corners c; uint32_t pair[2]; };

// Two small numbers next to each other
static inline uint32_t beside(uint32_t pair) { return (pair | pair >> 13) & 63; }

// The next pixels of a turned cel, as many of these as have their places in 32 bits, and says how many that was. Their
// corners go along together. Most cover a piece of one line, which is drawn right here.
static int turnedRun(struct Tdo* t, const struct Mixer* m, struct Known* k, struct Row* r, const struct Stretch* s, struct Pixel p,
		int count) {
	uint32_t const flags = t->cels.flags;
	count = count < r->near - r->column ? count : r->near - r->column;
	// (A pixel that may end the cel is the general way's)
	if (count <= 0 || (r->first && flags & CCB_WRONG_WAY_ENDS)) {
		return 0;
	}
	int const before = r->column, from = r->from > before ? r->from : before;
	int const to = r->to < before + count ? r->to : before + count;
	Four at, by;
	memcpy(&at, r->at, sizeof(at));
	memcpy(&by, r->by, sizeof(by));
	Four const start = at;
	at += by * (from - before);
	Corners now = __builtin_convertvector(at >> 20, Corners);
	int64_t cost = 0;
	for (int i = from; i < to; i++) {
		Corners const last = now;
		at += by;
		now = __builtin_convertvector(at >> 20, Corners);
		union Pairs const old = { last }, new = { now };
		if (old.pair[0] == new.pair[0] && old.pair[1] == new.pair[1]) {
			continue;
		}
		Corners const first = (union Pairs) { .pair = { old.pair[0], old.pair[0] } }.c;
		union Pairs const right = { now - first + SMALL }, left = { last - first + SMALL };
		const struct Outline* o = NULL;
		if (!((right.pair[0] | right.pair[1] | left.pair[1]) & 0x10001u * (0x10000 - SMALL * 2))) {
			uint32_t const key = 1u << 18 | beside(right.pair[0]) | beside(right.pair[1]) << 6 | beside(left.pair[1]) << 12;
			o = &outlines[key * 0x9E3779B1u >> 24];
			o = o->key == key ? o : outline((int[4]) { last[0], now[0], now[2], last[2] }, (int[4]) { last[1], now[1], now[3], last[3] });
			if (!o->count) {
				continue;
			}
		}
		if (!s->same) {
			uint32_t const v = s->framed ? load(t, s->at + (uint32_t) (i - before) * 4) >> s->half & 0xFFFF :
				bits(t, &(struct Source) { s->at + (uint32_t) ((i - before) * s->depth) }, s->depth);
			p = known(t, m, k, v, s->depth);
			if (p.clear) {
				continue;
			}
		}
		if (o && o->count == 1) {
			int const y = last[1] + o->piece[0].row;
			if (flags & (o->piece[0].up ? CCB_CLOCKWISE : CCB_COUNTERCLOCKWISE) && y >= 0 && y <= m->bottom) {
				bool const reads = m->reads[p.color >> 15];
				unsigned const half = y & 1 ? 0 : 16;
				int const end = last[0] + o->piece[0].right, stop = end > m->right ? m->right + 1 : end;
				int x = last[0] + o->piece[0].left;
				for (x = x < 0 ? 0 : x; x < stop; x++) {
					uint32_t out = p.mixed;
					if (reads) {
						out = mix(t, m, p, load(t, m->readBase + (uint32_t) ((y >> 1) * m->readPitch + x) * 4) >> half & 0xFFFF);
					}
					uint32_t* const word = tdoRam(t, m->writeBase + (uint32_t) ((y >> 1) * m->writePitch + x) * 4);
					*word = (*word & 0xFFFF0000u >> half) | out << half;
					cost += COST_WRITE + (reads ? COST_READ : 0);
				}
			}
			continue;
		}
		int const x[4] = { last[0], now[0], now[2], last[2] }, y[4] = { last[1], now[1], now[3], last[3] };
		shape(t, m, p, x, y, o);
	}
	t->cels.cost += cost;
	at = start + by * count;
	memcpy(r->at, &at, sizeof(at));
	r->column += count;
	rightCorners(r);
	return count;
}

// A row of a cel that is upright, or lies on its side: then its pixels go down or up the screen, and the row is so
// many of the screen's columns
struct Strip {
	int64_t at, step;             // where the row starts, and from one pixel to the next
	int top, bottom;              // the lines (or columns) it covers, but not bottom itself
	int column;                   // the next pixel
	int near;                     // up to this column 32 bits hold the sums: see place
	bool sideways;
	bool own;                     // upright, one line high and a column to each pixel (but for those past near)
	// Slanted: one column of the screen, whose pixels are higher on one side than on the other. The right side's
	// place and step are at and step, the left's are these
	bool slanted;
	int64_t leftAt, leftStep;
};

static inline int stripEdge(const struct Strip* s, int column) {
	int const edge = place(s->at, s->step, column, s->near);
	// An edge that falls to the left reaches the column only on the line below the one it starts on: see crossings
	return s->slanted ? edge + (edge < place(s->leftAt, s->leftStep, column, s->near)) : edge;
}

// Whether the next pixel is off the screen or covers nothing
static inline bool stripMisses(const struct Mixer* m, const struct Strip* s) {
	int const one = stripEdge(s, s->column), other = stripEdge(s, s->column + 1);
	if (s->sideways) {
		return one == other || (one <= 0 && other <= 0) || (one > m->bottom && other > m->bottom);
	}
	return one == other || other <= 0 || one > m->right;
}

// The next pixels, all of one colour
static inline void fillStrip(struct Tdo* t, const struct Mixer* m, struct Strip* s, struct Pixel p, int count) {
	int const one = stripEdge(s, s->column), other = stripEdge(s, s->column += count);
	if (s->sideways) {
		int const top = one < other ? one : other, bottom = one < other ? other : one;
		for (int y = top < 0 ? 0 : top; y < bottom && y <= m->bottom; y++) {
			span(t, m, p, s->top, s->bottom, y);
		}
		return;
	}
	for (int y = s->top; y < s->bottom; y++) {
		span(t, m, p, one, other, y);
	}
}

// A row of 16-bit pixels from a word on (from its lower half if odd), on an upright strip whose places 32 bits hold
static void stretchRow(struct Tdo* t, const struct Mixer* m, const struct Strip* s, uint32_t source, bool framed, int half,
		int first, int width) {
	uint32_t at = (uint32_t) s->at << 4;    // (pixels that are skipped take no place)
	int left = (int32_t) at >> 20, drawn = 0;
	for (int i = first; i < width && left <= m->right; i++) {
		int const from = left < 0 ? 0 : left, next = (int32_t) (at += (uint32_t) s->step) >> 20;
		int const to = next > m->right ? m->right + 1 : next;
		left = next;
		if (from >= to) {
			continue;
		}
		uint32_t const v = (framed ? load(t, source + (uint32_t) i * 4) >> half : load(t, source + (uint32_t) i * 2) >> (~((source >> 1) + (uint32_t) i) & 1) * 16) & 0xFFFF;
		if (!(v & 0x7FFF) && !m->all) {
			continue;
		}
		uint32_t const out = straight(m, v);
		for (int y = s->top; y < s->bottom; y++) {
			unsigned const lower = y & 1 ? 0 : 16;
			uint32_t const line = m->writeBase + (uint32_t) ((y >> 1) * m->writePitch) * 4;
			for (int x = from; x < to; x++) {
				uint32_t* const word = tdoRam(t, line + (uint32_t) x * 4);
				*word = (*word & 0xFFFF0000u >> lower) | out << lower;
			}
		}
		drawn += (to - from) * (s->bottom - s->top);
	}
	t->cels.cost += drawn * COST_WRITE;
}

// The same for pixels in their own size: a line at once. Says no if the memory isn't in one piece, or is its own source
static bool copyStraight(struct Tdo* t, const struct Mixer* m, uint32_t source, bool framed, int half, uint32_t here,
		unsigned lower, int count) {
	unsigned const odd = framed ? 0 : source >> 4 & 1;
	int const words = framed ? count : (int) (count + odd + 1) >> 1;
	const uint32_t* const from = piece32(t, framed ? source : source >> 3, words);
	uint32_t* const to = piece32(t, here, count);
	if (!from || !to || (from < to + count && to < from + words)) {
		return false;
	}
	uint16_t v[0x800], out[0x800];
	if (framed) {
		for (int i = 0; i < count; i++) {
			v[i] = (uint16_t) (from[i] >> half);
		}
	} else {
		for (int i = 0; i < count; i++) {
			unsigned const at = (unsigned) i + odd;
			v[i] = (uint16_t) (from[at >> 1] >> (~at & 1) * 16);
		}
	}
	if (m->shade[0] || m->shade[1]) {
		for (int i = 0; i < count; i++) {
			out[i] = (uint16_t) straight(m, v[i]);
		}
	} else {
		struct Mixer const n = *m;
		for (int i = 0; i < count; i++) {
			out[i] = (uint16_t) straightOut(&n, v[i], straightColor(&n, v[i]));
		}
	}
	uint32_t const keep = 0xFFFF0000u >> lower, all = m->all;
	int drawn = 0;
	for (int i = 0; i < count; i++) {
		uint32_t const draws = (v[i] & 0x7FFFu) | all ? 0xFFFFFFFFu : 0;
		to[i] = (to[i] & (keep | ~draws)) | ((uint32_t) out[i] << lower & draws);
		drawn -= (int) draws;
	}
	t->cels.cost += drawn * COST_WRITE;
	return true;
}

// Pixels of a cel in its own size, each on one of the screen's: from column x of line y on. Their source is at so many
// bits, or a word for each if it is laid out as a frame buffer (and then half says which of a word's two lines)
static void copyRow(struct Tdo* t, const struct Mixer* m, struct Known* k, uint32_t source, bool framed, int half, int depth,
		int x, int y, int count) {
	int const from = x < 0 ? -x : 0, to = count < m->right + 1 - x ? count : m->right + 1 - x;
	if (from >= to || y < 0 || y > m->bottom) {
		return;
	}
	unsigned const lower = y & 1 ? 0 : 16;
	uint32_t const there = m->readBase + (uint32_t) ((y >> 1) * m->readPitch + x) * 4;
	uint32_t const here = m->writeBase + (uint32_t) ((y >> 1) * m->writePitch + x) * 4;
	if (m->straight && (framed || !(source & 15)) &&
			copyStraight(t, m, source + (uint32_t) from * (framed ? 4 : 16), framed, half, here + (uint32_t) from * 4, lower, to - from)) {
		return;
	}
	uint32_t const keep = 0xFFFF0000u >> lower;
	int drawn = 0, mixed = 0;
	for (int i = from; i < to; i++) {
		uint32_t v;
		if (framed) {
			v = load(t, source + (uint32_t) i * 4) >> half & 0xFFFF;
		} else if (depth == 16) {
			uint32_t const at = source + (uint32_t) i * 16;
			v = at & 15 ? bits(t, &(struct Source) { at }, 16) : load(t, at >> 3) >> (~at & 16) & 0xFFFF;
		} else {
			v = bits(t, &(struct Source) { source + (uint32_t) (i * depth) }, depth);
		}
		struct Pixel const p = known(t, m, k, v, depth);
		if (p.clear) {
			continue;
		}
		uint32_t out = p.mixed;
		if (m->reads[p.color >> 15]) {
			out = mix(t, m, p, load(t, there + (uint32_t) i * 4) >> lower & 0xFFFF);
			mixed++;
		}
		drawn++;
		uint32_t* const word = tdoRam(t, here + (uint32_t) i * 4);
		*word = (*word & keep) | out << lower;
	}
	t->cels.cost += drawn * COST_WRITE + mixed * COST_READ;
}

static void drawCel(struct Tdo* t, uint32_t source) {
	struct TdoCels* const c = &t->cels;
	struct Mixer const m = mixer(t);
	int const type = c->pre0 & 7;
	if (type == 0 || type == 7) {
		tdoLog(t, "a cel of type %d", type);
		return;
	}
	int const depth = depths[type];
	struct Known memory;
	memset(memory.have, 0, sizeof(memory.have));
	bool const packed = c->flags & CCB_PACKED;
	// A source laid out as a frame buffer: two lines to a row of words, and the count is of those
	bool const framed = !packed && depth == 16 && c->pre1 & 0x800;
	int const lines = ((c->pre0 >> 6 & 0x3FF) + 1) << framed;
	int const width = (c->pre1 & 0x7FF) + 1;
	uint32_t const words = (depth >= 8 ? c->pre1 >> 16 & 0x3FF : c->pre1 >> 24) + 2;
	// A cel that is only placed, or made larger or smaller, but not turned: every row is a strip of the screen's lines
	bool const upright = c->hdx > 0 && !c->hdy && !c->hddx && !c->hddy && !c->vdx && c->vdy > 0 && c->flags & CCB_CLOCKWISE;
	// One that lies on its side, and whose face may be seen: its left edge goes up if one of its two directions is negative
	bool const sideways = !c->hdx && c->hdy && c->vdx && !c->vdy && !c->hddx && !c->hddy &&
		c->flags & ((c->vdx > 0) == (c->hdy < 0) ? CCB_CLOCKWISE : CCB_COUNTERCLOCKWISE);
	struct Row r = { .x = c->x, .y = c->y, .hdx = c->hdx, .hdy = c->hdy, .first = true };
	for (int line = 0; line < lines; line++) {
		// (A packed row can have more pixels than any screen has: 1024 words of packets)
		startRow(c, &r, packed ? 1 << 18 : width);
		uint32_t spent = COST_ROW;    // on this row, but for what it draws
		struct Strip strip = { .at = r.x, .step = r.hdx, .top = r.cornerY[1], .bottom = r.cornerY[2], .near = r.near };
		int const beside = r.cornerX[2] - r.cornerX[1];
		// (While the first pixel's face may still end the cel, the general way looks at it)
		bool const slanted = !upright && !sideways && !r.hdx && !r.hdxNext && r.hdy && r.hdyNext && (r.hdy < 0) == (r.hdyNext < 0) &&
			(beside == 1 || beside == -1) && c->flags & ((beside > 0) == (r.hdy < 0) ? CCB_CLOCKWISE : CCB_COUNTERCLOCKWISE) &&
			!(r.first && c->flags & CCB_WRONG_WAY_ENDS);
		bool const strips = upright || sideways || slanted;
		if (sideways || slanted) {
			bool const right = beside > 0;
			strip = (struct Strip) { .at = r.y, .step = r.hdy, .top = r.cornerX[right ? 1 : 2], .bottom = r.cornerX[right ? 2 : 1],
				.near = r.near, .sideways = true };
			if (slanted) {
				int64_t const other = r.y + c->vdy;
				strip.slanted = true;
				strip.at = right ? other : r.y, strip.step = right ? r.hdyNext : r.hdy;
				strip.leftAt = right ? r.y : other, strip.leftStep = right ? r.hdy : r.hdyNext;
			}
		}
		if (strips) {
			int const last = strip.sideways ? m.right : m.bottom;
			strip.top = strip.top < 0 ? 0 : strip.top;
			strip.bottom = strip.bottom > last ? last + 1 : strip.bottom;
			r.empty |= strip.top >= strip.bottom;
			strip.own = upright && c->hdx == 1 << 20 && strip.bottom - strip.top == 1 && r.near >= (packed ? 512 : width);
		} else if (!r.empty) {
			clipRow(c, &m, &r, packed ? 1 << 18 : width);
		}
		if (packed) {
			struct Source s = { source << 3 };
			uint32_t const next = source + (bits(t, &s, depth >= 8 ? 16 : 8) & 0x3FF) * 4 + 8;
			while ((s.at >> 3) < next) {
				uint32_t const packet = bits(t, &s, 8);
				int const kind = packet >> 6;
				if (!kind) {
					break;
				}
				int count = (packet & 63) + 1;
				struct Pixel p = { .clear = true };
				if (kind == 3) {
					p = known(t, &m, &memory, bits(t, &s, depth), depth);
				}
				if (kind != 1 && (p.clear || r.empty)) {
					spent += COST_SOURCE * count;
					int const skipped = r.skip < count ? r.skip : count;
					r.skip -= skipped;
					strip.column += count - skipped;
					if (!strips) {
						along(c, &r, count - skipped);
					}
					continue;
				}
				if (strips) {
					spent += COST_SOURCE * count;
					int const skipped = r.skip < count ? r.skip : count;
					r.skip -= skipped;
					s.at += kind == 1 ? (uint32_t) (skipped * depth) : 0;
					count -= skipped;
					if (kind == 3 && ((strip.bottom - strip.top == 1 && (upright || r.hdy > 0)) || !m.reads[p.color >> 15])) {
						fillStrip(t, &m, &strip, p, count);
						continue;
					}
					if (kind == 1 && strip.own && !r.empty && strip.column + count <= strip.near) {
						copyRow(t, &m, &memory, s.at, false, 0, depth, stripEdge(&strip, strip.column), strip.top, count);
						s.at += (uint32_t) (count * depth);
						strip.column += count;
						continue;
					}
					for (; count; count--) {
						if (kind == 1 && !r.empty) {
							p = known(t, &m, &memory, bits(t, &s, depth), depth);
						} else {
							s.at += kind == 1 ? depth : 0;
						}
						if (p.clear) {
							strip.column++;
						} else {
							fillStrip(t, &m, &strip, p, 1);
						}
					}
					continue;
				}
				if (!r.skip && !r.empty) {
					int const done = turnedRun(t, &m, &memory, &r, &(struct Stretch) { s.at, .same = kind != 1, .depth = depth }, p, count);
					spent += COST_SOURCE * done;
					s.at += kind == 1 ? (uint32_t) (done * depth) : 0;
					count -= done;
				}
				for (; count; count--) {
					int const off = r.skip || r.empty ? 0 : offScreen(&r, count);
					if (off) {
						spent += COST_SOURCE * off;
						s.at += kind == 1 ? (uint32_t) (off * depth) : 0;
						along(c, &r, off);
						count -= off;
						if (!count) {
							break;
						}
					}
					spent += COST_SOURCE;
					uint32_t const at = s.at;
					s.at += kind == 1 ? depth : 0;
					if (r.skip) {
						r.skip--;
						continue;
					}
					if (r.empty || !step(c, &r)) {
						continue;
					}
					struct Outline const* const o = outline(r.cornerX, r.cornerY);
					if (o && !o->count) {
						continue;             // too thin to cover a pixel
					}
					if (kind == 1) {
						p = known(t, &m, &memory, bits(t, &(struct Source) { at }, depth), depth);
					}
					if (!p.clear && !draw(t, &m, &r, p, o)) {
						c->cost += spent;
						goto done;
					}
				}
			}
			source = next;
		} else {
			int const skipped = r.skip < width ? r.skip : width;
			bool const stretched = upright && !strip.own && m.straight && r.near >= width;
			bool const atOnce = r.empty || strip.own || stretched;
			spent += COST_SOURCE * (atOnce ? width : skipped);
			if (strip.own && !r.empty) {
				uint32_t const at = framed ? source + (uint32_t) skipped * 4 : (source << 3) + (uint32_t) (skipped * depth);
				copyRow(t, &m, &memory, at, framed, line & 1 ? 0 : 16, depth, stripEdge(&strip, 0), strip.top, width - skipped);
			}
			if (stretched && !r.empty) {
				stretchRow(t, &m, &strip, source, framed, line & 1 ? 0 : 16, skipped, width);
			}
			int done = atOnce ? width : skipped;
			if (!strips && !atOnce) {
				struct Stretch const all = { framed ? source + (uint32_t) done * 4 : (source << 3) + (uint32_t) (done * depth), framed, false,
					line & 1 ? 0 : 16, depth };
				int const turned = turnedRun(t, &m, &memory, &r, &all, (struct Pixel) { 0 }, width - done);
				spent += COST_SOURCE * turned;
				done += turned;
			}
			for (int i = done; i < width; i++) {
				int const off = strips ? 0 : offScreen(&r, width - i);
				if (off) {
					spent += COST_SOURCE * off;
					along(c, &r, off);
					i += off;
					if (i == width) {
						break;
					}
				}
				spent += COST_SOURCE;
				if (strips ? stripMisses(&m, &strip) : !step(c, &r)) {
					strip.column++;
					continue;
				}
				struct Outline const* const o = strips ? NULL : outline(r.cornerX, r.cornerY);
				if (o && !o->count) {
					continue;
				}
				uint32_t v;
				if (framed) {
					v = load(t, source + (uint32_t) i * 4) >> (line & 1 ? 0 : 16) & 0xFFFF;
				} else {
					v = bits(t, &(struct Source) { (source << 3) + (uint32_t) (i * depth) }, depth);
				}
				struct Pixel const p = known(t, &m, &memory, v, depth);
				if (strips) {
					if (p.clear) {
						strip.column++;
					} else {
						fillStrip(t, &m, &strip, p, 1);
					}
				} else if (!p.clear && !draw(t, &m, &r, p, o)) {
					c->cost += spent;
					goto done;
				}
			}
			source += !framed || line & 1 ? words * 4 : 0;
		}
		c->cost += spent;
		r.x += c->vdx;
		r.y += c->vdy;
		r.hdx = r.hdxNext;
		r.hdy = r.hdyNext;
	}
done:
	// The registers have moved with the rows. A cel that doesn't load its own place goes on from here: that is how a
	// line of text is drawn, one letter's rows after the other's.
	c->x = (int32_t) r.x;
	c->y = (int32_t) r.y;
	c->hdx = (int32_t) r.hdx;
	c->hdy = (int32_t) r.hdy;
}

// An address in the block: as it is, or from the word after it
#include "cel2x.h"

static uint32_t pointer(struct Tdo* t, uint32_t at, bool absolute) { return load(t, at) + (absolute ? 0 : at + 4); }

void celStart(struct Tdo* t) {
	t->cels.next = madamDma(t, 26)[1];
	t->cels.running = true;
	// (Its system starts the engine when a program in user mode asks. A BIOS's intro does without either)
	if ((t->cpu.spsr & 0x1F) == 0x10) {
		t->cels.program = PROGRAM_STARTED;
	}
}

void celRun(struct Tdo* t) {
	struct TdoCels* const c = &t->cels;
	c->cost = 0;
	while (c->running && c->cost < SLICE) {
		uint32_t const at = c->next & ~3u;
		uint32_t const flags = c->flags = load(t, at);
		c->cost += COST_BLOCK;
		c->next = pointer(t, at + 0x04, flags & CCB_NEXT_ABSOLUTE);
		if (!(flags & CCB_SKIP)) {
			// (Whole words: a game's films are given two bytes late, and start where the word does)
			uint32_t source = pointer(t, at + 0x08, flags & CCB_SOURCE_ABSOLUTE) & ~3u;
			uint32_t const plut = pointer(t, at + 0x0C, flags & CCB_PLUT_ABSOLUTE);
			if (flags & CCB_LOAD_POSITION) {
				c->x = (int32_t) load(t, at + 0x10);
				c->y = (int32_t) load(t, at + 0x14);
			}
			// The words from here on are only there if the flags say so
			uint32_t more = at + 0x18;
			if (flags & CCB_LOAD_SIZE) {
				c->hdx = (int32_t) load(t, more);
				c->hdy = (int32_t) load(t, more + 4);
				c->vdx = (int32_t) load(t, more + 8);
				c->vdy = (int32_t) load(t, more + 12);
				more += 16;
			}
			if (flags & CCB_LOAD_PERSPECTIVE) {
				c->hddx = (int32_t) load(t, more);
				c->hddy = (int32_t) load(t, more + 4);
				more += 8;
			}
			if (flags & CCB_LOAD_PIXC) {
				c->pixc = load(t, more);
				more += 4;
			}
			// The preamble comes next, or it is before the pixels; a packed cel's is one word
			uint32_t* const preamble = flags & CCB_PREAMBLE ? &more : &source;
			c->pre0 = load(t, *preamble);
			*preamble += 4;
			if (!(flags & CCB_PACKED)) {
				c->pre1 = load(t, *preamble);
				*preamble += 4;
			}
			// The palette is last, as much of it as the pixels' depth can choose from
			if (flags & CCB_LOAD_PLUT) {
				static const uint8_t sizes[8] = { 4, 4, 4, 8, 16, 16, 16, 16 };
				for (int i = 0; i < sizes[c->pre0 & 7]; i++) {
					uint32_t const two = load(t, plut + (uint32_t) i * 4);
					c->plut[i * 2] = (uint16_t) (two >> 16);
					c->plut[i * 2 + 1] = (uint16_t) two;
				}
			}
			tdoLog(t, "cel %06x: flags %08x pre %08x %08x pixc %08x at %x,%x hd %x,%x vd %x,%x", at, flags, c->pre0, c->pre1,
				c->pixc, (unsigned) c->x, (unsigned) c->y, (unsigned) c->hdx, (unsigned) c->hdy, (unsigned) c->vdx, (unsigned) c->vdy);
			if (t->sharp) {
				drawCel2x(t, source);
			}
			drawCel(t, source);
			if (t->sharp) {
				settle2x(t);
			}
		}
		c->running = !(flags & CCB_LAST);
	}
	t->cpu.time += c->cost;
	if (t->jit) {
		// Where it may have drawn (past the end of the memory: anywhere)
		struct Mixer const m = mixer(t);
		uint32_t const from = m.writeBase & 0x3FFFFC, size = (uint32_t) ((m.bottom >> 1) * m.writePitch + m.right + 1) * 4;
		bool const inside = from + size <= TDO_RAM_SIZE;
		jitChanged(t, inside ? from : 0, inside ? size : TDO_RAM_SIZE);
	}
}
