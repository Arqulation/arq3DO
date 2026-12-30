/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef TDO_JIT_COMPILE_H
#define TDO_JIT_COMPILE_H

// The parts of compiling a block that don't depend on the host: which flags are live, where the time is looked at, and
// which loops wait on memory. Each backend includes this after its struct Compiler, which has the fields these use.

// The flags, one bit each
enum { F_V = 1, F_C = 2, F_Z = 4, F_N = 8, F_ALL = 15 };

// Where a shifter's carry comes from: kept, known when compiling, or worked out when it runs
enum { CARRY_SAME, CARRY_0, CARRY_1, CARRY_REG };

// How much a check may cover: long blocks look at the time again on the way, so that one with something due far ahead
// of its end still runs up to near it
enum { CHECK_SPAN = 96 };

// The operations whose carry comes from the shifter, not from an addition.
static bool isLogical(int op) {
	switch (op) {
	case ALU_AND:
	case ALU_EOR:
	case ALU_TST:
	case ALU_TEQ:
	case ALU_ORR:
	case ALU_MOV:
	case ALU_BIC:
	case ALU_MVN:
		return true;
	default:
		return false;
	}
}

// The four that only set flags.
static bool isTest(int op) {
	return op >= ALU_TST && op <= ALU_CMN;
}

// Whether a data-processing instruction is a jump.
static bool aluWritesPc(const struct Inst* in) {
	return in->kind == I_ALU && !isTest(in->op) && in->rd == 15;
}

// A block transfer's first address, counted from its base register.
static int32_t transferStart(const struct Inst* in) {
	int count = __builtin_popcount(in->list);
	return in->up ? (in->pre ? 4 : 0) : (in->pre ? -4 * count : -4 * count + 4);
}

// Where writeback leaves the base register, counted from the first address.
static int32_t transferWriteback(const struct Inst* in) {
	int count = __builtin_popcount(in->list);
	return (in->up ? 4 * count : -4 * count) - transferStart(in);
}

// Whether a load or block load writes r15, and so is a jump.
static bool loadsPc(const struct Inst* in) {
	if (in->kind == I_MEM) {
		return in->load && in->rd == 15;
	}
	return in->kind == I_BLOCK && in->load && (!in->list || (in->list & 0x8000));
}

// The flags each condition code reads.
static uint8_t condReads(int cond) {
	switch (cond) {
	case 0x0:
	case 0x1:
		return F_Z;
	case 0x2:
	case 0x3:
		return F_C;
	case 0x4:
	case 0x5:
		return F_N;
	case 0x6:
	case 0x7:
		return F_V;
	case 0x8:
	case 0x9:
		return F_C | F_Z;
	case 0xA:
	case 0xB:
		return F_N | F_V;
	case 0xC:
	case 0xD:
		return F_N | F_Z | F_V;
	default:
		return 0;
	}
}

// Whether an operand's shifter passes C through or sets it, for the flag analysis.
static int shifterCarry(const struct Inst* in) {
	const struct Operand* op = &in->op2;
	if (op->isImm) {
		// A constant read at run time may be unrotated, which passes C through.
		return op->immRotated && !in->patchable ? CARRY_REG : CARRY_SAME;
	}
	if (op->byReg) {
		return CARRY_SAME;
	}
	if (op->type == SHIFT_LSL && (!op->amount || in->patchable)) {
		return CARRY_SAME;
	}
	return CARRY_REG;
}

// The flags an instruction reads, including its condition's.
static uint8_t flagReads(const struct Inst* in) {
	uint8_t reads = in->cond != COND_AL ? condReads(in->cond) : 0;
	switch (in->kind) {
	case I_ALU:
		if (in->op == ALU_ADC || in->op == ALU_SBC || in->op == ALU_RSC) {
			reads |= F_C;
		}
		if (!in->op2.isImm && !in->op2.byReg && in->op2.type == SHIFT_ROR && !in->op2.amount) {
			reads |= F_C;
		}
		if (in->op2.byReg && in->setFlags && isLogical(in->op)) {
			reads |= F_C;
		}
		if (aluWritesPc(in)) {
			reads = F_ALL;
		}
		break;
	case I_MEM:
		if (!in->op2.isImm && in->op2.type == SHIFT_ROR && !in->op2.amount) {
			reads |= F_C;
		}
		break;
	case I_MUL:
	case I_MULL:
	case I_BL1:
		break;
	default:
		reads = F_ALL;
		break;
	}
	return reads;
}

