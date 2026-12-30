/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The block interpreter: the recompiler with blocks compiled to rows of 16-byte operations that one function in C runs
// (run.h), for hosts it has no backend for or that let nobody make code to run. All else is the recompiler's: finding and
// linking blocks, dropping changed ones, idle loops and the exact CPU around what is due. The operations do just what the
// other backends' code does, so the timing and the results are the same. Laid out like arqGBA's.

#include "../jit-internal.h"

#include "run.h"

// Where opsRun has the code for each kind of operation
static const void* const* opsTable;

struct Compiler {
	struct Jit* jit;
	struct Block* block;
	uint8_t* p;
	uint8_t* end;
	// The operation just emitted, and its form that makes the check after it too, or 0
	union Op* last;
	int checkKind;
	// Written instead of memory past the end; the block is then compiled again elsewhere
	union Op spare;
	struct Inst* insts;
	int count;
	bool careful;
	// As in the other backends (jit-compile.h)
	bool idle;
	struct { uint8_t base; int32_t offset; } idleLoads[4];
	int idleLoadCount;
	uint8_t liveAfter[MAX_BLOCK_INSTS];
	bool checkpoint[MAX_BLOCK_INSTS + 1];
	int cur;
	int pending;                  // time not counted yet
	struct Stub { union Op* check; uint32_t pc; int pending, index; } stubs[MAX_BLOCK_INSTS + 2];
	int stubCount;
	struct Link links[3 * MAX_BLOCK_INSTS + 16];
	int linkCount;
};

#include "../jit-compile.h"
#include "../jit-layout.h"

// The next 16 bytes of the block, zeroed
static union Op* slot(struct Compiler* c) {
	union Op* const op = c->p + sizeof(union Op) <= c->end ? (union Op*) (void*) c->p : &c->spare;
	memset(op, 0, sizeof(*op));
	c->p += sizeof(*op);
	return op;
}

static union Op* emit(struct Compiler* c, int kind) {
	union Op* const op = slot(c);
	op->run = opsTable[kind];
	c->last = op;
	c->checkKind = kind >= OP_LOAD32_I && kind <= OP_STORE8_A ? kind + 1 : 0;
	return op;
}

static union Op* emitImm(struct Compiler* c, int kind, int a, uint32_t imm) {
	union Op* const op = emit(c, kind);
	op->a = (uint8_t) a;
	op->imm = imm;
	return op;
}

// How far on from op a place is
static int32_t distance(const union Op* op, const uint8_t* to) { return (int32_t) ((intptr_t) to - (intptr_t) op); }

static void flushPending(struct Compiler* c) {
	if (c->pending) {
		emit(c, OP_WAIT)->rel = c->pending;
	}
	c->pending = 0;
}

// The time not counted yet, for an operation that counts it itself
static uint8_t takePending(struct Compiler* c) {
	if (c->pending < 0 || c->pending > 255) {
		flushPending(c);
	}
	uint8_t const time = (uint8_t) c->pending;
	c->pending = 0;
	return time;
}

// What the instructions after one cost up to the next check, for the exact CPU to know if the block can go on
static int remaining(const struct Compiler* c, int index) {
	return index + 1 < c->count && !c->checkpoint[index + 1] ? ahead(c, index + 1) + LATE_ACCESS : 0;
}

// The operation just emitted may call for the exact CPU, which goes on after it if the block does
static void site(struct Compiler* c, const struct Inst* in, bool resumes) {
	uint32_t const after = (uint32_t) (c->p - c->block->entry);
	struct Site* const s = jitRecordSite(c->block, after, in->address);
	s->remaining = remaining(c, c->cur);
	s->resume = resumes ? after : NO_RESUME;
}

static void emitExact(struct Compiler* c, const struct Inst* in, bool resumes) {
	emit(c, OP_SLOW)->rel = c->pending;
	c->pending = 0;
	site(c, in, resumes);
}

// Takes off again what an instruction that just ran, or didn't, made the next fetch cost, and says so
static void emitUndoLate(struct Compiler* c, const struct Inst* in) {
	int const by = jitLate(in);
	if (!by) {
		return;
	}
	union Op* const skip = in->cond == COND_AL ? NULL : emit(c, OP_SKIP_EQ + in->cond);
	emitImm(c, OP_LATE, 0, (uint32_t) by);
	if (skip) {
		skip->rel = distance(skip, c->p);
	}
}

// Jumps to the block at an address: at first to what leaves for the run loop to link it
static struct Link* linkHere(struct Compiler* c, uint32_t pc) {
	struct Link* const link = &c->links[c->linkCount++];
	*link = (struct Link) { .site = c->p, .targetKey = pc, .from = c->block };
	return link;
}

