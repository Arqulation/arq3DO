/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// Cels drawn a second time at twice the width and height, for the picture alone (included by cel.c). The machine
// doesn't know of it: memory, times and states are the same with and without.
//
// Each pixel of 16 bits in memory has a quad of four beside it, and what the pixel was when those were drawn. Where
// memory still has that, the picture shows the four; where anything else has written there since, just the pixel.

static inline uint32_t quadAt(struct Tdo* t, uint32_t base, int pitch, int x, int y) {
	uint32_t const* const word = tdoRam(t, base + (uint32_t) ((y >> 1) * pitch + x) * 4);
	return (uint32_t) (word - t->ram) * 2 + (y & 1);
}

static inline uint16_t pixelAt(const struct Tdo* t, uint32_t at) { return (uint16_t) (t->ram[at >> 1] >> (at & 1 ? 0 : 16)); }

static inline void fill2x(uint16_t quad[4], uint16_t pixel) {
	uint64_t const four = pixel * UINT64_C(0x0001000100010001);
	memcpy(quad, &four, sizeof(four));
}

// The half word's quad, about to be drawn in: the first time in this cel, it is made to be what memory shows
static inline uint16_t* open2x(struct Tdo* t, uint32_t at) {
	struct TdoSharp* const s = t->sharp;
	if (!s->touched[at]) {
		uint16_t const plain = pixelAt(t, at);
		if (s->was[at] != plain) {
			s->was[at] = plain;
			fill2x(s->quad[at], plain);
		}
		s->touched[at] = true;
		s->list[s->count++] = at;
	}
	return s->quad[at];
}

static bool plane2x(struct Tdo* t, const struct Mixer* m, uint32_t base, int pitch, uint32_t* at) {
	int const bottom = m->bottom | 1;
	*at = quadAt(t, base, pitch, 0, 0);
	return quadAt(t, base, pitch, m->right, bottom) == *at + (uint32_t) ((bottom >> 1) * pitch + m->right) * 2 + 1;
}

static inline uint32_t writes2x(struct Tdo* t, const struct Mixer* m, int x, int y) {
	return t->sharp->straight ? t->sharp->writeAt + (uint32_t) ((y >> 1) * m->writePitch + x) * 2 + (y & 1) :
		quadAt(t, m->writeBase, m->writePitch, x, y);
}

static inline uint32_t reads2x(struct Tdo* t, const struct Mixer* m, int x, int y) {
	return t->sharp->straight ? t->sharp->readAt + (uint32_t) ((y >> 1) * m->readPitch + x) * 2 + (y & 1) :
		quadAt(t, m->readBase, m->readPitch, x, y);
}

static inline void span2x(struct Tdo* t, const struct Mixer* m, struct Pixel p, int left, int right, int y) {
	struct TdoSharp* const s = t->sharp;
	left = left < 0 ? 0 : left;
	right = right > m->right * 2 + 1 ? m->right * 2 + 2 : right;
	int const half = (y & 1) * 2;
	if (!m->reads[p.color >> 15]) {
		for (int x = left; x < right; ) {
			uint16_t* const two = open2x(t, writes2x(t, m, x >> 1, y >> 1)) + half;
			if (!(x & 1) && x + 1 < right) {
				two[0] = two[1] = p.mixed;
				x += 2;
			} else {
				two[x++ & 1] = p.mixed;
			}
		}
		return;
	}
	for (int x = left; x < right; x++) {
		uint32_t const there = reads2x(t, m, x >> 1, y >> 1);
		uint16_t const plain = pixelAt(t, there);
		uint16_t const out = mix(t, m, p, s->was[there] == plain ? s->quad[there][half + (x & 1)] : plain);
		open2x(t, writes2x(t, m, x >> 1, y >> 1))[half + (x & 1)] = out;
	}
}

// outline(), for shapes of twice the size
enum { SMALL2X = 8, PIECES2X = 16 };
struct Outline2x {
	uint32_t key;
	uint8_t count;
	struct { int8_t row, left, right; bool up; } piece[PIECES2X];
};
static struct Outline2x outlines2x[256];

