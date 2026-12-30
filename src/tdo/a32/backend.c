/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The recompiler's 32-bit ARM backend, laid out like arqGBA's.

#include "../jit-internal.h"
#include "a32/emit.h"

// Register use in generated code:
//   r11  the machine            r10  the time, counted from t->deadline
//   r9   guest NZCV in bits 31-28, when the host's flags don't hold them
//   r4-r8  guest r0-r4
//   r0-r3, lr  scratch; memory routines take the address in r1 and a store value in r2, return a load in r0, and keep
//   r1
//   r12  the offset of a field too far from r11 for an instruction's own offset
// The host's flags and shifter work as the guest's do, so data processing compiles to the same instruction.

#define OFF(field) ((uint32_t) offsetof(struct Tdo, field))
#define REG(n) (OFF(cpu.r) + 4 * (uint32_t) (n))

enum { R_FLAGS = R9, R_CYC = R10, R_TDO = R11 };

static const int8_t hostReg[16] = { R4, R5, R6, R7, R8, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 };

_Static_assert(sizeof(struct LookupEntry) == 12 && offsetof(struct LookupEntry, entry) == 8, "the dispatcher's table layout");

// Tells the host about code that was written or changed; otherwise it may run what was there before
static void flushCode(void* start, void* end) { __builtin___clear_cache((char*) start, (char*) end); }

// Points the branch at site somewhere else. This is how blocks are linked and unlinked.
static void backendPatchJump(uint8_t* site, const void* target) {
	patchBranch(site, target);
	flushCode(site, site + 4);
}

// Calls a C function anywhere in the address space.
static void callAbs(struct Emitter* e, const void* fn) {
	aMovI(e, R12, (uint32_t) (uintptr_t) fn);
	aBlx(e, R12);
}

// Loads or stores a field of struct Tdo of 1, 2 or 4 bytes; a far one goes through r12.
static void fieldAccess(struct Emitter* e, bool load, int size, int rt, uint32_t offset) {
	if (size == 2) {
		if (offset < 256) {
			aMemH(e, load, H_HALF, rt, R_TDO, (int32_t) offset);
		} else {
			aMovI(e, R12, offset);
			aMemHR(e, load, H_HALF, rt, R_TDO, R12);
		}
		return;
	}
	if (offset < 4096) {
		aMem(e, C_AL, load, size == 1, rt, R_TDO, (int32_t) offset);
	} else {
		aMovI(e, R12, offset);
		aMemR(e, load, size == 1, rt, R_TDO, R12, 0);
	}
}

static void ldrF(struct Emitter* e, int rt, uint32_t offset) {
	fieldAccess(e, true, 4, rt, offset);
}

static void strF(struct Emitter* e, int rt, uint32_t offset) {
	fieldAccess(e, false, 4, rt, offset);
}

// Stores a constant to a field, through tmp.
static void strFImm(struct Emitter* e, uint32_t offset, uint32_t value, int size, int tmp) {
	aMovI(e, tmp, value);
	fieldAccess(e, false, size, tmp, offset);
}

// rd = the address of a field, for indexing into it.
static void fieldAddr(struct Emitter* e, int rd, uint32_t offset) {
	aAddI(e, rd, R_TDO, (int32_t) offset, R12);
}

// Compares rn with a constant, through tmp if it doesn't encode.
static void aCmpI(struct Emitter* e, int rn, int32_t value, int tmp) {
	if (immEncode((uint32_t) value) >= 0) {
		aDpI(e, C_AL, D_CMP, true, 0, rn, (uint32_t) value);
	} else if (immEncode((uint32_t) -value) >= 0) {
		aDpI(e, C_AL, D_CMN, true, 0, rn, (uint32_t) -value);
	} else {
		aMovI(e, tmp, (uint32_t) value);
		aDpR(e, C_AL, D_CMP, true, 0, rn, tmp, S_LSL, 0);
	}
}

// Shared routines.