static struct Link* emitLinkTo(struct Compiler* c, uint32_t pc) {
	uint8_t const time = takePending(c);
	struct Link* const link = linkHere(c, pc);
	emit(c, OP_JUMP)->d = time;
	return link;
}

// On to the instruction after the block's last
static void emitFallThrough(struct Compiler* c, const struct Inst* last) {
	uint32_t const next = last->address + 4;
	if (!jitLate(last) && codeKindOf(next) != CODE_NONE) {
		emitLinkTo(c, next);
		return;
	}
	flushPending(c);
	emitUndoLate(c, last);
	emitImm(c, OP_LEAVE, 0, next);
}

// A jump to the address in r15's place
static void emitIndirect(struct Compiler* c, bool idle) {
	uint8_t const time = takePending(c);
	union Op* const op = emit(c, OP_GO);
	op->a = 15;
	op->b = idle;
	op->d = time;
}

// A register to read: for r15, which the CPU's state doesn't keep while blocks run, its value is put there first
static int source(struct Compiler* c, const struct Inst* in, int r) {
	if (r == 15) {
		emitImm(c, OP_SET, 15, pcRead(c, in));
	}
	return r;
}

// What an instruction's second operand turned out to be: a constant, a register, or m
struct Second {
	int form;
	uint32_t imm;
	int reg;
};

static struct Second shifter(struct Compiler* c, const struct Inst* in, bool wantCarry) {
	const struct Operand* const o = &in->op2;
	if (o->isImm && in->patchable) {
		emitImm(c, OP_PATCH_IMM, wantCarry, in->address >> 2);
		return (struct Second) { .form = FORM_SHIFTED };
	}
	if (o->isImm) {
		if (wantCarry && o->immRotated) {
			emitImm(c, OP_CARRY, 0, o->imm >> 31);
		}
		return (struct Second) { .form = FORM_IMM, .imm = o->imm };
	}
	if (o->byReg) {
		if (o->rm == 15) {
			emitImm(c, OP_M_SET, 0, pcRead(c, in) + 4);
		} else {
			emit(c, OP_M_REG)->a = o->rm;
		}
		int const by = source(c, in, o->rs);
		union Op* const op = emit(c, OP_BY_REG);
		op->a = wantCarry;
		op->b = (uint8_t) by;
		op->c = o->type;
		return (struct Second) { .form = FORM_SHIFTED };
	}
	if (in->patchable) {
		int const rm = source(c, in, o->rm);
		emitImm(c, OP_PATCH_LSL, wantCarry, in->address >> 2)->b = (uint8_t) rm;
		return (struct Second) { .form = FORM_SHIFTED };
	}
	int const amount = o->amount;
	if (o->type == SHIFT_LSL && !amount) {
		return o->rm == 15 ? (struct Second) { .form = FORM_IMM, .imm = pcRead(c, in) } : (struct Second) { .form = FORM_REG, .reg = o->rm };
	}
	int const rm = source(c, in, o->rm);
	static const uint16_t kinds[4][2] = { { OP_LSL, OP_LSL_C }, { OP_LSR, OP_LSR_C }, { OP_ASR, OP_ASR_C }, { OP_ROR, OP_ROR_C } };
	union Op* const op = emit(c, o->type == SHIFT_ROR && !amount ? (wantCarry ? OP_RRX_C : OP_RRX) : kinds[o->type][wantCarry]);
	op->b = (uint8_t) rm;
	op->c = (uint8_t) (amount ? amount : 32);
	return (struct Second) { .form = FORM_SHIFTED };
}

