/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The recompiler's x86-64 backend, laid out like arqGBA's.

#include "../jit-internal.h"
#include "x64/emit.h"

// Register use in generated code:
//   r15  the machine            r14d  the time, counted from t->deadline
//   ebp  guest NZCV in lahf/seto form: N bit 15, Z bit 14, C bit 8 (ARM sense), V bit 0
//   rbx rsi rdi r8-r12  guest r0-r7     r13d  guest r13
//   rax rcx rdx  scratch; memory routines take the address in ecx and a store value in edx, return a load in eax,
//   and keep ecx. The stack is aligned in a block's code.

#define OFF(field) ((int32_t) offsetof(struct Tdo, field))
#define REG(n) (OFF(cpu.r) + 4 * (n))

static const int8_t hostReg[16] = { RBX, RSI, RDI, R8, R9, R10, R11, R12, -1, -1, -1, -1, -1, R13, -1, -1 };
static const int pinned[] = { RBX, RSI, RDI, R8, R9, R10, R11, R12, R13 };
static const int pinnedGuest[] = { 0, 1, 2, 3, 4, 5, 6, 7, 13 };

// Where a guest register lives: its host register, or its slot in the CPU state.
static struct Opnd guest(int r) {
	return hostReg[r] >= 0 ? R(hostReg[r]) : M(R15, REG(r));
}

// Calls a C function anywhere in the address space.
static void callAbs(struct Emitter* e, const void* fn) {
	xMovI64(e, RAX, (uint64_t) (uintptr_t) fn);
	xCallR(e, RAX);
}

// Points the branch at site somewhere else. This is how blocks are linked and unlinked.
static void backendPatchJump(uint8_t* site, const void* target) {
	patchRel32(site, target);
}

// Shared routines.

// Puts the state in memory
static void emitSpill(struct Emitter* e) {
	for (int i = 0; i < 9; ++i) {
		xStore(e, 4, M(R15, REG(pinnedGuest[i])), pinned[i]);
	}
	xMovsxd(e, RDX, R(R14));
	xAluRM(e, X_ADD, 8, RDX, M(R15, OFF(deadline)));
	xStore(e, 8, M(R15, OFF(cpu.time)), RDX);
	xMovRR(e, 4, RAX, RBP);
	xAluI(e, X_AND, 4, R(RAX), 0xC000);
	xShiftI(e, X_SHL, 4, R(RAX), 16);
	xMovRR(e, 4, RDX, RBP);
	xAluI(e, X_AND, 4, R(RDX), 0x100);
	xShiftI(e, X_SHL, 4, R(RDX), 21);
	xAluRR(e, X_OR, 4, R(RAX), RDX);
	xMovRR(e, 4, RDX, RBP);
	xAluI(e, X_AND, 4, R(RDX), 1);
	xShiftI(e, X_SHL, 4, R(RDX), 28);
	xAluRR(e, X_OR, 4, R(RAX), RDX);
	xLoad(e, 4, RDX, M(R15, OFF(cpu.cpsr)));
	xAluI(e, X_AND, 4, R(RDX), 0x0FFFFFFF);
	xAluRR(e, X_OR, 4, R(RDX), RAX);
	xStore(e, 4, M(R15, OFF(cpu.cpsr)), RDX);
	xRet(e);
}

// And back. Preserves rax.
static void emitReload(struct Emitter* e) {
	for (int i = 0; i < 9; ++i) {
		xLoad(e, 4, pinned[i], M(R15, REG(pinnedGuest[i])));
	}
	xLoad(e, 8, R14, M(R15, OFF(cpu.time)));
	xAluRM(e, X_SUB, 8, R14, M(R15, OFF(deadline)));
	xLoad(e, 4, RDX, M(R15, OFF(cpu.cpsr)));
	xMovRR(e, 4, RBP, RDX);
	xShiftI(e, X_SHR, 4, R(RBP), 16);
	xAluI(e, X_AND, 4, R(RBP), 0xC000);
	xMovRR(e, 4, RCX, RDX);
	xShiftI(e, X_SHR, 4, R(RCX), 21);
	xAluI(e, X_AND, 4, R(RCX), 0x100);
	xAluRR(e, X_OR, 4, R(RBP), RCX);
	xShiftI(e, X_SHR, 4, R(RDX), 28);
	xAluI(e, X_AND, 4, R(RDX), 1);
	xAluRR(e, X_OR, 4, R(RBP), RDX);
	xRet(e);
}

// What C calls to run compiled code: saves the host's registers, loads the guest's, and jumps to the block
static void emitEnter(struct Jit* jit, struct Emitter* e) {
	xPush(e, RBX);
	xPush(e, RBP);
	xPush(e, R12);
	xPush(e, R13);
	xPush(e, R14);
	xPush(e, R15);
	xAluI(e, X_SUB, 8, R(RSP), 8);
	xMovRR(e, 8, R15, RDI);
	xMovRR(e, 8, RAX, RSI);
	xCall(e, jit->reloadRoutine);
	xJmpR(e, RAX);
}

// The way back out; returns the reason
static void emitExit(struct Jit* jit, struct Emitter* e) {
	xCall(e, jit->spillRoutine);
	xLoad(e, 4, RAX, M(R15, OFF(host.exitReason)));
	xAluI(e, X_ADD, 8, R(RSP), 8);
	xPop(e, R15);
	xPop(e, R14);
	xPop(e, R13);
	xPop(e, R12);
	xPop(e, RBP);
	xPop(e, RBX);
	xRet(e);
}

// The shared tail of the exits of unlinked branches; rax holds the link
static void emitExitLink(struct Jit* jit, struct Emitter* e) {
	xLoad(e, 4, RCX, M(RAX, offsetof(struct Link, targetKey)));
	xStore(e, 4, M(R15, OFF(host.exitPc)), RCX);
	xStore(e, 8, M(R15, OFF(host.exitLink)), RAX);
	xStoreI(e, 4, M(R15, OFF(host.exitReason)), EXIT_LINK);
	xJmp(e, jit->exitRoutine);
}

// An instruction the exact CPU has to run, called for with a site: jitHelperSlow says where to go on
static void emitSlow(struct Jit* jit, struct Emitter* e) {
	xPop(e, RAX);
	xStore(e, 8, M(R15, OFF(host.stack)), RAX);
	xCall(e, jit->spillRoutine);
	xMovRR(e, 8, RDI, R15);
	xLoad(e, 8, RSI, M(R15, OFF(host.stack)));
	callAbs(e, jitHelperSlow);
	xCall(e, jit->reloadRoutine);
	xJmpR(e, RAX);
}

