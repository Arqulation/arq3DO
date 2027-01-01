/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The sound DSP's recompiler: the part for every host.
//
// A block starts at any instruction and holds for one place of the registers. It goes on through instructions that move
// them, and ends with a branch, a call, a return, with sleep, or before an instruction that is left to dsp.c: one whose
// operands' addresses are kept in memory, a jump to the accumulator, and what reads or sets the counters. Each word of it is a tick, so it only runs
// where that many are left. When a word of the program changes, all blocks are thrown away.

#include "dsp-jit.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "codemem.h"

#ifndef DSP_JIT_WARM
#define DSP_JIT_WARM 8             // runs before an instruction gets blocks
#endif
enum { CODE_SIZE = 256 << 10, WARM = DSP_JIT_WARM, MOVES = 32 };

// Brackets a backend's writes to the code memory. Only memory that code runs from is switched:
// a host that refused it may fault the switch.
#define WRITE_CODE(jit, write) \
	do { \
		if ((jit)->backend != &dspOpsBackend) { \
			codeMemWrite(); \
		} \
		write; \
		if ((jit)->backend != &dspOpsBackend) { \
			codeMemRun(); \
		} \
	} while (0)

static void* map(bool executable) {
	void* const code = mmap(NULL, CODE_SIZE, PROT_READ | PROT_WRITE | (executable ? PROT_EXEC : 0), executable ? CODEMEM_FLAGS : MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	return code == MAP_FAILED ? NULL : code;
}

void dspJitInit(struct Tdo* t, bool native) {
	struct DspJit* const jit = calloc(1, sizeof(*jit));
	if (!jit) {
		return;
	}
	jit->t = t;
	jit->backend = &dspOpsBackend;
	void* code = NULL;
#ifndef TDO_NO_NATIVE
	if (native && (code = map(true))) {
		jit->backend = &dspNativeBackend;
	}
#else
	(void) native;
#endif
	if (!code && !(code = map(false))) {
		free(jit);
		return;
	}
	jit->code = code;
	jit->size = CODE_SIZE;
	jit->e = (struct Emitter) { jit->code, jit->code, jit->code + CODE_SIZE };
	WRITE_CODE(jit, jit->backend->init(jit));
	jit->first = jit->e.p;
	t->dspJit = jit;
}

void dspJitDeinit(struct Tdo* t) {
	if (t->dspJit) {
		munmap(t->dspJit->code, t->dspJit->size);
		free(t->dspJit);
		t->dspJit = NULL;
	}
}

void dspJitFlush(struct Tdo* t) {
	if (t->dspJit) {
		t->dspJit->numbers = 0;
		memset(t->dspJit->places, 0, sizeof(t->dspJit->places));
		t->dspJit->e.p = t->dspJit->first;
	}
}

// Whether a block can have it
static bool fits(struct TdoDspOp* o) {
	if (o->lookUp || o->in[0] == (OTHER | AT_PC) || o->in[0] == (OTHER | AT_CLOCK) || o->to == (OTHER | AT_CLOCK_RELOAD)) {
		return false;
	}
	if (o->kind == MOVE) {
		return true;
	}
	int32_t const others[4] = { o->times[0], o->times[1], o->in[1], o->shift };
	for (int i = 0; i < 4; i++) {
		if (others[i] == (OTHER | AT_PC) || others[i] == (OTHER | AT_CLOCK)) {
			return false;
		}
	}
	return o->shift < 0 || o->shift & NUMBER;
}

static void plan(const struct TdoDsp* d, struct DspPlan* p) {
	uint16_t base[4];
	memcpy(base, d->base, sizeof(base));
	int pc = d->pc;
	p->count = p->words = 0;
	p->end = END_THERE;
	while (p->count < DSP_BLOCK_STEPS) {
		struct DspStep* const s = &p->step[p->count];
		dspWorkOut(d, base, &s->o, pc);
		uint32_t const op = s->o.op;
		if (s->o.kind != CONTROL) {
			if (!fits(&s->o)) {
				break;
			}
		} else {
			unsigned const which = op >> 13 & 3, what = op >> 10 & 7;
			uint16_t const to = op & 0x1FF;
			if (which) {
				p->end = END_IF;
				p->op = op;
				p->to = to;
			} else if (what == 1) {
				s->o.next = to;
			} else if (what == 2) {
				p->end = END_CALL;
				p->to = to;
			} else if (!what && (op >> 7 & 7) == 4) {
				p->end = END_RETURN;
			} else if (!what && (op >> 7 & 7) == 7) {
				p->end = END_ASLEEP;
			} else if ((!what && (op >> 7 & 7) == 2) || what == 5) {
				dspBases(base, op);
				memcpy(s->base, base, sizeof(base));
			} else if (what == 3 || (!what && (op >> 7 & 7) != 1)) {
				s->o.kind = NOT_YET;  // it does nothing
			} else {
				break;
			}
			if (what == 1 || p->end != END_THERE) {
				p->words += s->o.words;
				pc = s->o.next;
				break;
			}
		}
		p->words += s->o.words;
		pc = s->o.next;
		p->count++;
	}
	p->next = (uint16_t) pc;
	// Backwards: which flags are still read before they are set again
	int needed = FLAGS_ALL;
	for (int i = p->count - 1; i >= 0; i--) {
		if (p->step[i].o.kind == ARITHMETIC) {
			unsigned const alu = p->step[i].o.op >> 4 & 15;
			p->step[i].flags = (uint8_t) needed;
			needed = alu == 3 || alu == 5 ? FLAGS_CARRY : FLAGS_NONE;
		}
	}
}

static uint64_t bases(const struct TdoDsp* d) {
	uint64_t all;
	memcpy(&all, d->base, sizeof(all));
	return all;
}

int dspJitRun(struct Tdo* t, int left) {
	struct DspJit* const jit = t->dspJit;
	struct TdoDsp* const d = &t->dsp;
	struct DspPlace* const at = &jit->places[d->pc];
	uint64_t const base = bases(d);
	struct DspBlock* b = at->blocks;
	struct DspBlock* const end = b + at->count;
	while (b < end && b->base != base) {
		b++;
	}
	if (b == end) {
		if (at->refused || (at->runs < WARM && ++at->runs < WARM)) {
			return 0;
		}
		if (at->count == DSP_WAYS) {
			// One that is run with the registers in ever new places isn't worth it
			b = &at->blocks[at->moves % DSP_WAYS];
			if (++at->moves > MOVES) {
				at->refused = true;
				return 0;
			}
		}
		struct DspPlan p;
		plan(d, &p);
		if (!p.words) {
			at->refused = true;
			return 0;
		}
		const void* code;
		WRITE_CODE(jit, code = jit->backend->compile(jit, &p));
		if (!code) {
			dspJitFlush(t);
			return 0;
		}
		*b = (struct DspBlock) { .base = base, .code = code, .words = (uint16_t) p.words };
		at->count += b == end && at->count < DSP_WAYS;
	}
	if (b->words > left) {
		return 0;
	}
	int const words = jit->backend->enter(t, b, left);
	d->clock -= words;
	return words;
}
