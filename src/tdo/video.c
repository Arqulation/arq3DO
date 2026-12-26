/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The picture: MADAM reads a display list (the VDL) as the beam goes down, and hands AMY a line of the frame
// buffer and its colours. And the VRAM's own tricks, a page copied or filled at a time (the SPORT).
//
// A frame buffer is 16 bits a dot, two lines to a row of words: the upper line in the words' top halves.

#include "tdo.h"

#include <string.h>

enum {
	// The line the list starts at, and the first one shown: the ROMs' lists begin with sixteen dark lines
	LIST_LINE = 5,
	FIRST_SHOWN = LIST_LINE + 16,
	MCTL_CLUT = 0x2000,
	MCTL_VIDEO = 0x4000,
};
// A list entry's first word
enum {
	VDL_PREVIOUS = 1 << 15,       // it gives a new address for the other lines' frame buffer
	VDL_CURRENT = 1 << 16,        // and for the shown one
	VDL_RELATIVE = 1 << 18,       // the next entry's address counts from this one
	VDL_VIDEO = 1 << 21,          // the frame buffer is shown
};

void videoReset(struct Tdo* t) {
	struct TdoVideo* const v = &t->video;
	v->lineAt = 1600;
	for (int i = 0; i < 32; i++) {
		v->clut[i] = (uint32_t) (i << 3 | i >> 2) * 0x010101;
	}
}

static int lastLine(const struct Tdo* t) { return (t->pal ? 311 : 261) + t->video.field; }

// What the memory is taken for on each line: its refresh, moving a line of VRAM into its serial register, and
// an entry of the display list
enum { BUS_REFRESH = 20, BUS_LINE = 18, BUS_ENTRY = 20, BUS_WORD = 2 };

// Takes the list's next entry. One for no lines only sets things and leads on to the next.
static void listEntry(struct Tdo* t) {
	struct TdoVideo* const v = &t->video;
	uint32_t const at = v->next;
	if (!(at & 0x200000)) {
		v->running = false;       // (only VRAM can hold a list)
		return;
	}
	uint32_t const control = v->control = *tdoRam(t, at);
	v->left = control & 0x1FF;
	if (control & VDL_CURRENT) {
		v->current = *tdoRam(t, at + 4);
		v->row = 0;
	}
	if (control & VDL_PREVIOUS) {
		v->previous = *tdoRam(t, at + 8);
	}
	uint32_t const next = *tdoRam(t, at + 12);
	v->next = control & VDL_RELATIVE ? at + 16 + next : next;
	int words = control >> 9 & 0x3F;
	words = words > 34 ? 34 : words;
	tdoBus(t, BUS_ENTRY + words * BUS_WORD);
	for (int i = 0; i < words && (t->madam.mctl & MCTL_CLUT); i++) {
		uint32_t const word = *tdoRam(t, at + 16 + i * 4);
		if (word >> 31) {
			switch (word >> 24) {
			case 0xE0:
				v->background = word & 0xFFFFFF;
				break;
			case 0xC0: case 0xC1: case 0xC2: case 0xC3:
				v->display = word;
				break;
			}
			continue;
		}
		// Bits 30 and 29 pick one colour to change, or all three
		static const uint32_t parts[4] = { 0xFFFFFF, 0x0000FF, 0x00FF00, 0xFF0000 };
		uint32_t const mask = parts[word >> 29 & 3];
		uint32_t* const entry = &v->clut[word >> 24 & 31];
		*entry = (*entry & ~mask) | (word & mask);
	}
}