// Puts the state in memory. Preserves r0.
static void emitSpill(struct Emitter* e) {
	for (int r = 0; r < 5; ++r) {
		strF(e, hostReg[r], REG(r));
	}
	ldrF(e, R1, OFF(deadline));
	ldrF(e, R2, OFF(deadline) + 4);
	aDpR(e, C_AL, D_ADD, true, R1, R1, R_CYC, S_LSL, 0);
	aDpR(e, C_AL, D_ADC, false, R2, R2, R_CYC, S_ASR, 31);
	strF(e, R1, OFF(cpu.time));
	strF(e, R2, OFF(cpu.time) + 4);
	ldrF(e, R1, OFF(cpu.cpsr));
	aDpI(e, C_AL, D_BIC, false, R1, R1, 0xF0000000);
	aDpI(e, C_AL, D_AND, false, R2, R_FLAGS, 0xF0000000);
	aDpR(e, C_AL, D_ORR, false, R1, R1, R2, S_LSL, 0);
	strF(e, R1, OFF(cpu.cpsr));
	aBx(e, LR);
}

// And back. Preserves r0.
static void emitReload(struct Emitter* e) {
	for (int r = 0; r < 5; ++r) {
		ldrF(e, hostReg[r], REG(r));
	}
	ldrF(e, R_CYC, OFF(cpu.time));
	ldrF(e, R1, OFF(deadline));
	aDpR(e, C_AL, D_SUB, false, R_CYC, R_CYC, R1, S_LSL, 0);
	ldrF(e, R_FLAGS, OFF(cpu.cpsr));
	aBx(e, LR);
}

// What C calls to run compiled code: saves the host's registers, loads the guest's, and jumps to the block. Ten
// registers keep the stack aligned.
static void emitEnter(struct Jit* jit, struct Emitter* e) {
	aPush(e, 0x5FF0);
	aMov(e, R_TDO, R0);
	aMov(e, R0, R1);
	aBl(e, jit->reloadRoutine);
	aBx(e, R0);
}

// The way back out; returns the reason. (Compiled code leaves the stack as it is.)
static void emitExit(struct Jit* jit, struct Emitter* e) {
	aBl(e, jit->spillRoutine);
	ldrF(e, R0, OFF(host.exitReason));
	aPop(e, 0x9FF0);
}

// The shared tail of the exits of unlinked branches; r0 holds the link
static void emitExitLink(struct Jit* jit, struct Emitter* e) {
	aLdr(e, R1, R0, offsetof(struct Link, targetKey));
	strF(e, R1, OFF(host.exitPc));
	strF(e, R0, OFF(host.exitLink));
	strFImm(e, OFF(host.exitReason), EXIT_LINK, 4, R1);
	aB(e, C_AL, jit->exitRoutine);
}

// An instruction the exact CPU has to run, called for with a site: jitHelperSlow says where to go on
static void emitSlow(struct Jit* jit, struct Emitter* e) {
	aMov(e, R0, LR);
	aBl(e, jit->spillRoutine);
	aMov(e, R1, R0);
	aMov(e, R0, R_TDO);
	callAbs(e, jitHelperSlow);
	aBl(e, jit->reloadRoutine);
	aBx(e, R0);
}

// A jump to r0. An address between words turned round is past the end of RAM as well.
static void emitDispatch(struct Jit* jit, struct Emitter* e, bool idle) {
	aDpR(e, C_AL, D_MOV, false, R2, 0, R0, S_ROR, 2);
	aDpI(e, C_AL, D_CMP, true, 0, R2, (TDO_RAM_SIZE - 0x4000) >> 2);
	uint8_t* slow = aB(e, C_HS, NULL);
	aDpI(e, C_AL, D_ADD, false, R_CYC, R_CYC, FIRST + NEXT - (idle ? LATE_ACCESS - LATE_IDLE : 0));
	aDpR(e, C_AL, D_EOR, false, R1, R2, R2, S_LSR, 12);
	aUbfx(e, R1, R1, 0, LOOKUP_BITS);
	aDpR(e, C_AL, D_ADD, false, R1, R1, R1, S_LSL, 1);
	ldrF(e, R2, OFF(host.lookup));
	aDpR(e, C_AL, D_ADD, false, R2, R2, R1, S_LSL, 2);
	aLdr(e, R3, R2, 0);
	aDpR(e, C_AL, D_CMP, true, 0, R3, R0, S_LSL, 0);
	aMem(e, C_EQ, true, false, PC, R2, 8);
	jit->lookupMiss = e->p;
	strF(e, R0, OFF(host.exitPc));
	strFImm(e, OFF(host.exitReason), EXIT_LOOKUP, 4, R1);
	aB(e, C_AL, jit->exitRoutine);
	patchHere(e, slow);
	aBl(e, jit->spillRoutine);
	aMov(e, R1, R0);
	aMov(e, R0, R_TDO);
	aMovI(e, R2, idle);
	callAbs(e, jitHelperReload);
	aBl(e, jit->reloadRoutine);
	aBx(e, R0);
}

