/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The sound DSP's recompiler: the x86-64 backend (dsp-jit.c is the part for every host).

#include "../dsp-jit.h"

// Kept in registers while compiled code runs, all of them ones that calls keep:
//   rbx  the DSP   rbp  its accumulator   r12  its carry   r13-r15  an instruction's operands
// The rest is scratch. In the arithmetic, the DSP's 20 bits are a register's top ones: the host's carry, overflow and
// sign are then the DSP's.
enum { R_DSP = RBX, R_ACC = RBP, R_CARRY = R12, R_X = R13, R_Y = R14, R_PRODUCT = R15 };
enum { LOW = 12, ROOM = 512 };    // the bits under those 20; more than an instruction's code takes

#define AT(field) ((int32_t) offsetof(struct TdoDsp, field))

// With the machine and an address; a store's value is in edx by then
static void call(struct Emitter* e, const void* fn, unsigned address) {
	xLea(e, 8, RDI, M(R_DSP, -(int32_t) offsetof(struct Tdo, dsp)));
	xMovI(e, RSI, address);
	xMovI64(e, RAX, (uint64_t) (uintptr_t) fn);
	xCallR(e, RAX);
}

// 16 bits, the rest 0
static void loadOperand(struct Emitter* e, int reg, int32_t at) {
	if (at & OTHER) {
		call(e, dspLoadOther, at & 0x3FF);
		xMovzx(e, reg, 2, R(RAX));
	} else if (at & NUMBER) {
		xMovI(e, reg, at & 0xFFFF);
	} else {
		xMovzx(e, reg, 2, M(R_DSP, AT(ei) + (at & 0x1FF) * 2));
	}
}

static bool storesMore(unsigned address) {
	return (address >= AT_AUDLOCK && address < AT_OUTPUT + 4);
}