// A jump to eax. An address between words turned round is past the end of RAM as well.
static void emitDispatch(struct Jit* jit, struct Emitter* e, bool idle) {
	xMovRR(e, 4, RDX, RAX);
	xShiftI(e, X_ROR, 4, R(RDX), 2);
	xAluI(e, X_CMP, 4, R(RDX), (TDO_RAM_SIZE - 0x4000) >> 2);
	uint8_t* slow = xJcc(e, CC_AE, NULL);
	xAluI(e, X_ADD, 4, R(R14), FIRST + NEXT - (idle ? LATE_ACCESS - LATE_IDLE : 0));
	xMovRR(e, 4, RCX, RDX);
	xShiftI(e, X_SHR, 4, R(RCX), 12);
	xAluRR(e, X_XOR, 4, R(RDX), RCX);
	xAluI(e, X_AND, 4, R(RDX), LOOKUP_SIZE - 1);
	xShiftI(e, X_SHL, 4, R(RDX), 4);
	xLoad(e, 8, RCX, M(R15, OFF(host.lookup)));
	xAluRM(e, X_CMP, 4, RAX, MI(RCX, RDX, 1, offsetof(struct LookupEntry, key)));
	uint8_t* miss = xJcc(e, CC_NE, NULL);
	xJmpM(e, MI(RCX, RDX, 1, offsetof(struct LookupEntry, entry)));
	patchHere(e, miss);
	jit->lookupMiss = e->p;
	xStore(e, 4, M(R15, OFF(host.exitPc)), RAX);
	xStoreI(e, 4, M(R15, OFF(host.exitReason)), EXIT_LOOKUP);
	xJmp(e, jit->exitRoutine);
	patchHere(e, slow);
	xStore(e, 4, M(R15, OFF(host.exitPc)), RAX);
	xCall(e, jit->spillRoutine);
	xMovRR(e, 8, RDI, R15);
	xLoad(e, 4, RSI, M(R15, OFF(host.exitPc)));
	xMovI(e, RDX, idle);
	callAbs(e, jitHelperReload);
	xCall(e, jit->reloadRoutine);
	xJmpR(e, RAX);
}

// Copies the host's carry flag into a register.
static void setcEcx(struct Emitter* e) {
	xSetcc(e, CC_B, R(RCX));
	xMovzx(e, RCX, 1, R(RCX));
}

// Register-specified shifts take edx = value and ecx = the shift register, and return edx = result
// and ecx = carry.
static void carryFromFlags(struct Emitter* e) {
	xMovRR(e, 4, RCX, RBP);
	xShiftI(e, X_SHR, 4, R(RCX), 8);
	xAluI(e, X_AND, 4, R(RCX), 1);
}

// The shared routines for shifts by a register, which follow ARM's rules for amounts of 32 and
// over.
static uint8_t* emitShiftRoutine(struct Emitter* e, int type) {
	uint8_t* start = e->p;
	xAluI(e, X_AND, 4, R(RCX), 0xFF);
	uint8_t* zero = xJcc(e, CC_E, NULL);
	uint8_t* big = NULL;
	if (type == SHIFT_ROR) {
		xAluI(e, X_AND, 4, R(RCX), 0x1F);
		uint8_t* rotate = xJcc(e, CC_NE, NULL);
		xMovRR(e, 4, RCX, RDX);
		xShiftI(e, X_SHR, 4, R(RCX), 31);
		xRet(e);
		patchHere(e, rotate);
		xShiftCl(e, X_ROR, 4, R(RDX));
		setcEcx(e);
		xRet(e);
	} else {
		xAluI(e, X_CMP, 4, R(RCX), 32);
		big = xJcc(e, CC_AE, NULL);
		xShiftCl(e, type == SHIFT_LSL ? X_SHL : type == SHIFT_LSR ? X_SHR : X_SAR, 4, R(RDX));
		setcEcx(e);
		xRet(e);
		patchHere(e, big);
		switch (type) {
		case SHIFT_LSL: {
			uint8_t* over = xJcc(e, CC_NE, NULL);
			xMovRR(e, 4, RCX, RDX);
			xAluI(e, X_AND, 4, R(RCX), 1);
			xMovI(e, RDX, 0);
			xRet(e);
			patchHere(e, over);
			xMovI(e, RCX, 0);
			xMovI(e, RDX, 0);
			xRet(e);
			break;
		}
		case SHIFT_LSR: {
			uint8_t* over = xJcc(e, CC_NE, NULL);
			xMovRR(e, 4, RCX, RDX);
			xShiftI(e, X_SHR, 4, R(RCX), 31);
			xMovI(e, RDX, 0);
			xRet(e);
			patchHere(e, over);
			xMovI(e, RCX, 0);
			xMovI(e, RDX, 0);
			xRet(e);
			break;
		}
		case SHIFT_ASR:
			xMovRR(e, 4, RCX, RDX);
			xShiftI(e, X_SHR, 4, R(RCX), 31);
			xShiftI(e, X_SAR, 4, R(RDX), 31);
			xRet(e);
			break;
		}
	}
	patchHere(e, zero);
	carryFromFlags(e);
	xRet(e);
	return start;
}

// One access to RAM. A word's address turned round by two bits is its index, and for one between words past the end of
// RAM; that, anything outside RAM and stores to words compiled code depends on are the exact CPU's.
static uint8_t* emitAccess(struct Emitter* e, enum MemKind kind, uint8_t** covered) {
	bool const word = kind == MEM_LOAD32 || kind == MEM_STORE32;
	*covered = NULL;
	xMovRR(e, 4, RAX, RCX);
	if (word) {
		xShiftI(e, X_ROR, 4, R(RAX), 2);
	}
	xAluI(e, X_CMP, 4, R(RAX), word ? TDO_RAM_SIZE >> 2 : TDO_RAM_SIZE);
	uint8_t* const outside = xJcc(e, CC_AE, NULL);
	if (kind >= MEM_STORE32) {
		if (!word) {
			xShiftI(e, X_SHR, 4, R(RAX), 2);
		}
		xAluI(e, X_CMP, 1, MI(R15, RAX, 1, OFF(ramCode)), 0);
		*covered = xJcc(e, CC_NE, NULL);
	}
	if (!word) {
		if (kind >= MEM_STORE32) {
			xMovRR(e, 4, RAX, RCX);
		}
		xAluI(e, X_XOR, 4, R(RAX), 3);
	}
	struct Opnd const there = MI(R15, RAX, word ? 4 : 1, OFF(ram));
	switch (kind) {
	case MEM_LOAD32: xLoad(e, 4, RAX, there); break;
	case MEM_LOAD8: xMovzx(e, RAX, 1, there); break;
	case MEM_STORE32: xStore(e, 4, there, RDX); break;
	default: xStore(e, 1, there, RDX); break;
	}
	return outside;
}

