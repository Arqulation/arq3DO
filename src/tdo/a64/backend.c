/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The recompiler's 64-bit ARM backend, laid out like arqGBA's.

#include "../jit-internal.h"
#include "a64/emit.h"
#include "codemem.h"

// Register use in generated code:
//   x19  the machine       w20  the time, counted from t->deadline
//   w21  guest NZCV in bits 31-28, as in the CPSR
//   w22-w29  guest r0-r7   w9-w15  guest r8-r14
//   w0-w8, w16, w17  scratch; memory routines take the address in w0 and a store value in w1 and return a load in w2,
//   keeping w0, w8 and the guest registers
// The guest flags may instead be live in the host NZCV, which uses the same layout and senses.

#define OFF(field) ((uint32_t) offsetof(struct Tdo, field))
#define REG(n) (OFF(cpu.r) + 4 * (n))

enum { R_TDO = 19, R_CYC = 20, R_FLAGS = 21, LR = 30 };
#define SCALED 0x1000             // an index in words, for aLdst

static const int8_t hostReg[16] = { 22, 23, 24, 25, 26, 27, 28, 29, 9, 10, 11, 12, 13, 14, 15, -1 };

// Tells the host about code that was written or changed; otherwise it may run what was there
// before.
static void flushCode(void* start, void* end) {
	codeMemFlush((char*) start, (char*) end);
}

// Points the branch at site somewhere else. This is how blocks are linked and unlinked.
static void backendPatchJump(uint8_t* site, const void* target) {
	patchBranch(site, target);
	flushCode(site, site + 4);
}

// Calls a C function anywhere in the address space.
static void callAbs(struct Emitter* e, const void* fn) {
	aMovImm64(e, 16, (uint64_t) (uintptr_t) fn);
	aBlr(e, 16);
}

// Loads a field of struct Tdo, whatever its offset; a far one goes through x17.
static void loadField(struct Emitter* e, int rt, uint32_t offset, int size) {
	if (size == 4 && offset < 16384 && !(offset & 3)) {
		aLdr(e, rt, R_TDO, offset);
	} else if (size == 2 && offset < 8192 && !(offset & 1)) {
		aLdrh(e, rt, R_TDO, offset);
	} else if (size == 1 && offset < 4096) {
		aLdrb(e, rt, R_TDO, offset);
	} else if (size == 8 && offset < 32768 && !(offset & 7)) {
		aLdrX(e, rt, R_TDO, offset);
	} else {
		aMovImm(e, 17, offset);
		aLdst(e, size == 8 ? L_LDRX : size == 4 ? L_LDR : size == 2 ? L_LDRH : L_LDRB, rt, R_TDO, 17, L_LSL);
	}
}

// Stores to a field of struct Tdo, with whichever addressing the offset allows.
static void storeField(struct Emitter* e, int rt, uint32_t offset, int size) {
	if (size == 4 && offset < 16384 && !(offset & 3)) {
		aStr(e, rt, R_TDO, offset);
	} else if (size == 2 && offset < 8192 && !(offset & 1)) {
		aStrh(e, rt, R_TDO, offset);
	} else if (size == 1 && offset < 4096) {
		aStrb(e, rt, R_TDO, offset);
	} else if (size == 8 && offset < 32768 && !(offset & 7)) {
		aStrX(e, rt, R_TDO, offset);
	} else {
		aMovImm(e, 17, offset);
		aLdst(e, size == 8 ? L_STRX : size == 4 ? L_STR : size == 2 ? L_STRH : L_STRB, rt, R_TDO, 17, L_LSL);
	}
}

// Stores a constant to a field, using w16 as scratch.
static void storeFieldImm(struct Emitter* e, uint32_t offset, uint32_t value, int size) {
	if (!value) {
		storeField(e, ZR, offset, size);
		return;
	}
	aMovImm(e, 16, value);
	storeField(e, 16, offset, size);
}

// Shared routines.

// Puts the state in memory. Preserves x0-x8.
static void emitSpill(struct Emitter* e) {
	for (int r = 0; r < 14; r += 2) {
		aStpW(e, hostReg[r], hostReg[r + 1], R_TDO, REG(r));
	}
	aStr(e, hostReg[14], R_TDO, REG(14));
	loadField(e, 16, OFF(deadline), 8);
	emit32(e, 0x8B20C000 | R_CYC << 16 | 16 << 5 | 16);    // add x16, x16, w20, sxtw
	storeField(e, 16, OFF(cpu.time), 8);
	aLdr(e, 16, R_TDO, OFF(cpu.cpsr));
	aLsrImm(e, 17, R_FLAGS, 28);
	aBfi(e, 16, 17, 28, 4);
	aStr(e, 16, R_TDO, OFF(cpu.cpsr));
	aRet(e);
}

// And back. Preserves x0-x8.
static void emitReload(struct Emitter* e) {
	for (int r = 0; r < 14; r += 2) {
		aLdpW(e, hostReg[r], hostReg[r + 1], R_TDO, REG(r));
	}
	aLdr(e, hostReg[14], R_TDO, REG(14));
	loadField(e, 16, OFF(deadline), 8);
	loadField(e, R_CYC, OFF(cpu.time), 8);
	aDp(e, A_SUB, R_CYC, R_CYC, 16, S_LSL, 0);
	aLdr(e, R_FLAGS, R_TDO, OFF(cpu.cpsr));
	aLogicImm(e, A_AND_IMM, R_FLAGS, R_FLAGS, 0xF0000000);
	aRet(e);
}

// What C calls to run compiled code: saves the host's registers, loads the guest's, and jumps to the block
static void emitEnter(struct Jit* jit, struct Emitter* e) {
	aPush(e, 19, 20, 96);
	aStp(e, 21, 22, 16);
	aStp(e, 23, 24, 32);
	aStp(e, 25, 26, 48);
	aStp(e, 27, 28, 64);
	aStp(e, 29, LR, 80);
	aMovX(e, R_TDO, 0);
	aMovX(e, 0, 1);
	aBl(e, jit->reloadRoutine);
	aBr(e, 0);
}