static void emitAlu(struct Compiler* c, const struct Inst* in) {
	int const op = in->op;
	const struct Operand* const o = &in->op2;
	uint8_t const live = c->liveAfter[c->cur];
	bool const byReg = !o->isImm && o->byReg;
	// Flags nothing reads before they are written again are left alone
	bool const flags = in->setFlags && (aluWrites(in) & live);
	bool const wantCarry = flags && isLogical(op) && (live & F_C);
	bool const moves = op == ALU_MOV || op == ALU_MVN;
	bool const plainShift = !o->isImm && !byReg && !in->patchable && o->rm != 15;
	if (isTest(op) && !flags) {
		// Nothing it does is seen
	} else if (op == ALU_MOV && plainShift && o->type != SHIFT_ROR && (o->type != SHIFT_LSL || o->amount)) {
		static const uint8_t kinds[3][2] = { { OP_MOV_LSL, OP_MOV_LSL_S }, { OP_MOV_LSR, OP_MOV_LSR_S }, { OP_MOV_ASR, OP_MOV_ASR_S } };
		union Op* const to = emit(c, kinds[o->type][flags]);
		to->a = in->rd;
		to->b = o->rm;
		to->c = o->amount ? o->amount : 32;
	} else if (op == ALU_ADD && plainShift && !flags && o->type == SHIFT_LSL && o->amount && in->rn != 15) {
		union Op* const to = emit(c, OP_ADD_LSL);
		to->a = in->rd;
		to->b = in->rn;
		to->c = o->rm;
		to->d = o->amount;
	} else {
		struct Second const second = shifter(c, in, wantCarry);
		uint32_t const pc = pcRead(c, in) + (byReg ? 4 : 0), y = second.imm;
		if (second.form == FORM_IMM && !flags && (moves || (in->rn == 15 && (op == ALU_ADD || op == ALU_SUB)))) {
			emitImm(c, OP_SET, in->rd, op == ALU_MOV ? y : op == ALU_MVN ? ~y : op == ALU_ADD ? pc + y : pc - y);
		} else {
			if (!moves && in->rn == 15) {
				emitImm(c, OP_SET, 15, pc);
			}
			union Op* const to = emit(c, OP_AND + op * (OP_EOR - OP_AND) + second.form + flags);
			to->a = in->rd;
			to->b = moves ? 0 : in->rn;
			if (second.form == FORM_IMM) {
				to->imm = y;
			} else {
				to->c = (uint8_t) second.reg;
			}
		}
	}
	c->pending += byReg ? IDLE : 0;
	if (aluWritesPc(in)) {
		emitIndirect(c, byReg);
	}
}

static void emitMul(struct Compiler* c, const struct Inst* in) {
	int const rm = source(c, in, in->rm), rs = source(c, in, in->rs);
	union Op* const op = emit(c, in->setFlags && c->liveAfter[c->cur] ? OP_MUL_S : OP_MUL);
	op->a = in->rd;
	op->b = (uint8_t) rm;
	op->c = (uint8_t) rs;
	op->d = in->accumulate ? in->rn : 0;
	op->imm = (uint32_t) in->accumulate << 16 | (uint32_t) c->pending;
	c->pending = 0;
}

static void emitMem(struct Compiler* c, const struct Inst* in) {
	if (!in->load && in->rd == 15) {
		emitExact(c, in, true);
		return;
	}
	const struct Operand* const o = &in->op2;
	bool const toPc = in->load && in->rd == 15, still = in->pre && !in->writeback && !in->patchable;
	int const kind = OP_LOAD32_I + memKind(in) * (OP_LOAD8_I - OP_LOAD32_I);
	int32_t const offset = in->up ? (int32_t) o->imm : -(int32_t) o->imm;
	union Op* op;
	if (in->rn == 15 && still && o->isImm) {
		uint32_t const at = in->address + 8 + (uint32_t) offset;
		if (at < TDO_RAM_SIZE && !(at & 3) && memKind(in) == MEM_LOAD32) {
			c->pending += FIRST + IDLE;
			uint8_t const time = takePending(c);
			emitImm(c, OP_LITERAL, in->rd, at >> 2)->d = time;
			if (toPc) {
				emitIndirect(c, true);
			}
			return;
		}
		uint8_t const time = takePending(c);
		emitImm(c, OP_ADDRESS, 0, at);
		op = emit(c, kind + ADDRESS_READY);
		op->time = time;
	} else if (still && in->rn != 15 && (o->isImm || (in->up && o->type == SHIFT_LSL && !o->byReg && o->rm != 15))) {
		uint8_t const time = takePending(c);
		op = emit(c, kind + (o->isImm ? 0 : ADDRESS_REG));
		op->b = in->rn;
		if (o->isImm) {
			op->offset = (int16_t) offset;
		} else {
			op->c = o->rm;
			op->d = o->amount;
		}
		op->time = time;
	} else {
		uint8_t const time = takePending(c);
		union Op* to;
		if (o->isImm && !in->patchable) {
			int const base = source(c, in, in->rn);
			to = emitImm(c, OP_ADDRESS_I, 0, (uint32_t) offset);
			to->b = (uint8_t) base;
		} else {
			bool subtract = false;
			if (o->isImm) {
				emitImm(c, OP_PATCH_OFFSET, 0, in->address >> 2);
			} else {
				struct Second const second = shifter(c, in, false);
				if (second.form == FORM_IMM) {
					emitImm(c, OP_M_SET, 0, second.imm);
				} else if (second.form == FORM_REG) {
					emit(c, OP_M_REG)->a = (uint8_t) second.reg;
				}
				subtract = !in->up;
			}
			int const base = source(c, in, in->rn);
			to = emit(c, OP_ADDRESS_M);
			to->b = (uint8_t) base;
			to->c = subtract;
		}
		to->d = !in->pre;
		op = emit(c, kind + ADDRESS_READY);
		op->b = in->rn;
		op->d = in->writeback;
		op->time = time;
	}
	op->a = in->rd;
	site(c, in, !toPc);
	if (toPc) {
		emitIndirect(c, true);
	}
}

