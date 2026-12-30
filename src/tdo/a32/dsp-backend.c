/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The sound DSP's recompiler: the 32-bit ARM backend, laid out like a64/'s.

#include "../dsp-jit.h"

// Kept in registers while compiled code runs:
//   r4  the DSP   r5  its accumulator   r6  its carry   r7  the machine
//   r8-r10  an instruction's operands, which calls keep; r0-r3 and r12 scratch
// In the arithmetic, the DSP's 20 bits are a register's top ones: the host's carry, overflow and sign are then the DSP's.
enum { R_DSP = R4, R_ACC = R5, R_CARRY = R6, R_TDO = R7, R_X = R8, R_Y = R9, R_PRODUCT = R10 };
enum { LOW = 12, ROOM = 256 };    // the bits under those 20; more than an instruction's code takes
enum { SAVED = 0xFF0 | 1 << R12 }; // r4-r11, and r12 to keep the stack aligned

#define AT(field) ((uint32_t) offsetof(struct TdoDsp, field))

static void call(struct Emitter* e, const void* fn) {
	aMovI(e, R12, (uint32_t) (uintptr_t) fn);
	aBlx(e, R12);
}

static void logic(struct Emitter* e, int op, int rd, int rn, int rm) { aDpR(e, C_AL, op, false, rd, rn, rm, S_LSL, 0); }
static void shifted(struct Emitter* e, int rd, int rm, int type, int amount) {
	aDpR(e, C_AL, D_MOV, false, rd, 0, rm, type, amount);
}
static void set(struct Emitter* e, int rd, int c) {
	aDpI(e, C_AL, D_MOV, false, rd, 0, 0);
	aDpI(e, c, D_MOV, false, rd, 0, 1);
}

// 16 bits of the DSP's: their instructions only reach 255 bytes
static void half(struct Emitter* e, bool load, int reg, uint32_t offset) {
	int from = R_DSP;
	if (offset > 0xFF) {
		aDpI(e, C_AL, D_ADD, false, R12, R_DSP, offset & ~0xFFu);
		from = R12;
	}
	aMemH(e, load, H_HALF, reg, from, (int32_t) (offset & 0xFF));
}

// 16 bits, the rest 0
static void loadOperand(struct Emitter* e, int reg, int32_t at) {
	if (at & OTHER) {
		aMov(e, R0, R_TDO);
		aMovI(e, R1, at & 0x3FF);
		call(e, dspLoadOther);
		aExtend(e, X_UXTH, reg, R0);
	} else if (at & NUMBER) {
		aMovI(e, reg, at & 0xFFFF);
	} else {
		half(e, true, reg, AT(ei) + (at & 0x1FF) * 2);
	}
}

static bool storesMore(unsigned address) {
	return (address >= AT_AUDLOCK && address < AT_OUTPUT + 4);
}