static inline const struct Outline2x* outline2x(const int x[4], const int y[4]) {
	uint32_t key = 1u << 24, all = 0;
	for (int i = 1; i < 4; i++) {
		uint32_t const dx = (uint32_t) x[i] - (uint32_t) x[0] + SMALL2X, dy = (uint32_t) y[i] - (uint32_t) y[0] + SMALL2X;
		all |= dx | dy;
		key |= (dx | dy << 4) << (i - 1) * 8;
	}
	if (all >= SMALL2X * 2) {
		return NULL;
	}
	struct Outline2x* const o = &outlines2x[key * 0x9E3779B1u >> 24];
	if (o->key != key) {
		int const cx[4] = { 0, x[1] - x[0], x[2] - x[0], x[3] - x[0] }, cy[4] = { 0, y[1] - y[0], y[2] - y[0], y[3] - y[0] };
		o->key = key;
		o->count = 0;
		for (int row = -SMALL2X; row < SMALL2X; row++) {
			int cross[4];
			bool up[4];
			int const count = crossings(cx, cy, row, cross, up);
			for (int i = 0; i + 1 < count; i += 2) {
				if (cross[i] == cross[i + 1]) {
					continue;
				}
				if (o->count < PIECES2X) {
					o->piece[o->count].row = (int8_t) row;
					o->piece[o->count].left = (int8_t) cross[i];
					o->piece[o->count].right = (int8_t) cross[i + 1];
					o->piece[o->count].up = up[i];
				}
				o->count++;
			}
		}
	}
	return o->count <= PIECES2X ? o : NULL;
}

static inline enum Facing piece2x(struct Tdo* t, const struct Mixer* m, struct Pixel p, int left, int right, int row, bool up,
		enum Facing before) {
	if (!(t->cels.flags & (up ? CCB_CLOCKWISE : CCB_COUNTERCLOCKWISE))) {
		return before == NOTHING ? WRONG_WAY : before;
	}
	span2x(t, m, p, left, right, row);
	return before == NOTHING ? DRAWN : before;
}

// As shape(), with corners in half pixels
static enum Facing shape2x(struct Tdo* t, const struct Mixer* m, struct Pixel p, const int x[4], const int y[4],
		const struct Outline2x* o) {
	enum Facing result = NOTHING;
	int const last = m->bottom * 2 + 1;
	if (o) {
		for (int i = 0; i < o->count; i++) {
			int const row = y[0] + o->piece[i].row;
			if (row >= 0 && row <= last) {
				result = piece2x(t, m, p, x[0] + o->piece[i].left, x[0] + o->piece[i].right, row, o->piece[i].up, result);
			}
		}
		return result;
	}
	int top = y[0], bottom = y[0];
	for (int i = 1; i < 4; i++) {
		top = y[i] < top ? y[i] : top;
		bottom = y[i] > bottom ? y[i] : bottom;
	}
	bool const square = y[0] == y[1] && x[1] == x[2] && y[2] == y[3] && x[3] == x[0];
	for (int row = top < 0 ? 0 : top; row < bottom && row <= last; row++) {
		int cross[4] = { x[0] < x[1] ? x[0] : x[1], x[0] < x[1] ? x[1] : x[0] };
		bool up[4] = { (x[0] < x[1]) == (y[0] < y[3]) };
		int const count = square ? 2 : crossings(x, y, row, cross, up);
		for (int i = 0; i + 1 < count; i += 2) {
			if (cross[i] != cross[i + 1]) {
				result = piece2x(t, m, p, cross[i], cross[i + 1], row, up[i], result);
			}
		}
	}
	return result;
}