// Shifts by a register are the host's own.

// One access to RAM. A word's address turned round by two bits is its index, and for one between words past the end of
// RAM; that, anything outside RAM and stores to words compiled code depends on are the exact CPU's.
static uint8_t* emitAccess(struct Emitter* e, enum MemKind kind, uint8_t** covered) {
	bool const word = kind == MEM_LOAD32 || kind == MEM_STORE32, load = kind < MEM_STORE32;
	*covered = NULL;
	if (word) {
		aDpR(e, C_AL, D_MOV, false, R3, 0, R1, S_ROR, 2);
	}
	aDpI(e, C_AL, D_CMP, true, 0, word ? R3 : R1, word ? TDO_RAM_SIZE >> 2 : TDO_RAM_SIZE);
	uint8_t* const outside = aB(e, C_HS, NULL);
	if (!load) {
		if (!word) {
			aDpR(e, C_AL, D_MOV, false, R3, 0, R1, S_LSR, 2);
		}
		fieldAddr(e, R0, OFF(ramCode));
		aMemR(e, true, true, R0, R0, R3, 0);
		aDpI(e, C_AL, D_CMP, true, 0, R0, 0);
		*covered = aB(e, C_NE, NULL);
	}
	if (!word) {
		aDpI(e, C_AL, D_EOR, false, R3, R1, 3);
	}
	fieldAddr(e, R0, OFF(ram));
	aMemR(e, load, !word, load ? R0 : R2, R0, R3, word ? 2 : 0);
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
	strFImm(&e, OFF(host.exitReason), EXIT_EXACT, 4, R1);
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
	for (int kind = 0; kind < 4; ++kind) {
		jit->memRoutines[kind] = e.p;
		uint8_t* covered;
		uint8_t* const outside = emitAccess(&e, kind, &covered);
		aBx(&e, LR);
		patchHere(&e, outside);
		if (covered) {
			patchHere(&e, covered);
		}
		aB(&e, C_AL, jit->slowRoutine);
	}
	static const char* const kinds[4] = { "mem.load32", "mem.load8", "mem.store32", "mem.store8" };
	jitNameCode(jit->spillRoutine, jit->dispatch[0], "enter and leave");
	jitNameCode(jit->dispatch[0], jit->memRoutines[0], "dispatch");
	for (int kind = 0; kind < 4; ++kind) {
		jitNameCode(jit->memRoutines[kind], kind < 3 ? jit->memRoutines[kind + 1] : e.p, kinds[kind]);
	}
	flushCode(jit->codeNext, e.p);
	jit->codeNext = e.p;
	return true;
}

// Block compiler.

// The shifter operand in host form: a constant, or a register shifted by an amount or by a register
enum { OP_IMM, OP_SHIFT_IMM, OP_SHIFT_REG };
struct Operand2 {
	int kind;
	uint32_t imm;
	int32_t enc;                  // the guest's own field, for a constant whose rotation sets the carry; -1 if none
	int rm, type, amount, rs;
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

	// Where the guest flags are: the host's, r9, or both
	bool inHost, inReg;
	uint8_t liveAfter[MAX_BLOCK_INSTS];
	bool checkpoint[MAX_BLOCK_INSTS + 1];
	int cur;
	int pending;                  // time counted but not yet added to r10
	struct Stub { uint8_t* site; uint32_t pc; int pending, index; } stubs[MAX_BLOCK_INSTS + 2];
	int stubCount;
	struct Link links[3 * MAX_BLOCK_INSTS + 16];
	uint8_t* linkSites[3 * MAX_BLOCK_INSTS + 16];
	int linkCount;
	// Accesses whose way to the exact CPU is with the cold code
	struct SlowAccess { uint8_t* sites[6]; int siteCount; uint32_t pc; int index; uint8_t* resume; } slow[MAX_BLOCK_INSTS];
	int slowCount;
};

#include "../jit-compile.h"
#include "../jit-layout.h"

// (Keeps the host's flags)
static void flushPending(struct Compiler* c) {
	if (c->pending) {
		aAddI(&c->e, R_CYC, R_CYC, c->pending, R12);
	}
	c->pending = 0;
}