static bool backendInit(struct Jit* jit) {
	struct Emitter e = { .start = jit->codeNext, .p = jit->codeNext, .end = jit->codeEnd };
	jit->spillRoutine = e.p;
	emitSpill(&e);
	jit->reloadRoutine = e.p;
	emitReload(&e);
	jit->enter = (int (*)(struct Tdo*, void*)) (void*) e.p;
	emitEnter(jit, &e);
	jit->exitExact = e.p;
	xStoreI(&e, 4, M(R15, OFF(host.exitReason)), EXIT_EXACT);
	jit->exitRoutine = e.p;
	emitExit(jit, &e);
	jit->exitLinkRoutine = e.p;
	emitExitLink(jit, &e);
	jit->slowRoutine = e.p;
	emitSlow(jit, &e);
	for (int idle = 0; idle < 2; ++idle) {
		jit->dispatch[idle] = e.p;
		emitDispatch(jit, &e, idle);
	}
	for (int type = 0; type < 4; ++type) {
		jit->shiftRoutines[type] = emitShiftRoutine(&e, type);
	}
	for (int kind = 0; kind < 4; ++kind) {
		jit->memRoutines[kind] = e.p;
		uint8_t* covered;
		uint8_t* const outside = emitAccess(&e, kind, &covered);
		xRet(&e);
		patchHere(&e, outside);
		if (covered) {
			patchHere(&e, covered);
		}
		xJmp(&e, jit->slowRoutine);
	}
	static const char* const kinds[4] = { "mem.load32", "mem.load8", "mem.store32", "mem.store8" };
	jitNameCode(jit->spillRoutine, jit->dispatch[0], "enter and leave");
	jitNameCode(jit->dispatch[0], jit->shiftRoutines[0], "dispatch");
	jitNameCode(jit->shiftRoutines[0], jit->memRoutines[0], "shift");
	for (int kind = 0; kind < 4; ++kind) {
		jitNameCode(jit->memRoutines[kind], kind < 3 ? jit->memRoutines[kind + 1] : e.p, kinds[kind]);
	}
	jit->codeNext = e.p;
	return true;
}

// Block compiler.

// A constant, or a register or its slot in the state
struct Operand2 {
	bool isImm;
	uint32_t imm;
	struct Opnd reg;
	int carry;
};

struct Compiler {
	struct Jit* jit;
	struct Tdo* t;
	struct Block* block;
	struct Emitter e;
	struct Inst* insts;
	int count;
	bool careful;
	// Loads a waiting loop makes through registers it doesn't change, which must be from RAM for it to be skipped
	bool idle;
	struct { uint8_t base; int32_t offset; } idleLoads[4];
	int idleLoadCount;

	// Where the guest flags are: in the host's (C inverted after a subtraction), in ebp, or both
	bool hostFlags, hostInverted;
	uint8_t liveAfter[MAX_BLOCK_INSTS];
	bool checkpoint[MAX_BLOCK_INSTS + 1];
	int cur;
	int pending;                  // time counted but not yet added to r14d
	struct Stub { uint8_t* site; uint32_t pc; int pending, index; } stubs[MAX_BLOCK_INSTS + 2];
	int stubCount;
	struct Link links[3 * MAX_BLOCK_INSTS + 16];
	uint8_t* linkSites[3 * MAX_BLOCK_INSTS + 16];
	int linkCount;
	// Accesses whose way to the exact CPU is with the cold code
	struct SlowAccess { uint8_t* sites[8]; int siteCount; uint32_t pc; int index; uint8_t* resume; } slow[MAX_BLOCK_INSTS];
	int slowCount;
};

#include "../jit-compile.h"
#include "../jit-layout.h"

// (Keeps the host's flags)
static void flushPending(struct Compiler* c) {
	if (c->pending) {
		xLea(&c->e, 4, R14, M(R14, c->pending));
	}
	c->pending = 0;
}

// A jump to eax, the instruction's own cost pending and the flags in ebp
static void emitIndirect(struct Compiler* c, bool idle) {
	flushPending(c);
	xJmp(&c->e, c->jit->dispatch[idle]);
}

// Moves the host's flags after an operation to where the guest's are kept.
static void captureFlags(struct Compiler* c) {
	struct Emitter* e = &c->e;
	if (c->hostInverted) {
		xCmc(e);
		c->hostInverted = false;
	}
	xSetcc(e, CC_O, R(RAX));
	xLahf(e);
	xMovzx(e, RBP, 2, R(RAX));
}

// Called before emitting anything that changes the host flags.
static void clobberFlags(struct Compiler* c) {
	if (c->hostFlags) {
		captureFlags(c);
		c->hostFlags = false;
	}
}

// Jumps when the ARM condition holds (or fails, if negate). Leaves the canonical flags valid.
static uint8_t* emitCondJump(struct Compiler* c, int cond, bool negate) {
	struct Emitter* e = &c->e;
	if (negate) {
		cond ^= 1;
	}
	static const int simpleMask[8] = { 0x4000, 0x100, 0x8000, 1 };
	if (c->hostFlags) {
		captureFlags(c);
	} else if (cond < 8) {
		xTestI(e, 4, R(RBP), simpleMask[cond >> 1]);
		return xJcc(e, (cond & 1) ? CC_E : CC_NE, NULL);
	} else {
		xMovRR(e, 4, RAX, RBP);
		xAluI(e, X_ADD, 1, R(RAX), 0x7F);
		xSahf(e);
		c->hostFlags = true;
		c->hostInverted = false;
	}
	// The host flags hold N=SF, Z=ZF, V=OF, and C=CF unless inverted.
	int cc;
	switch (cond) {
	case 0x0: cc = CC_E; break;
	case 0x1: cc = CC_NE; break;
	case 0x2: cc = c->hostInverted ? CC_AE : CC_B; break;
	case 0x3: cc = c->hostInverted ? CC_B : CC_AE; break;
	case 0x4: cc = CC_S; break;
	case 0x5: cc = CC_NS; break;
	case 0x6: cc = CC_O; break;
	case 0x7: cc = CC_NO; break;
	case 0x8:
	case 0x9:
		if (!c->hostInverted) {
			xCmc(e);
			c->hostInverted = true;
		}
		cc = cond == 0x8 ? CC_A : CC_BE;
		break;
	case 0xA: cc = CC_GE; break;
	case 0xB: cc = CC_L; break;
	case 0xC: cc = CC_G; break;
	default: cc = CC_LE; break;
	}
	return xJcc(e, cc, NULL);
}

// Loads a guest register's value into a host register. r15 is a constant when compiling.
static void loadGuest(struct Compiler* c, int dst, int r, const struct Inst* in) {
	if (r == 15) {
		xMovIKeepFlags(&c->e, dst, pcRead(c, in));
	} else if (hostReg[r] >= 0) {
		xMovRR(&c->e, 4, dst, hostReg[r]);
	} else {
		xLoad(&c->e, 4, dst, guest(r));
	}
}

// Stores a host register's value into a guest register. r15 lives in the CPU state, not in a host
// register.
static void storeGuest(struct Compiler* c, int r, int src) {
	if (hostReg[r] >= 0) {
		xMovRR(&c->e, 4, hostReg[r], src);
	} else {
		xStore(&c->e, 4, guest(r), src);
	}
}

// Stores a constant into a guest register.
static void storeGuestImm(struct Compiler* c, int r, uint32_t value) {
	if (hostReg[r] >= 0) {
		xMovIKeepFlags(&c->e, hostReg[r], value);
	} else {
		xStoreI(&c->e, 4, guest(r), value);
	}
}

// Rotates right, as ARM's rotated constants do.
static uint32_t ror32(uint32_t value, int rotate) {
	rotate &= 31;
	return rotate ? (value >> rotate) | (value << (32 - rotate)) : value;
}