// The next pixels of a row. False: one ends the cel
static bool run2x(struct Tdo* t, const struct Mixer* m, struct Known* k, struct Row* r, const struct Stretch* s, struct Pixel p,
		int count) {
	struct TdoCels const* const c = &t->cels;
	int const start = r->column, end = start + count;
	r->column = end;
	int const from = r->from > start ? r->from : start, to = r->to < end ? r->to : end;
	if (from >= to || (s->same && p.clear)) {
		return true;
	}
	Four at, by;
	memcpy(&at, r->at, sizeof(at));
	memcpy(&by, r->by, sizeof(by));
	at += by * from;
	// (Places are 16.16 and steps 12.20: a shift by one less than for pixels makes half pixels of them)
	Corners now = __builtin_convertvector(at >> 19, Corners);
	for (int i = from; i < to; i++) {
		int x[4], y[4];
		if (i < r->near) {
			Corners const last = now;
			at += by;
			now = __builtin_convertvector(at >> 19, Corners);
			union Pairs const old = { last }, new = { now };
			if (old.pair[0] == new.pair[0] && old.pair[1] == new.pair[1]) {
				continue;
			}
			x[0] = last[0], x[1] = now[0], x[2] = now[2], x[3] = last[2];
			y[0] = last[1], y[1] = now[1], y[2] = now[3], y[3] = last[3];
		} else {
			int64_t const x2 = r->x + c->vdx, y2 = r->y + c->vdy, next = (int64_t) i + 1;
#define PLACE(at, step, n) ((int) (((at) * 16 + (step) * (n)) >> 19))
			x[0] = PLACE(r->x, r->hdx, i), x[1] = PLACE(r->x, r->hdx, next), x[2] = PLACE(x2, r->hdxNext, next), x[3] = PLACE(x2, r->hdxNext, i);
			y[0] = PLACE(r->y, r->hdy, i), y[1] = PLACE(r->y, r->hdy, next), y[2] = PLACE(y2, r->hdyNext, next), y[3] = PLACE(y2, r->hdyNext, i);
#undef PLACE
		}
		struct Outline2x const* const o = outline2x(x, y);
		if (o && !o->count) {
			continue;
		}
		if (!s->same) {
			uint32_t const v = s->framed ? load(t, s->at + (uint32_t) (i - start) * 4) >> s->half & 0xFFFF :
				bits(t, &(struct Source) { s->at + (uint32_t) ((i - start) * s->depth) }, s->depth);
			p = known(t, m, k, v, s->depth);
			if (p.clear) {
				continue;
			}
		}
		enum Facing const facing = shape2x(t, m, p, x, y, o);
		if (r->first && facing != NOTHING) {
			if (facing == WRONG_WAY && c->flags & CCB_WRONG_WAY_ENDS && !cornerSeen(c)) {
				return false;
			}
			r->first = false;
		}
	}
	return true;
}

// The same for a cel at its own size, whose pixels are the screen's: each is a whole quad
static void whole2x(struct Tdo* t, const struct Mixer* m, struct Known* k, struct Row* r, const struct Stretch* s, struct Pixel p,
		int count) {
	struct TdoSharp* const q = t->sharp;
	int const start = r->column, y = (int) (r->y >> 16), left = (int) (r->x >> 16);
	r->column += count;
	int const from = start + left < 0 ? -left : start, to = start + count + left > m->right + 1 ? m->right + 1 - left : start + count;
	if (from >= to || y < 0 || y > m->bottom || (s->same && p.clear)) {
		return;
	}
	bool const plain = !m->reads[0] && !m->reads[1];
	for (int i = from; i < to; i++) {
		if (!s->same) {
			uint32_t const v = s->framed ? load(t, s->at + (uint32_t) (i - start) * 4) >> s->half & 0xFFFF :
				bits(t, &(struct Source) { s->at + (uint32_t) ((i - start) * s->depth) }, s->depth);
			p = known(t, m, k, v, s->depth);
			if (p.clear) {
				continue;
			}
		}
		uint32_t const at = writes2x(t, m, left + i, y);
		if (plain) {
			// (Nothing of this cel looks at it again: what memory is about to have can be told now)
			q->was[at] = p.mixed;
			fill2x(q->quad[at], p.mixed);
			continue;
		}
		uint16_t four[4];
		if (m->reads[p.color >> 15]) {
			uint32_t const there = reads2x(t, m, left + i, y);
			uint16_t const now = pixelAt(t, there);
			bool const sharp = q->was[there] == now;
			four[0] = mix(t, m, p, sharp ? q->quad[there][0] : now);
			for (int n = 1; n < 4; n++) {
				four[n] = !sharp || q->quad[there][n] == q->quad[there][0] ? four[0] : mix(t, m, p, q->quad[there][n]);
			}
		} else {
			fill2x(four, p.mixed);
		}
		memcpy(open2x(t, at), four, sizeof(four));
	}
}