// The flags it is sure to write. A conditional instruction may not run, so it is sure of none.
static uint8_t flagWrites(const struct Inst* in) {
	if (in->cond != COND_AL || !in->setFlags) {
		return 0;
	}
	switch (in->kind) {
	case I_ALU:
		if (aluWritesPc(in)) {
			return 0;
		}
		if (!isLogical(in->op)) {
			return F_ALL;
		}
		return F_N | F_Z | (shifterCarry(in) == CARRY_REG ? F_C : 0);
	case I_MUL:
		return F_N | F_Z;
	default:
		return 0;
	}
}

// The flags a data-processing instruction may set when it runs: C for a logical one unless its
// operand is a plain register or an unrotated constant compiled in.
static inline uint8_t aluWrites(const struct Inst* in) {
	if (!isLogical(in->op)) {
		return F_ALL;
	}
	const struct Operand* op = &in->op2;
	bool keepsC = !in->patchable && (op->isImm ? !op->immRotated : !op->byReg && op->type == SHIFT_LSL && !op->amount);
	return F_N | F_Z | (keepsC ? 0 : F_C);
}

// What r15 reads as in an instruction: two instructions ahead.
static uint32_t pcRead(struct Compiler* c, const struct Inst* in) {
	return in->address + 8;
}

// A known register shifted left or right by a constant, or a constant.
static bool knownOperand(const struct Operand* op, uint16_t known, const uint32_t* value, uint32_t* out) {
	if (op->isImm) {
		*out = op->imm;
		return true;
	}
	if (op->byReg || !((known >> op->rm) & 1)) {
		return false;
	}
	if (op->type == SHIFT_LSL) {
		*out = value[op->rm] << op->amount;
		return true;
	}
	if (op->type == SHIFT_LSR && op->amount) {
		*out = value[op->rm] >> op->amount;
		return true;
	}
	return false;
}

// Whether a word is moved to or from the stack: such an access is done inline
static __attribute__((unused)) bool stackAccess(const struct Inst* in) { return in->rn == 13 && in->size == 4 && in->rd != 15; }

static enum MemKind memKind(const struct Inst* in) {
	return in->load ? in->size == 4 ? MEM_LOAD32 : MEM_LOAD8 : in->size == 4 ? MEM_STORE32 : MEM_STORE8;
}

// Whether the exact CPU may take over after it, which then has to find all the flags right
static bool mayLeave(const struct Inst* in) {
	return in->poly || in->kind == I_MEM || in->kind == I_BLOCK || cpuEndsBlock(in) || jitStepOnly(in);
}

// What a check before an instruction covers: up to the next check
static int ahead(const struct Compiler* c, int index) {
	int cost = 0;
	do {
		cost += jitCost(&c->insts[index]);
	} while (++index < c->count && !c->checkpoint[index]);
	return cost;
}

// A pass over the block before emitting: where the time is looked at, and which flags are live after each instruction,
// so that only those are computed
static void analyze(struct Compiler* c) {
	int cost = 0;
	for (int i = 0; i < c->count; ++i) {
		int const own = jitCost(&c->insts[i]);
		c->checkpoint[i] = c->careful || !i || cost + own > CHECK_SPAN;
		cost = c->checkpoint[i] ? own : cost + own;
	}
	uint8_t live = F_ALL;
	for (int i = c->count - 1; i >= 0; --i) {
		const struct Inst* in = &c->insts[i];
		live = mayLeave(in) ? F_ALL : live;
		c->liveAfter[i] = live;
		live = in->poly ? F_ALL : (uint8_t) (flagReads(in) | (live & ~flagWrites(in)));
		live = c->checkpoint[i] ? F_ALL : live;
	}
}