// The way back out; returns the reason. (Compiled code leaves the stack as it is.)
static void emitExit(struct Jit* jit, struct Emitter* e) {
	aBl(e, jit->spillRoutine);
	loadField(e, 0, OFF(host.exitReason), 4);
	aLdp(e, 21, 22, 16);
	aLdp(e, 23, 24, 32);
	aLdp(e, 25, 26, 48);
	aLdp(e, 27, 28, 64);
	aLdp(e, 29, LR, 80);
	aPop(e, 19, 20, 96);
	aRet(e);
}

// The shared tail of the exits of unlinked branches; x0 holds the link
static void emitExitLink(struct Jit* jit, struct Emitter* e) {
	aLdr(e, 1, 0, offsetof(struct Link, targetKey));
	storeField(e, 1, OFF(host.exitPc), 4);
	storeField(e, 0, OFF(host.exitLink), 8);
	storeFieldImm(e, OFF(host.exitReason), EXIT_LINK, 4);
	aB(e, jit->exitRoutine);
}

// An instruction the exact CPU has to run, called for with a site: jitHelperSlow says where to go on
static void emitSlow(struct Jit* jit, struct Emitter* e) {
	aMovX(e, 1, LR);
	aBl(e, jit->spillRoutine);
	aMovX(e, 0, R_TDO);
	callAbs(e, jitHelperSlow);
	aBl(e, jit->reloadRoutine);
	aBr(e, 0);
}

// A jump to w0. An address between words turned round is past the end of RAM as well.
static void emitDispatch(struct Jit* jit, struct Emitter* e, bool idle) {
	aRorImm(e, 2, 0, 2);
	aDpImm(e, A_SUBS_IMM, ZR, 2, (TDO_RAM_SIZE - 0x4000) >> 2);
	uint8_t* slow = aBcond(e, C_HS, NULL);
	aDpImm(e, A_ADD_IMM, R_CYC, R_CYC, FIRST + NEXT - (idle ? LATE_ACCESS - LATE_IDLE : 0));
	aDp(e, A_EOR, 3, 2, 2, S_LSR, 12);
	aAndBits(e, 3, 3, 0, LOOKUP_BITS);
	loadField(e, 1, OFF(host.lookup), 8);
	aDp(e, A_ADD | W64, 1, 1, 3, S_LSL, 4);
	aLdr(e, 4, 1, offsetof(struct LookupEntry, key));
	aDp(e, A_SUBS, ZR, 4, 0, S_LSL, 0);
	uint8_t* miss = aBcond(e, C_NE, NULL);
	aLdrX(e, 3, 1, offsetof(struct LookupEntry, entry));
	aBr(e, 3);
	patchHere(e, miss);
	jit->lookupMiss = e->p;
	storeField(e, 0, OFF(host.exitPc), 4);
	storeFieldImm(e, OFF(host.exitReason), EXIT_LOOKUP, 4);
	aB(e, jit->exitRoutine);
	patchHere(e, slow);
	aMov(e, 1, 0);
	aBl(e, jit->spillRoutine);
	aMovX(e, 0, R_TDO);
	aMovImm(e, 2, idle);
	callAbs(e, jitHelperReload);
	aBl(e, jit->reloadRoutine);
	aBr(e, 0);
}

// Register-specified shifts take w1 = value and w2 = the shift register, and return w1 = result and
// w2 = carry. A zero amount keeps C, so the flags must be in w21.
static uint8_t* emitShiftRoutine(struct Emitter* e, int type) {
	uint8_t* start = e->p;
	aAndBits(e, 2, 2, 0, 8);
	uint8_t* zero = aCbz(e, 2, NULL);
	if (type == SHIFT_ROR) {
		aAndBits(e, 3, 2, 0, 5);
		uint8_t* rotate = aCbnz(e, 3, NULL);
		aLsrImm(e, 2, 1, 31);
		aRet(e);
		patchHere(e, rotate);
		aDp(e, A_RORV, 1, 1, 3, S_LSL, 0);
		aLsrImm(e, 2, 1, 31);
		aRet(e);
	} else {
		aDpImm(e, A_SUBS_IMM, ZR, 2, 32);
		uint8_t* big = aBcond(e, C_HS, NULL);
		if (type == SHIFT_LSL) {
			// carry = bit (32 - n)
			aDp(e, A_SUB, 3, ZR, 2, S_LSL, 0);
			aDp(e, A_LSRV, 3, 1, 3, S_LSL, 0);
			aDp(e, A_LSLV, 1, 1, 2, S_LSL, 0);
		} else {
			// carry = bit (n - 1)
			aDpImm(e, A_SUB_IMM, 3, 2, 1);
			aDp(e, A_LSRV, 3, 1, 3, S_LSL, 0);
			aDp(e, type == SHIFT_LSR ? A_LSRV : A_ASRV, 1, 1, 2, S_LSL, 0);
		}
		aAndBits(e, 2, 3, 0, 1);
		aRet(e);
		patchHere(e, big);
		switch (type) {
		case SHIFT_LSL: {
			uint8_t* over = aBcond(e, C_NE, NULL);
			aAndBits(e, 2, 1, 0, 1);
			aMov(e, 1, ZR);
			aRet(e);
			patchHere(e, over);
			aMov(e, 2, ZR);
			aMov(e, 1, ZR);
			aRet(e);
			break;
		}
		case SHIFT_LSR: {
			uint8_t* over = aBcond(e, C_NE, NULL);
			aLsrImm(e, 2, 1, 31);
			aMov(e, 1, ZR);
			aRet(e);
			patchHere(e, over);
			aMov(e, 2, ZR);
			aMov(e, 1, ZR);
			aRet(e);
			break;
		}
		case SHIFT_ASR:
			aLsrImm(e, 2, 1, 31);
			aAsrImm(e, 1, 1, 31);
			aRet(e);
			break;
		}
	}
	patchHere(e, zero);
	aUbfx(e, 2, R_FLAGS, 29, 1);
	aRet(e);
	return start;
}