// Before the cel itself is drawn, so that what is read from memory is what was there
static void drawCel2x(struct Tdo* t, uint32_t source) {
	struct TdoCels const* const c = &t->cels;
	int const type = c->pre0 & 7;
	if (type == 0 || type == 7) {
		return;
	}
	struct Mixer const m = mixer(t);
	t->sharp->straight = plane2x(t, &m, m.writeBase, m.writePitch, &t->sharp->writeAt);
	t->sharp->straight &= plane2x(t, &m, m.readBase, m.readPitch, &t->sharp->readAt);
	int const depth = depths[type];
	struct Known memory;
	memset(memory.have, 0, sizeof(memory.have));
	bool const packed = c->flags & CCB_PACKED, framed = !packed && depth == 16 && c->pre1 & 0x800;
	int const lines = ((c->pre0 >> 6 & 0x3FF) + 1) << framed, width = packed ? 1 << 18 : (int) (c->pre1 & 0x7FF) + 1;
	uint32_t const words = (depth >= 8 ? c->pre1 >> 16 & 0x3FF : c->pre1 >> 24) + 2;
	bool const own = c->hdx == 1 << 20 && !c->hdy && !c->vdx && c->vdy == 1 << 16 && !c->hddx && !c->hddy &&
		c->flags & CCB_CLOCKWISE && !((c->x | c->y) & 0x8000);
	struct Row r = { .x = c->x, .y = c->y, .hdx = c->hdx, .hdy = c->hdy, .first = true };
	for (int line = 0; line < lines; line++) {
		r.hdxNext = r.hdx + c->hddx;
		r.hdyNext = r.hdy + c->hddy;
		r.column = 0;
		int skip = c->pre0 >> 24 & 15;
		if (!own) {
			setOut(c, &r, width > 512 ? 512 : width);
			clipRow(c, &m, &r, width);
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
				struct Pixel p = { .clear = true };
				if (kind == 3) {
					p = known(t, &m, &memory, bits(t, &s, depth), depth);
				}
				int count = (packet & 63) + 1;
				int const skipped = skip < count ? skip : count;
				skip -= skipped;
				count -= skipped;
				s.at += kind == 1 ? (uint32_t) (skipped * depth) : 0;
				struct Stretch const all = { s.at, .same = kind != 1, .depth = depth };
				s.at += kind == 1 ? (uint32_t) (count * depth) : 0;
				if (own) {
					whole2x(t, &m, &memory, &r, &all, p, count);
				} else if (!run2x(t, &m, &memory, &r, &all, p, count)) {
					return;
				}
			}
			source = next;
		} else {
			skip = skip < width ? skip : width;
			struct Stretch const all = { framed ? source + (uint32_t) skip * 4 : (source << 3) + (uint32_t) (skip * depth), framed, false,
				line & 1 ? 0 : 16, depth };
			if (own) {
				whole2x(t, &m, &memory, &r, &all, (struct Pixel) { 0 }, width - skip);
			} else if (!run2x(t, &m, &memory, &r, &all, (struct Pixel) { 0 }, width - skip)) {
				return;
			}
			source += !framed || line & 1 ? words * 4 : 0;
		}
		r.x += c->vdx;
		r.y += c->vdy;
		r.hdx = r.hdxNext;
		r.hdy = r.hdyNext;
	}
}

// After it: what its pixels are now
static void settle2x(struct Tdo* t) {
	struct TdoSharp* const s = t->sharp;
	for (uint32_t i = 0; i < s->count; i++) {
		uint32_t const at = s->list[i];
		s->was[at] = pixelAt(t, at);
		s->touched[at] = false;
	}
	s->count = 0;
}

// So many bytes of memory, written by something else: their quads are just the pixels
void sharpForget(struct Tdo* t, uint32_t from, uint32_t size) {
	struct TdoSharp* const s = t->sharp;
	for (uint32_t at = from / 2; s && at < (from + size) / 2; at++) {
		s->was[at] = pixelAt(t, at);
		fill2x(s->quad[at], s->was[at]);
	}
}

void sharpSet(struct Tdo* t, bool on) {
	if (on && !t->sharp) {
		t->sharp = calloc(1, sizeof(*t->sharp));
		sharpForget(t, 0, TDO_RAM_SIZE);
	} else if (!on) {
		free(t->sharp);
		t->sharp = NULL;
	}
}