// r2's low 16 bits
static void storeResult(struct Emitter* e, int32_t at) {
	unsigned const address = at & 0x3FF;
	if (!(at & OTHER)) {
		if (at & 0x100) {
			half(e, false, R2, AT(ei) + (at & 0x1FF) * 2);
		}
	} else if (storesMore(address)) {
		aExtend(e, X_UXTH, R2, R2);
		aMov(e, R0, R_TDO);
		aMovI(e, R1, address);
		call(e, dspStoreOther);
	} else if (address >= 0x300) {
		half(e, false, R2, AT(eo) + (address & 0xFF) * 2);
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
			aExtend(e, X_SXTH, R1, R_Y);
		} else {
			shifted(e, R1, R_ACC, S_ASR, 4);
		}
		aExtend(e, X_SXTH, R0, R_X);
		aMul(e, false, R_PRODUCT, R0, R1);
		shifted(e, R_PRODUCT, R_PRODUCT, S_ASR, 11);
	}
	for (int i = 0; i < 2; i++) {
		if (o->in[i] >= 0) {
			// (Reading a channel does more than read)
			if (uses[i] || o->in[i] & OTHER) {
				loadOperand(e, in[i], o->in[i]);
				shifted(e, in[i], in[i], S_LSL, LOW + 4);
			}
		} else if (uses[i]) {
			shifted(e, in[i], from[i] ? R_PRODUCT : R_ACC, S_LSL, LOW);
		}
	}

	enum { V = R0, OVER = R3 };
	bool const flags = s->flags == FLAGS_ALL, mayGoOver = alu == 2 || alu == 4 || alu == 6 || alu == 7;
	bool const carries = alu >= 2 && alu <= 5;
	switch (alu) {
	case 0: case 8: case 9:
		aMov(e, V, R_X);
		break;
	case 1:
		aDpI(e, C_AL, D_RSB, false, V, R_Y, 0);
		break;
	case 2:
		aDpR(e, C_AL, D_ADD, true, V, R_X, R_Y, S_LSL, 0);
		break;
	case 3:
		aDpR(e, C_AL, D_ADD, true, V, R_X, R_CARRY, S_LSL, LOW + 4);
		break;
	case 4:
		aDpR(e, C_AL, D_SUB, true, V, R_X, R_Y, S_LSL, 0);
		break;
	case 5:
		aDpI(e, C_AL, D_EOR, false, R1, R_CARRY, 1);
		aDpR(e, C_AL, D_SUB, true, V, R_X, R1, S_LSL, LOW + 4);
		break;
	case 6:
		aDpI(e, C_AL, D_ADD, true, V, R_X, 1 << LOW);
		break;
	case 7:
		aDpI(e, C_AL, D_SUB, true, V, R_X, 1 << LOW);
		break;
	case 10: case 11:
		logic(e, D_AND, V, R_X, R_Y);
		break;
	case 12: case 13:
		logic(e, D_ORR, V, R_X, R_Y);
		break;
	case 14: case 15:
		logic(e, D_EOR, V, R_X, R_Y);
		break;
	}
	if (alu >= 9 && alu & 1) {
		// All 20 inverted, and the ones under them still 0
		aDpI(e, C_AL, D_RSB, false, V, V, 0);
		aDpI(e, C_AL, D_SUB, false, V, V, 1 << LOW);
	}
	if (s->flags != FLAGS_NONE) {
		if (carries) {
			set(e, R_CARRY, C_HS);
		} else {
			aMovI(e, R_CARRY, 0);
		}
	}
	if (flags || (mayGoOver && shift == 7)) {
		if (mayGoOver) {
			set(e, OVER, C_VS);
		} else {
			aMovI(e, OVER, 0);
		}
	}
	if (flags) {
		aStrb(e, OVER, R_DSP, AT(over));
		shifted(e, R1, V, S_LSR, 31);
		aStrb(e, R1, R_DSP, AT(negative));
		aDpR(e, C_AL, D_MOV, true, R1, 0, V, S_LSR, 16);
		set(e, R1, C_EQ);
		aStrb(e, R1, R_DSP, AT(zero));
		aDpI(e, C_AL, D_TST, true, 0, V, 0xF << LOW);
		set(e, R1, C_EQ);
		aStrb(e, R1, R_DSP, AT(exact));
	}

	if (shift & 8) {
		unsigned const n = dspShifts[(16 - shift) & 7];
		shifted(e, R_ACC, V, alu < 8 || !n ? S_ASR : S_LSR, LOW + n);
	} else if (shift == 7) {
		shifted(e, R_ACC, V, S_ASR, LOW);
		if (mayGoOver) {
			aDpI(e, C_AL, D_CMP, true, 0, OVER, 0);
			aMovI(e, R1, 0xFFF80000);
			aDpR(e, C_NE, D_EOR, false, R_ACC, R1, V, S_ASR, 31);
		}
	} else {
		unsigned const n = dspShifts[shift];
		if (n) {
			shifted(e, V, V, S_LSL, n);
		}
		shifted(e, R_ACC, V, S_ASR, LOW);
	}
	if (o->to >= 0) {
		shifted(e, R2, R_ACC, S_ASR, 4);
		storeResult(e, o->to);
	}
}