// Computes the shifter operand, in edx unless it's a constant or an unshifted register; a computed
// carry lands in ecx as 0 or 1.
static struct Operand2 emitShifter(struct Compiler* c, const struct Inst* in, bool wantCarry) {
	struct Emitter* e = &c->e;
	const struct Operand* op = &in->op2;
	struct Operand2 out = { .carry = CARRY_SAME };
	if (op->isImm && in->patchable) {
		// The game rewrites this constant: rotate it from the instruction word at run time, passing
		// C through when it isn't rotated.
		clobberFlags(c);
		int32_t word = OFF(ram) + (int32_t) in->address;
		xLoad(e, 4, RDX, M(R15, word));
		xMovRR(e, 4, RCX, RDX);
		xShiftI(e, X_SHR, 4, R(RCX), 7);
		xAluI(e, X_AND, 4, R(RCX), 0x1E);
		xAluI(e, X_AND, 4, R(RDX), 0xFF);
		xShiftCl(e, X_ROR, 4, R(RDX));
		if (wantCarry) {
			xTest(e, 4, R(RCX), RCX);
			uint8_t* same = xJcc(e, CC_E, NULL);
			xMovRR(e, 4, RCX, RDX);
			xShiftI(e, X_SHR, 4, R(RCX), 31);
			uint8_t* done = xJmp(e, NULL);
			patchHere(e, same);
			xMovRR(e, 4, RCX, RBP);
			xShiftI(e, X_SHR, 4, R(RCX), 8);
			xAluI(e, X_AND, 4, R(RCX), 1);
			patchHere(e, done);
		}
		out.reg = R(RDX);
		out.carry = CARRY_REG;
		return out;
	}
	if (op->isImm) {
		out.isImm = true;
		out.imm = op->imm;
		if (op->immRotated) {
			out.carry = (op->imm >> 31) ? CARRY_1 : CARRY_0;
		}
		return out;
	}
	if (op->byReg) {
		clobberFlags(c);
		if (op->rm == 15) {
			xMovI(e, RDX, pcRead(c, in) + 4);
		} else {
			loadGuest(c, RDX, op->rm, in);
		}
		loadGuest(c, RCX, op->rs, in);
		xCall(e, c->jit->shiftRoutines[op->type]);
		out.reg = R(RDX);
		out.carry = CARRY_REG;
		return out;
	}
	if (in->patchable) {
		// The game rewrites this amount: shift LSL by the one in the instruction word, which passes
		// C through when it is 0.
		clobberFlags(c);
		int32_t word = OFF(ram) + (int32_t) in->address;
		xLoad(e, 4, RCX, M(R15, word));
		xShiftI(e, X_SHR, 4, R(RCX), 7);
		xAluI(e, X_AND, 4, R(RCX), 31);
		if (op->rm == 15) {
			xMovI(e, RDX, pcRead(c, in));
		} else {
			loadGuest(c, RDX, op->rm, in);
		}
		if (wantCarry) {
			// SHL leaves the last bit shifted out in CF, and leaves the flags alone for an amount
			// of 0.
			xTest(e, 4, R(RCX), RCX);
			uint8_t* zero = xJcc(e, CC_E, NULL);
			xShiftCl(e, X_SHL, 4, R(RDX));
			xSetcc(e, CC_B, R(RCX));
			xMovzx(e, RCX, 1, R(RCX));
			uint8_t* done = xJmp(e, NULL);
			patchHere(e, zero);
			xMovRR(e, 4, RCX, RBP);
			xShiftI(e, X_SHR, 4, R(RCX), 8);
			xAluI(e, X_AND, 4, R(RCX), 1);
			patchHere(e, done);
		} else {
			xShiftCl(e, X_SHL, 4, R(RDX));
		}
		out.reg = R(RDX);
		out.carry = CARRY_REG;
		return out;
	}
	int amount = op->amount;
	int type = op->type;
	if (op->rm == 15) {
		// A constant: fold the shift in when compiling.
		uint32_t v = pcRead(c, in);
		uint32_t result;
		int carry;
		switch (type) {
		case SHIFT_LSL:
			result = amount ? v << amount : v;
			carry = amount ? ((v >> (32 - amount)) & 1 ? CARRY_1 : CARRY_0) : CARRY_SAME;
			break;
		case SHIFT_LSR:
			result = amount ? v >> amount : 0;
			carry = ((amount ? v >> (amount - 1) : v >> 31) & 1) ? CARRY_1 : CARRY_0;
			break;
		case SHIFT_ASR:
			result = amount ? (uint32_t) ((int32_t) v >> amount) : (uint32_t) ((int32_t) v >> 31);
			carry = ((amount ? v >> (amount - 1) : v >> 31) & 1) ? CARRY_1 : CARRY_0;
			break;
		default:
			if (amount) {
				result = ror32(v, amount);
				carry = ((v >> (amount - 1)) & 1) ? CARRY_1 : CARRY_0;
			} else {
				// RRX needs the carry, so do it at run time.
				clobberFlags(c);
				xMovI(e, RDX, v);
				xBtI(e, 4, R(RBP), 8);
				xShiftI(e, X_RCR, 4, R(RDX), 1);
				if (wantCarry) {
					setcEcx(e);
				}
				out.reg = R(RDX);
				out.carry = CARRY_REG;
				return out;
			}
		}
		out.isImm = true;
		out.imm = result;
		out.carry = carry;
		return out;
	}
	if (type == SHIFT_LSL && !amount) {
		out.reg = guest(op->rm);
		return out;
	}
	clobberFlags(c);
	loadGuest(c, RDX, op->rm, in);
	out.reg = R(RDX);
	out.carry = CARRY_REG;
	switch (type) {
	case SHIFT_LSL:
		xShiftI(e, X_SHL, 4, R(RDX), amount);
		if (wantCarry) {
			setcEcx(e);
		}
		break;
	case SHIFT_LSR:
		if (amount) {
			xShiftI(e, X_SHR, 4, R(RDX), amount);
			if (wantCarry) {
				setcEcx(e);
			}
		} else {
			if (wantCarry) {
				xMovRR(e, 4, RCX, RDX);
				xShiftI(e, X_SHR, 4, R(RCX), 31);
			}
			xMovI(e, RDX, 0);
		}
		break;
	case SHIFT_ASR:
		xShiftI(e, X_SAR, 4, R(RDX), amount ? amount : 31);
		if (wantCarry) {
			if (amount) {
				setcEcx(e);
			} else {
				xMovRR(e, 4, RCX, RDX);
				xAluI(e, X_AND, 4, R(RCX), 1);
			}
		}
		break;
	case SHIFT_ROR:
		if (amount) {
			xShiftI(e, X_ROR, 4, R(RDX), amount);
		} else {
			xBtI(e, 4, R(RBP), 8);
			xShiftI(e, X_RCR, 4, R(RDX), 1);
		}
		if (wantCarry) {
			setcEcx(e);
		}
		break;
	}
	return out;
}