// One access to RAM. A word's address turned round by two bits is its index, and for one between words past the end of
// RAM; that, anything outside RAM and stores to words compiled code depends on are the exact CPU's.
static uint8_t* emitAccess(struct Emitter* e, enum MemKind kind, uint8_t** covered) {
	bool const word = kind == MEM_LOAD32 || kind == MEM_STORE32;
	*covered = NULL;
	if (word) {
		aRorImm(e, 3, 0, 2);
		aDpImm(e, A_SUBS_IMM, ZR, 3, TDO_RAM_SIZE >> 2);
	} else {
		aDpImm(e, A_SUBS_IMM, ZR, 0, TDO_RAM_SIZE);
	}
	uint8_t* const outside = aBcond(e, C_HS, NULL);
	if (kind >= MEM_STORE32) {
		if (!word) {
			aLsrImm(e, 3, 0, 2);
		}
		aAddImmX(e, 4, R_TDO, OFF(ramCode));
		aLdst(e, L_LDRB, 5, 4, 3, L_UXTW);
		*covered = aCbnz(e, 5, NULL);
	}
	if (!word) {
		aLogicImm(e, A_EOR_IMM, 3, 0, 3);
	}
	aAddImmX(e, 4, R_TDO, OFF(ram));
	aLdst(e, kind == MEM_LOAD32 ? L_LDR | SCALED : kind == MEM_LOAD8 ? L_LDRB : kind == MEM_STORE32 ? L_STR | SCALED : L_STRB,
		kind >= MEM_STORE32 ? 1 : 2, 4, 3, L_UXTW);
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
	storeFieldImm(&e, OFF(host.exitReason), EXIT_EXACT, 4);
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
		aRet(&e);
		patchHere(&e, outside);
		if (covered) {
			patchHere(&e, covered);
		}
		aB(&e, jit->slowRoutine);
	}
	static const char* const kinds[4] = { "mem.load32", "mem.load8", "mem.store32", "mem.store8" };
	jitNameCode(jit->spillRoutine, jit->dispatch[0], "enter and leave");
	jitNameCode(jit->dispatch[0], jit->shiftRoutines[0], "dispatch");
	jitNameCode(jit->shiftRoutines[0], jit->memRoutines[0], "shift");
	for (int kind = 0; kind < 4; ++kind) {
		jitNameCode(jit->memRoutines[kind], kind < 3 ? jit->memRoutines[kind + 1] : e.p, kinds[kind]);
	}
	flushCode(jit->codeNext, e.p);
	jit->codeNext = e.p;
	return true;
}

// Block compiler.

// A constant, or a host register with a shift its consumer applies
struct Operand2 {
	bool isImm;
	uint32_t imm;
	int reg, shift, amount, carry;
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

	// Where the guest flags are: host NZCV, w21, or both
	bool inHost, inReg;
	uint8_t liveAfter[MAX_BLOCK_INSTS];
	bool checkpoint[MAX_BLOCK_INSTS + 1];
	int cur;
	int pending;                  // time counted but not yet added to w20
	struct Stub { uint8_t* site; uint32_t pc; int pending, index; } stubs[MAX_BLOCK_INSTS + 2];
	int stubCount;
	struct Link links[3 * MAX_BLOCK_INSTS + 16];
	uint8_t* linkSites[3 * MAX_BLOCK_INSTS + 16];
	int linkCount;
	// Accesses whose way to the exact CPU is with the cold code
	struct SlowAccess { uint8_t* sites[5]; int siteCount; uint32_t pc; int index; uint8_t* resume; } slow[MAX_BLOCK_INSTS];
	int slowCount;
};

#include "../jit-compile.h"
#include "../jit-layout.h"

static void flushPending(struct Compiler* c) {
	if (c->pending) {
		aAddImm(&c->e, R_CYC, R_CYC, c->pending, 17);
	}
	c->pending = 0;
}

static void clobberFlags(struct Compiler* c);
static void needRegFlags(struct Compiler* c);

// A jump to w0, the instruction's own cost pending
static void emitIndirect(struct Compiler* c, bool idle) {
	needRegFlags(c);
	flushPending(c);
	aB(&c->e, c->jit->dispatch[idle]);
}

// Makes w21 hold the guest flags.
static void needRegFlags(struct Compiler* c) {
	if (!c->inReg) {
		aMrsNzcv(&c->e, R_FLAGS);
		c->inReg = true;
	}
}

// Makes the host NZCV hold the guest flags.
static void needHostFlags(struct Compiler* c) {
	if (!c->inHost) {
		aMsrNzcv(&c->e, R_FLAGS);
		c->inHost = true;
	}
}

// Called before emitting anything that changes the host flags.
static void clobberFlags(struct Compiler* c) {
	needRegFlags(c);
	c->inHost = false;
}

// Called after a host instruction that set all four guest flags.
static void flagsSet(struct Compiler* c) {
	c->inHost = true;
	c->inReg = false;
}

// Called between instructions where anything can come in: puts the flags in w21 and leaves nothing
// pending.
static void canonical(struct Compiler* c) {
	c->inReg = true;
	c->inHost = false;
}

// Jumps when the ARM condition holds (or fails, if negate). Both paths have the flags in w21.
static uint8_t* emitCondJump(struct Compiler* c, int cond, bool negate) {
	struct Emitter* e = &c->e;
	if (negate) {
		cond ^= 1;
	}
	if (c->inHost) {
		needRegFlags(c);
	} else if (cond < 8) {
		static const int bit[4] = { 30, 29, 31, 28 };
		return (cond & 1) ? aTbz(e, R_FLAGS, bit[cond >> 1], NULL) : aTbnz(e, R_FLAGS, bit[cond >> 1], NULL);
	} else {
		needHostFlags(c);
	}
	// ARM and AArch64 condition codes are the same.
	return aBcond(e, cond, NULL);
}

