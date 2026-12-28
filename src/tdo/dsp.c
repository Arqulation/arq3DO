/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// CLIO's sound DSP: a 16-bit processor with a 20-bit accumulator that runs its program once for each stereo
// sample, 44,100 times a second, on what thirteen DMA channels bring it from memory.
//
// The instructions and the registers' places are from MAME 0.289's notes on the later chip of the same family;
// how they are used is from the programs in the consoles' ROMs. Each sample's program runs all at once when the
// sample is due, which the ARM can only tell from how the counters move within a sample.
//
// Not known, and guessed here:
// - carry after a subtraction: set when nothing was borrowed, as an adder leaves it, and "less the borrow" to match
// - the semaphore's two lowest status bits (each side's "I have read it")
// - how long an instruction takes: a tick for each of its words
// - what the output channels' status says (the room left)
// - that a cleared input channel waits for the program's first look before it fills (worked out from what programs do)

#include "tdo.h"

#include <string.h>

enum { CODE_MASK = 0x1FF, SAMPLE_TICKS = TDO_CLOCK / TDO_SAMPLE_RATE, SLOWEST = SAMPLE_TICKS };

// Data addresses
enum {
	AT_HELD = 0x70,               // each input channel's last sample, still there
	AT_INPUT_STATUS = 0xD0,
	AT_OUTPUT_STATUS = 0xE0,
	AT_NOISE = 0xEA,
	AT_SEMAPHORE_STATUS = 0xEC,
	AT_SEMAPHORE = 0xED,
	AT_PC = 0xEE,
	AT_CLOCK = 0xEF,
	AT_INPUT = 0xF0,
	AT_AUDLOCK = 0x3EB,
	AT_SEMAPHORE_ACK = 0x3EC,
	AT_SEMAPHORE_ANSWER = 0x3ED,
	AT_INTERRUPT = 0x3EE,
	AT_CLOCK_RELOAD = 0x3EF,
	AT_OUTPUT = 0x3F0,
	AT_LEFT = 0x3FE,
	AT_RIGHT = 0x3FF,
};

enum { SEMA_ARM_WROTE = 8, SEMA_DSP_WROTE = 4, SEMA_DSP_READ = 2, SEMA_ARM_READ = 1 };

void dspReset(struct Tdo* t) {
	t->dsp.noise = 1;
	t->dsp.sampleAt = SAMPLE_TICKS;
}

// --- The channels

enum { BUS_WORD = 6 };            // a word moved, with its share of finding the place

// A buffer is done once its count falls below 0. The next one's address and count stay where they are, so a channel
// left alone plays the same one again and again.
static void dmaMoved(struct Tdo* t, int channel, uint32_t* dma) {
	tdoBus(t, BUS_WORD);
	dma[0] += 4;
	dma[1] -= 4;
	if ((int32_t) dma[1] < 0) {
		dma[0] = dma[2];
		dma[1] = dma[3];
		clioIrq(t, channel < TDO_DSP_INPUTS ? IRQ_DSP_INPUT + channel : IRQ_DSP_OUTPUT + channel - 16);
	}
}

static void fill(struct Tdo* t, int channel) {
	struct TdoFifo* const f = &t->dsp.fifo[channel];
	uint32_t* const dma = madamDma(t, channel);
	while (f->count <= 6 && (t->clio.dmaEnable >> channel & 1)) {
		uint32_t const word = *tdoRam(t, dma[0]);
		f->data[(f->first + f->count++) & 7] = word >> 16;
		f->data[(f->first + f->count++) & 7] = (uint16_t) word;
		dmaMoved(t, channel, dma);
	}
}

// A channel is filled after the program has looked at it, so the first look at one that was cleared finds nothing: a
// program that decodes films throws one sample of each channel away first, and has all of its data after that. The
// ones that play stereo ask how many samples there are first, and so still start with the left one.
static uint16_t take(struct Tdo* t, int channel) {
	struct TdoFifo* const f = &t->dsp.fifo[channel];
	if (f->count) {
		t->dsp.ei[AT_HELD + channel] = f->data[f->first];
		f->first = (f->first + 1) & 7;
		f->count--;
	}
	fill(t, channel);
	return t->dsp.ei[AT_HELD + channel];
}

