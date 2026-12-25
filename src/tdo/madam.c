/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// MADAM: the memory's set-up, DMA, and (milestone 2) the matrix unit. The cel engine is in cel.c.

#include "tdo.h"

#include <string.h>

enum {
	REG_REVISION = 0x000,
	REG_MSYS = 0x004,
	REG_MCTL = 0x008,
	REG_STATUS = 0x028,
	REG_DIAGNOSTIC = 0x040,
	REG_CEL_START = 0x100,
	REG_CEL_STOP = 0x104,
	REG_CEL_CONTINUE = 0x108,
	REG_CEL_PAUSE = 0x10C,
	REG_MATRIX_START = 0x7FC,
};
enum { MCTL_PLAYER_BUS = 0x8000 };

void madamReset(struct Tdo* t) {
	t->madam.msys = 0x29;         // 2 MB of DRAM and 1 MB of VRAM
	t->madam.playerAt = t->madam.expansionAt = TDO_NEVER;
}

uint32_t madamRead(struct Tdo* t, uint32_t offset) {
	switch (offset) {
	case REG_REVISION:
		return 0x01020200;
	case REG_MSYS:
		return t->madam.msys;
	case REG_MCTL:
		return t->madam.mctl;
	case REG_DIAGNOSTIC:
		return 1;
	}
	return offset < sizeof(t->madam.regs) ? t->madam.regs[offset >> 2] : 0;
}

void madamWrite(struct Tdo* t, uint32_t offset, uint32_t value) {
	switch (offset) {
	case REG_REVISION:
		// The ROMs' own messages, a byte at a time, for whoever had a terminal there
		tdoLog(t, "says %02x", value);
		return;
	case REG_MSYS:
		tdoLog(t, "msys = %08x", value);
		t->madam.msys = value;
		tdoMemorySet(t);
		return;
	case REG_MCTL:
		if ((value & ~t->madam.mctl) & MCTL_PLAYER_BUS) {
			t->madam.playerAt = t->cpu.time + 500;
			tdoDue(t, t->madam.playerAt);
		} else if (!(value & MCTL_PLAYER_BUS)) {
			t->madam.playerAt = TDO_NEVER;
		}
		t->madam.mctl = value;
		return;
	case REG_CEL_START: case REG_CEL_CONTINUE:
		celStart(t);
		return;
	case REG_MATRIX_START:
		tdoLog(t, "matrix %08x", value);
		return;
	case REG_CEL_STOP: case REG_CEL_PAUSE:
		return;
	}
	if (offset < sizeof(t->madam.regs)) {
		t->madam.regs[offset >> 2] = value;
	}
}

// --- DMA

// The player bus: what the CPU left in memory goes out to the pads, and what they answer comes in. The first
// word in is the first one that went out; then a halfword for each pad, and ones after the last.
void madamPlayerBus(struct Tdo* t) {
	uint32_t* const dma = madamDma(t, DMA_PLAYER_BUS);
	uint32_t to = dma[0], from = dma[2];
	int32_t left = (int32_t) dma[1];
	for (int word = 0; left >= 0 && word < 0x100; word++, left -= 4, to += 4, from += 4) {
		uint32_t in = 0xFFFFFFFF;
		if (!word) {
			in = *tdoRam(t, from);
		} else if ((word - 1) * 2 < t->padCount) {
			int const pad = (word - 1) * 2;
			in = (0x8000u | t->pads[pad]) << 16 | (pad + 1 < t->padCount ? 0x8000u | t->pads[pad + 1] : 0xFFFF);
		}
		*tdoRam(t, to) = in;
	}
	dma[0] = to;
	dma[1] = (uint32_t) left;
	dma[2] = from;
	t->madam.playerAt = TDO_NEVER;
	t->madam.mctl &= ~MCTL_PLAYER_BUS;
	clioIrq(t, IRQ_PLAYER_BUS);
}

// The drive's data into memory: a word at a time while it has some, until the count is below 0
enum { EXPANSION_WORD = 32 };

void madamExpansionStart(struct Tdo* t) {
	bool const on = (t->clio.dmaEnable >> 20 & 1) && (t->clio.expansion & 0x800);
	if (on && t->madam.expansionAt == TDO_NEVER) {
		int64_t const now = t->cpu.time > t->now ? t->cpu.time : t->now;
		t->madam.expansionAt = now + EXPANSION_WORD;
		tdoDue(t, t->madam.expansionAt);
	}
}

void madamExpansion(struct Tdo* t) {
	uint32_t* const dma = madamDma(t, DMA_EXPANSION);
	if ((int32_t) dma[1] >= 0 && !driveHasData(t)) {
		t->madam.expansionAt = TDO_NEVER;    // (the drive's next sector starts it again)
		return;
	}
	if ((int32_t) dma[1] >= 0) {
		uint32_t word = 0;
		for (int i = 0; i < 4; i++) {
			word = word << 8 | driveData(t);
		}
		*tdoRam(t, dma[0]) = word;
		dma[0] += 4;
		dma[1] -= 4;
	}
	if ((int32_t) dma[1] >= 0) {
		t->madam.expansionAt += EXPANSION_WORD;
		return;
	}
	tdoLog(t, "expansion DMA done at %06x", dma[0]);
	t->madam.expansionAt = TDO_NEVER;
	t->clio.dmaEnable &= ~(1u << 20);
	t->clio.expansion = (t->clio.expansion & ~0x400u) | 0x80;
	clioIrq(t, IRQ_EXPANSION_DMA);
}