// edx's low 16 bits
static void storeResult(struct Emitter* e, int32_t at) {
	unsigned const address = at & 0x3FF;
	if (!(at & OTHER)) {
		if (at & 0x100) {
			xStore(e, 2, M(R_DSP, AT(ei) + (at & 0x1FF) * 2), RDX);
		}
	} else if (storesMore(address)) {
		xMovzx(e, RDX, 2, R(RDX));
		call(e, dspStoreOther, address);
	} else if (address >= 0x300) {
		xStore(e, 2, M(R_DSP, AT(eo) + (address & 0xFF) * 2), RDX);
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
			xMovsx(e, RCX, 2, R(R_Y));
		} else {
			xMovRR(e, 4, RCX, R_ACC);
			xShiftI(e, X_SAR, 4, R(RCX), 4);
		}
		xMovsx(e, R_PRODUCT, 2, R(R_X));
		xImul(e, 4, R_PRODUCT, R(RCX));
		xShiftI(e, X_SAR, 4, R(R_PRODUCT), 11);
	}
	for (int i = 0; i < 2; i++) {
		if (o->in[i] >= 0) {
			// (Reading a channel does more than read)
			if (uses[i] || o->in[i] & OTHER) {
				loadOperand(e, in[i], o->in[i]);
				xShiftI(e, X_SHL, 4, R(in[i]), LOW + 4);
			}
		} else if (uses[i]) {
			xMovRR(e, 4, in[i], from[i] ? R_PRODUCT : R_ACC);
			xShiftI(e, X_SHL, 4, R(in[i]), LOW);
		}
	}

	enum { V = RAX, OVER = RCX };
	bool const flags = s->flags == FLAGS_ALL, mayGoOver = alu == 2 || alu == 4 || alu == 6 || alu == 7;
	bool const carries = alu >= 2 && alu <= 5;
	if (alu == 1) {
		xMovRR(e, 4, V, R_Y);
		xNeg(e, 4, R(V));
	} else {
		xMovRR(e, 4, V, R_X);
	}
	switch (alu) {
	case 2:
		xAluRR(e, X_ADD, 4, R(V), R_Y);
		break;
	case 3:
		xMovRR(e, 4, RDX, R_CARRY);
		xShiftI(e, X_SHL, 4, R(RDX), LOW + 4);
		xAluRR(e, X_ADD, 4, R(V), RDX);
		break;
	case 4:
		xAluRR(e, X_SUB, 4, R(V), R_Y);
		break;
	case 5:
		xMovRR(e, 4, RDX, R_CARRY);
		xAluI(e, X_XOR, 4, R(RDX), 1);
		xShiftI(e, X_SHL, 4, R(RDX), LOW + 4);
		xAluRR(e, X_SUB, 4, R(V), RDX);
		break;
	case 6:
		xAluI(e, X_ADD, 4, R(V), 1 << LOW);
		break;
	case 7:
		xAluI(e, X_SUB, 4, R(V), 1 << LOW);
		break;
	case 10: case 11:
		xAluRR(e, X_AND, 4, R(V), R_Y);
		break;
	case 12: case 13:
		xAluRR(e, X_OR, 4, R(V), R_Y);
		break;
	case 14: case 15:
		xAluRR(e, X_XOR, 4, R(V), R_Y);
		break;
	default:
		break;
	}
	// The host's flags first: what follows changes them
	bool const setsCarry = s->flags != FLAGS_NONE, setsOver = mayGoOver && (flags || shift == 7);
	if (setsOver) {
		xSetcc(e, CC_O, R(OVER));
	}
	if (setsCarry && carries) {
		xSetcc(e, alu >= 4 ? CC_AE : CC_B, R(R_CARRY));
		xMovzx(e, R_CARRY, 1, R(R_CARRY));
	} else if (setsCarry) {
		xMovI(e, R_CARRY, 0);
	}
	if (alu >= 9 && alu & 1) {
		xAluI(e, X_XOR, 4, R(V), (int32_t) 0xFFFFF000);
	}
	if (flags) {
		if (mayGoOver) {
			xStore(e, 1, M(R_DSP, AT(over)), OVER);
		} else {
			xStoreI(e, 1, M(R_DSP, AT(over)), 0);
		}
		xTest(e, 4, R(V), V);
		xSetcc(e, CC_S, M(R_DSP, AT(negative)));
		xTestI(e, 4, R(V), 0xFFFF0000);
		xSetcc(e, CC_E, M(R_DSP, AT(zero)));
		xTestI(e, 4, R(V), 0xF << LOW);
		xSetcc(e, CC_E, M(R_DSP, AT(exact)));
	}

	if (shift & 8) {
		unsigned const n = dspShifts[(16 - shift) & 7];
		xMovRR(e, 4, R_ACC, V);
		xShiftI(e, alu < 8 || !n ? X_SAR : X_SHR, 4, R(R_ACC), LOW + n);
	} else if (shift == 7) {
		xMovRR(e, 4, R_ACC, V);
		xShiftI(e, X_SAR, 4, R(R_ACC), LOW);
		if (mayGoOver) {
			xShiftI(e, X_SAR, 4, R(V), 31);
			xAluI(e, X_XOR, 4, R(V), (int32_t) 0xFFF80000);
			xTest(e, 1, R(OVER), OVER);
			xCmov(e, CC_NE, 4, R_ACC, R(V));
		}
	} else {
		unsigned const n = dspShifts[shift];
		xMovRR(e, 4, R_ACC, V);
		if (n) {
			xShiftI(e, X_SHL, 4, R(R_ACC), n);
		}
		xShiftI(e, X_SAR, 4, R(R_ACC), LOW);
	}
	if (o->to >= 0) {
		xMovRR(e, 4, RDX, R_ACC);
		xShiftI(e, X_SAR, 4, R(RDX), 4);
		storeResult(e, o->to);
	}
}

static void loadFlag(struct Emitter* e, int reg, int32_t at) { xMovzx(e, reg, 1, M(R_DSP, at)); }