// alu dst, operand
static void aluWith(struct Compiler* c, int alu, int dst, const struct Operand2* op) {
	if (op->isImm) {
		xAluI(&c->e, alu, 4, R(dst), op->imm);
	} else if (op->reg.mem) {
		xAluRM(&c->e, alu, 4, dst, op->reg);
	} else {
		xAluRR(&c->e, alu, 4, R(dst), op->reg.reg);
	}
}

// Loads an operand (a constant, a host register or a slot in the CPU state) into a host register.
static void movOperand(struct Compiler* c, int dst, const struct Operand2* op) {
	if (op->isImm) {
		xMovIKeepFlags(&c->e, dst, op->imm);
	} else if (op->reg.mem) {
		xLoad(&c->e, 4, dst, op->reg);
	} else {
		xMovRR(&c->e, 4, dst, op->reg.reg);
	}
}

// Sets N and Z from a result, C from the shifter (or kept), and keeps V.
static void logicalFlags(struct Compiler* c, int result, int carry, uint8_t live) {
	struct Emitter* e = &c->e;
	xTest(e, 4, R(result), result);
	if (!(live & (F_C | F_V))) {
		c->hostFlags = true;
		c->hostInverted = false;
		return;
	}
	xLahf(e);
	xAluI(e, X_AND, 4, R(RAX), 0xC000);
	switch (carry) {
	case CARRY_SAME:
		xAluI(e, X_AND, 4, R(RBP), 0x0101);
		break;
	case CARRY_0:
		xAluI(e, X_AND, 4, R(RBP), 0x0001);
		break;
	case CARRY_1:
		xAluI(e, X_AND, 4, R(RBP), 0x0001);
		xAluI(e, X_OR, 4, R(RBP), 0x0100);
		break;
	case CARRY_REG:
		xAluI(e, X_AND, 4, R(RBP), 0x0001);
		xShiftI(e, X_SHL, 4, R(RCX), 8);
		xAluRR(e, X_OR, 4, R(RBP), RCX);
		break;
	}
	xAluRR(e, X_OR, 4, R(RBP), RAX);
	c->hostFlags = false;
}

// Compiles a data-processing instruction. Flags are computed only if something later reads them,
// and the host's own flags are used where they come out the same.
static void emitAlu(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	int op = in->op;
	uint8_t live = c->liveAfter[c->cur];
	bool setFlags = in->setFlags;
	bool logical = isLogical(op);
	// A write to r15 that sets flags is left to the exact CPU.
	bool writesPc = aluWritesPc(in);
	bool wantCarry = setFlags && logical && (live & F_C);
	struct Operand2 op2 = emitShifter(c, in, wantCarry);

	if (!writesPc && !setFlags && (op == ALU_MOV || op == ALU_MVN)) {
		// Doesn't need to touch the host flags.
		if (hostReg[in->rd] >= 0) {
			movOperand(c, hostReg[in->rd], &op2);
			if (op == ALU_MVN) {
				xNot(e, 4, R(hostReg[in->rd]));
			}
		} else {
			movOperand(c, RAX, &op2);
			if (op == ALU_MVN) {
				xNot(e, 4, R(RAX));
			}
			xStore(e, 4, guest(in->rd), RAX);
		}
		c->pending += !in->op2.isImm && in->op2.byReg ? IDLE : 0;
		return;
	}

	clobberFlags(c);
	int rn = in->rn;
	bool needsRn = op != ALU_MOV && op != ALU_MVN;
	int dst = (!writesPc && !isTest(op) && hostReg[in->rd] >= 0) ? hostReg[in->rd] : RAX;
	// Works in place only when the destination isn't also the operand register.
	bool inPlace = needsRn && rn != 15 && dst != RAX && hostReg[rn] == dst && op != ALU_RSB && op != ALU_RSC;
	if (!inPlace) {
		dst = RAX;
	}

	switch (op) {
	case ALU_MOV:
	case ALU_MVN:
		movOperand(c, RAX, &op2);
		if (op == ALU_MVN) {
			xNot(e, 4, R(RAX));
		}
		break;
	case ALU_RSB:
	case ALU_RSC:
		movOperand(c, RAX, &op2);
		if (rn == 15) {
			xMovIKeepFlags(e, RCX, pcRead(c, in) + (in->op2.byReg ? 4 : 0));
		}
		if (op == ALU_RSC) {
			xBtI(e, 4, R(RBP), 8);
			xCmc(e);
		}
		if (rn == 15) {
			xAluRR(e, op == ALU_RSB ? X_SUB : X_SBB, 4, R(RAX), RCX);
		} else if (hostReg[rn] >= 0) {
			xAluRR(e, op == ALU_RSB ? X_SUB : X_SBB, 4, R(RAX), hostReg[rn]);
		} else {
			xAluRM(e, op == ALU_RSB ? X_SUB : X_SBB, 4, RAX, guest(rn));
		}
		break;
	default: {
		static const int hostAlu[16] = {
			[ALU_AND] = X_AND, [ALU_EOR] = X_XOR, [ALU_SUB] = X_SUB, [ALU_ADD] = X_ADD,
			[ALU_ADC] = X_ADC, [ALU_SBC] = X_SBB, [ALU_TST] = X_AND, [ALU_TEQ] = X_XOR,
			[ALU_CMP] = X_SUB, [ALU_CMN] = X_ADD, [ALU_ORR] = X_OR, [ALU_BIC] = X_AND,
		};
		if (op == ALU_BIC) {
			if (op2.isImm) {
				op2.imm = ~op2.imm;
			} else {
				movOperand(c, RDX, &op2);
				xNot(e, 4, R(RDX));
				op2.reg = R(RDX);
			}
		}
		if (!inPlace) {
			if (rn == 15) {
				xMovIKeepFlags(e, RAX, pcRead(c, in) + (in->op2.byReg ? 4 : 0));
			} else {
				loadGuest(c, RAX, rn, in);
			}
		}
		if (op == ALU_ADC) {
			xBtI(e, 4, R(RBP), 8);
		} else if (op == ALU_SBC) {
			xBtI(e, 4, R(RBP), 8);
			xCmc(e);
		}
		aluWith(c, hostAlu[op], dst, &op2);
		break;
	}
	}

	bool subtract = op == ALU_SUB || op == ALU_SBC || op == ALU_RSB || op == ALU_RSC || op == ALU_CMP;
	if (dst == RAX && !isTest(op) && !writesPc) {
		storeGuest(c, in->rd, RAX);
	}
	if (setFlags) {
		if (logical) {
			int result = dst;
			if (dst == RAX) {
				xMovRR(e, 4, RDX, RAX);
				result = RDX;
			}
			int carry = op2.carry;
			if (carry == CARRY_REG && !wantCarry) {
				carry = CARRY_SAME;
			}
			logicalFlags(c, result, carry, live);
			if (writesPc) {
				xMovRR(e, 4, RAX, RDX);
			}
		} else {
			c->hostFlags = true;
			c->hostInverted = subtract;
		}
	}

	bool const byReg = !in->op2.isImm && in->op2.byReg;
	c->pending += byReg ? IDLE : 0;
	if (writesPc) {
		emitIndirect(c, byReg);
	}
}

