/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The sound DSP's recompiler: the 64-bit ARM backend (dsp-jit.c is the part for every host).

#include "../dsp-jit.h"

// Kept in registers while compiled code runs:
//   x19  the DSP   w20  its accumulator   w21  its carry   x22  the machine
//   w23-w26  an instruction's operands, which calls keep; w0-w17 scratch
// In the arithmetic, the DSP's 20 bits are a register's top ones: the host's carry, overflow and sign are then the DSP's.
enum { R_DSP = 19, R_ACC = 20, R_CARRY = 21, R_TDO = 22, R_X = 23, R_Y = 24, R_PRODUCT = 25, R_LR = 30 };
enum { LOW = 12, ROOM = 256 };    // the bits under those 20; more than an instruction's code takes

#define AT(field) ((uint32_t) offsetof(struct TdoDsp, field))

static void call(struct Emitter* e, const void* fn) {
	aMovImm64(e, 16, (uint64_t) (uintptr_t) fn);
	aBlr(e, 16);
}

static void logic(struct Emitter* e, uint32_t op, int rd, int rn, uint32_t value) {
	if (!aLogicImm(e, op, rd, rn, value)) {
		abort();
	}
}

// 16 bits, the rest 0
static void loadOperand(struct Emitter* e, int reg, int32_t at) {
	if (at & OTHER) {
		aMovX(e, 0, R_TDO);
		aMovImm(e, 1, at & 0x3FF);
		call(e, dspLoadOther);
		aUxth(e, reg, 0);
	} else if (at & NUMBER) {
		aMovImm(e, reg, at & 0xFFFF);
	} else {
		aLdrh(e, reg, R_DSP, AT(ei) + (at & 0x1FF) * 2);
	}
}

static bool storesMore(unsigned address) {
	return (address >= AT_AUDLOCK && address < AT_OUTPUT + 4);
}

// w2's low 16 bits
static void storeResult(struct Emitter* e, int32_t at) {
	unsigned const address = at & 0x3FF;
	if (!(at & OTHER)) {
		if (at & 0x100) {
			aStrh(e, 2, R_DSP, AT(ei) + (at & 0x1FF) * 2);
		}
	} else if (storesMore(address)) {
		aUxth(e, 2, 2);
		aMovX(e, 0, R_TDO);
		aMovImm(e, 1, address);
		call(e, dspStoreOther);
	} else if (address >= 0x300) {
		aStrh(e, 2, R_DSP, AT(eo) + (address & 0xFF) * 2);
	}
}