static void emitBlockTransfer(struct Compiler* c, const struct Inst* in) {
	uint8_t const time = takePending(c);
	if (!in->load && in->list & 0x8000) {
		emitImm(c, OP_SET, 15, in->address + 12);
	}
	union Op* const op = emitImm(c, in->load ? OP_LDM : OP_STM, in->rn, (uint32_t) time << 16 | in->list);
	op->b = in->writeback && !(in->load && (in->list & 1 << in->rn));
	op->c = (uint8_t) (transferStart(in) / 4);
	op->d = (uint8_t) (transferWriteback(in) / 4);
	site(c, in, !loadsPc(in));
	if (loadsPc(in)) {
		emitIndirect(c, true);
	}
}

static void emitBody(struct Compiler* c, const struct Inst* in) {
	if (jitStepOnly(in)) {
		emitExact(c, in, false);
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
		emit(c, OP_MRS)->a = in->rd;
		c->last->b = in->spsr;
		break;
	case I_B:
		if (in->link) {
			emitImm(c, OP_SET, 14, in->address + 4);
		}
		if (c->idle) {
			emitImm(c, OP_MARK, 0, c->block->pc);
		}
		c->pending += FIRST + NEXT;
		emitLinkTo(c, in->target);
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
	c->pending += FETCH;
	if (in->cond == 0xF) {
		return true;
	}
	if (in->cond == COND_AL) {
		emitBody(c, in);
		return !leaves(in);
	}
	uint8_t const time = takePending(c);
	if (in->kind == I_B && !in->link && !c->idle && !jitStepOnly(in) && time + FIRST + NEXT < 256) {
		linkHere(c, in->target);
		int const kind = OP_BRANCH_EQ + 2 * in->cond;
		union Op* const branch = emit(c, kind);
		branch->a = 1 + in->cond;     // (for backendPatchJump)
		branch->c = time + FIRST + NEXT;
		branch->d = time;
		return true;
	}
	union Op* const skip = emit(c, OP_SKIP_EQ + in->cond);
	skip->d = time;
	emitBody(c, in);
	if (leaves(in)) {
		c->pending = 0;
	}
	flushPending(c);
	skip->rel = distance(skip, c->p);
	c->checkKind = 0;             // (the check after it is for both ways)
	return true;
}

static void emitAfter(struct Compiler* c, const struct Inst* last) {
	if (leaves(last)) {
		emitLinkTo(c, last->address + 4);
	} else {
		emitFallThrough(c, last);
	}
}

// A word the game keeps rewriting, the last of its block: runs the operations for the form it holds now, or leaves to compile
// a new form
static void emitPoly(struct Compiler* c, const struct Inst* in) {
	const struct Poly* const poly = in->poly;
	flushPending(c);
	emitImm(c, OP_FORM_WORD, 0, in->address >> 2);
	union Op* forms[MAX_FORMS];
	union Op* more[MAX_FORMS];
	for (int i = 0; i < poly->count; ++i) {
		forms[i] = emitImm(c, OP_FORM, 0, poly->forms[i].opcode);
		more[i] = slot(c);
		more[i]->data[0] = poly->masks[i];
	}
	emitLinkTo(c, in->address)->formMiss = true;
	for (int i = 0; i < poly->count; ++i) {
		more[i]->data[1] = (uint32_t) distance(forms[i], c->p);
		c->pending = 0;
		if (emitOne(c, &poly->forms[i])) {
			emitAfter(c, &poly->forms[i]);
		}
	}
}

// Leaves unless the instructions up to the next check, which cost most, end before something is due
static void emitCheck(struct Compiler* c, int index, int most) {
	if (c->checkKind) {
		c->last->run = opsTable[c->checkKind];
	}
	int const total = c->pending + most;
	union Op* const op = emit(c, OP_CHECK);
	op->total = (uint16_t) total;
	c->stubs[c->stubCount++] = (struct Stub) { op, c->insts[index].address, c->pending, index };
}

// Compiles a block into the current stretch: the analysis, then each instruction, then the cold operations. Returns false,
// having written nothing outside the free space there, if they didn't fit.
static bool compileInStretch(struct Jit* jit, struct Block* block, struct Inst* insts, int count) {
	static struct Compiler c;
	memset(&c, 0, sizeof(c));
	c.jit = jit;
	c.block = block;
	c.insts = insts;
	c.count = count;
	c.careful = block->careful;
	c.p = c.careful ? jit->coldNext : jit->codeNext;
	c.end = c.careful ? jit->coldEnd : jit->hotEnd;
	analyze(&c);
	c.idle = idleLoop(&c);
	block->ahead = ahead(&c, 0);
	block->entry = c.p;
	if (block->idleHead) {
		emitImm(&c, OP_HEAD, 0, block->pc);
	}
	if (c.idle) {
		emitImm(&c, OP_IDLE, c.idleLoadCount, block->pc);
		for (int i = 0; i < c.idleLoadCount; ++i) {
			union Op* const load = slot(&c);
			load->data[0] = c.idleLoads[i].base;
			load->data[1] = (uint32_t) c.idleLoads[i].offset;
		}
	}
	bool goesOn = true;
	for (int i = 0; i < count; ++i) {
		const struct Inst* const in = &insts[i];
		c.cur = i;
		if (c.careful) {
			// Comes in here between instructions, with nothing pending
			flushPending(&c);
			block->entries[i] = c.p;
			emitCheck(&c, i, 0);
		} else if (c.checkpoint[i]) {
			emitCheck(&c, i, ahead(&c, i));
		}
		if (in->poly) {
			emitPoly(&c, in);
			goesOn = false;
		} else {
			goesOn = emitOne(&c, in);
		}
	}
	if (goesOn) {
		emitAfter(&c, &insts[count - 1]);
	}

	uint8_t* const bodyEnd = c.p;
	if (c.p > c.end) {
		abandon(&c);
		return false;
	}
	if (!c.careful) {
		c.p = jit->coldNext;
		c.end = jit->coldEnd;
	}
	block->cold = c.careful ? block->entry : c.p;
	for (int i = 0; i < c.stubCount; ++i) {
		const struct Stub* const stub = &c.stubs[i];
		stub->check->rel = distance(stub->check, c.p);
		c.pending = stub->pending;
		if (c.careful) {
			flushPending(&c);
			if (stub->index) {
				emitUndoLate(&c, &insts[stub->index - 1]);
			}
			emitImm(&c, OP_LEAVE_CHECK, 0, stub->pc);
			slot(&c)->pointer = block;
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
		link->stub = c.p;
		if (link->careful && link->index) {
			emitUndoLate(&c, &insts[link->index - 1]);
		}
		emit(&c, OP_LINK);
		slot(&c)->pointer = link;
	}
	if (c.p > c.end) {
		abandon(&c);
		return false;
	}
	for (int i = 0; i < block->outCount; ++i) {
		union Op* const from = (union Op*) (void*) block->out[i].site;
		from->rel = distance(from, block->out[i].stub);
	}
	if (!c.careful) {
		jit->codeNext = bodyEnd;
	}
	jit->coldNext = c.p;
	return true;
}

// Points a jump at an operation, to make the check itself if that is one
static void backendPatchJump(uint8_t* from, const void* target) {
	union Op* const op = (union Op*) (void*) from;
	op->rel = distance(op, target);
	bool const check = ((const union Op*) target)->run == opsTable[OP_CHECK];
	op->run = opsTable[op->a ? OP_BRANCH_EQ + 2 * (op->a - 1) + check : check ? OP_JUMP_CHECK : OP_JUMP];
}

static int enter(struct Tdo* t, void* entry) { return opsRun(t, entry, NULL); }

static uint8_t* lone(struct Jit* jit, int kind) {
	union Op* const op = (union Op*) (void*) jit->codeNext;
	memset(op, 0, sizeof(*op));
	op->run = opsTable[kind];
	jit->codeNext += sizeof(*op);
	return (uint8_t*) op;
}

static bool backendInit(struct Jit* jit) {
	const void* const* table;
	opsRun(NULL, NULL, &table);
	opsTable = table;
	jit->enter = enter;
	jit->lookupMiss = lone(jit, OP_MISS);
	jit->exitExact = lone(jit, OP_EXACT);
	return true;
}

const struct JitBackend jitOpsBackend = {
	.init = backendInit,
	.compile = backendCompile,
	.patchJump = backendPatchJump,
	.reset = backendReset,
	.coldSide = backendColdSide,
};