// eax: whether the branch is taken
static void condition(struct Emitter* e, uint32_t op) {
	unsigned const kind = op >> 13 & 3;
	if (kind != 3) {
		xMovI(e, RAX, 1);
		if (op & 0x800) {
			if (op & 0x1000) {
				xMovRR(e, 4, RAX, R_CARRY);
			} else {
				loadFlag(e, RAX, AT(negative));
			}
		}
		if (op & 0x400) {
			loadFlag(e, RCX, op & 0x1000 ? AT(zero) : AT(over));
			xAluRR(e, X_AND, 4, R(RAX), RCX);
		}
		if (kind == 2) {
			xAluI(e, X_XOR, 4, R(RAX), 1);
		}
		return;
	}
	unsigned const which = op >> 10 & 7;
	switch (which) {
	case 0: case 1: case 2: case 3:
		loadFlag(e, RAX, AT(negative));
		loadFlag(e, RCX, AT(over));
		xAluRR(e, X_XOR, 4, R(RAX), RCX);
		if (which & 1) {
			loadFlag(e, RCX, AT(zero));
			xAluRR(e, X_OR, 4, R(RAX), RCX);
		}
		break;
	case 4: case 5:
		loadFlag(e, RAX, AT(zero));
		xAluI(e, X_XOR, 4, R(RAX), 1);
		xAluRR(e, X_AND, 4, R(RAX), R_CARRY);
		break;
	default:
		loadFlag(e, RAX, AT(exact));
		break;
	}
	if (which == 2 || which == 3 || which == 5 || which == 7) {
		xAluI(e, X_XOR, 4, R(RAX), 1);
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
			loadOperand(e, RDX, s->o.in[0]);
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
		xMovI64(e, RAX, all);
		xStore(e, 8, M(R_DSP, AT(base)), RAX);
	}
	if (p->end == END_IF) {
		condition(e, p->op);
		xMovI(e, RCX, p->next);
		xMovI(e, RDX, p->to);
		xTest(e, 4, R(RAX), RAX);
		xCmov(e, CC_NE, 4, RCX, R(RDX));
	} else if (p->end == END_CALL || p->end == END_RETURN) {
		// ecx: the way on
		loadFlag(e, RDX, AT(depth));
		if (p->end == END_CALL) {
			xMovI(e, RCX, p->next);
			xStore(e, 2, MI(R_DSP, RDX, 2, AT(stack)), RCX);
			xAluI(e, X_ADD, 4, R(RDX), 1);
			xAluI(e, X_AND, 4, R(RDX), 3);
			xMovI(e, RCX, p->to);
		} else {
			xAluI(e, X_SUB, 4, R(RDX), 1);
			xAluI(e, X_AND, 4, R(RDX), 3);
			xMovzx(e, RCX, 2, MI(R_DSP, RDX, 2, AT(stack)));
			xAluI(e, X_AND, 4, R(RCX), 0x1FF);
		}
		xStore(e, 1, M(R_DSP, AT(depth)), RDX);
	} else {
		xMovI(e, RCX, p->next);
	}
	if (p->end == END_ASLEEP) {
		xStoreI(e, 1, M(R_DSP, AT(asleep)), 1);
	}
	xStore(e, 2, M(R_DSP, AT(pc)), RCX);
	xJmp(e, jit->code);
	return start;
}

static void backendDspInit(struct DspJit* jit) {
	struct Emitter* const e = &jit->e;
	static int const kept[] = { RBX, RBP, R12, R13, R14, R15 };
	int const count = sizeof(kept) / sizeof(*kept);
	// Out of a block, at the start of the code memory
	xStore(e, 4, M(R_DSP, AT(acc)), R_ACC);
	xStore(e, 1, M(R_DSP, AT(carry)), R_CARRY);
	xAluI(e, X_ADD, 8, R(RSP), 8);
	for (int i = count - 1; i >= 0; i--) {
		xPop(e, kept[i]);
	}
	xRet(e);
	// And into one
	jit->enter = (void (*)(struct Tdo*, const void*)) (void*) e->p;
	for (int i = 0; i < count; i++) {
		xPush(e, kept[i]);
	}
	xAluI(e, X_SUB, 8, R(RSP), 8);    // (calls want the stack at a multiple of 16)
	xLea(e, 8, R_DSP, M(RDI, (int32_t) offsetof(struct Tdo, dsp)));
	xLoad(e, 4, R_ACC, M(R_DSP, AT(acc)));
	xMovzx(e, R_CARRY, 1, M(R_DSP, AT(carry)));
	xJmpR(e, RSI);
}

static int enter(struct Tdo* t, const struct DspBlock* block, int left) {
	(void) left;
	t->dspJit->enter(t, block->code);
	return block->words;
}

const struct DspBackend dspNativeBackend = { backendDspInit, backendDspCompile, enter };