// Returns the host register holding guest r, or puts r15's value in scratch and returns that.
static int guestReg(struct Compiler* c, int r, const struct Inst* in, int scratch) {
	if (r == 15) {
		aMovImm(&c->e, scratch, pcRead(c, in));
		return scratch;
	}
	return hostReg[r];
}

// Loads a guest register's value into a host register. r15 is a constant when compiling.
static void loadGuest(struct Compiler* c, int dst, int r, const struct Inst* in) {
	if (r == 15) {
		aMovImm(&c->e, dst, pcRead(c, in));
	} else {
		aMov(&c->e, dst, hostReg[r]);
	}
}

// Stores a host register's value into a guest register. r15 lives in the CPU state, not in a host
// register.
static void storeGuest(struct Compiler* c, int r, int src) {
	if (r == 15) {
		aStr(&c->e, src, R_TDO, REG(15));
	} else if (hostReg[r] != src) {
		aMov(&c->e, hostReg[r], src);
	}
}

// Stores a constant into a guest register.
static void storeGuestImm(struct Compiler* c, int r, uint32_t value) {
	if (r == 15) {
		storeFieldImm(&c->e, REG(15), value, 4);
	} else {
		aMovImm(&c->e, hostReg[r], value);
	}
}

// Rotates right, as ARM's rotated constants do.
static uint32_t ror32(uint32_t value, int rotate) {
	rotate &= 31;
	return rotate ? (value >> rotate) | (value << (32 - rotate)) : value;
}

// Computes the shifter operand. Shifts by a register and rotations end up in w1; a computed carry
// lands in w2 as 0 or 1.
static struct Operand2 emitShifter(struct Compiler* c, const struct Inst* in, bool wantCarry) {
	struct Emitter* e = &c->e;
	const struct Operand* op = &in->op2;
	struct Operand2 out = { .carry = CARRY_SAME, .shift = S_LSL };
	if (op->isImm && in->patchable) {
		// The game rewrites this constant: rotate it from the instruction word at run time, passing
		// C through when it isn't rotated.
		clobberFlags(c);
		uint32_t word = OFF(ram) + in->address;
		loadField(e, 1, word, 4);
		aUbfx(e, 3, 1, 8, 4);
		aDp(e, A_ADD, 3, 3, 3, S_LSL, 0);
		aAndBits(e, 1, 1, 0, 8);
		aDp(e, A_RORV, 1, 1, 3, S_LSL, 0);
		if (wantCarry) {
			aUbfx(e, 2, R_FLAGS, 29, 1);
			aLsrImm(e, 4, 1, 31);
			aDpImm(e, A_SUBS_IMM, ZR, 3, 0);
			aCsel(e, 2, 2, 4, C_EQ);
		}
		out.reg = 1;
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
			aMovImm(e, 1, pcRead(c, in) + 4);
		} else {
			aMov(e, 1, hostReg[op->rm]);
		}
		loadGuest(c, 2, op->rs, in);
		aBl(e, c->jit->shiftRoutines[op->type]);
		out.reg = 1;
		out.carry = CARRY_REG;
		return out;
	}
	if (in->patchable) {
		// The game rewrites this amount: shift LSL by the one in the instruction word, which passes
		// C through when it is 0.
		clobberFlags(c);
		uint32_t word = OFF(ram) + in->address;
		loadField(e, 3, word, 4);
		aUbfx(e, 3, 3, 7, 5);
		int value = 1;
		if (op->rm == 15) {
			aMovImm(e, 1, pcRead(c, in));
		} else {
			value = hostReg[op->rm];
		}
		if (wantCarry) {
			aMovImm(e, 4, 32);
			aDp(e, A_SUB, 4, 4, 3, S_LSL, 0);
			aDp(e, A_LSRV, 4, value, 4, S_LSL, 0);
			aAndBits(e, 4, 4, 0, 1);
			aUbfx(e, 2, R_FLAGS, 29, 1);
			aDpImm(e, A_SUBS_IMM, ZR, 3, 0);
			aCsel(e, 2, 2, 4, C_EQ);
		}
		aDp(e, A_LSLV, 1, value, 3, S_LSL, 0);
		out.reg = 1;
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
				needRegFlags(c);
				aMovImm(e, 1, v);
				if (wantCarry) {
					aAndBits(e, 2, 1, 0, 1);
				}
				aUbfx(e, 3, R_FLAGS, 29, 1);
				emit32(e, 0x13800000 | (1 << 16) | (1 << 10) | (3 << 5) | 1);
				out.reg = 1;
				out.carry = CARRY_REG;
				return out;
			}
		}
		out.isImm = true;
		out.imm = result;
		out.carry = carry;
		return out;
	}
	int rm = hostReg[op->rm];
	out.reg = rm;
	if (type == SHIFT_LSL && !amount) {
		return out;
	}
	out.carry = CARRY_REG;
	switch (type) {
	case SHIFT_LSL:
		if (wantCarry) {
			aUbfx(e, 2, rm, 32 - amount, 1);
		}
		out.shift = S_LSL;
		out.amount = amount;
		break;
	case SHIFT_LSR:
		if (wantCarry) {
			aUbfx(e, 2, rm, amount ? amount - 1 : 31, 1);
		}
		if (amount) {
			out.shift = S_LSR;
			out.amount = amount;
		} else {
			out.isImm = true;
			out.imm = 0;
		}
		break;
	case SHIFT_ASR:
		if (wantCarry) {
			aUbfx(e, 2, rm, amount ? amount - 1 : 31, 1);
		}
		// ASR #32 gives the same value as ASR #31.
		out.shift = S_ASR;
		out.amount = amount ? amount : 31;
		break;
	case SHIFT_ROR:
		if (amount) {
			if (wantCarry) {
				aUbfx(e, 2, rm, amount - 1, 1);
			}
			aRorImm(e, 1, rm, amount);
		} else {
			// RRX: extr w1, wC, wm, #1
			needRegFlags(c);
			aUbfx(e, 3, R_FLAGS, 29, 1);
			if (wantCarry) {
				aAndBits(e, 2, rm, 0, 1);
			}
			emit32(e, 0x13800000 | (rm << 16) | (1 << 10) | (3 << 5) | 1);
		}
		out.reg = 1;
		break;
	}
	return out;
}

