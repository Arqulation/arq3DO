/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// MADAM: the memory's set-up, DMA and the matrix unit. The cel engine is in cel.c.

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
	REG_MATRIX = 0x600,
	REG_MATRIX_BANKS = 0x640,
	REG_MATRIX_END = 0x6A0,
	REG_MATRIX_SET = 0x7F0,
	REG_MATRIX_CLEAR = 0x7F4,
	REG_MATRIX_STATUS = 0x7F8,
	REG_MATRIX_START = 0x7FC,
};
enum { MCTL_PLAYER_BUS = 0x8000 };

void madamReset(struct Tdo* t) {
	t->madam.regs[3] = 0x7FFFFF;  // (the ROM and the slow devices at their slowest, till the ROM sets them)
	t->madam.msys = 0x29;         // 2 MB of DRAM and 1 MB of VRAM
	t->madam.playerAt = t->madam.expansionAt = TDO_NEVER;
}

// --- The matrix unit
//
// Sixteen words of matrix, and two banks of twelve words of vectors and results: the CPU has one while the
// unit works on the other, and each start (process 0 is nothing else) exchanges them. The registers are laid
// out as below, and used as the system's own operamath folio has it: it
// always writes a vector at 0x640 and finds the result at 0x660 after the next start, or at 0x670 before.
//
// Not known, and guessed here: how long each process takes, that results are cut off and not rounded, and
// what a division by zero leaves. The processes neither the folio's vector calls nor a game has used yet are
// only logged: the 4 x 1 and 1 x 1 multiplies, the cel corners' (8 and 9) and the plain division.

enum { MATRIX_BANK = 0x10, MATRIX_BIGNUM = 0x40 };
enum { MATRIX_BUSY = 3, MATRIX_OVERFLOW = 4, MATRIX_DIV_ZERO = 8 };
enum { MATRIX_MULTIPLY_TICKS = 4, MATRIX_DIVIDE_TICKS = 32 };

// A bank's words are 0x10 bytes apart from the other's, and the bank bit says which of them 0x640 is
static uint32_t* matrixWord(struct Tdo* t, uint32_t offset) {
	if (offset >= REG_MATRIX_BANKS && (t->madam.matrixControl & MATRIX_BANK)) {
		offset ^= 0x10;
	}
	return &t->madam.regs[offset >> 2];
}

static uint32_t matrixResult(struct Tdo* t, int64_t v) {
	if (v == (int32_t) v) {
		return (uint32_t) v;
	}
	t->madam.matrixStatus |= MATRIX_OVERFLOW;
	return !(t->madam.matrixControl & MATRIX_BIGNUM) ? (uint32_t) v : v < 0 ? 0x80000001 : 0x7FFFFFFF;
}

static void matrixStart(struct Tdo* t, uint32_t process) {
	uint32_t* const m = &t->madam.regs[REG_MATRIX >> 2];
	uint32_t* const bank = matrixWord(t, REG_MATRIX_BANKS);
	uint32_t* const out = bank + 8;
	uint32_t* const n = bank + 16;
	t->madam.matrixControl ^= MATRIX_BANK;
	if (!process) {
		return;
	}
	t->madam.matrixStatus = process << 4 & 0xF0;
	int const size = process == 1 ? 4 : 3;
	if (process > 3) {
		tdoLog(t, "matrix process %x isn't there yet", process);
		return;
	}
	uint32_t result[4];
	for (int row = 0; row < size; row++) {
		uint64_t sum = 0;    // (the accumulator is 64 bits, and goes round)
		for (int i = 0; i < size; i++) {
			sum += (uint64_t) ((int64_t) (int32_t) m[row * 4 + i] * (int32_t) bank[i]);
		}
		result[row] = matrixResult(t, (int64_t) sum >> 16);
	}
	int ticks = size * size * MATRIX_MULTIPLY_TICKS;
	if (process == 3) {
		// x and y by N/Z: N is 64 bits, a 16.16 number in its upper word
		int64_t const top = (int64_t) ((uint64_t) n[0] << 32 | n[1]) >> 16;
		int32_t const z = (int32_t) result[2];
		if (z) {
			n[2] = matrixResult(t, top / z);
		} else {
			t->madam.matrixStatus |= MATRIX_DIV_ZERO;
			n[2] = top < 0 ? 0x80000001 : 0x7FFFFFFF;
		}
		for (int i = 0; i < 2; i++) {
			result[i] = matrixResult(t, (int64_t) (int32_t) result[i] * (int32_t) n[2] >> 16);
		}
		ticks += MATRIX_DIVIDE_TICKS + 2 * MATRIX_MULTIPLY_TICKS;
	}
	memcpy(out, result, (size_t) size * 4);
	t->madam.matrixDone = t->cpu.time + ticks;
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
	case REG_MATRIX_SET: case REG_MATRIX_CLEAR:
		return t->madam.matrixControl;
	case REG_MATRIX_STATUS:
		return t->madam.matrixStatus | (t->cpu.time < t->madam.matrixDone ? MATRIX_BUSY : 0);
	}
	if (offset >= REG_MATRIX && offset < REG_MATRIX_END) {
		return *matrixWord(t, offset);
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
			t->madam.playerAt = t->cpu.time + tdoTicks(t, 500);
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
		matrixStart(t, value & 15);
		return;
	case REG_MATRIX_SET:
		t->madam.matrixControl |= value & 0x7F;
		return;
	case REG_MATRIX_CLEAR:
		t->madam.matrixControl &= ~value;
		return;
	case REG_MATRIX_STATUS:
		return;
	case REG_CEL_STOP: case REG_CEL_PAUSE:
		return;
	}
	if (offset >= REG_MATRIX && offset < REG_MATRIX_END) {
		*matrixWord(t, offset) = value;
	} else if (offset < sizeof(t->madam.regs)) {
		t->madam.regs[offset >> 2] = value;
	}
}

