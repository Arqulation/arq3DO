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

static void span2x(struct Tdo* t, const struct Mixer* m, struct Pixel p, int left, int right, int y) {
	struct TdoSharp* const s = t->sharp;
	bool const reads = m->reads[p.color >> 15];
	left = left < 0 ? 0 : left;
	right = right > m->right * 2 + 1 ? m->right * 2 + 2 : right;
	for (int x = left; x < right; x++) {
		int const part = (y & 1) * 2 + (x & 1);
		uint16_t out = p.mixed;
		if (reads) {
			uint32_t const from = quadAt(t, m->readBase, m->readPitch, x >> 1, y >> 1);
			uint16_t const plain = pixelAt(t, from);
			out = mix(t, m, p, s->was[from] == plain ? s->quad[from][part] : plain);
		}
		uint32_t const at = quadAt(t, m->writeBase, m->writePitch, x >> 1, y >> 1);
		if (!s->touched[at]) {
			uint16_t const plain = pixelAt(t, at);
			if (s->was[at] != plain) {
				s->was[at] = s->quad[at][0] = s->quad[at][1] = s->quad[at][2] = s->quad[at][3] = plain;
			}
			s->touched[at] = true;
			s->list[s->count++] = at;
		}
		s->quad[at][part] = out;
	}
}

static enum Facing shape2x(struct Tdo* t, const struct Mixer* m, struct Pixel p, const int x[4], const int y[4]) {
	enum Facing result = NOTHING;
	int top = y[0], bottom = y[0];
	for (int i = 1; i < 4; i++) {
		top = y[i] < top ? y[i] : top;
		bottom = y[i] > bottom ? y[i] : bottom;
	}
	for (int row = top < 0 ? 0 : top; row < bottom && row <= m->bottom * 2 + 1; row++) {
		int cross[4];
		bool up[4];
		int const count = crossings(x, y, row, cross, up);
		for (int i = 0; i + 1 < count; i += 2) {
			if (cross[i] == cross[i + 1]) {
				continue;
			}
			bool const seen = t->cels.flags & (up[i] ? CCB_CLOCKWISE : CCB_COUNTERCLOCKWISE);
			result = result == NOTHING ? (seen ? DRAWN : WRONG_WAY) : result;
			if (seen) {
				span2x(t, m, p, cross[i], cross[i + 1], row);
			}
		}
	}
	return result;
}

// One pixel of a row. False: it ends the cel
static bool pixel2x(struct Tdo* t, const struct Mixer* m, struct Row* r, struct Pixel p) {
	struct TdoCels const* const c = &t->cels;
	int const i = r->column++;
	int64_t const from = (int64_t) i, to = from + 1;
	int64_t const x2 = r->x + c->vdx, y2 = r->y + c->vdy;
	// (Places are 16.16 and steps 12.20: a shift by 15 instead of 16 makes half pixels of them)
#define PLACE(at, step, n) ((int) ((((at) * 16 + (step) * (n)) >> 19)))
	int const x[4] = { PLACE(r->x, r->hdx, from), PLACE(r->x, r->hdx, to), PLACE(x2, r->hdxNext, to), PLACE(x2, r->hdxNext, from) };
	int const y[4] = { PLACE(r->y, r->hdy, from), PLACE(r->y, r->hdy, to), PLACE(y2, r->hdyNext, to), PLACE(y2, r->hdyNext, from) };
#undef PLACE
	if (p.clear) {
		return true;
	}
	enum Facing const facing = shape2x(t, m, p, x, y);
	if (facing == WRONG_WAY && r->first && c->flags & CCB_WRONG_WAY_ENDS) {
		return false;
	}
	r->first = r->first && facing == NOTHING;
	return true;
}

// Before the cel itself is drawn, so that what is read from memory is what was there
static void drawCel2x(struct Tdo* t, uint32_t source) {
	struct TdoCels const* const c = &t->cels;
	int const type = c->pre0 & 7;
	if (type == 0 || type == 7) {
		return;
	}
	struct Mixer const m = mixer(t);
	int const depth = depths[type];
	struct Known memory;
	memset(memory.have, 0, sizeof(memory.have));
	bool const packed = c->flags & CCB_PACKED, framed = !packed && depth == 16 && c->pre1 & 0x800;
	int const lines = ((c->pre0 >> 6 & 0x3FF) + 1) << framed, width = (c->pre1 & 0x7FF) + 1;
	uint32_t const words = (depth >= 8 ? c->pre1 >> 16 & 0x3FF : c->pre1 >> 24) + 2;
	struct Row r = { .x = c->x, .y = c->y, .hdx = c->hdx, .hdy = c->hdy, .first = true };
	for (int line = 0; line < lines; line++) {
		r.hdxNext = r.hdx + c->hddx;
		r.hdyNext = r.hdy + c->hddy;
		r.column = 0;
		int skip = c->pre0 >> 24 & 15;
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
				for (int count = (packet & 63) + 1; count; count--) {
					if (kind == 1) {
						p = known(t, &m, &memory, bits(t, &s, depth), depth);
					}
					if (skip) {
						skip--;
					} else if (!pixel2x(t, &m, &r, p)) {
						return;
					}
				}
			}
			source = next;
		} else {
			for (int i = skip; i < width; i++) {
				uint32_t const v = framed ? load(t, source + (uint32_t) i * 4) >> (line & 1 ? 0 : 16) & 0xFFFF :
					bits(t, &(struct Source) { (source << 3) + (uint32_t) (i * depth) }, depth);
				if (!pixel2x(t, &m, &r, known(t, &m, &memory, v, depth))) {
					return;
				}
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
		s->was[at] = s->quad[at][0] = s->quad[at][1] = s->quad[at][2] = s->quad[at][3] = pixelAt(t, at);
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