// Returns the operand as a plain register, using scratch if it needs work.
static int operandReg(struct Compiler* c, const struct Operand2* op, int scratch) {
	if (op->isImm) {
		aMovImm(&c->e, scratch, op->imm);
		return scratch;
	}
	if (op->amount) {
		aDp(&c->e, A_ORR, scratch, ZR, op->reg, op->shift, op->amount);
		return scratch;
	}
	return op->reg;
}

// Sets N and Z from a result the host flags were just set from, C from the shifter (or kept), and
// keeps V. The old flags must be in w21 when C or V is live.
static void logicalFlags(struct Compiler* c, int carry, uint8_t live) {
	struct Emitter* e = &c->e;
	if (!(live & (F_C | F_V))) {
		flagsSet(c);
		return;
	}
	// N and Z from the host, C and V (or just V) from w21.
	aMrsNzcv(e, 6);
	aBfxil(e, 6, R_FLAGS, 0, carry == CARRY_SAME ? 30 : 29);
	switch (carry) {
	case CARRY_SAME:
	case CARRY_0:
		aMov(e, R_FLAGS, 6);
		break;
	case CARRY_1:
		aLogicImm(e, A_ORR_IMM, R_FLAGS, 6, 0x20000000);
		break;
	case CARRY_REG:
		aDp(e, A_ORR, R_FLAGS, 6, 2, S_LSL, 29);
		break;
	}
	c->inReg = true;
	c->inHost = false;
}

// dst = rn op operand for the add/subtract family; rn may be ZR.
static void emitAddSub(struct Compiler* c, bool sub, bool flags, int dst, int rn, const struct Operand2* op) {
	struct Emitter* e = &c->e;
	if (op->isImm) {
		uint32_t imm = op->imm;
		if (rn != ZR && (imm < 0x1000 || (!(imm & 0xFFF) && imm < 0x1000000))) {
			aDpImm(e, (sub ? A_SUB_IMM : A_ADD_IMM) | (flags ? 0x20000000 : 0), dst, rn, imm);
			return;
		}
		uint32_t neg = -imm;
		if (rn != ZR && !flags && (neg < 0x1000 || (!(neg & 0xFFF) && neg < 0x1000000))) {
			aDpImm(e, sub ? A_ADD_IMM : A_SUB_IMM, dst, rn, neg);
			return;
		}
		aMovImm(e, 4, imm);
		aDp(e, (sub ? A_SUB : A_ADD) | (flags ? 0x20000000 : 0), dst, rn, 4, S_LSL, 0);
		return;
	}
	aDp(e, (sub ? A_SUB : A_ADD) | (flags ? 0x20000000 : 0), dst, rn, op->reg, op->shift, op->amount);
}

// dst = rn op operand for AND, ORR, EOR and BIC (as AND NOT).
static void emitLogic(struct Compiler* c, int alu, bool flags, int dst, int rn, const struct Operand2* op) {
	struct Emitter* e = &c->e;
	static const uint32_t immOps[] = { A_AND_IMM, A_ORR_IMM, A_EOR_IMM, A_ANDS_IMM };
	static const uint32_t regOps[] = { A_AND, A_ORR, A_EOR, A_ANDS };
	// alu: 0 AND, 1 ORR, 2 EOR; flags only with AND.
	int k = flags ? 3 : alu;
	if (op->isImm) {
		if (aLogicImm(e, immOps[k], dst, rn, op->imm)) {
			return;
		}
		aMovImm(e, 4, op->imm);
		aDp(e, regOps[k], dst, rn, 4, S_LSL, 0);
		return;
	}
	aDp(e, regOps[k], dst, rn, op->reg, op->shift, op->amount);
}