static void clobberFlags(struct Compiler* c);

// A jump to r0, the instruction's own cost pending
static void emitIndirect(struct Compiler* c, bool idle) {
	clobberFlags(c);
	flushPending(c);
	aB(&c->e, C_AL, c->jit->dispatch[idle]);
}

// Makes r9 hold the guest flags.
static void needRegFlags(struct Compiler* c) {
	if (!c->inReg) {
		aMrs(&c->e, R_FLAGS);
		c->inReg = true;
	}
}

// Makes the host's flags hold the guest's.
static void needHostFlags(struct Compiler* c) {
	if (!c->inHost) {
		aMsr(&c->e, R_FLAGS);
		c->inHost = true;
	}
}

// Called before emitting anything that changes the host flags.
static void clobberFlags(struct Compiler* c) {
	needRegFlags(c);
	c->inHost = false;
}

// Called after a host instruction set the guest flags.
static void flagsSet(struct Compiler* c) {
	c->inHost = true;
	c->inReg = false;
}

// Called where code joins or is entered from elsewhere: the flags are in r9.
static void canonical(struct Compiler* c) {
	c->inReg = true;
	c->inHost = false;
}

// Jumps when the ARM condition holds (or fails, if negate). Both paths have the flags in r9.
static uint8_t* emitCondJump(struct Compiler* c, int cond, bool negate) {
	struct Emitter* e = &c->e;
	if (negate) {
		cond ^= 1;
	}
	if (c->inHost) {
		needRegFlags(c);
	} else if (cond < 8) {
		static const int bit[4] = { 30, 29, 31, 28 };
		aDpI(e, C_AL, D_TST, true, 0, R_FLAGS, 1u << bit[cond >> 1]);
		return aB(e, (cond & 1) ? C_EQ : C_NE, NULL);
	} else {
		needHostFlags(c);
	}
	// The host's condition codes are the guest's.
	return aB(e, cond, NULL);
}

// Stores a constant to a field, using lr as scratch.
static void storeConst(struct Compiler* c, uint32_t offset, uint32_t value) {
	strFImm(&c->e, offset, value, 4, LR);
}

// Returns the host register holding guest r: its own, or scratch with the value loaded. r15 is a
// constant when compiling.
static int guestReg(struct Compiler* c, int r, const struct Inst* in, int scratch) {
	if (r == 15) {
		aMovI(&c->e, scratch, pcRead(c, in));
		return scratch;
	}
	if (hostReg[r] >= 0) {
		return hostReg[r];
	}
	ldrF(&c->e, scratch, REG(r));
	return scratch;
}

// Loads a guest register's value into a host register.
static void loadGuest(struct Compiler* c, int dst, int r, const struct Inst* in) {
	aMov(&c->e, dst, guestReg(c, r, in, dst));
}

// Stores a host register's value into a guest register. r15 lives in the CPU state, not in a host
// register.
static void storeGuest(struct Compiler* c, int r, int src) {
	if (hostReg[r] >= 0) {
		aMov(&c->e, hostReg[r], src);
	} else {
		strF(&c->e, src, REG(r));
	}
}

// Stores a constant into a guest register.
static void storeGuestImm(struct Compiler* c, int r, uint32_t value) {
	if (hostReg[r] >= 0) {
		aMovI(&c->e, hostReg[r], value);
	} else {
		storeConst(c, REG(r), value);
	}
}