static void arithmetic(struct Emitter* e, const struct DspStep* s) {
	const struct TdoDspOp* const o = &s->o;
	uint32_t const op = o->op;
	unsigned const from[2] = { op >> 10 & 3, op >> 8 & 3 }, alu = op >> 4 & 15;
	unsigned const shift = o->shift >= 0 ? o->shift & 15 : op & 15;
	bool const uses[2] = { alu != 1, alu == 1 || alu == 2 || alu == 4 || alu >= 10 };
	int const in[2] = { R_X, R_Y };

	if (o->times[0] >= 0) {
		loadOperand(e, R_X, o->times[0]);
		if (o->times[1] >= 0) {
			loadOperand(e, R_Y, o->times[1]);
			aSxth(e, 1, R_Y);
		} else {
			aAsrImm(e, 1, R_ACC, 4);
		}
		aSxth(e, 0, R_X);
		aMadd(e, R_PRODUCT, 0, 1, ZR);
		aAsrImm(e, R_PRODUCT, R_PRODUCT, 11);
	}
	for (int i = 0; i < 2; i++) {
		if (o->in[i] >= 0) {
			// (Reading a channel does more than read)
			if (uses[i] || o->in[i] & OTHER) {
				loadOperand(e, in[i], o->in[i]);
				aLslImm(e, in[i], in[i], LOW + 4);
			}
		} else if (uses[i]) {
			aLslImm(e, in[i], from[i] ? R_PRODUCT : R_ACC, LOW);
		}
	}

	enum { V = 0, OVER = 3 };
	bool const flags = s->flags == FLAGS_ALL, mayGoOver = alu == 2 || alu == 4 || alu == 6 || alu == 7;
	bool const carries = alu >= 2 && alu <= 5;
	switch (alu) {
	case 0: case 8:
		aMov(e, V, R_X);
		break;
	case 1:
		aDp(e, A_SUB, V, ZR, R_Y, S_LSL, 0);
		break;
	case 2:
		aDp(e, A_ADDS, V, R_X, R_Y, S_LSL, 0);
		break;
	case 3:
		aDp(e, A_ADDS, V, R_X, R_CARRY, S_LSL, LOW + 4);
		break;
	case 4:
		aDp(e, A_SUBS, V, R_X, R_Y, S_LSL, 0);
		break;
	case 5:
		logic(e, A_EOR_IMM, 1, R_CARRY, 1);
		aDp(e, A_SUBS, V, R_X, 1, S_LSL, LOW + 4);
		break;
	case 6:
		aDpImm(e, A_ADDS_IMM, V, R_X, 1 << LOW);
		break;
	case 7:
		aDpImm(e, A_SUBS_IMM, V, R_X, 1 << LOW);
		break;
	case 9:
		aMov(e, V, R_X);
		break;
	case 10: case 11:
		aDp(e, A_AND, V, R_X, R_Y, S_LSL, 0);
		break;
	case 12: case 13:
		aDp(e, A_ORR, V, R_X, R_Y, S_LSL, 0);
		break;
	case 14: case 15:
		aDp(e, A_EOR, V, R_X, R_Y, S_LSL, 0);
		break;
	}
	if (alu >= 9 && alu & 1) {
		logic(e, A_EOR_IMM, V, V, 0xFFFFF000);
	}
	if (s->flags != FLAGS_NONE) {
		if (carries) {
			aCset(e, R_CARRY, C_HS);
		} else {
			aMovImm(e, R_CARRY, 0);
		}
	}
	if (mayGoOver && (flags || shift == 7)) {
		aCset(e, OVER, C_VS);
	}
	if (flags) {
		aStrb(e, mayGoOver ? OVER : ZR, R_DSP, AT(over));
		aLsrImm(e, 4, V, 31);
		aStrb(e, 4, R_DSP, AT(negative));
		logic(e, A_ANDS_IMM, ZR, V, 0xFFFF0000);
		aCset(e, 4, C_EQ);
		aStrb(e, 4, R_DSP, AT(zero));
		logic(e, A_ANDS_IMM, ZR, V, 0xF << LOW);
		aCset(e, 4, C_EQ);
		aStrb(e, 4, R_DSP, AT(exact));
	}

	if (shift & 8) {
		unsigned const n = dspShifts[(16 - shift) & 7];
		if (alu < 8 || !n) {
			aAsrImm(e, R_ACC, V, LOW + n);
		} else {
			aLsrImm(e, R_ACC, V, LOW + n);
		}
	} else if (shift == 7) {
		aAsrImm(e, R_ACC, V, LOW);
		if (mayGoOver) {
			aAsrImm(e, 1, V, 31);
			logic(e, A_EOR_IMM, 1, 1, 0xFFF80000);
			aDpImm(e, A_SUBS_IMM, ZR, OVER, 0);
			aCsel(e, R_ACC, 1, R_ACC, C_NE);
		}
	} else {
		unsigned const n = dspShifts[shift];
		if (n) {
			aLslImm(e, V, V, n);
		}
		aAsrImm(e, R_ACC, V, LOW);
	}
	if (o->to >= 0) {
		aAsrImm(e, 2, R_ACC, 4);
		storeResult(e, o->to);
	}
}

// w0: whether the branch is taken
static void condition(struct Emitter* e, uint32_t op) {
	unsigned const kind = op >> 13 & 3;
	if (kind != 3) {
		aMovImm(e, 0, 1);
		if (op & 0x800) {
			if (op & 0x1000) {
				aMov(e, 0, R_CARRY);
			} else {
				aLdrb(e, 0, R_DSP, AT(negative));
			}
		}
		if (op & 0x400) {
			aLdrb(e, 1, R_DSP, op & 0x1000 ? AT(zero) : AT(over));
			aDp(e, A_AND, 0, 0, 1, S_LSL, 0);
		}
		if (kind == 2) {
			logic(e, A_EOR_IMM, 0, 0, 1);
		}
		return;
	}
	unsigned const which = op >> 10 & 7;
	switch (which) {
	case 0: case 1: case 2: case 3:
		aLdrb(e, 0, R_DSP, AT(negative));
		aLdrb(e, 1, R_DSP, AT(over));
		aDp(e, A_EOR, 0, 0, 1, S_LSL, 0);
		if (which & 1) {
			aLdrb(e, 1, R_DSP, AT(zero));
			aDp(e, A_ORR, 0, 0, 1, S_LSL, 0);
		}
		break;
	case 4: case 5:
		aLdrb(e, 1, R_DSP, AT(zero));
		aDp(e, A_BIC, 0, R_CARRY, 1, S_LSL, 0);
		break;
	default:
		aLdrb(e, 0, R_DSP, AT(exact));
		break;
	}
	if (which == 2 || which == 3 || which == 5 || which == 7) {
		logic(e, A_EOR_IMM, 0, 0, 1);
	}
}