// Compiles a data-processing instruction. Flags are computed only if something later reads them,
// and the host's own flags are used where they come out the same.
static void emitAlu(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	int op = in->op;
	uint8_t live = c->liveAfter[c->cur];
	bool logical = isLogical(op);
	// A write to r15 that sets flags restores the CPSR; jitSystem handles it.
	bool writesPc = aluWritesPc(in);
	// Flags nothing reads before they are written again are left alone.
	bool flags = in->setFlags && (aluWrites(in) & live);
	bool wantCarry = flags && logical && (live & F_C);
	if (flags && logical && (live & (F_C | F_V))) {
		// The flags this instruction keeps.
		needRegFlags(c);
	}
	struct Operand2 op2 = emitShifter(c, in, wantCarry);
	int carry = op2.carry;
	if (carry == CARRY_REG && !wantCarry) {
		carry = CARRY_SAME;
	}

	int dst = writesPc ? 0 : isTest(op) ? ZR : hostReg[in->rd];
	int rn = 0;
	if (op != ALU_MOV && op != ALU_MVN) {
		if (in->rn == 15) {
			aMovImm(e, 3, pcRead(c, in) + (in->op2.byReg ? 4 : 0));
			rn = 3;
		} else {
			rn = hostReg[in->rn];
		}
	}
	// Logical results set N and Z with a test, unless the operation sets them itself.
	bool tested = false;
	switch (op) {
	case ALU_MOV:
	case ALU_MVN:
		if (op2.isImm) {
			aMovImm(e, dst, op == ALU_MVN ? ~op2.imm : op2.imm);
		} else {
			aDp(e, op == ALU_MVN ? A_ORN : A_ORR, dst, ZR, op2.reg, op2.shift, op2.amount);
		}
		break;
	case ALU_AND:
	case ALU_TST:
		if (op == ALU_TST && !flags) {
			break;
		}
		emitLogic(c, 0, flags, dst, rn, &op2);
		tested = flags;
		break;
	case ALU_BIC:
		if (op2.isImm) {
			struct Operand2 inverted = op2;
			inverted.imm = ~op2.imm;
			emitLogic(c, 0, flags, dst, rn, &inverted);
		} else {
			aDp(e, flags ? A_BICS : A_BIC, dst, rn, op2.reg, op2.shift, op2.amount);
		}
		tested = flags;
		break;
	case ALU_ORR:
		emitLogic(c, 1, false, dst, rn, &op2);
		break;
	case ALU_EOR:
		emitLogic(c, 2, false, dst, rn, &op2);
		break;
	case ALU_TEQ:
		if (!flags) {
			break;
		}
		dst = 0;
		emitLogic(c, 2, false, dst, rn, &op2);
		break;
	case ALU_ADD:
	case ALU_CMN:
		if (op == ALU_CMN && !flags) {
			break;
		}
		emitAddSub(c, false, flags, dst, rn, &op2);
		break;
	case ALU_SUB:
	case ALU_CMP:
		if (op == ALU_CMP && !flags) {
			break;
		}
		emitAddSub(c, true, flags, dst, rn, &op2);
		break;
	case ALU_RSB: {
		int value = operandReg(c, &op2, 4);
		aDp(e, flags ? A_SUBS : A_SUB, dst, value, rn, S_LSL, 0);
		break;
	}
	case ALU_ADC:
	case ALU_SBC:
	case ALU_RSC: {
		int value = operandReg(c, &op2, 4);
		needHostFlags(c);
		uint32_t opcode = op == ALU_ADC ? (flags ? A_ADCS : A_ADC) : (flags ? A_SBCS : A_SBC);
		if (op == ALU_RSC) {
			aDp(e, opcode, dst, value, rn, S_LSL, 0);
		} else {
			aDp(e, opcode, dst, rn, value, S_LSL, 0);
		}
		break;
	}
	}

	if (flags && logical && (op == ALU_MOV || op == ALU_MVN) && op2.isImm && (live & (F_C | F_V))) {
		// The result is a constant, and so are N and Z.
		uint32_t value = op == ALU_MVN ? ~op2.imm : op2.imm;
		uint32_t bits = (value & 0x80000000) | (value ? 0 : 0x40000000) | (carry == CARRY_1 ? 0x20000000 : 0);
		aLogicImm(e, A_AND_IMM, R_FLAGS, R_FLAGS, carry == CARRY_SAME ? 0x30000000 : 0x10000000);
		if (bits && !aLogicImm(e, A_ORR_IMM, R_FLAGS, R_FLAGS, bits)) {
			aMovImm(e, 6, bits);
			aDp(e, A_ORR, R_FLAGS, R_FLAGS, 6, S_LSL, 0);
		}
		if (carry == CARRY_REG) {
			aDp(e, A_ORR, R_FLAGS, R_FLAGS, 2, S_LSL, 29);
		}
		c->inReg = true;
		c->inHost = false;
	} else if (flags) {
		if (logical) {
			if (!tested) {
				aDp(e, A_ANDS, ZR, dst, dst, S_LSL, 0);
			}
			logicalFlags(c, carry, live);
		} else {
			flagsSet(c);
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
	aBl(&c->e, c->jit->slowRoutine);
	site(c, in->address, c->cur);
}

// Leaves unless the instructions up to the next check end before something is due
static void emitCheck(struct Compiler* c, int index) {
	struct Emitter* e = &c->e;
	clobberFlags(c);
	int const total = c->pending + ahead(c, index);
	if (total < 0x1000) {
		aDpImm(e, A_ADDS_IMM, ZR, R_CYC, (unsigned) total);
	} else {
		aAddImm(e, 0, R_CYC, total, 17);
		aDpImm(e, A_SUBS_IMM, ZR, 0, 0);
	}
	c->stubs[c->stubCount++] = (struct Stub) { aBcond(e, C_GE, NULL), c->insts[index].address, c->pending, index };
}

// Takes off again what an instruction that just ran, or didn't, made the next fetch cost, and says so. The flags are
// in w21, as they were for its condition.
static void emitUndoLate(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	int const by = jitLate(in);
	if (!by) {
		return;
	}
	c->inReg = true;
	c->inHost = false;
	uint8_t* const skip = in->cond == COND_AL ? NULL : emitCondJump(c, in->cond, true);
	aDpImm(e, A_SUB_IMM, R_CYC, R_CYC, (unsigned) by);
	storeFieldImm(e, OFF(host.late), (uint32_t) by, 4);
	if (skip) {
		patchHere(e, skip);
	}
	canonical(c);
}

static void emitLeave(struct Compiler* c, uint32_t pc, enum ExitReason reason) {
	storeFieldImm(&c->e, OFF(host.exitPc), pc, 4);
	storeFieldImm(&c->e, OFF(host.exitReason), reason, 4);
	aB(&c->e, c->jit->exitRoutine);
}

// Jumps to the block at an address. It is emitted as a jump to a stub that leaves for the run loop, and is patched to
// go straight there once the block exists.
static struct Link* emitLinkTo(struct Compiler* c, uint32_t pc) {
	needRegFlags(c);
	flushPending(c);
	struct Link* link = &c->links[c->linkCount];
	*link = (struct Link) { .targetKey = pc, .from = c->block };
	c->linkSites[c->linkCount++] = aB(&c->e, NULL);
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
	// m = (34 - clz(rs | 1)) / 2, at most 16, but 1 for a multiplier of 0 or 1: of 2m ticks, and at least 2
	int const rs = guestReg(c, in->rs, in, 1), rm = guestReg(c, in->rm, in, 0);
	int const dst = hostReg[in->rd];
	aLogicImm(e, A_ORR_IMM, 2, rs, 1);
	aClz(e, 2, 2);
	aMovImm(e, 3, 34);
	aDp(e, A_SUB, 2, 3, 2, S_LSL, 0);
	aLogicImm(e, A_AND_IMM, 2, 2, ~1u);
	aMovImm(e, 3, 32);
	aDp(e, A_SUBS, ZR, 2, 3, S_LSL, 0);
	aCsel(e, 2, 3, 2, C_HI);
	aDp(e, A_ADD, R_CYC, R_CYC, 2, S_LSL, 0);
	aMadd(e, dst, rm, rs, in->accumulate ? hostReg[in->rn] : ZR);
	uint8_t const live = in->setFlags ? c->liveAfter[c->cur] : 0;
	if (live) {
		aDp(e, A_ANDS, ZR, dst, dst, S_LSL, 0);
		logicalFlags(c, CARRY_SAME, live);
	}
}

// A load or store: the address goes in w0, a base to write back in w8, and a stored value in w1. Nothing the guest
// sees changes before the access is done, so that the exact CPU can run the whole instruction instead.
static void emitMem(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	clobberFlags(c);
	flushPending(c);
	struct Operand2 off = { .isImm = true, .imm = in->op2.imm, .shift = S_LSL };
	bool subtract = !in->up;
	if (!in->op2.isImm) {
		off = emitShifter(c, in, false);
	} else if (in->patchable) {
		// The game rewrites this offset and its direction, so read them from the instruction word
		loadField(e, 2, OFF(ram) + in->address, 4);
		aUbfx(e, 3, 2, 23, 1);
		aDpImm(e, A_SUB_IMM, 3, 3, 1);
		aAndBits(e, 2, 2, 0, 12);
		aDp(e, A_EOR, 2, 2, 3, S_LSL, 0);
		aDp(e, A_SUB, 2, 2, 3, S_LSL, 0);
		off = (struct Operand2) { .reg = 2, .shift = S_LSL };
		subtract = false;
	}
	int const base = in->rn == 15 ? 5 : hostReg[in->rn];
	if (in->rn == 15) {
		aMovImm(e, 5, in->address + 8);
	}
	int const moved = in->pre ? 0 : 8;
	if (in->pre || in->writeback) {
		if (off.isImm) {
			aAddImm(e, moved, base, subtract ? -(int32_t) off.imm : (int32_t) off.imm, 17);
		} else {
			aDp(e, subtract ? A_SUB : A_ADD, moved, base, off.reg, off.shift, (unsigned) off.amount);
		}
	}
	if (!in->pre) {
		aMov(e, 0, base);
	}
	if (!in->load) {
		if (in->rd == 15) {
			aMovImm(e, 1, in->address + 12);
		} else {
			aMov(e, 1, hostReg[in->rd]);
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
		aBl(e, c->jit->memRoutines[memKind(in)]);
		at = site(c, in->address, c->cur);
	}
	if (in->writeback) {
		storeGuest(c, in->rn, moved);
	}
	c->pending += FIRST + (in->load ? IDLE : 0);
	if (in->load && in->rd == 15) {
		aMov(e, 0, 2);
		emitIndirect(c, true);
		return;
	}
	if (in->load) {
		storeGuest(c, in->rd, 2);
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
	int const count = __builtin_popcount(in->list), base = hostReg[in->rn];
	struct SlowAccess* const slow = &c->slow[c->slowCount++];
	slow->siteCount = 0;
	slow->pc = in->address;
	slow->index = c->cur;
	slow->resume = NULL;
	int regs[16], k = 0;
	for (int r = 0; r < 16; ++r) {
		if (in->list & 1 << r) {
			regs[k++] = r == 15 ? 1 : hostReg[r];
		}
	}
	aAddImm(e, 0, base, transferStart(in), 17);
	aLogicImm(e, A_AND_IMM, 3, 0, ~3u);
	aMovImm(e, 4, TDO_RAM_SIZE - 4 * (uint32_t) count);
	aDp(e, A_SUBS, ZR, 3, 4, S_LSL, 0);
	slow->sites[slow->siteCount++] = aBcond(e, C_HI, NULL);
	if (!in->load) {
		// Eight words at a time (the map has room past its end for the last read)
		aAddImmX(e, 6, R_TDO, OFF(ramCode));
		aDp(e, A_ADD | W64, 6, 6, 3, S_LSR, 2);
		for (int part = 0; part < count; part += 8) {
			int const bytes = count - part < 8 ? count - part : 8;
			aLdrX(e, 7, 6, (unsigned) part);
			if (bytes < 8) {
				aLslImmX(e, 7, 7, (unsigned) (64 - 8 * bytes));
			}
			slow->sites[slow->siteCount++] = aCbnzX(e, 7, NULL);
		}
	}
	aAddImmX(e, 5, R_TDO, OFF(ram));
	aDp(e, A_ADD | W64, 5, 5, 3, S_LSL, 0);
	if (!in->load && in->list & 0x8000) {
		aMovImm(e, 1, in->address + 12);
	}
	for (k = 0; k + 1 < count; k += 2) {
		(in->load ? aLdpW : aStpW)(e, regs[k], regs[k + 1], 5, 4 * k);
	}
	if (k < count) {
		(in->load ? aLdr : aStr)(e, regs[k], 5, (unsigned) (4 * k));
	}
	if (in->writeback && !(in->load && (in->list & 1 << in->rn))) {
		aAddImm(e, base, 0, transferWriteback(in), 17);
	}
	c->pending += FIRST + NEXT * (count - 1) + (in->load ? IDLE : 0);
	if (loadsPc(in)) {
		aMov(e, 0, 1);
		emitIndirect(c, true);
		return;
	}
	flushPending(c);
	slow->resume = e->p;
}

static void emitMrs(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	if (in->spsr) {
		aLdr(e, 0, R_TDO, OFF(cpu.spsr));
	} else {
		needRegFlags(c);
		aLdr(e, 0, R_TDO, OFF(cpu.cpsr));
		aLsrImm(e, 1, R_FLAGS, 28);
		aBfi(e, 0, 1, 28, 4);
	}
	storeGuest(c, in->rd, 0);
}

static void emitBranch(struct Compiler* c, const struct Inst* in) {
	clobberFlags(c);
	if (in->link) {
		storeGuestImm(c, 14, in->address + 4);
	}
	if (c->idle) {
		aMovImm(&c->e, 16, c->block->pc);
		storeField(&c->e, 16, OFF(host.idleMark), 4);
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
	// Both ways go on from the flags in w21 (and the host's, if they were there)
	bool const skipHost = c->inHost;
	emitBody(c, in);
	if (leaves(in)) {
		c->pending = 0;
		patchHere(e, skip);
		c->inReg = true;
		c->inHost = skipHost;
		return true;
	}
	clobberFlags(c);
	flushPending(c);
	patchHere(e, skip);
	canonical(c);
	return true;
}

// A word the game keeps rewriting, the last of its block: runs the code for the form it holds now, or leaves to compile
// a new form
static void emitPoly(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	const struct Poly* poly = in->poly;
	clobberFlags(c);
	flushPending(c);
	loadField(e, 0, OFF(ram) + in->address, 4);
	uint8_t* to[MAX_FORMS];
	for (int i = 0; i < poly->count; ++i) {
		aMovImm(e, 1, poly->forms[i].opcode);
		aDp(e, A_EOR, 2, 0, 1, S_LSL, 0);
		if (poly->masks[i] != ~0u) {
			aMovImm(e, 3, poly->masks[i]);
			aDp(e, A_AND, 2, 2, 3, S_LSL, 0);
		}
		to[i] = aCbz(e, 2, NULL);
	}
	emitLinkTo(c, in->address)->formMiss = true;
	for (int i = 0; i < poly->count; ++i) {
		const struct Inst* form = &poly->forms[i];
		patchHere(e, to[i]);
		c->pending = 0;
		canonical(c);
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
	loadField(e, 0, OFF(host.idleMark), 4);
	aMovImm(e, 1, c->block->pc);
	aDp(e, A_SUBS, ZR, 0, 1, S_LSL, 0);
	again[count++] = aBcond(e, C_NE, NULL);
	loadField(e, 0, OFF(host.runs), 4);
	loadField(e, 1, OFF(host.idleRuns), 4);
	aDp(e, A_SUBS, ZR, 0, 1, S_LSL, 0);
	again[count++] = aBcond(e, C_NE, NULL);
	// w2 = one time round, w0 = what is left before the deadline, less one
	loadField(e, 1, OFF(host.idleTicks), 4);
	aDp(e, A_SUBS, 2, R_CYC, 1, S_LSL, 0);
	again[count++] = aBcond(e, C_LE, NULL);
	for (int i = 0; i < c->idleLoadCount; ++i) {
		aAddImm(e, 3, hostReg[c->idleLoads[i].base], c->idleLoads[i].offset, 4);
		aDpImm(e, A_SUBS_IMM, ZR, 3, TDO_RAM_SIZE);
		again[count++] = aBcond(e, C_HS, NULL);
	}
	aMvn(e, 0, R_CYC);
	again[count++] = aTbnz(e, 0, 31, NULL);
	aUdiv(e, 3, 0, 2);
	aMadd(e, R_CYC, 3, 2, R_CYC);
	for (int i = 0; i < count; ++i) {
		patchHere(e, again[i]);
	}
	aMovImm(e, 0, 1);
	storeField(e, 0, OFF(host.idleMark), 4);
	storeField(e, R_CYC, OFF(host.idleTicks), 4);
	loadField(e, 0, OFF(host.runs), 4);
	storeField(e, 0, OFF(host.idleRuns), 4);
}

// An idle loop's head: once in each run of the CPU it leaves for the run loop to look at it
static void emitIdleHead(struct Compiler* c) {
	struct Emitter* e = &c->e;
	loadField(e, 0, OFF(host.runs), 4);
	loadField(e, 1, OFF(host.headRuns), 4);
	aDp(e, A_SUBS, ZR, 0, 1, S_LSL, 0);
	uint8_t* const same = aBcond(e, C_EQ, NULL);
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
	c.inReg = true;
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
			// Comes in here between instructions, with the flags in w21 and nothing pending
			clobberFlags(&c);
			flushPending(&c);
			canonical(&c);
			block->entries[i] = e->p;
			aDpImm(e, A_SUBS_IMM, ZR, R_CYC, 0);
			c.stubs[c.stubCount++] = (struct Stub) { aBcond(e, C_GE, NULL), in->address, 0, i };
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
		aBl(e, jit->slowRoutine);
		struct Site* const at = site(&c, slow->pc, slow->index);
		at->resume = slow->resume ? (uint32_t) (slow->resume - block->entry) : NO_RESUME;
	}
	for (int i = 0; i < c.stubCount; ++i) {
		struct Stub* const stub = &c.stubs[i];
		patchHere(e, stub->site);
		c.pending = stub->pending;
		flushPending(&c);
		canonical(&c);
		if (c.careful) {
			if (stub->index) {
				emitUndoLate(&c, &insts[stub->index - 1]);
			}
			// ldr x0, =block
			emit32(e, 0x58000000 | 2 << 5);
			uint8_t* const over = aB(e, NULL);
			uint64_t const pointer = (uintptr_t) block;
			emit32(e, (uint32_t) pointer);
			emit32(e, (uint32_t) (pointer >> 32));
			patchHere(e, over);
			storeField(e, 0, OFF(host.exitBlock), 8);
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
			canonical(&c);
			emitUndoLate(&c, &insts[link->index - 1]);
		}
		// ldr x0, =link
		emit32(e, 0x58000000 | 2 << 5);
		aB(e, jit->exitLinkRoutine);
		uint64_t const pointer = (uintptr_t) link;
		emit32(e, (uint32_t) pointer);
		emit32(e, (uint32_t) (pointer >> 32));
	}
	if (e->p > e->end) {
		abandon(&c);
		return false;
	}
	for (int i = 0; i < block->outCount; ++i) {
		patchBranch(block->out[i].site, block->out[i].stub);
	}
	if (c.careful) {
		flushCode(e->start, e->p);
	} else {
		flushCode(e->start, bodyEnd);
		flushCode(cold, e->p);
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