// Works out the shifter operand in host form. A register not held in a host register is loaded
// into r1, and a shift register into r2; a constant or amount the game rewrites is read from the
// instruction word into r1 and r3, and becomes a shift by a register, which treats a zero amount
// as the guest does.
static struct Operand2 emitShifter(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	const struct Operand* op = &in->op2;
	struct Operand2 out = { .kind = OP_SHIFT_IMM, .enc = -1, .type = S_LSL };
	if (op->isImm && in->patchable) {
		ldrF(e, R1, OFF(ram) + in->address);
		aDpR(e, C_AL, D_MOV, false, R3, 0, R1, S_LSR, 7);
		aDpI(e, C_AL, D_AND, false, R3, R3, 0x1E);
		aDpI(e, C_AL, D_AND, false, R1, R1, 0xFF);
		out.kind = OP_SHIFT_REG;
		out.rm = R1;
		out.type = S_ROR;
		out.rs = R3;
		return out;
	}
	if (op->isImm) {
		out.kind = OP_IMM;
		out.imm = op->imm;
		if (op->immRotated && in->kind == I_ALU) {
			out.enc = in->opcode & 0xFFF;
		}
		return out;
	}
	if (op->byReg) {
		if (op->rm == 15) {
			aMovI(e, R1, pcRead(c, in) + 4);
			out.rm = R1;
		} else {
			out.rm = guestReg(c, op->rm, in, R1);
		}
		out.kind = OP_SHIFT_REG;
		out.type = op->type;
		out.rs = guestReg(c, op->rs, in, R2);
		return out;
	}
	out.rm = guestReg(c, op->rm, in, R1);
	if (in->patchable) {
		ldrF(e, R3, OFF(ram) + in->address);
		aUbfx(e, R3, R3, 7, 5);
		out.kind = OP_SHIFT_REG;
		out.rs = R3;
		return out;
	}
	// The amount is as encoded: LSR and ASR by 0 are by 32, and ROR by 0 is RRX.
	out.type = op->type;
	out.amount = op->amount;
	return out;
}

// Whether the operand reads the carry: RRX.
static bool operandReadsCarry(const struct Operand2* op) {
	return op->kind == OP_SHIFT_IMM && op->type == S_ROR && !op->amount;
}

// rd = rn op operand, as a host instruction, setting the flags if s. A constant that doesn't
// encode, or whose encoding would set C where the guest's doesn't, goes through r3.
static void emitDp(struct Compiler* c, int op, bool s, int rd, int rn, const struct Operand2* o) {
	struct Emitter* e = &c->e;
	switch (o->kind) {
	case OP_IMM: {
		int32_t enc = o->enc;
		if (enc < 0 && (!s || !isLogical(op) || o->imm < 256)) {
			enc = immEncode(o->imm);
		}
		if (enc >= 0) {
			aDpEnc(e, C_AL, op, s, rd, rn, (uint32_t) enc);
		} else if (!s && (op == D_ADD || op == D_SUB) && immEncode(-o->imm) >= 0) {
			aDpI(e, C_AL, op == D_ADD ? D_SUB : D_ADD, false, rd, rn, -o->imm);
		} else {
			aMovI(e, R3, o->imm);
			aDpR(e, C_AL, op, s, rd, rn, R3, S_LSL, 0);
		}
		break;
	}
	case OP_SHIFT_IMM:
		aDpR(e, C_AL, op, s, rd, rn, o->rm, o->type, o->amount);
		break;
	default:
		aDpRR(e, C_AL, op, s, rd, rn, o->rm, o->type, o->rs);
		break;
	}
}

// Compiles a data-processing instruction to the same host instruction. Flags are set only if
// something later reads them.
static void emitAlu(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	int op = in->op;
	uint8_t live = c->liveAfter[c->cur];
	bool logical = isLogical(op);
	// A write to r15 that sets flags restores the CPSR; jitSystem handles it.
	bool writesPc = aluWritesPc(in);
	bool flags = in->setFlags && (aluWrites(in) & live);
	if (!isTest(op) || flags) {
		struct Operand2 op2 = emitShifter(c, in);
		int rn = 0;
		if (op != ALU_MOV && op != ALU_MVN) {
			if (in->rn == 15) {
				aMovI(e, R0, pcRead(c, in) + (in->op2.byReg ? 4 : 0));
				rn = R0;
			} else {
				rn = guestReg(c, in->rn, in, R0);
			}
		}
		int dst = writesPc || isTest(op) || hostReg[in->rd] < 0 ? R0 : hostReg[in->rd];
		// The carry going in, and the flags a logical operation keeps.
		if (op == ALU_ADC || op == ALU_SBC || op == ALU_RSC || operandReadsCarry(&op2) || (flags && logical && (live & (F_C | F_V)))) {
			needHostFlags(c);
		}
		if (!flags && (op == ALU_MOV || op == ALU_MVN) && op2.kind == OP_IMM) {
			aMovI(e, dst, op == ALU_MVN ? ~op2.imm : op2.imm);
		} else {
			emitDp(c, op, flags, isTest(op) ? 0 : dst, rn, &op2);
		}
		if (flags) {
			flagsSet(c);
		}
		if (dst == R0 && !isTest(op) && !writesPc) {
			storeGuest(c, in->rd, R0);
		}
	}

	bool const byReg = !in->op2.isImm && in->op2.byReg;
	c->pending += byReg ? IDLE : 0;
	if (writesPc) {
		emitIndirect(c, byReg);
	}
}