static const void* backendDspCompile(struct DspJit* jit, const struct DspPlan* p) {
	struct Emitter* const e = &jit->e;
	uint8_t* const start = e->p;
	const uint16_t* base = NULL;
	for (int i = 0; i < p->count; i++) {
		const struct DspStep* const s = &p->step[i];
		if (e->end - e->p < ROOM * 2) {
			return NULL;
		}
		if (s->o.kind == ARITHMETIC) {
			arithmetic(e, s);
		} else if (s->o.kind == MOVE) {
			loadOperand(e, 2, s->o.in[0]);
			storeResult(e, s->o.to);
		} else if (s->o.kind == CONTROL) {
			base = s->base;
		}
	}
	if (e->end - e->p < ROOM * 2) {
		return NULL;
	}
	if (base) {
		uint64_t all;
		memcpy(&all, base, sizeof(all));
		aMovImm64(e, 0, all);
		aAddImmX(e, 1, R_DSP, AT(base));
		aStrX(e, 0, 1, 0);
	}
	if (p->end == END_IF) {
		condition(e, p->op);
		aMovImm(e, 1, p->next);
		aMovImm(e, 2, p->to);
		aDpImm(e, A_SUBS_IMM, ZR, 0, 0);
		aCsel(e, 1, 2, 1, C_NE);
	} else if (p->end == END_CALL || p->end == END_RETURN) {
		// w3: the place in the stack, w1 the way on
		aLdrb(e, 2, R_DSP, AT(depth));
		if (p->end == END_CALL) {
			aAddImmX(e, 3, R_DSP, AT(stack));
			aDp(e, A_ADD | W64, 3, 3, 2, S_LSL, 1);
			aMovImm(e, 1, p->next);
			aStrh(e, 1, 3, 0);
			aDpImm(e, A_ADD_IMM, 2, 2, 1);
			logic(e, A_AND_IMM, 2, 2, 3);
			aMovImm(e, 1, p->to);
		} else {
			aDpImm(e, A_SUB_IMM, 2, 2, 1);
			logic(e, A_AND_IMM, 2, 2, 3);
			aAddImmX(e, 3, R_DSP, AT(stack));
			aDp(e, A_ADD | W64, 3, 3, 2, S_LSL, 1);
			aLdrh(e, 1, 3, 0);
			logic(e, A_AND_IMM, 1, 1, 0x1FF);
		}
		aStrb(e, 2, R_DSP, AT(depth));
	} else {
		aMovImm(e, 1, p->next);
	}
	if (p->end == END_ASLEEP) {
		aMovImm(e, 0, 1);
		aStrb(e, 0, R_DSP, AT(asleep));
	}
	aStrh(e, 1, R_DSP, AT(pc));
	aB(e, jit->code);
	__builtin___clear_cache((char*) start, (char*) e->p);
	return start;
}

static void backendDspInit(struct DspJit* jit) {
	struct Emitter* const e = &jit->e;
	// Out of a block, at the start of the code memory
	aStr(e, R_ACC, R_DSP, AT(acc));
	aStrb(e, R_CARRY, R_DSP, AT(carry));
	aLdp(e, 21, 22, 16);
	aLdp(e, 23, 24, 32);
	aLdp(e, 25, R_LR, 48);
	aPop(e, 19, 20, 64);
	aRet(e);
	// And into one
	jit->enter = (void (*)(struct Tdo*, const void*)) (void*) e->p;
	aPush(e, 19, 20, 64);
	aStp(e, 21, 22, 16);
	aStp(e, 23, 24, 32);
	aStp(e, 25, R_LR, 48);
	aMovX(e, R_TDO, 0);
	aAddImmX(e, R_DSP, 0, (uint32_t) offsetof(struct Tdo, dsp));
	aLdr(e, R_ACC, R_DSP, AT(acc));
	aLdrb(e, R_CARRY, R_DSP, AT(carry));
	aBr(e, 1);
	__builtin___clear_cache((char*) jit->code, (char*) e->p);
}

static int enter(struct Tdo* t, const struct DspBlock* block, int left) {
	(void) left;
	t->dspJit->enter(t, block->code);
	return block->words;
}

const struct DspBackend dspNativeBackend = { backendDspInit, backendDspCompile, enter };