static void give(struct Tdo* t, int output, uint16_t value) {
	struct TdoDsp* const d = &t->dsp;
	if (!d->outputHalf[output]) {
		d->output[output] = value;
	} else if (t->clio.dmaEnable >> (16 + output) & 1) {
		uint32_t* const dma = madamDma(t, 16 + output);
		tdoPut(t, dma[0], (uint32_t) d->output[output] << 16 | value);
		dmaMoved(t, 16 + output, dma);
	}
	d->outputHalf[output] ^= 1;
}

void dspFlush(struct Tdo* t, uint32_t channels) {
	for (int i = 0; i < TDO_DSP_INPUTS; i++) {
		if (channels >> i & 1) {
			t->dsp.fifo[i].first = t->dsp.fifo[i].count = 0;
		}
	}
	for (int i = 0; i < 4; i++) {
		if (channels >> (16 + i) & 1) {
			t->dsp.outputHalf[i] = 0;
		}
	}
}

// --- The DSP's own memory

static uint16_t loadOther(struct Tdo* t, unsigned address) {
	struct TdoDsp* const d = &t->dsp;
	address &= 0x3FF;
	if (address >= 0x300) {
		return 0;                 // (only written from here)
	}
	if (address >= AT_INPUT && address < AT_INPUT + TDO_DSP_INPUTS) {
		return take(t, address - AT_INPUT);
	}
	if (address >= AT_INPUT_STATUS && address < AT_INPUT_STATUS + TDO_DSP_INPUTS) {
		unsigned const count = d->fifo[address - AT_INPUT_STATUS].count;
		fill(t, address - AT_INPUT_STATUS);
		return count;
	}
	switch (address) {
	case AT_OUTPUT_STATUS: case AT_OUTPUT_STATUS + 1: case AT_OUTPUT_STATUS + 2: case AT_OUTPUT_STATUS + 3:
		return 8;
	case AT_NOISE:
		d->noise ^= d->noise << 13;
		d->noise ^= d->noise >> 17;
		d->noise ^= d->noise << 5;
		return (uint16_t) d->noise;
	case AT_SEMAPHORE_STATUS:
		return d->semaphoreStatus;
	case AT_SEMAPHORE:
		return d->semaphore;
	case AT_PC:
		return d->pc;
	case AT_CLOCK:
		return (uint16_t) d->clock;
	}
	return d->ei[address];
}

// Most of what a program reads is in the DSP's own memory, or what the ARM wrote below the channels
static inline uint16_t load(struct Tdo* t, unsigned address) {
	address &= 0x3FF;
	if (address - 0x100 < 0x200) {
		return t->dsp.mem[address & 0xFF];
	}
	return address < AT_INPUT_STATUS ? t->dsp.ei[address] : loadOther(t, address);
}

static void storeOther(struct Tdo* t, unsigned address, uint16_t value) {
	struct TdoDsp* const d = &t->dsp;
	if (address >= 0x300) {
		d->eo[address & 0xFF] = value;
	}
	switch (address) {
	case AT_AUDLOCK:
		d->locked = value >> 15;
		break;
	case AT_SEMAPHORE_ACK:
		d->semaphoreStatus |= SEMA_DSP_READ;
		break;
	case AT_SEMAPHORE_ANSWER:
		d->semaphore = value;
		d->semaphoreStatus = SEMA_DSP_WROTE;
		break;
	case AT_INTERRUPT:
		clioIrq(t, IRQ_DSP);
		break;
	case AT_CLOCK_RELOAD:
		d->clock = SAMPLE_TICKS;
		break;
	case AT_OUTPUT: case AT_OUTPUT + 1: case AT_OUTPUT + 2: case AT_OUTPUT + 3:
		give(t, address - AT_OUTPUT, value);
		break;
	}
}

static inline void store(struct Tdo* t, unsigned address, uint16_t value) {
	address &= 0x3FF;
	if (address - 0x100 < 0x200) {
		t->dsp.mem[address & 0xFF] = value;
		return;
	}
	storeOther(t, address, value);
}