// What the instructions after one cost up to the next check, for the exact CPU to know if the block can go on
static int remaining(const struct Compiler* c, int index) {
	return index + 1 < c->count && !c->checkpoint[index + 1] ? ahead(c, index + 1) + LATE_ACCESS : 0;
}

static struct Site* site(struct Compiler* c, uint32_t pc, int index) {
	struct Site* const s = jitRecordSite(c->block, (uint32_t) (c->e.p - c->block->entry), pc);
	s->remaining = remaining(c, index);
	return s;
}

// The exact CPU runs the instruction and says where to go on. The block ends with it.
static void emitExact(struct Compiler* c, const struct Inst* in) {
	clobberFlags(c);
	flushPending(c);
	xCall(&c->e, c->jit->slowRoutine);
	site(c, in->address, c->cur);
}

// Leaves unless the instructions up to the next check end before something is due
static void emitCheck(struct Compiler* c, int index) {
	struct Emitter* e = &c->e;
	clobberFlags(c);
	xAluI(e, X_CMP, 4, R(R14), -(c->pending + ahead(c, index)));
	c->stubs[c->stubCount++] = (struct Stub) { xJcc(e, CC_GE, NULL), c->insts[index].address, c->pending, index };
}

// Takes off again what an instruction that just ran, or didn't, made the next fetch cost, and says so. The flags are
// in ebp, as they were for its condition.
static void emitUndoLate(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	int const by = jitLate(in);
	if (!by) {
		return;
	}
	c->hostFlags = false;
	uint8_t* const skip = in->cond == COND_AL ? NULL : emitCondJump(c, in->cond, true);
	xLea(e, 4, R14, M(R14, -by));
	xStoreI(e, 4, M(R15, OFF(host.late)), (uint32_t) by);
	if (skip) {
		patchHere(e, skip);
	}
	c->hostFlags = false;
}

static void emitLeave(struct Compiler* c, uint32_t pc, enum ExitReason reason) {
	xStoreI(&c->e, 4, M(R15, OFF(host.exitPc)), pc);
	xStoreI(&c->e, 4, M(R15, OFF(host.exitReason)), reason);
	xJmp(&c->e, c->jit->exitRoutine);
}

// Jumps to the block at an address. It is emitted as a jump to a stub that leaves for the run loop, and is patched to
// go straight there once the block exists.
static struct Link* emitLinkTo(struct Compiler* c, uint32_t pc) {
	clobberFlags(c);
	flushPending(c);
	struct Link* link = &c->links[c->linkCount];
	*link = (struct Link) { .targetKey = pc, .from = c->block };
	c->linkSites[c->linkCount++] = xJmp(&c->e, NULL);
	return link;
}

// On to the instruction after the block's last
static void emitFallThrough(struct Compiler* c, const struct Inst* last) {
	uint32_t const next = last->address + 4;
	if (!jitLate(last) && codeKindOf(next) != CODE_NONE) {
		emitLinkTo(c, next);
		return;
	}
	clobberFlags(c);
	flushPending(c);
	emitUndoLate(c, last);
	emitLeave(c, next, EXIT_LOOKUP);
}

static void emitMul(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	clobberFlags(c);
	// m = (3 + the multiplier's highest bit) / 2, at most 16, but 1 for 0 or 1: of 2m ticks
	loadGuest(c, RAX, in->rs, in);
	xAluI(e, X_OR, 4, R(RAX), 1);
	xBsr(e, 4, RAX, R(RAX));
	xAluI(e, X_ADD, 4, R(RAX), 3);
	xAluI(e, X_AND, 4, R(RAX), ~1);
	xMovI(e, RCX, 32);
	xAluRR(e, X_CMP, 4, R(RAX), RCX);
	xCmov(e, CC_A, 4, RAX, R(RCX));
	xAluRR(e, X_ADD, 4, R(R14), RAX);
	loadGuest(c, RDX, in->rm, in);
	loadGuest(c, RAX, in->rs, in);
	xImul(e, 4, RDX, R(RAX));
	if (in->accumulate) {
		loadGuest(c, RAX, in->rn, in);
		xAluRR(e, X_ADD, 4, R(RDX), RAX);
	}
	storeGuest(c, in->rd, RDX);
	uint8_t const live = in->setFlags ? c->liveAfter[c->cur] : 0;
	if (live) {
		logicalFlags(c, RDX, CARRY_SAME, live);
	}
}

// How far an access moves its base, into edx or as a constant. Keeps eax.
static struct Operand2 emitOffset(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	if (!in->op2.isImm) {
		return emitShifter(c, in, false);
	}
	if (in->patchable) {
		// The game rewrites this offset and its direction, so read them from the instruction word
		xLoad(e, 4, RDX, M(R15, OFF(ram) + (int32_t) in->address));
		xMovRR(e, 4, RCX, RDX);
		xAluI(e, X_AND, 4, R(RDX), 0xFFF);
		xBtI(e, 4, R(RCX), 23);
		uint8_t* const up = xJcc(e, CC_B, NULL);
		xNeg(e, 4, R(RDX));
		patchHere(e, up);
		return (struct Operand2) { .reg = R(RDX) };
	}
	return (struct Operand2) { .isImm = true, .imm = in->op2.imm };
}

// Puts the base and that together in ecx
static void emitMoved(struct Compiler* c, const struct Inst* in) {
	bool const subtract = !in->up && !(in->op2.isImm && in->patchable);
	struct Operand2 const off = emitOffset(c, in);
	loadGuest(c, RCX, in->rn, in);
	if (!off.isImm || off.imm) {
		aluWith(c, subtract ? X_SUB : X_ADD, RCX, &off);
	}
}

// A load or store: the address goes in ecx and a stored value in edx. Nothing the guest sees changes before the access
// is done, so that the exact CPU can run the whole instruction instead.
static void emitMem(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	clobberFlags(c);
	flushPending(c);
	if (in->pre) {
		emitMoved(c, in);
	} else {
		loadGuest(c, RCX, in->rn, in);
	}
	if (!in->load) {
		if (in->rd == 15) {
			xMovI(e, RDX, in->address + 12);
		} else {
			loadGuest(c, RDX, in->rd, in);
		}
	}
	struct Site* at = NULL;
	struct SlowAccess* slow = NULL;
	if (stackAccess(in)) {
		slow = &c->slow[c->slowCount++];
		uint8_t* covered;
		slow->sites[0] = emitAccess(e, memKind(in), &covered);
		slow->sites[1] = covered;
		slow->siteCount = covered ? 2 : 1;
		slow->pc = in->address;
		slow->index = c->cur;
	} else {
		xCall(e, c->jit->memRoutines[memKind(in)]);
		at = site(c, in->address, c->cur);
	}
	if (in->writeback) {
		if (!in->pre) {
			emitMoved(c, in);
		}
		storeGuest(c, in->rn, RCX);
	}
	c->pending += FIRST + (in->load ? IDLE : 0);
	if (in->load && in->rd == 15) {
		emitIndirect(c, true);
		return;
	}
	if (in->load) {
		storeGuest(c, in->rd, RAX);
	}
	flushPending(c);
	if (slow) {
		slow->resume = e->p;
	} else {
		at->resume = (uint32_t) (e->p - c->block->entry);
	}
}