// r0: whether the branch is taken
static void condition(struct Emitter* e, uint32_t op) {
	unsigned const kind = op >> 13 & 3;
	if (kind != 3) {
		aMovI(e, R0, 1);
		if (op & 0x800) {
			if (op & 0x1000) {
				aMov(e, R0, R_CARRY);
			} else {
				aLdrb(e, R0, R_DSP, AT(negative));
			}
		}
		if (op & 0x400) {
			aLdrb(e, R1, R_DSP, op & 0x1000 ? AT(zero) : AT(over));
			logic(e, D_AND, R0, R0, R1);
		}
		if (kind == 2) {
			aDpI(e, C_AL, D_EOR, false, R0, R0, 1);
		}
		return;
	}
	unsigned const which = op >> 10 & 7;
	switch (which) {
	case 0: case 1: case 2: case 3:
		aLdrb(e, R0, R_DSP, AT(negative));
		aLdrb(e, R1, R_DSP, AT(over));
		logic(e, D_EOR, R0, R0, R1);
		if (which & 1) {
			aLdrb(e, R1, R_DSP, AT(zero));
			logic(e, D_ORR, R0, R0, R1);
		}
		break;
	case 4: case 5:
		aLdrb(e, R1, R_DSP, AT(zero));
		logic(e, D_BIC, R0, R_CARRY, R1);
		break;
	default:
		aLdrb(e, R0, R_DSP, AT(exact));
		break;
	}
	if (which == 2 || which == 3 || which == 5 || which == 7) {
		aDpI(e, C_AL, D_EOR, false, R0, R0, 1);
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
			loadOperand(e, R2, s->o.in[0]);
			storeResult(e, s->o.to);
		} else if (s->o.kind == CONTROL) {
			base = s->base;
		}
	}
	if (e->end - e->p < ROOM * 2) {
		return NULL;
	}
	if (base) {
		uint32_t all[2];
		memcpy(all, base, sizeof(all));
		for (int i = 0; i < 2; i++) {
			aMovI(e, R0, all[i]);
			aStr(e, R0, R_DSP, (int32_t) (AT(base) + 4 * i));
		}
	}
	if (p->end == END_IF) {
		condition(e, p->op);
		aMovI(e, R1, p->next);
		aDpI(e, C_AL, D_CMP, true, 0, R0, 0);
		aMovw(e, C_NE, R1, p->to);
	} else if (p->end == END_CALL || p->end == END_RETURN) {
		// r3: the place in the stack, r1 the way on
		aLdrb(e, R2, R_DSP, AT(depth));
		if (p->end == END_CALL) {
			aAddI(e, R3, R_DSP, AT(stack), R12);
			aDpR(e, C_AL, D_ADD, false, R3, R3, R2, S_LSL, 1);
			aMovI(e, R1, p->next);
			aMemH(e, false, H_HALF, R1, R3, 0);
			aDpI(e, C_AL, D_ADD, false, R2, R2, 1);
			aDpI(e, C_AL, D_AND, false, R2, R2, 3);
			aMovI(e, R1, p->to);
		} else {
			aDpI(e, C_AL, D_SUB, false, R2, R2, 1);
			aDpI(e, C_AL, D_AND, false, R2, R2, 3);
			aAddI(e, R3, R_DSP, AT(stack), R12);
			aDpR(e, C_AL, D_ADD, false, R3, R3, R2, S_LSL, 1);
			aMemH(e, true, H_HALF, R1, R3, 0);
			aUbfx(e, R1, R1, 0, 9);
		}
		aStrb(e, R2, R_DSP, AT(depth));
	} else {
		aMovI(e, R1, p->next);
	}
	if (p->end == END_ASLEEP) {
		aMovI(e, R0, 1);
		aStrb(e, R0, R_DSP, AT(asleep));
	}
	half(e, false, R1, AT(pc));
	aB(e, C_AL, jit->code);
	__builtin___clear_cache((char*) start, (char*) e->p);
	return start;
}

static void backendDspInit(struct DspJit* jit) {
	struct Emitter* const e = &jit->e;
	// Out of a block, at the start of the code memory
	aStr(e, R_ACC, R_DSP, AT(acc));
	aStrb(e, R_CARRY, R_DSP, AT(carry));
	aPop(e, SAVED | 1 << PC);
	// And into one
	jit->enter = (void (*)(struct Tdo*, const void*)) (void*) e->p;
	aPush(e, SAVED | 1 << LR);
	aMov(e, R_TDO, R0);
	aAddI(e, R_DSP, R0, (int32_t) offsetof(struct Tdo, dsp), R12);
	aLdr(e, R_ACC, R_DSP, AT(acc));
	aLdrb(e, R_CARRY, R_DSP, AT(carry));
	aBx(e, R1);
	__builtin___clear_cache((char*) jit->code, (char*) e->p);
}

static int enter(struct Tdo* t, const struct DspBlock* block, int left) {
	(void) left;
	t->dspJit->enter(t, block->code);
	return block->words;
}

const struct DspBackend dspNativeBackend = { backendDspInit, backendDspCompile, enter };