// --- Instructions

static inline uint16_t fetch(struct TdoDsp* d) {
	uint16_t const word = d->code[d->pc];
	d->pc = (d->pc + 1) & CODE_MASK;
	d->clock--;
	return word;
}

// An instruction's operands: each an address or a number, and where the result goes too, if one was marked for it
struct Operands {
	int32_t at[8];                // an address, or a number with NUMBER added
	int count, used, back;
};
enum { NUMBER = 0x10000 };

static void operands(struct Tdo* t, struct Operands* o, int wanted) {
	struct TdoDsp* const d = &t->dsp;
	o->count = o->used = 0;
	o->back = -1;
	while (o->count < wanted) {
		uint32_t const word = fetch(d);
		if ((word & 0xC000) == 0xC000) {
			uint32_t const v = word & 0x1FFF;
			o->at[o->count++] = NUMBER | (word & 0x2000 ? v << 3 : ((v ^ 0x1000) - 0x1000) & 0xFFFF);
			continue;
		}
		if ((word & 0xE000) == 0x8000) {
			int const at = word & 0x400 ? load(t, word & 0x3FF) & 0x3FF : word & 0x3FF;
			o->at[o->count++] = at;
			o->back = word & 0x800 ? at : o->back;
			continue;
		}
		int const registers = !(word & 0x8000) ? 3 : word & 0x400 ? 2 : 1;
		for (int i = registers - 1; i >= 0; i--) {
			uint32_t const r = word >> i * 5 & 0x1F;
			int at = (d->base[r >> 2 & 3] + (r & 3)) & 0x3FF;
			at = r & 0x10 ? load(t, at) & 0x3FF : at;
			o->at[o->count++] = at;
			if ((registers == 2 && (word & (i ? 0x1000 : 0x800))) || (registers == 1 && (word & 0x800))) {
				o->back = at;
			}
		}
	}
}

static inline uint16_t operand(struct Tdo* t, struct Operands* o) {
	int32_t const at = o->used < o->count ? o->at[o->used++] : NUMBER;
	return at & NUMBER ? (uint16_t) at : load(t, at);
}

static int32_t extend(uint32_t v) { return (int32_t) (v << 12) >> 12; }

static void arithmetic(struct Tdo* t, uint32_t op) {
	struct TdoDsp* const d = &t->dsp;
	unsigned const a = op >> 10 & 3, b = op >> 8 & 3, alu = op >> 4 & 15;
	unsigned shift = op & 15;
	int wanted = op >> 13 & 3;
	if (!wanted && (a == 1 || a == 2 || b == 1 || b == 2)) {
		wanted = 4;
	}
	wanted += shift == 8;
	struct Operands o;
	operands(t, &o, wanted);

	uint32_t in[2], product = 0;
	if (a == 3 || b == 3) {
		int32_t const x = (int16_t) operand(t, &o);
		int32_t const y = op & 0x1000 ? (int16_t) operand(t, &o) : d->acc >> 4;
		product = (uint32_t) (x * y >> 11);
	}
	unsigned const from[2] = { a, b };
	for (int i = 0; i < 2; i++) {
		in[i] = (!from[i] ? (uint32_t) d->acc : from[i] == 3 ? product : (uint32_t) operand(t, &o) << 4) & 0xFFFFF;
	}

	uint32_t const x = in[0], y = in[1], top = 0x80000;
	uint32_t v = 0;
	bool carry = false, over = false;
	switch (alu) {
	case 0: case 8:
		v = x;
		break;
	case 1:
		v = 0 - y;
		break;
	case 2:
		v = x + y;
		carry = v >> 20 & 1;
		over = ~(x ^ y) & (x ^ v) & top;
		break;
	case 3:
		v = x + ((uint32_t) d->carry << 4);
		carry = v >> 20 & 1;
		break;
	case 4:
		v = x + (y ^ 0xFFFFF) + 1;
		carry = v >> 20 & 1;
		over = (x ^ y) & (x ^ v) & top;
		break;
	case 5:
		v = x + (d->carry ? 0x100000 : 0xFFFF0);
		carry = v >> 20 & 1;
		break;
	case 6:
		v = x + 1;
		over = ~x & v & top;
		break;
	case 7:
		v = x - 1;
		over = x & ~v & top;
		break;
	case 9:
		v = ~x;
		break;
	case 10: case 11:
		v = x & y;
		break;
	case 12: case 13:
		v = x | y;
		break;
	case 14: case 15:
		v = x ^ y;
		break;
	}
	if (alu >= 11 && (alu & 1)) {
		v = ~v;
	}
	v &= 0xFFFFF;
	d->carry = carry;
	d->over = over;
	d->negative = (v & top) != 0;
	d->zero = !(v & 0xFFFF0);
	d->exact = !(v & 15);

	// The shifter: 0 to 7 to the left (7: hold it at the largest or smallest instead), 9 to 15 to the right
	static uint8_t const by[8] = { 0, 1, 2, 3, 4, 5, 8, 16 };
	if (shift == 8) {
		shift = operand(t, &o) & 15;
	}
	if (shift & 8) {
		unsigned const n = by[(16 - shift) & 7];
		d->acc = extend(alu < 8 ? (uint32_t) (extend(v) >> n) : v >> n);
	} else if (shift == 7) {
		d->acc = !over ? extend(v) : d->negative ? 0x7FFFF : -0x80000;
	} else {
		d->acc = extend(v << by[shift]);
	}

	if (o.back >= 0) {
		store(t, o.back, (uint16_t) (d->acc >> 4));
	} else if (o.used < o.count && !(o.at[o.used] & NUMBER)) {
		store(t, o.at[o.used], (uint16_t) (d->acc >> 4));
	}
}

