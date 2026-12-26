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
//   - the "Maria" flag, which does nothing here (super-clipping only saves the engine time)

#include "tdo.h"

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
	bool clear;
};
struct Source {
	uint32_t at;                  // in bits, from the start of the memory
};

static inline uint32_t load(struct Tdo* t, uint32_t address) { return *tdoRam(t, address); }

static uint32_t bits(struct Tdo* t, struct Source* s, int count) {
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
};

static int pitch(uint32_t code) {
	static const uint16_t first[16] = { [1] = 32, [2] = 512, [4] = 256, [8] = 1024 }, second[16] = { [1] = 64, [2] = 128, [8] = 1024 };
	return first[code & 15] + second[code >> 4 & 15];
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
	return m;
}

static int channel(uint32_t color, int i) { return color >> (10 - i * 5) & 31; }

static void plot(struct Tdo* t, const struct Mixer* m, struct Pixel p, int x, int y) {
	uint32_t const flags = t->cels.flags;
	uint32_t const control = m->half[p.color >> 15];
	unsigned const half = y & 1 ? 0 : 16;
	uint32_t const cobs = t->madam.regs[REG_CONTROL / 4];
	uint32_t out = p.color, position = p.position;
	if ((control & 0xFFFF) != 0x1F00 || flags & (CCB_XOR | CCB_AV_IS_CONTROL)) {
		uint32_t there = m->reads[p.color >> 15] ?
			load(t, m->readBase + (uint32_t) ((y >> 1) * m->readPitch + x) * 4) >> half & 0xFFFF : 0;
		if (m->reads[p.color >> 15] && cobs & CONTROL_POSITION_THERE) {
			position = there & 0x8001;
		}
		there = lowBlue(there, cobs >> 22);
		uint32_t const first = control & 0x8000 ? there : p.color;
		int const av = control >> 1 & 31;
		bool const steered = flags & CCB_AV_IS_CONTROL;
		out = p.color & 0x8000;
		for (int i = 0; i < 3; i++) {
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
	uint32_t* const word = tdoRam(t, m->writeBase + (uint32_t) ((y >> 1) * m->writePitch + x) * 4);
	*word = (*word & 0xFFFF0000u >> half) | (out & 0xFFFF) << half;
	t->cels.cost += COST_WRITE + (m->reads[p.color >> 15] ? COST_READ : 0);
}

// --- The shape

struct Corner {
	int64_t x, y;                 // 16.16
};

static int whole(int64_t v) {
	v >>= 16;
	return v < -0x8000 ? -0x8000 : v > 0x7FFF ? 0x7FFF : (int) v;
}

enum Facing { NOTHING, DRAWN, WRONG_WAY };

// Draws the four-sided shape. Which way it faces is found on each line, from the edge on the left: going round
// clockwise that one goes up. So a twisted shape can have one half drawn and the other left out.
static enum Facing shape(struct Tdo* t, const struct Mixer* m, struct Pixel p, const struct Corner c[4]) {
	int x[4], y[4];
	for (int i = 0; i < 4; i++) {
		x[i] = whole(c[i].x);
		y[i] = whole(c[i].y);
	}
	uint32_t const flags = t->cels.flags;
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
			for (int at = left < 0 ? 0 : left; at < right && at <= m->right; at++) {
				plot(t, m, p, at, row);
			}
		}
		return DRAWN;
	}
	enum Facing result = NOTHING;
	int top = y[0], bottom = y[0];
	for (int i = 1; i < 4; i++) {
		top = y[i] < top ? y[i] : top;
		bottom = y[i] > bottom ? y[i] : bottom;
	}
	for (int row = top < 0 ? 0 : top; row < bottom && row <= m->bottom; row++) {
		int cross[4], count = 0;
		bool up[4];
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
			// Rounded down, so that two shapes agree on the edge they share
			int64_t const over = (int64_t) (x[b] - x[a]) * (row - y[a]);
			int const high = y[b] - y[a];
			int const at = x[a] + (int) (over >= 0 ? over / high : -((-over + high - 1) / high));
			int k = count++;
			for (; k && cross[k - 1] > at; k--) {
				cross[k] = cross[k - 1];
				up[k] = up[k - 1];
			}
			cross[k] = at;
			up[k] = rises;
		}
		for (int i = 0; i + 1 < count; i += 2) {
			if (cross[i] == cross[i + 1]) {
				continue;
			}
			if (!(flags & (up[i] ? CCB_CLOCKWISE : CCB_COUNTERCLOCKWISE))) {
				result = result == NOTHING ? WRONG_WAY : result;
				continue;
			}
			result = result == NOTHING ? DRAWN : result;
			for (int at = cross[i] < 0 ? 0 : cross[i]; at < cross[i + 1] && at <= m->right; at++) {
				plot(t, m, p, at, row);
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
	int column;
	bool first;                   // no pixel of the cel has been drawn yet
	int skip;                     // so many of its first pixels aren't there
};

// A run of pixels. The first one that would be drawn may end the whole cel, if it faces the wrong way: then
// it returns false
static bool put(struct Tdo* t, const struct Mixer* m, struct Row* r, struct Pixel p, int count) {
	struct TdoCels* const c = &t->cels;
	int const skipped = r->skip < count ? r->skip : count;
	r->skip -= skipped;
	count -= skipped;
	c->cost += COST_SOURCE * (skipped + count);
	if (p.clear) {
		r->column += count;
		return true;
	}
	for (int end = r->column + count; r->column < end; r->column++) {
		int64_t const n = r->column;
		struct Corner const corners[4] = {
			{ r->x + (r->hdx * n >> 4), r->y + (r->hdy * n >> 4) },
			{ r->x + (r->hdx * (n + 1) >> 4), r->y + (r->hdy * (n + 1) >> 4) },
			{ r->x + c->vdx + (r->hdxNext * (n + 1) >> 4), r->y + c->vdy + (r->hdyNext * (n + 1) >> 4) },
			{ r->x + c->vdx + (r->hdxNext * n >> 4), r->y + c->vdy + (r->hdyNext * n >> 4) },
		};
		enum Facing const facing = shape(t, m, p, corners);
		if (facing == WRONG_WAY && r->first && c->flags & CCB_WRONG_WAY_ENDS) {
			return false;
		}
		r->first = r->first && facing == NOTHING;
	}
	return true;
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
	bool const packed = c->flags & CCB_PACKED;
	// A source laid out as a frame buffer: two lines to a row of words, and the count is of those
	bool const framed = !packed && depth == 16 && c->pre1 & 0x800;
	int const lines = ((c->pre0 >> 6 & 0x3FF) + 1) << framed;
	int const width = (c->pre1 & 0x7FF) + 1;
	uint32_t const words = (depth >= 8 ? c->pre1 >> 16 & 0x3FF : c->pre1 >> 24) + 2;
	struct Row r = { .x = c->x, .y = c->y, .hdx = c->hdx, .hdy = c->hdy, .first = true };
	for (int line = 0; line < lines; line++) {
		r.hdxNext = r.hdx + c->hddx;
		r.hdyNext = r.hdy + c->hddy;
		r.column = 0;
		c->cost += COST_ROW;
		r.skip = c->pre0 >> 24 & 15;
		if (packed) {
			struct Source s = { source << 3 };
			uint32_t const next = source + (bits(t, &s, depth >= 8 ? 16 : 8) & 0x3FF) * 4 + 8;
			while ((s.at >> 3) < next) {
				uint32_t const packet = bits(t, &s, 8);
				int const count = (packet & 63) + 1;
				if (packet >> 6 == 0) {
					break;
				} else if (packet >> 6 == 2) {
					put(t, &m, &r, (struct Pixel) { .clear = true }, count);
				} else if (packet >> 6 == 3) {
					if (!put(t, &m, &r, decode(t, bits(t, &s, depth)), count)) {
						return;
					}
				} else {
					for (int i = 0; i < count; i++) {
						if (!put(t, &m, &r, decode(t, bits(t, &s, depth)), 1)) {
							return;
						}
					}
				}
			}
			source = next;
		} else if (framed) {
			for (int i = 0; i < width; i++) {
				uint32_t const word = load(t, source + (uint32_t) i * 4);
				if (!put(t, &m, &r, decode(t, line & 1 ? word & 0xFFFF : word >> 16), 1)) {
					return;
				}
			}
			source += line & 1 ? words * 4 : 0;
		} else {
			struct Source s = { source << 3 };
			for (int i = 0; i < width; i++) {
				if (!put(t, &m, &r, decode(t, bits(t, &s, depth)), 1)) {
					return;
				}
			}
			source += words * 4;
		}
		r.x += c->vdx;
		r.y += c->vdy;
		r.hdx = r.hdxNext;
		r.hdy = r.hdyNext;
	}
}

// An address in the block: as it is, or from the word after it
static uint32_t pointer(struct Tdo* t, uint32_t at, bool absolute) { return load(t, at) + (absolute ? 0 : at + 4); }

void celStart(struct Tdo* t) {
	t->cels.next = madamDma(t, 26)[1];
	t->cels.running = true;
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
			uint32_t source = pointer(t, at + 0x08, flags & CCB_SOURCE_ABSOLUTE);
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
			drawCel(t, source);
		}
		c->running = !(flags & CCB_LAST);
	}
	t->cpu.time += c->cost;
}
