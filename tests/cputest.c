/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// Random programs for the ARM60 and the sound DSP, on the interpreter, the block interpreter and the recompiler at once:
// after every field all that a state keeps has to be the same on the three. The programs loop, store over themselves and
// into the DSP's memory, take interrupts and now and then go wherever a register points. Every so many fields the other two
// go on from the interpreter's state.
// usage: cputest FIRST COUNT [FIELDS]    (programs by number; the fields each runs for)

#include "tdo/tdo.h"
#include "tdo/jit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void cpuReload(struct Tdo* t);

enum { CORES = 3, CODE = 0x10000, DATA = 0x12000, WORDS = 160 };
static const char* const names[CORES] = { "interpreter", "block interpreter", "recompiler" };
static struct Tdo machines[CORES];

static uint64_t seed;
static uint32_t any(void) {
	seed ^= seed << 13;
	seed ^= seed >> 7;
	seed ^= seed << 17;
	return (uint32_t) (seed * 0x2545F4914F6CDD1Dull >> 32);
}
static uint32_t below(uint32_t n) { return any() % n; }
static bool chance(int percent) { return below(100) < (uint32_t) percent; }

// r8 to r11 point into memory, and mostly stay: the rest hold anything
static uint32_t value(void) { return below(8); }
static uint32_t base(void) { return 8 + below(4); }

static uint32_t instruction(int at) {
	uint32_t const cond = chance(70) ? 14 : below(15);
	uint32_t const c = cond << 28;
	uint32_t const kind = below(100);
	if (kind < 45) {
		uint32_t const op = below(16), s = chance(50) || (op >= 8 && op < 12);
		uint32_t const rn = chance(4) ? 15 : below(13), rd = chance(1) ? 15 : value();
		uint32_t second = chance(35) ? 1u << 25 | below(4096) : (chance(4) ? 15 : below(15));
		if (!(second >> 25)) {
			second |= chance(80) ? below(chance(40) ? 1 : 32) << 7 | below(4) << 5 : value() << 8 | below(4) << 5 | 0x10;
		}
		return c | second | op << 21 | s << 20 | rn << 16 | rd << 12;
	}
	if (kind < 70) {
		uint32_t const load = chance(60), byte = chance(40), pre = chance(75), back = chance(20);
		uint32_t const where = chance(60) ? below(64) * (byte ? 1 : 4) : 1u << 25 | below(chance(50) ? 1 : 4) << 7 | value();
		return c | 1u << 26 | (chance(90) ? where : where | below(4096)) | pre << 24 | chance(80) << 23 | byte << 22 | back << 21 | load << 20 |
			(chance(5) ? 15 : base()) << 16 | (chance(1) ? 15 : value()) << 12;
	}
	if (kind < 76) {
		return c | 1u << 27 | below(4) << 23 | chance(3) << 22 | chance(40) << 21 | chance(50) << 20 | base() << 16 | (any() & (chance(5) ? 0xFFFF : 0xFF));
	}
	if (kind < 80) {
		return c | below(4) << 20 | value() << 16 | value() << 12 | value() << 8 | 0x90 | value();
	}
	if (kind < 90) {
		// Within the program, more often on than back
		int const to = chance(75) ? at + 1 + (int) below(12) : (int) below(WORDS);
		return c | 5u << 25 | chance(20) << 24 | ((uint32_t) (to - at - 2) & 0xFFFFFF);
	}
	if (kind < 97) {
		// Puts one of the pointers back: the data, or the program itself
		uint32_t const r = base();
		return 0xE3A00000 | r << 12 | (r == 11 && chance(50) ? 0x801 : 0xA12);
	}
	switch (below(5)) {
	case 0:
		return c | 0x010F0000 | chance(20) << 22 | value() << 12;
	case 1:
		return c | 0x0328F000 | below(16) << 28 >> 28 << 4 | 4 << 8;   // (the flags)
	case 2:
		return c | 0x01000090 | chance(50) << 22 | base() << 16 | value() << 12 | value();
	case 3:
		return c | 0x0F000000 | below(256);
	default:
		return any();
	}
}