static uint16_t moved(struct Tdo* t) {
	struct Operands o;
	operands(t, &o, 1);
	return operand(t, &o);
}

static void control(struct Tdo* t, uint32_t op) {
	struct TdoDsp* const d = &t->dsp;
	uint16_t const to = op & CODE_MASK;
	bool taken = false;
	switch (op >> 13 & 3) {
	case 0:
		switch (op >> 10 & 7) {
		case 0:
			switch (op >> 7 & 7) {
			case 1:
				d->pc = d->acc >> 4 & CODE_MASK;
				break;
			case 2:
				// Where the registers are: eight words of the DSP's own memory that a program has to itself. The programs on
				// the discs use the fourth to the tenth, and store to them all, and the next program's words follow the
				// eight. (Which of the two fours comes first makes no difference to them.)
				for (unsigned i = 0; i < 4; i++) {
					d->base[i] = (0x100 | (op & 0x3F) << 2) ^ (i & 1) << 2;
				}
				break;
			case 4:
				d->depth = (d->depth - 1) & 3;
				d->pc = d->stack[d->depth] & CODE_MASK;
				break;
			case 7:
				d->asleep = true;
				break;
			}
			break;
		case 2:
			d->stack[d->depth] = d->pc;
			d->depth = (d->depth + 1) & 3;
			d->pc = to;
			break;
		case 1:
			d->pc = to;
			break;
		case 4: {
			unsigned at = d->base[op >> 2 & 3] + (op & 3);
			at = op & 0x10 ? load(t, at) : at;
			store(t, at, moved(t));
			break;
		}
		case 5:
			// The registers from here on, but for the second four, which can be set alone
			for (unsigned i = op & 3; i < ((op & 3) == 1 ? 2 : 4); i++) {
				d->base[i] = (op & 0x3FC) + (i - (op & 3)) * 4;
			}
			break;
		case 6:
			store(t, op & 0x3FF, moved(t));
			break;
		case 7: {
			unsigned const at = load(t, op & 0x3FF);
			store(t, at, moved(t));
			break;
		}
		}
		return;
	case 1: case 2: {
		bool const first = op & 0x1000 ? d->carry : d->negative, second = op & 0x1000 ? d->zero : d->over;
		taken = (first || !(op & 0x800)) && (second || !(op & 0x400));
		taken = (op >> 13 & 3) == 2 ? !taken : taken;
		break;
	}
	case 3: {
		bool const less = d->negative != d->over;
		bool const which[8] = { less, less || d->zero, !less, !less && !d->zero, d->carry && !d->zero, !d->carry || d->zero, d->exact, !d->exact };
		taken = which[op >> 10 & 7];
		break;
	}
	}
	if (taken) {
		d->pc = to;
	}
}