// LDM and STM within RAM; the rest is the exact CPU's
static void emitBlockTransfer(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	clobberFlags(c);
	flushPending(c);
	int const count = __builtin_popcount(in->list);
	struct SlowAccess* const slow = &c->slow[c->slowCount++];
	slow->siteCount = 0;
	slow->pc = in->address;
	slow->index = c->cur;
	slow->resume = NULL;
	loadGuest(c, RCX, in->rn, in);
	xLea(e, 4, RCX, M(RCX, transferStart(in)));
	xMovRR(e, 4, RAX, RCX);
	xAluI(e, X_AND, 4, R(RAX), ~3);
	xAluI(e, X_CMP, 4, R(RAX), TDO_RAM_SIZE - 4 * count);
	slow->sites[slow->siteCount++] = xJcc(e, CC_A, NULL);
	if (!in->load) {
		xMovRR(e, 4, RDX, RAX);
		xShiftI(e, X_SHR, 4, R(RDX), 2);
		for (int part = 0; part < count;) {
			int const left = count - part, bytes = left >= 8 ? 8 : left >= 4 ? 4 : left >= 2 ? 2 : 1;
			xAluI(e, X_CMP, bytes, MI(R15, RDX, 1, OFF(ramCode) + part), 0);
			slow->sites[slow->siteCount++] = xJcc(e, CC_NE, NULL);
			part += bytes;
		}
	}
	int k = 0;
	for (int r = 0; r < 16; ++r) {
		if (!(in->list & 1 << r)) {
			continue;
		}
		struct Opnd const there = MI(R15, RAX, 1, OFF(ram) + 4 * k++);
		if (!in->load) {
			if (r == 15) {
				xStoreI(e, 4, there, in->address + 12);
			} else if (hostReg[r] >= 0) {
				xStore(e, 4, there, hostReg[r]);
			} else {
				xLoad(e, 4, RDX, guest(r));
				xStore(e, 4, there, RDX);
			}
		} else if (r == 15) {
			xLoad(e, 4, RAX, there);
		} else if (hostReg[r] >= 0) {
			xLoad(e, 4, hostReg[r], there);
		} else {
			xLoad(e, 4, RDX, there);
			storeGuest(c, r, RDX);
		}
	}
	if (in->writeback && !(in->load && (in->list & 1 << in->rn))) {
		xLea(e, 4, RDX, M(RCX, transferWriteback(in)));
		storeGuest(c, in->rn, RDX);
	}
	c->pending += FIRST + NEXT * (count - 1) + (in->load ? IDLE : 0);
	if (loadsPc(in)) {
		emitIndirect(c, true);
		return;
	}
	flushPending(c);
	slow->resume = e->p;
}

static void emitMrs(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	clobberFlags(c);
	if (in->spsr) {
		xLoad(e, 4, RAX, M(R15, OFF(cpu.spsr)));
	} else {
		xCall(e, c->jit->spillRoutine);
		xLoad(e, 4, RAX, M(R15, OFF(cpu.cpsr)));
	}
	storeGuest(c, in->rd, RAX);
}

static void emitBranch(struct Compiler* c, const struct Inst* in) {
	clobberFlags(c);
	if (in->link) {
		storeGuestImm(c, 14, in->address + 4);
	}
	if (c->idle) {
		xStoreI(&c->e, 4, M(R15, OFF(host.idleMark)), c->block->pc);
	}
	c->pending += FIRST + NEXT;
	emitLinkTo(c, in->target);
}

static void emitBody(struct Compiler* c, const struct Inst* in) {
	if (jitStepOnly(in)) {
		emitExact(c, in);
		return;
	}
	switch (in->kind) {
	case I_ALU:
		emitAlu(c, in);
		break;
	case I_MUL:
		emitMul(c, in);
		break;
	case I_MEM:
		emitMem(c, in);
		break;
	case I_BLOCK:
		emitBlockTransfer(c, in);
		break;
	case I_MRS:
		emitMrs(c, in);
		break;
	case I_B:
		emitBranch(c, in);
		break;
	default:
		abort();
	}
	c->pending += jitLate(in);
}

// Whether nothing comes back from it to the instruction after
static bool leaves(const struct Inst* in) { return in->cond != 0xF && (cpuEndsBlock(in) || jitStepOnly(in)); }

// An instruction with its condition. Its fetch comes first, whether it runs or not. Returns whether the block may go on
// after it.
static bool emitOne(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	c->pending += FETCH;
	if (in->cond == 0xF) {
		return true;
	}
	if (in->cond == COND_AL) {
		emitBody(c, in);
		return !leaves(in);
	}
	flushPending(c);
	uint8_t* const skip = emitCondJump(c, in->cond, true);
	// Both ways go on from the flags in ebp
	c->hostFlags = false;
	emitBody(c, in);
	if (!leaves(in)) {
		clobberFlags(c);
		flushPending(c);
	}
	c->pending = 0;
	patchHere(e, skip);
	c->hostFlags = false;
	return true;
}

// A word the game keeps rewriting, the last of its block: runs the code for the form it holds now, or leaves to compile
// a new form
static void emitPoly(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	const struct Poly* poly = in->poly;
	clobberFlags(c);
	flushPending(c);
	xLoad(e, 4, RAX, M(R15, OFF(ram) + (int32_t) in->address));
	uint8_t* to[MAX_FORMS];
	for (int i = 0; i < poly->count; ++i) {
		if (poly->masks[i] == ~0u) {
			xAluI(e, X_CMP, 4, R(RAX), (int32_t) poly->forms[i].opcode);
		} else {
			xMovRR(e, 4, RCX, RAX);
			xAluI(e, X_AND, 4, R(RCX), (int32_t) poly->masks[i]);
			xAluI(e, X_CMP, 4, R(RCX), (int32_t) (poly->forms[i].opcode & poly->masks[i]));
		}
		to[i] = xJcc(e, CC_E, NULL);
	}
	emitLinkTo(c, in->address)->formMiss = true;
	for (int i = 0; i < poly->count; ++i) {
		const struct Inst* form = &poly->forms[i];
		patchHere(e, to[i]);
		c->pending = 0;
		c->hostFlags = false;
		if (emitOne(c, form)) {
			if (leaves(form)) {
				emitLinkTo(c, form->address + 4);
			} else {
				emitFallThrough(c, form);
			}
		}
	}
}

