/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef TDO_DSP_JIT_H
#define TDO_DSP_JIT_H

// The sound DSP's recompiler, laid out like arqSAT's for the Saturn's DSP: dsp-jit.c finds a block's instructions,
// dsp-backend.c in a64, x64 or a32 writes the host's code, and the one in ops makes operations for C to run instead. dsp.c runs what isn't compiled, and is what this has to match.

#include "tdo.h"

// What dsp.c shares: an operand is a number, a word of ei or mem (which follow each other), or another address
enum { NUMBER = 0x10000, OTHER = 0x20000 };
enum { NOT_YET, ARITHMETIC, MOVE, CONTROL };
void dspWorkOut(const struct TdoDsp* d, const uint16_t base[4], struct TdoDspOp* o, int pc);
void dspBases(uint16_t base[4], uint32_t op);
uint16_t dspLoadOther(struct Tdo* t, unsigned address);
void dspStoreOther(struct Tdo* t, unsigned address, uint16_t value);
extern const uint8_t dspShifts[8];
// Data addresses that are more than memory
enum { AT_PC = 0xEE, AT_CLOCK = 0xEF, AT_AUDLOCK = 0x3EB, AT_CLOCK_RELOAD = 0x3EF, AT_OUTPUT = 0x3F0 };

#ifdef TDO_DSP_JIT
#ifdef TDO_NO_NATIVE
struct Emitter { uint8_t *start, *p, *end; };
#elif defined __aarch64__
#include "a64/emit.h"
#elif defined __x86_64__
#include "x64/emit.h"
#else
#include "a32/emit.h"
#endif
#include <stddef.h>

enum { DSP_BLOCK_STEPS = 64, DSP_WAYS = 8 };
enum DspFlags { FLAGS_NONE, FLAGS_CARRY, FLAGS_ALL };

struct DspStep {
	struct TdoDspOp o;            // CONTROL: the registers move to base
	uint16_t base[4];
	uint8_t flags;                // which of its flags anything reads
};

enum DspEnd { END_THERE, END_IF, END_ASLEEP, END_CALL, END_RETURN };

struct DspPlan {
	struct DspStep step[DSP_BLOCK_STEPS];
	int count, words;
	enum DspEnd end;
	uint32_t op;                  // END_IF: the branch
	uint16_t next, to;            // where it goes on, and where if the branch is taken or the call is made
};

struct DspBlock {
	uint64_t base;                // where the registers have to be
	const void* code;
	uint16_t words;
};

// An instruction where blocks start: one for each place of the registers, as the voices that share a routine have their own
struct DspPlace {
	uint8_t runs, moves, count;
	bool refused;
	struct DspBlock blocks[DSP_WAYS];
};

struct DspJit;
struct DspBackend {
	void (*init)(struct DspJit* jit);
	const void* (*compile)(struct DspJit* jit, const struct DspPlan* plan);  // NULL: no room
	// Runs a block, and others after it if it can within so many words. Returns how many it took
	int (*enter)(struct Tdo* t, const struct DspBlock* block, int left);
};
#ifndef TDO_NO_NATIVE
extern const struct DspBackend dspNativeBackend;
#endif
extern const struct DspBackend dspOpsBackend;

struct DspJit {
	struct Tdo* t;
	const struct DspBackend* backend;
	int numbers;                  // ops: how many of t->dspPool are taken
	struct DspPlace places[0x200];
	uint8_t *code, *first;        // the code memory, and where the blocks start in it
	size_t size;
	struct Emitter e;
	void (*enter)(struct Tdo* t, const void* code);
};

// native: the host's code, if it lets any be made
void dspJitInit(struct Tdo* t, bool native);
void dspJitDeinit(struct Tdo* t);
void dspJitFlush(struct Tdo* t);
// Runs the block at the DSP's PC if it takes no more than so many words. Returns how many it took: 0 if nothing ran
int dspJitRun(struct Tdo* t, int left);
#endif
#endif