// --- A stereo sample

void dspSample(struct Tdo* t) {
	struct TdoDsp* const d = &t->dsp;
	d->sampleAt += SAMPLE_TICKS;
	if (d->running) {
		if (d->locked || d->asleep) {
			// The program asked to be started again with the sample, or is done. (The ROMs switch the DSP on with nothing
			// but sleep in its memory and then write a program there, which only starts if this wakes it.)
			d->locked = d->asleep = false;
			d->pc = 0;
			d->depth = 0;
		}
		d->clock = SAMPLE_TICKS;
		for (int left = SLOWEST; !d->asleep && left > 0;) {
			int const before = d->clock;
			uint32_t const op = fetch(d);
			if (op & 0x8000) {
				control(t, op);
			} else {
				arithmetic(t, op);
			}
			left -= d->clock < before ? before - d->clock : 1;
		}
	}
	if (t->sampleCount < TDO_MAX_SAMPLES) {
		t->samples[t->sampleCount * 2] = (int16_t) d->eo[AT_LEFT & 0xFF];
		t->samples[t->sampleCount++ * 2 + 1] = (int16_t) d->eo[AT_RIGHT & 0xFF];
	}
}

// --- As the ARM sees it. Offsets are CLIO's.

enum { REG_SEMAPHORE = 0x17D0, REG_SEMAPHORE_ACK = 0x17D4, REG_RESET = 0x17E4, REG_NOISE = 0x17F0, REG_PC = 0x17F4, REG_RUN = 0x17FC };

uint32_t dspRead(struct Tdo* t, uint32_t offset) {
	struct TdoDsp* const d = &t->dsp;
	if (offset >= 0x3C00 && offset < 0x4000) {
		return d->eo[offset >> 2 & 0xFF];
	}
	if (offset >= 0x3800 && offset < 0x3A00) {
		return (uint32_t) d->eo[offset >> 1 & 0xFE] << 16 | d->eo[(offset >> 1 & 0xFE) + 1];
	}
	switch (offset) {
	case REG_SEMAPHORE:
		return (uint32_t) d->semaphoreStatus << 16 | d->semaphore;
	case REG_NOISE:
		return load(t, AT_NOISE);
	case REG_PC:
		return d->pc;
	case REG_RUN:
		return d->running;
	}
	return 0;
}

void dspWrite(struct Tdo* t, uint32_t offset, uint32_t value) {
	struct TdoDsp* const d = &t->dsp;
	if (offset < 0x1800) {
		tdoLog(t, "dsp write %04x = %08x", offset, value);
	}
	uint16_t const low = (uint16_t) value, high = value >> 16;
	if (offset >= 0x1800 && offset < 0x2000) {
		d->code[offset >> 1 & (CODE_MASK - 1)] = high;
		d->code[(offset >> 1 & (CODE_MASK - 1)) + 1] = low;
	} else if (offset >= 0x2000 && offset < 0x3000) {
		d->code[offset >> 2 & CODE_MASK] = low;
	} else if (offset >= 0x3000 && offset < 0x3200) {
		d->ei[offset >> 1 & 0xFE] = high;
		d->ei[(offset >> 1 & 0xFE) + 1] = low;
	} else if (offset >= 0x3400 && offset < 0x3800) {
		d->ei[offset >> 2 & 0xFF] = low;
	} else if (offset == REG_SEMAPHORE) {
		d->semaphore = low;
		d->semaphoreStatus = SEMA_ARM_WROTE;
	} else if (offset == REG_SEMAPHORE_ACK) {
		d->semaphoreStatus |= SEMA_ARM_READ;
	} else if (offset == REG_RESET || offset == REG_RESET + 4) {
		d->pc = d->depth = 0;
		d->asleep = d->locked = false;
	} else if (offset == REG_RUN) {
		d->running = value & 1;
	}
}