// Finds a loop waiting on memory: it goes from the block's start round to it again, through the last instruction. It
// stores nothing, loads only from fixed addresses in RAM or through a register it never changes, and each register and
// flag it reads is either set first that time round or never set. Each time round then goes like the one before, as
// long as nothing else runs. Returns whether it is one.
static bool idleLoop(struct Compiler* c) {
	const struct Inst* last = &c->insts[c->count - 1];
	uint32_t const start = c->insts[0].address;
	if (c->careful || c->block->polymorphic || c->block->patchable || last->kind != I_B || last->link || last->target != start) {
		return false;
	}
	uint16_t written = 0;
	uint8_t flagsWritten = 0;
	for (int i = 0; i < c->count - 1; ++i) {
		const struct Inst* in = &c->insts[i];
		if (in->kind == I_MEM || (in->kind == I_ALU && !isTest(in->op))) {
			written |= 1 << in->rd;
		}
		if (in->setFlags) {
			flagsWritten = F_ALL;
		}
	}
	uint16_t set = 0, known = 0;
	uint32_t value[16] = { 0 };
	uint8_t flagsSet = 0;
	for (int i = 0; i < c->count; ++i) {
		const struct Inst* in = &c->insts[i];
		uint8_t const reads = i == c->count - 1 ? (in->cond != COND_AL ? condReads(in->cond) : 0) : flagReads(in);
		if (reads & flagsWritten & ~flagsSet) {
			return false;
		}
		if (i == c->count - 1) {
			break;
		}
		uint16_t regs = 0;
		bool isKnown = false;
		uint32_t result = 0, operand;
		if (in->kind == I_ALU && in->rd != 15) {
			if (in->op != ALU_MOV && in->op != ALU_MVN) {
				regs |= 1 << in->rn;
			}
			if (!in->op2.isImm) {
				regs |= 1 << in->op2.rm;
				if (in->op2.byReg) {
					regs |= 1 << in->op2.rs;
				}
			}
			if (knownOperand(&in->op2, known, value, &operand)) {
				bool const base = known >> in->rn & 1;
				isKnown = in->op == ALU_MOV || (base && (in->op == ALU_ADD || in->op == ALU_SUB || in->op == ALU_ORR));
				result = in->op == ALU_MOV ? operand : in->op == ALU_ADD ? value[in->rn] + operand :
					in->op == ALU_SUB ? value[in->rn] - operand : value[in->rn] | operand;
			}
		} else if (in->kind == I_MEM && in->load && !in->writeback && in->pre && in->rd != 15) {
			if (!knownOperand(&in->op2, known, value, &operand)) {
				return false;
			}
			if (!in->op2.isImm) {
				regs |= 1 << in->op2.rm;
			}
			int32_t const offset = (int32_t) (in->up ? operand : -operand);
			if (in->rn == 15) {
				// (a constant next to the code, in RAM as that is)
				if (in->address + 8 + (uint32_t) offset >= TDO_RAM_SIZE) {
					return false;
				}
			} else {
				regs |= 1 << in->rn;
				if (known >> in->rn & 1) {
					if (value[in->rn] + (uint32_t) offset >= TDO_RAM_SIZE) {
						return false;
					}
				} else if (!(written >> in->rn & 1) && c->idleLoadCount < 4) {
					c->idleLoads[c->idleLoadCount].base = in->rn;
					c->idleLoads[c->idleLoadCount++].offset = offset;
				} else {
					return false;
				}
			}
		} else {
			return false;
		}
		if ((regs & 1 << 15) || (regs & written & ~set)) {
			return false;
		}
		if (in->kind == I_MEM || !isTest(in->op)) {
			known &= ~(1 << in->rd);
			if (in->cond == COND_AL) {
				set |= 1 << in->rd;
				known |= isKnown << in->rd;
				value[in->rd] = result;
			}
		}
		flagsSet |= flagWrites(in);
	}
	return true;
}

#endif