// The whole times round of lap cycles that fit in budget, in cycles.
static uint32_t wholeLaps(uint32_t budget, uint32_t lap) {
	return budget / lap * lap;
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
	aCmpI(e, R_CYC, -(c->pending + ahead(c, index)), R12);
	c->stubs[c->stubCount++] = (struct Stub) { aB(e, C_GE, NULL), c->insts[index].address, c->pending, index };
}

// Takes off again what an instruction that just ran, or didn't, made the next fetch cost, and says so. The flags are
// in r9, as they were for its condition.
static void emitUndoLate(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	int const by = jitLate(in);
	if (!by) {
		return;
	}
	canonical(c);
	uint8_t* const skip = in->cond == COND_AL ? NULL : emitCondJump(c, in->cond, true);
	aDpI(e, C_AL, D_SUB, false, R_CYC, R_CYC, (uint32_t) by);
	strFImm(e, OFF(host.late), (uint32_t) by, 4, R1);
	if (skip) {
		patchHere(e, skip);
	}
	canonical(c);
}

static void emitLeave(struct Compiler* c, uint32_t pc, enum ExitReason reason) {
	strFImm(&c->e, OFF(host.exitPc), pc, 4, R1);
	strFImm(&c->e, OFF(host.exitReason), reason, 4, R1);
	aB(&c->e, C_AL, c->jit->exitRoutine);
}

// Jumps to the block at an address. It is emitted as a jump to a stub that leaves for the run loop, and is patched to
// go straight there once the block exists.
static struct Link* emitLinkTo(struct Compiler* c, uint32_t pc) {
	clobberFlags(c);
	flushPending(c);
	struct Link* link = &c->links[c->linkCount];
	*link = (struct Link) { .targetKey = pc, .from = c->block };
	c->linkSites[c->linkCount++] = aB(&c->e, C_AL, NULL);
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
	// m = (34 - clz(rs | 1)) / 2, at most 16, but 1 for a multiplier of 0 or 1: of 2m ticks
	int const rs = guestReg(c, in->rs, in, R2), rm = guestReg(c, in->rm, in, R1);
	aDpI(e, C_AL, D_ORR, false, R0, rs, 1);
	aClz(e, R0, R0);
	aDpI(e, C_AL, D_RSB, false, R0, R0, 34);
	aDpI(e, C_AL, D_BIC, false, R0, R0, 1);
	aDpI(e, C_AL, D_CMP, true, 0, R0, 32);
	aDpI(e, C_HI, D_MOV, false, R0, 0, 32);
	aDpR(e, C_AL, D_ADD, false, R_CYC, R_CYC, R0, S_LSL, 0);
	int const dst = hostReg[in->rd] >= 0 ? hostReg[in->rd] : R0;
	if (in->accumulate) {
		aMla(e, false, dst, rm, rs, guestReg(c, in->rn, in, R3));
	} else {
		aMul(e, false, dst, rm, rs);
	}
	if (dst == R0) {
		storeGuest(c, in->rd, R0);
	}
	if (in->setFlags && c->liveAfter[c->cur] & (F_N | F_Z)) {
		aDpI(e, C_AL, D_BIC, false, R_FLAGS, R_FLAGS, 0xC0000000);
		aDpI(e, C_AL, D_AND, false, R1, dst, 0x80000000);
		aDpR(e, C_AL, D_ORR, false, R_FLAGS, R_FLAGS, R1, S_LSL, 0);
		aDpI(e, C_AL, D_CMP, true, 0, dst, 0);
		aDpI(e, C_EQ, D_ORR, false, R_FLAGS, R_FLAGS, 0x40000000);
		canonical(c);
	}
}