static void program(struct Tdo* t) {
	tdoPower(t);
	t->overlay = false;
	t->madam.msys = 0x29;
	tdoMemorySet(t);
	for (int i = 0; i < TDO_RAM_SIZE / 4; i++) {
		t->ram[i] = i < 0x8000 ? any() : 0;
	}
	for (int i = 0; i < WORDS; i++) {
		t->ram[CODE / 4 + i] = instruction(i);
	}
	t->ram[CODE / 4 + WORDS] = 0xEA000000 | ((uint32_t) (-WORDS - 2) & 0xFFFFFF);
	// The vectors: on after the instruction, or back to the start of the program
	for (int i = 0; i < 8; i++) {
		t->ram[i] = 0xEA000000 | (CODE / 4 - (uint32_t) i - 2);
	}
	t->ram[2] = 0xE1B0F00E;
	t->ram[6] = 0xE25EF004;
	static const uint32_t fiq[] = { 0xE3A0850D, 0xE5989040, 0xE5889044, 0xE5989060, 0xE5889064, 0xE25EF004 };
	memcpy(&t->ram[7], fiq, sizeof(fiq));
	for (int i = 0; i < 13; i++) {
		t->cpu.r[i] = any();
	}
	for (int i = 8; i < 12; i++) {
		t->cpu.r[i] = DATA;
	}
	t->cpu.r[13] = DATA + 0x400;
	t->cpu.mode = 0x10;
	t->cpu.cpsr = 0x10 | (chance(50) ? 0 : 0x40);
	t->cpu.fiqMasked = t->cpu.cpsr & 0x40;
	t->cpu.irqMasked = false;
	t->cpu.r[15] = CODE;
	cpuReload(t);
	t->clio.irqEnable[0] = any() & any() & 0x1FFFFFFF;
	t->clio.dmaEnable = any() & 0xF1FFF;
	for (int i = 0; i < 16; i++) {
		t->clio.timer[i] = t->clio.reload[i] = (uint16_t) (200 + below(3000));
	}

	struct TdoDsp* const d = &t->dsp;
	for (int i = 0; i < 0x200; i++) {
		uint32_t const word = any() & 0xFFFF, kind = below(100);
		d->code[i] = (uint16_t) (kind < 45 ? word & 0x7FFF : kind < 60 ? 0x8000 | (word & 0x1FFF) : kind < 70 ? 0xC000 | word : kind < 80 ? 0x9800 | (word & 0x3FF) : word);
	}
	for (int i = 0; i < 0x100; i++) {
		d->ei[i] = (uint16_t) any();
		d->mem[i] = (uint16_t) any();
	}
	d->running = true;
	dspForget(t);
}

// Where two states part, in words a person can use
static void difference(const struct Tdo* a, const struct Tdo* b) {
	for (int i = 0; i < 16; i++) {
		if (a->cpu.r[i] != b->cpu.r[i]) {
			printf("  r%d %08x, not %08x\n", i, b->cpu.r[i], a->cpu.r[i]);
		}
	}
	if (a->cpu.cpsr != b->cpu.cpsr || a->cpu.time != b->cpu.time) {
		printf("  cpsr %08x time %lld, not %08x %lld\n", b->cpu.cpsr, (long long) b->cpu.time, a->cpu.cpsr, (long long) a->cpu.time);
	}
	const uint8_t *const x = (const uint8_t*) a, *const y = (const uint8_t*) b;
	int shown = 0;
	for (size_t i = 0; i < offsetof(struct Tdo, savedEnd) && shown < 6; i++) {
		if (x[i] != y[i]) {
			const char* const where = i >= offsetof(struct Tdo, ram) ? "memory" : i >= offsetof(struct Tdo, video) ? "the rest" : i >= offsetof(struct Tdo, dsp) ? "the DSP" : "the CPU or its chips";
			size_t const from = i >= offsetof(struct Tdo, ram) ? offsetof(struct Tdo, ram) : i >= offsetof(struct Tdo, video) ? 0 : i >= offsetof(struct Tdo, dsp) ? offsetof(struct Tdo, dsp) : 0;
			printf("  %s at %zx: %02x, not %02x\n", where, i - from, y[i], x[i]);
			shown++;
			i |= 3;
		}
	}
}

int main(int argc, char** argv) {
	if (argc < 3) {
		fprintf(stderr, "usage: cputest FIRST COUNT [FIELDS]\n");
		return 2;
	}
	unsigned const first = (unsigned) atoi(argv[1]), count = (unsigned) atoi(argv[2]);
	int const fields = argc > 3 ? atoi(argv[3]) : 12;
	void* const state = malloc(tdoStateSize());
	int bad = 0;
	uint64_t ticks = 0;
	for (int i = 0; i < CORES; i++) {
		jitSetCore(&machines[i], i ? i == 1 ? CORE_BLOCKS : CORE_RECOMPILER : CORE_INTERPRETER);
	}
	for (unsigned n = first; n < first + count; n++) {
		seed = (n + 1) * 0x9E3779B97F4A7C15ull;
		program(&machines[0]);
		tdoSaveState(&machines[0], state);
		for (int i = 0; i < CORES; i++) {
			if (i) {
				tdoPower(&machines[i]);
			}
			tdoLoadState(&machines[i], state, tdoStateSize());
		}
		bool failed = false;
		for (int field = 0; field < fields && !failed; field++) {
			for (int i = 0; i < CORES; i++) {
				tdoRunField(&machines[i]);
			}
			for (int i = 1; i < CORES; i++) {
				if (memcmp(&machines[0], &machines[i], offsetof(struct Tdo, savedEnd))) {
					printf("program %u, field %d: the %s\n", n, field, names[i]);
					difference(&machines[0], &machines[i]);
					failed = true;
				}
			}
			if (field % 5 == 4) {
				tdoSaveState(&machines[0], state);
				for (int i = 0; i < CORES; i++) {
					tdoLoadState(&machines[i], state, tdoStateSize());
				}
			}
		}
		ticks += (uint64_t) machines[0].cpu.time;
		bad += failed;
		if (bad == 10) {
			break;
		}
	}
	printf("%u programs, %.1f million ticks: %d differ\n", count, (double) ticks / 1e6, bad);
	for (int i = 0; i < CORES; i++) {
		jitDeinit(&machines[i]);
	}
	free(state);
	return bad ? 1 : 0;
}