static void drawLine(struct Tdo* t, uint32_t* out) {
	struct TdoVideo* const v = &t->video;
	int const width = tdoWidth(t);
	if (!v->running || !(v->control & VDL_VIDEO) || !(t->madam.mctl & MCTL_VIDEO)) {
		memset(out, 0, width * 4);
		return;
	}
	static const uint16_t pitches[8] = { 320, 384, 512, 640, 1024, 320, 320, 320 };
	uint32_t const row = v->current + (v->row >> 1) * pitches[v->control >> 23 & 7] * 4;
	int const shift = v->row & 1 ? 0 : 16;
	uint32_t const* const from = tdoRam(t, row);
	bool const whole = tdoRam(t, row + (width - 1) * 4) == from + width - 1;    // (or it goes past the end of the memory)
	for (int x = 0; x < width; x++) {
		uint32_t const dot = (whole ? from[x] : *tdoRam(t, row + x * 4)) >> shift;
		out[x] = (v->clut[dot >> 10 & 31] & 0xFF0000) | (v->clut[dot >> 5 & 31] & 0x00FF00) | (v->clut[dot & 31] & 0x0000FF);
	}
}

void videoLine(struct Tdo* t) {
	struct TdoVideo* const v = &t->video;
	if (v->line++ >= lastLine(t)) {
		v->line = 0;
		v->field ^= 1;
	}
	// A line is 1560 halves of the 12.27 MHz dot clock; PAL's is 64 us
	v->lineAt += t->pal ? 1603 : 1592;
	tdoBus(t, BUS_REFRESH);
	for (int i = 0; i < 2; i++) {
		if (v->line == (t->clio.vint[i] & 0x7FF)) {
			clioIrq(t, i ? IRQ_VINT1 : IRQ_VINT0);
		}
	}
	if (v->line == LIST_LINE) {
		v->running = t->madam.mctl & (MCTL_VIDEO | MCTL_CLUT);
		v->next = madamDma(t, DMA_DISPLAY)[0];
		v->left = 0;
		if (t->log && (v->next ^ v->running << 31) != t->listLogged) {
			t->listLogged = v->next ^ v->running << 31;
			uint32_t const* const e = tdoRam(t, v->next);
			tdoLog(t, "list at %06x, mctl %08x: %08x %08x %08x %08x", v->next, t->madam.mctl, e[0], e[1], e[2], e[3]);
		}
	}
	if (v->line < LIST_LINE) {
		return;
	}
	// (A list that leads round in a ring of such entries would never end)
	for (int i = 0; v->running && !v->left && i < 64; i++) {
		listEntry(t);
	}
	v->running &= v->left != 0;
	int const shown = v->line - FIRST_SHOWN;
	if (shown >= 0 && shown < tdoHeight(t)) {
		drawLine(t, &t->picture[shown * tdoWidth(t)]);
	}
	if (v->running) {
		tdoBus(t, v->control & VDL_VIDEO ? BUS_LINE : 0);
		v->left--;
		v->row++;
	}
}

// --- The SPORT: offset bits 2-10 pick one of VRAM's 512 pages of 2 KB, bits 13-15 what is done

static uint32_t* sportPage(struct Tdo* t, uint32_t offset) { return &t->ram[(TDO_DRAM_SIZE + (offset & 0x7FC) * 512) / 4]; }

uint32_t videoSportRead(struct Tdo* t, uint32_t offset) {
	switch (offset >> 13) {
	case 0:
		memcpy(t->video.sport, sportPage(t, offset), sizeof(t->video.sport));
		break;
	case 1:
		return t->video.color;
	}
	return 0;
}

// The value is a mask of the bits to change, but for the colour
void videoSportWrite(struct Tdo* t, uint32_t offset, uint32_t value) {
	uint32_t* const page = sportPage(t, offset);
	switch (offset >> 13) {
	case 0:
		for (int i = 0; i < 512; i++) {
			page[i] = (page[i] & ~value) | (t->video.sport[i] & value);
		}
		break;
	case 1:
		t->video.color = value;
		return;
	case 2:
		for (int i = 0; i < 512; i++) {
			page[i] = (page[i] & ~value) | (t->video.color & value);
		}
		break;
	}
	jitChanged(t, (uint32_t) (page - t->ram) * 4, 2048);
}