// At a waiting loop's start: when the last time round came back the same way with nothing else run, the times round that
// end before the next thing due are skipped at once
static void emitIdleSkip(struct Compiler* c) {
	struct Emitter* e = &c->e;
	uint8_t* again[16];
	int count = 0;
	xAluI(e, X_CMP, 4, M(R15, OFF(host.idleMark)), (int32_t) c->block->pc);
	again[count++] = xJcc(e, CC_NE, NULL);
	xLoad(e, 4, RAX, M(R15, OFF(host.runs)));
	xAluRM(e, X_CMP, 4, RAX, M(R15, OFF(host.idleRuns)));
	again[count++] = xJcc(e, CC_NE, NULL);
	// ecx = one time round, eax = what is left before the deadline, less one
	xMovRR(e, 4, RCX, R14);
	xAluRM(e, X_SUB, 4, RCX, M(R15, OFF(host.idleTicks)));
	again[count++] = xJcc(e, CC_LE, NULL);
	for (int i = 0; i < c->idleLoadCount; ++i) {
		loadGuest(c, RAX, c->idleLoads[i].base, NULL);
		xAluI(e, X_ADD, 4, R(RAX), c->idleLoads[i].offset);
		xAluI(e, X_CMP, 4, R(RAX), TDO_RAM_SIZE);
		again[count++] = xJcc(e, CC_AE, NULL);
	}
	xMovRR(e, 4, RAX, R14);
	xNot(e, 4, R(RAX));
	xTest(e, 4, R(RAX), RAX);
	again[count++] = xJcc(e, CC_S, NULL);
	xMovI(e, RDX, 0);
	xDiv(e, 4, R(RCX));
	xImul(e, 4, RAX, R(RCX));
	xAluRR(e, X_ADD, 4, R(R14), RAX);
	for (int i = 0; i < count; ++i) {
		patchHere(e, again[i]);
	}
	xStoreI(e, 4, M(R15, OFF(host.idleMark)), 1);
	xStore(e, 4, M(R15, OFF(host.idleTicks)), R14);
	xLoad(e, 4, RAX, M(R15, OFF(host.runs)));
	xStore(e, 4, M(R15, OFF(host.idleRuns)), RAX);
}

// An idle loop's head: once in each run of the CPU it leaves for the run loop to look at it
static void emitIdleHead(struct Compiler* c) {
	struct Emitter* e = &c->e;
	xLoad(e, 4, RAX, M(R15, OFF(host.runs)));
	xAluRM(e, X_CMP, 4, RAX, M(R15, OFF(host.headRuns)));
	uint8_t* const same = xJcc(e, CC_E, NULL);
	emitLeave(c, c->block->pc, EXIT_LOOKUP);
	patchHere(e, same);
}

// Compiles a block into the current stretch: the analysis, then each instruction, then the cold code. Returns false,
// having written nothing outside the free space there, if its code didn't fit.
static bool compileInStretch(struct Jit* jit, struct Block* block, struct Inst* insts, int count) {
	static struct Compiler c;
	memset(&c, 0, sizeof(c));
	c.jit = jit;
	c.t = jit->t;
	c.block = block;
	c.insts = insts;
	c.count = count;
	c.careful = block->careful;
	c.e = c.careful ? (struct Emitter) { jit->coldNext, jit->coldNext, jit->coldEnd } : (struct Emitter) { jit->codeNext, jit->codeNext, jit->hotEnd };
	struct Emitter* const e = &c.e;
	analyze(&c);
	c.idle = idleLoop(&c);
	block->ahead = ahead(&c, 0);
	block->entry = e->p;
	if (block->idleHead) {
		emitIdleHead(&c);
	}
	if (c.idle) {
		emitIdleSkip(&c);
	}
	bool goesOn = true;
	for (int i = 0; i < count; ++i) {
		const struct Inst* in = &insts[i];
		c.cur = i;
		if (c.careful) {
			// Comes in here between instructions, with the flags in ebp and nothing pending
			clobberFlags(&c);
			flushPending(&c);
			block->entries[i] = e->p;
			xTest(e, 4, R(R14), R14);
			c.stubs[c.stubCount++] = (struct Stub) { xJcc(e, CC_NS, NULL), in->address, 0, i };
		} else if (c.checkpoint[i]) {
			emitCheck(&c, i);
		}
		if (in->poly) {
			emitPoly(&c, in);
			goesOn = false;
		} else {
			goesOn = emitOne(&c, in);
		}
	}
	const struct Inst* const last = &insts[count - 1];
	if (goesOn) {
		if (leaves(last)) {
			emitLinkTo(&c, last->address + 4);
		} else {
			emitFallThrough(&c, last);
		}
	}

	uint8_t* const bodyEnd = e->p;
	if (e->p > e->end) {
		// Nothing is patched, since the sites past the end were never written
		abandon(&c);
		return false;
	}
	if (!c.careful) {
		e->p = jit->coldNext;
		e->end = jit->coldEnd;
	}
	uint8_t* const cold = e->p;
	block->cold = c.careful ? block->entry : cold;
	for (int i = 0; i < c.slowCount; ++i) {
		struct SlowAccess* const slow = &c.slow[i];
		for (int k = 0; k < slow->siteCount; ++k) {
			patchHere(e, slow->sites[k]);
		}
		xCall(e, jit->slowRoutine);
		struct Site* const at = site(&c, slow->pc, slow->index);
		at->resume = slow->resume ? (uint32_t) (slow->resume - block->entry) : NO_RESUME;
	}
	for (int i = 0; i < c.stubCount; ++i) {
		struct Stub* const stub = &c.stubs[i];
		patchHere(e, stub->site);
		c.pending = stub->pending;
		flushPending(&c);
		c.hostFlags = false;
		if (c.careful) {
			if (stub->index) {
				emitUndoLate(&c, &insts[stub->index - 1]);
			}
			xMovI64(e, RAX, (uintptr_t) block);
			xStore(e, 8, M(R15, OFF(host.exitBlock)), RAX);
			emitLeave(&c, stub->pc, EXIT_CHECK);
			continue;
		}
		// Goes on in the careful copy from the same instruction, once there is one
		struct Link* const link = emitLinkTo(&c, stub->pc);
		link->careful = true;
		link->index = stub->index;
	}
	block->outCount = c.linkCount;
	block->out = malloc((size_t) (c.linkCount ? c.linkCount : 1) * sizeof(*block->out));
	memcpy(block->out, c.links, (size_t) c.linkCount * sizeof(*block->out));
	for (int i = 0; i < block->outCount; ++i) {
		struct Link* const link = &block->out[i];
		link->site = c.linkSites[i];
		link->stub = e->p;
		if (link->careful && link->index) {
			c.hostFlags = false;
			emitUndoLate(&c, &insts[link->index - 1]);
		}
		xMovI64(e, RAX, (uintptr_t) link);
		xJmp(e, jit->exitLinkRoutine);
	}
	if (e->p > e->end) {
		abandon(&c);
		return false;
	}
	for (int i = 0; i < block->outCount; ++i) {
		patchRel32(block->out[i].site, block->out[i].stub);
	}
	if (!c.careful) {
		jit->codeNext = bodyEnd;
	}
	jitNameBlock(block, c.careful ? e->p : bodyEnd, cold, e->p);
	jit->coldNext = e->p;
	return true;
}

const struct JitBackend jitNativeBackend = {
	.init = backendInit,
	.compile = backendCompile,
	.patchJump = backendPatchJump,
	.reset = backendReset,
	.coldSide = backendColdSide,
};