// --- DMA

enum { BUS_WORD = 7 };            // one written to memory

// A gun counts at 20 MHz from the start of a line in the vertical blank until it sees the beam: so many lines before
// the picture's first, then 11.8 us into each line to its left edge.
static uint32_t gunCount(struct Tdo* t, const struct TdoDevice* d) {
	enum { EDGE = 236, NTSC_WIDTH = 320, NTSC_HEIGHT = 240 };
	bool const pal = t->pal && !t->gunNtsc;
	int const line = pal ? 12800 : 12711, across = pal ? 1051 : 1024, above = pal ? 46 : 10;  // (line in tenths)
	int const width = pal ? tdoWidth(t) : NTSC_WIDTH, height = pal ? tdoHeight(t) : NTSC_HEIGHT;
	// (NTSC's picture is in the middle of PAL's)
	int const x = (d->x * tdoWidth(t) >> 8) - (tdoWidth(t) - width) * 128 + t->gunAcross * 256;
	int const y = (d->y * tdoHeight(t) >> 16) - (tdoHeight(t) - height) / 2 + t->gunDown;
	int const count = (above + y) * line / 10 + EDGE + (int) ((int64_t) x * across / (width * 256));
	return count > 0 ? (uint32_t) count : 0;
}

static void put32(uint8_t* out, uint32_t v) {
	out[0] = (uint8_t) (v >> 24), out[1] = (uint8_t) (v >> 16), out[2] = (uint8_t) (v >> 8), out[3] = (uint8_t) v;
}

static uint32_t get32(const uint8_t* in) { return (uint32_t) in[0] << 24 | in[1] << 16 | in[2] << 8 | in[3]; }

static int less(int* from, int most) {
	int const n = *from > most ? most : *from < -most ? -most : *from;
	*from -= n;
	return n;
}

// What a device answers, most significant bit first: a pad begins with a 1, the others with a number that says
// what they are. Returns its bytes.
static int answer(struct Tdo* t, struct TdoDevice* d, uint8_t* out) {
	switch (d->kind) {
	case TDO_MOUSE: {
		uint32_t const y = (uint32_t) less(&d->y, 511) & 0x3FF, x = (uint32_t) less(&d->x, 511) & 0x3FF;
		put32(out, 0x49000000u | (d->buttons & 0xF0) << 16 | y << 10 | x);
		return 4;
	}
	case TDO_GUN: {
		// Pointed past the picture it sees no light, and its count means nothing
		uint32_t const count = d->off ? 0 : gunCount(t, d);
		out[0] = 0x4D;
		put32(out + 1, (d->buttons & 0xF8) << 24 | (count & 0xFFFFF) << 5 | (d->off ? 0 : 15));
		return 5;
	}
	case TDO_STICK: {
		// (its first three bytes say how long it is: 8 bits, and 8 times 8 more)
		uint32_t const x = d->x & 0x3FF, y = d->y & 0x3FF, z = d->z & 0x3FF;
		out[0] = 0x01, out[1] = 0x70, out[2] = 0x08;
		put32(out + 3, x << 22 | y << 12 | z << 2);
		out[7] = (uint8_t) (d->buttons >> 8);
		out[8] = d->buttons & 0xF0;
		return 9;
	}
	case TDO_PANEL:
		out[0] = 0xC0, out[1] = 0, out[2] = (uint8_t) d->buttons;
		return 3;
	default:
		out[0] = (uint8_t) (0x80 | d->buttons >> 8);
		out[1] = (uint8_t) d->buttons;
		return 2;
	}
}

// The player bus: what the CPU left in memory goes out to the devices, and what they answer comes in. The first
// word in is the first one that went out; then each device's answer, and ones after the last.
void madamPlayerBus(struct Tdo* t) {
	uint32_t* const dma = madamDma(t, DMA_PLAYER_BUS);
	uint32_t to = dma[0], from = dma[2];
	int32_t left = (int32_t) dma[1];
	uint8_t in[(TDO_PORTS * 9 + 3) & ~3];
	int length = 0;
	memset(in, 0xFF, sizeof(in));
	for (int i = 0; i < t->padCount; i++) {
		length += answer(t, &t->pads[i], in + length);
	}
	for (int word = 0; left >= 0 && word < 0x100; word++, left -= 4, to += 4, from += 4) {
		uint32_t const at = (uint32_t) (word - 1) * 4;
		tdoPut(t, to, !word ? *tdoRam(t, from) : at < sizeof(in) ? get32(in + at) : 0xFFFFFFFF);
		tdoBus(t, 2 * BUS_WORD);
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
		t->madam.expansionAt = now + tdoTicks(t, EXPANSION_WORD);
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
		tdoPut(t, dma[0], word);
		tdoBus(t, BUS_WORD);
		dma[0] += 4;
		dma[1] -= 4;
	}
	if ((int32_t) dma[1] >= 0) {
		t->madam.expansionAt += tdoTicks(t, EXPANSION_WORD);
		return;
	}
	tdoLog(t, "expansion DMA done at %06x", dma[0]);
	t->madam.expansionAt = TDO_NEVER;
	t->clio.dmaEnable &= ~(1u << 20);
	t->clio.expansion = (t->clio.expansion & ~0x400u) | 0x80;
	clioIrq(t, IRQ_EXPANSION_DMA);
}