// Puts an access's base and offset together in r1. Keeps r0.
static void emitMoved(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	struct Operand2 off;
	int op = in->up ? D_ADD : D_SUB;
	if (in->op2.isImm && in->patchable) {
		// The game rewrites this offset and its direction, so read them from the instruction word
		ldrF(e, R3, OFF(ram) + in->address);
		aDpI(e, C_AL, D_TST, true, 0, R3, 1u << 23);
		aUbfx(e, R3, R3, 0, 12);
		aDpI(e, C_EQ, D_RSB, false, R3, R3, 0);
		off = (struct Operand2) { .kind = OP_SHIFT_IMM, .rm = R3, .type = S_LSL };
		op = D_ADD;
	} else {
		off = emitShifter(c, in);
		if (operandReadsCarry(&off)) {
			needHostFlags(c);
		}
	}
	emitDp(c, op, false, R1, guestReg(c, in->rn, in, R2), &off);
	clobberFlags(c);
}

// A load or store: the address goes in r1 and a stored value in r2. Nothing the guest sees changes before the access
// is done, so that the exact CPU can run the whole instruction instead.
static void emitMem(struct Compiler* c, const struct Inst* in) {
	struct Emitter* e = &c->e;
	clobberFlags(c);
	flushPending(c);
	if (in->pre) {
		emitMoved(c, in);
	} else {
		loadGuest(c, R1, in->rn, in);
	}
	if (!in->load) {
		if (in->rd == 15) {
			aMovI(e, R2, in->address + 12);
		} else {
			loadGuest(c, R2, in->rd, in);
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
		if (!in->pre) {
			emitMoved(c, in);
		}
		storeGuest(c, in->rn, R1);
	}
	c->pending += FIRST + (in->load ? IDLE : 0);
	if (in->load && in->rd == 15) {
		emitIndirect(c, true);
		return;
	}
	if (in->load) {
		storeGuest(c, in->rd, R0);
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
	aAddI(e, R1, guestReg(c, in->rn, in, R1), transferStart(in), R12);
	aDpR(e, C_AL, D_MOV, false, R3, 0, R1, S_LSR, 2);
	aCmpI(e, R3, TDO_RAM_SIZE / 4 - count, R12);
	slow->sites[slow->siteCount++] = aB(e, C_HI, NULL);
	if (!in->load) {
		// (The map has room past its end for the last read)
		fieldAddr(e, LR, OFF(ramCode));
		aDpR(e, C_AL, D_ADD, false, LR, LR, R3, S_LSL, 0);
		for (int part = 0; part < count; part += 4) {
			int const bytes = count - part < 4 ? count - part : 4;
			aLdr(e, R2, LR, part);
			if (bytes < 4) {
				aDpR(e, C_AL, D_MOV, true, R2, 0, R2, S_LSL, 32 - 8 * bytes);
			} else {
				aDpI(e, C_AL, D_CMP, true, 0, R2, 0);
			}
			slow->sites[slow->siteCount++] = aB(e, C_NE, NULL);
		}
	}
	fieldAddr(e, R0, OFF(ram));
	aDpR(e, C_AL, D_ADD, false, R0, R0, R3, S_LSL, 2);
	int k = 0;
	for (int r = 0; r < 16; ++r) {
		if (!(in->list & 1 << r)) {
			continue;
		}
		// Words in a row whose registers are the host's too move with one LDM or STM
		uint32_t run = 0;
		int last = r;
		for (int n = r; n < 15 && (in->list & 1 << n) && hostReg[n] >= 0; ++n) {
			run |= 1u << hostReg[n];
			last = n;
		}
		if (__builtin_popcount(run) > 1) {
			if (k) {
				aDpI(e, C_AL, D_ADD, false, R2, R0, 4 * (uint32_t) k);
			}
			aLdmStm(e, in->load, k ? R2 : R0, run);
			k += __builtin_popcount(run);
			r = last;
			continue;
		}
		if (!in->load) {
			if (r == 15) {
				aMovI(e, R2, in->address + 12);
			}
			aStr(e, r == 15 ? R2 : guestReg(c, r, in, R2), R0, 4 * k);
		} else if (r == 15 || hostReg[r] < 0) {
			aLdr(e, R2, R0, 4 * k);
			if (r != 15) {
				storeGuest(c, r, R2);
			}
		} else {
			aLdr(e, hostReg[r], R0, 4 * k);
		}
		++k;
	}
	if (in->writeback && !(in->load && (in->list & 1 << in->rn))) {
		aAddI(e, R3, R1, transferWriteback(in), R12);
		storeGuest(c, in->rn, R3);
	}
	c->pending += FIRST + NEXT * (count - 1) + (in->load ? IDLE : 0);
	if (loadsPc(in)) {
		aMov(e, R0, R2);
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
		ldrF(e, R0, OFF(cpu.spsr));
	} else {
		aBl(e, c->jit->spillRoutine);
		ldrF(e, R0, OFF(cpu.cpsr));
	}
	storeGuest(c, in->rd, R0);
}

static void emitBranch(struct Compiler* c, const struct Inst* in) {
	clobberFlags(c);
	if (in->link) {
		storeGuestImm(c, 14, in->address + 4);
	}
	if (c->idle) {
		storeConst(c, OFF(host.idleMark), c->block->pc);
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
	// Both ways go on from the flags in r9
	canonical(c);
	emitBody(c, in);
	if (!leaves(in)) {
		clobberFlags(c);
		flushPending(c);
	}
	c->pending = 0;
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
	ldrF(e, R0, OFF(ram) + in->address);
	uint8_t* to[MAX_FORMS];
	for (int i = 0; i < poly->count; ++i) {
		aMovI(e, R1, poly->forms[i].opcode);
		aDpR(e, C_AL, D_EOR, false, R2, R0, R1, S_LSL, 0);
		if (poly->masks[i] != ~0u) {
			aMovI(e, R3, poly->masks[i]);
			aDpR(e, C_AL, D_AND, false, R2, R2, R3, S_LSL, 0);
		}
		aDpI(e, C_AL, D_CMP, true, 0, R2, 0);
		to[i] = aB(e, C_EQ, NULL);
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
	ldrF(e, R0, OFF(host.idleMark));
	aMovI(e, R1, c->block->pc);
	aDpR(e, C_AL, D_CMP, true, 0, R0, R1, S_LSL, 0);
	again[count++] = aB(e, C_NE, NULL);
	ldrF(e, R0, OFF(host.runs));
	ldrF(e, R1, OFF(host.idleRuns));
	aDpR(e, C_AL, D_CMP, true, 0, R0, R1, S_LSL, 0);
	again[count++] = aB(e, C_NE, NULL);
	for (int i = 0; i < c->idleLoadCount; ++i) {
		aAddI(e, R3, guestReg(c, c->idleLoads[i].base, NULL, R3), c->idleLoads[i].offset, R12);
		aDpI(e, C_AL, D_CMP, true, 0, R3, TDO_RAM_SIZE);
		again[count++] = aB(e, C_HS, NULL);
	}
	// r1 = one time round, r0 = what is left before the deadline, less one
	ldrF(e, R1, OFF(host.idleTicks));
	aDpR(e, C_AL, D_SUB, true, R1, R_CYC, R1, S_LSL, 0);
	again[count++] = aB(e, C_LE, NULL);
	aDpR(e, C_AL, D_MVN, true, R0, 0, R_CYC, S_LSL, 0);
	again[count++] = aB(e, C_MI, NULL);
	callAbs(e, wholeLaps);
	aDpR(e, C_AL, D_ADD, false, R_CYC, R_CYC, R0, S_LSL, 0);
	for (int i = 0; i < count; ++i) {
		patchHere(e, again[i]);
	}
	strFImm(e, OFF(host.idleMark), 1, 4, R0);
	strF(e, R_CYC, OFF(host.idleTicks));
	ldrF(e, R0, OFF(host.runs));
	strF(e, R0, OFF(host.idleRuns));
}

// An idle loop's head: once in each run of the CPU it leaves for the run loop to look at it
static void emitIdleHead(struct Compiler* c) {
	struct Emitter* e = &c->e;
	ldrF(e, R0, OFF(host.runs));
	ldrF(e, R1, OFF(host.headRuns));
	aDpR(e, C_AL, D_CMP, true, 0, R0, R1, S_LSL, 0);
	uint8_t* const same = aB(e, C_EQ, NULL);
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
			// Comes in here between instructions, with the flags in r9 and nothing pending
			clobberFlags(&c);
			flushPending(&c);
			block->entries[i] = e->p;
			aDpI(e, C_AL, D_CMP, true, 0, R_CYC, 0);
			c.stubs[c.stubCount++] = (struct Stub) { aB(e, C_GE, NULL), in->address, 0, i };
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
			strFImm(e, OFF(host.exitBlock), (uint32_t) (uintptr_t) block, 4, R0);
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
		aMovI(e, R0, (uint32_t) (uintptr_t) link);
		aB(e, C_AL, jit->exitLinkRoutine);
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
