/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The block interpreter's operations, and the one function that runs them, laid out like arqGBA's. Included by backend.c.

// An operation: what runs it, and sixteen bytes in all on every CPU. Some are followed by slots that hold more.
union Op {
	struct {
		const void* run;
		union {
			struct { uint8_t a, b, c, d; };
			uint16_t total;           // a check's time
		};
		union {
			uint32_t imm;
			int32_t rel;              // how far on another operation is, in bytes
			struct {                  // a load's or store's: the offset, and the time to count before it
				int16_t offset;
				uint8_t time;
			};
		};
	};
	uint32_t data[4];
	void* pointer;
	uint64_t align[2];
};
_Static_assert(sizeof(union Op) == 16, "operations are 16 bytes");

// In enum AluOp's order
#define ALU_OPS(X) X(AND) X(EOR) X(SUB) X(RSB) X(ADD) X(ADC) X(SBC) X(RSC) X(TST) X(TEQ) X(CMP) X(CMN) X(ORR) X(MOV) X(BIC) X(MVN)
// The conditions, in their order
#define CONDITIONS(X) \
	X(EQ, !z) X(NE, z) X(CS, carry) X(CC, !carry) X(MI, (int32_t) n < 0) X(PL, (int32_t) n >= 0) X(VS, (int32_t) v < 0) X(VC, (int32_t) v >= 0) \
	X(HI, carry && z) X(LS, !carry || !z) X(GE, (int32_t) (n ^ v) >= 0) X(LT, (int32_t) (n ^ v) < 0) X(GT, z && (int32_t) (n ^ v) >= 0) X(LE, !z || (int32_t) (n ^ v) < 0)
// In enum MemKind's order
#define ACCESSES(X) X(LOAD32) X(LOAD8) X(STORE32) X(STORE8)
#define OTHERS(X) \
	X(MISS) X(EXACT) X(WAIT) X(CHECK) X(JUMP) X(JUMP_CHECK) X(SET) X(CARRY) X(M_SET) X(M_REG) X(LITERAL) \
	X(LSL) X(LSR) X(ASR) X(ROR) X(RRX) X(LSL_C) X(LSR_C) X(ASR_C) X(ROR_C) X(RRX_C) X(BY_REG) \
	X(MOV_LSL) X(MOV_LSR) X(MOV_ASR) X(MOV_LSL_S) X(MOV_LSR_S) X(MOV_ASR_S) X(ADD_LSL) \
	X(PATCH_IMM) X(PATCH_LSL) X(PATCH_OFFSET) X(ADDRESS) X(ADDRESS_I) X(ADDRESS_M) X(LDM) X(STM) X(MUL) X(MUL_S) X(MRS) \
	X(SLOW) X(GO) X(LINK) X(LEAVE) X(LEAVE_CHECK) X(LATE) X(FORM_WORD) X(FORM) X(MARK) X(HEAD) X(IDLE)

enum {
#define X(N) OP_##N, OP_##N##_S, OP_##N##_R, OP_##N##_RS, OP_##N##_M, OP_##N##_MS,
	ALU_OPS(X)
#undef X
#define X(N, passes) OP_SKIP_##N,
	CONDITIONS(X)
#undef X
	// Conditional jumps, and with the check they go to made too
#define X(N, passes) OP_BRANCH_##N, OP_BRANCH_##N##_CHECK,
	CONDITIONS(X)
#undef X
	// Each load and store: a base and a constant, a base and a register, and an address worked out before it. Each has a
	// second form that also makes the check after it, which is still there.
#define X(N) OP_##N##_I, OP_##N##_I_CHECK, OP_##N##_R, OP_##N##_R_CHECK, OP_##N##_A, OP_##N##_A_CHECK,
	ACCESSES(X)
#undef X
#define X(N) OP_##N,
	OTHERS(X)
#undef X
	OPS
};
// What an operation on data takes second: a constant, a register, or m, what an operation before it left
enum { FORM_IMM = 0, FORM_REG = 2, FORM_SHIFTED = 4 };
enum { ADDRESS_REG = 2, ADDRESS_READY = 4 };

#define RARE(x) __builtin_expect(!!(x), 0)
#define RELATIVE(op, by) ((const union Op*) (const void*) ((const uint8_t*) (op) + (int32_t) (by)))

static inline uint32_t opsRor(uint32_t value, uint32_t by) {
	by &= 31;
	return value >> by | value << (-by & 31);
}

// An LDM or STM within RAM: false, having done nothing, when the exact CPU has to run it. imm's lower half is the list, c the
// first word's place from the base and d where the base ends up from there, in words; b: whether it moves
static inline __attribute__((always_inline)) bool opsTransfer(struct Tdo* t, const union Op* op, bool load) {
	uint32_t* const r = t->cpu.r;
	uint32_t list = op->imm & 0xFFFF;
	uint32_t const count = (uint32_t) __builtin_popcount(list);
	uint32_t const first = r[op->a] + (uint32_t) ((int8_t) op->c * 4);
	uint32_t const at = first >> 2;
	if (at > (TDO_RAM_SIZE >> 2) - count) {
		return false;
	}
	uint32_t* const words = &t->ram[at];
	if (load) {
		for (uint32_t k = 0; list; list &= list - 1) {
			r[__builtin_ctz(list)] = words[k++];
		}
	} else {
		for (uint32_t k = 0; k < count; k++) {
			if (t->ramCode[at + k]) {
				return false;
			}
		}
		for (uint32_t k = 0; list; list &= list - 1) {
			words[k++] = r[__builtin_ctz(list)];
		}
	}
	if (op->b) {
		r[op->a] = first + (uint32_t) ((int8_t) op->d * 4);
	}
	return true;
}

// Runs operations from op until they leave, and says why (enum ExitReason). Without a machine it only tells where each kind is.
static __attribute__((noinline)) int opsRun(struct Tdo* t, const union Op* op, const void* const** table) {
	static const void* const labels[OPS] = {
#define X(N) &&N##_I, &&N##_IS, &&N##_R, &&N##_RS, &&N##_M, &&N##_MS,
		ALU_OPS(X)
#undef X
#define X(N, passes) &&SKIP_##N,
		CONDITIONS(X)
#undef X
#define X(N, passes) &&BRANCH_##N, &&BRANCH_##N##_CHECK,
		CONDITIONS(X)
#undef X
#define X(N) &&N##_AT_I, &&N##_AT_I_CHECK, &&N##_AT_R, &&N##_AT_R_CHECK, &&N##_AT_A, &&N##_AT_A_CHECK,
		ACCESSES(X)
#undef X
#define X(N) &&DO_##N,
		OTHERS(X)
#undef X
	};
	if (!t) {
		*table = labels;
		return 0;
	}
	struct TdoCpu* const cpu = &t->cpu;
	uint32_t* const r = cpu->r;
	int32_t now;                      // the time, counted from the deadline
	// The flags: N and V in bit 31, Z when z is 0, the carry 0 or 1
	uint32_t n, z, carry, v;
	// What a shift left; an access's address and where its base moves; where a jump goes
	uint32_t m = 0, address = 0, moved = 0, key = 0;

#define FLAGS_IN() (n = cpu->cpsr, z = ~cpu->cpsr & PSR_Z, carry = cpu->cpsr >> 29 & 1, v = cpu->cpsr << 3)
#define FLAGS_OUT() (cpu->cpsr = (cpu->cpsr & 0x0FFFFFFF) | (n & 0x80000000) | (uint32_t) !z << 30 | carry << 29 | (v >> 31) << 28)
#define SPILL() do { FLAGS_OUT(); cpu->time = t->deadline + now; } while (0)
#define FILL() do { now = (int32_t) (cpu->time - t->deadline); FLAGS_IN(); } while (0)
#define GO() goto *op->run
#define NEXT() do { ++op; GO(); } while (0)
	// Leaves unless the instructions up to the next check end before something is due
#define CHECK() if (RARE(now + op->total >= 0)) { op = RELATIVE(op, op->rel); GO(); }
	// The next operation, which is a check, made here
#define NEXT_CHECK() do { ++op; CHECK(); NEXT(); } while (0)
	FILL();
	GO();

	// Data processing: x and y, the result d
#define LOGIC_FLAGS() n = z = d
#define ADD_FLAGS() n = z = d; v = ~(x ^ y) & (x ^ d)
#define SUB_FLAGS() n = z = d; v = (x ^ y) & (x ^ d)
#define DO_AND(S) uint32_t const d = x & y; if (S) { LOGIC_FLAGS(); } r[op->a] = d
#define DO_EOR(S) uint32_t const d = x ^ y; if (S) { LOGIC_FLAGS(); } r[op->a] = d
#define DO_ORR(S) uint32_t const d = x | y; if (S) { LOGIC_FLAGS(); } r[op->a] = d
#define DO_BIC(S) uint32_t const d = x & ~y; if (S) { LOGIC_FLAGS(); } r[op->a] = d
#define DO_MOV(S) (void) x; uint32_t const d = y; if (S) { LOGIC_FLAGS(); } r[op->a] = d
#define DO_MVN(S) (void) x; uint32_t const d = ~y; if (S) { LOGIC_FLAGS(); } r[op->a] = d
#define DO_TST(S) uint32_t const d = x & y; LOGIC_FLAGS()
#define DO_TEQ(S) uint32_t const d = x ^ y; LOGIC_FLAGS()
#define DO_ADD(S) uint32_t const d = x + y; if (S) { ADD_FLAGS(); carry = d < x; } r[op->a] = d
#define DO_CMN(S) uint32_t const d = x + y; ADD_FLAGS(); carry = d < x
#define DO_SUB(S) uint32_t const d = x - y; if (S) { SUB_FLAGS(); carry = x >= y; } r[op->a] = d
#define DO_CMP(S) uint32_t const d = x - y; SUB_FLAGS(); carry = x >= y
#define DO_RSB(S) uint32_t const d = y - x; if (S) { n = z = d; v = (y ^ x) & (y ^ d); carry = y >= x; } r[op->a] = d
#define DO_ADC(S) uint64_t const w = (uint64_t) x + y + carry; uint32_t const d = (uint32_t) w; if (S) { ADD_FLAGS(); carry = (uint32_t) (w >> 32); } r[op->a] = d
#define DO_SBC(S) uint64_t const w = (uint64_t) x + (uint32_t) ~y + carry; uint32_t const d = (uint32_t) w; if (S) { SUB_FLAGS(); carry = (uint32_t) (w >> 32); } r[op->a] = d
#define DO_RSC(S) uint64_t const w = (uint64_t) y + (uint32_t) ~x + carry; uint32_t const d = (uint32_t) w; if (S) { n = z = d; v = (y ^ x) & (y ^ d); carry = (uint32_t) (w >> 32); } r[op->a] = d
#define X(N) \
	N##_I: { uint32_t const x = r[op->b], y = op->imm; DO_##N(0); } NEXT(); \
	N##_IS: { uint32_t const x = r[op->b], y = op->imm; DO_##N(1); } NEXT(); \
	N##_R: { uint32_t const x = r[op->b], y = r[op->c]; DO_##N(0); } NEXT(); \
	N##_RS: { uint32_t const x = r[op->b], y = r[op->c]; DO_##N(1); } NEXT(); \
	N##_M: { uint32_t const x = r[op->b], y = m; DO_##N(0); } NEXT(); \
	N##_MS: { uint32_t const x = r[op->b], y = m; DO_##N(1); } NEXT();
	ALU_OPS(X)
#undef X

	// A condition that fails goes past what it's on. The fetch counts either way.
#define X(N, passes) SKIP_##N: now += op->d; if (passes) { NEXT(); } op = RELATIVE(op, op->rel); GO();
	CONDITIONS(X)
#undef X
	// d and c: the time when it fails and when it jumps
#define X(N, passes) \
	BRANCH_##N: if (passes) { now += op->c; op = RELATIVE(op, op->rel); GO(); } now += op->d; NEXT(); \
	BRANCH_##N##_CHECK: if (passes) { now += op->c; op = RELATIVE(op, op->rel); CHECK(); NEXT(); } now += op->d; NEXT();
	CONDITIONS(X)
#undef X

	// Loads and stores in RAM. The rest, words at addresses between words and stores to words that code was made from are
	// the exact CPU's, which runs the whole instruction: nothing it changes is changed before. A word's address turned
	// round by two bits is its index, and past the end of RAM for one between words.
#define LOAD32(WHERE, AFTER) { \
		uint32_t const at = WHERE, word = at >> 2 | at << 30; \
		now += op->time; \
		if (RARE(word >= TDO_RAM_SIZE >> 2)) { \
			goto slow; \
		} \
		now += FIRST + IDLE; \
		AFTER(r[op->a] = t->ram[word]); \
	}
#define LOAD8(WHERE, AFTER) { \
		uint32_t const at = WHERE; \
		now += op->time; \
		if (RARE(at >= TDO_RAM_SIZE)) { \
			goto slow; \
		} \
		now += FIRST + IDLE; \
		AFTER(r[op->a] = t->ram[at >> 2] >> (24 - (at & 3) * 8) & 0xFF); \
	}
#define STORE32(WHERE, AFTER) { \
		uint32_t const at = WHERE, word = at >> 2 | at << 30; \
		now += op->time; \
		if (RARE(word >= TDO_RAM_SIZE >> 2) || RARE(t->ramCode[word])) { \
			goto slow; \
		} \
		now += FIRST; \
		AFTER(t->ram[word] = r[op->a]); \
	}
#define STORE8(WHERE, AFTER) { \
		uint32_t const at = WHERE; \
		now += op->time; \
		if (RARE(at >= TDO_RAM_SIZE) || RARE(t->ramCode[at >> 2])) { \
			goto slow; \
		} \
		now += FIRST; \
		unsigned const by = 24 - (at & 3) * 8; \
		uint32_t* const word = &t->ram[at >> 2]; \
		AFTER(*word = (*word & ~(0xFFu << by)) | (r[op->a] & 0xFF) << by); \
	}
#define AT_I (r[op->b] + (uint32_t) (int32_t) op->offset)
#define AT_R (r[op->b] + (r[op->c] << op->d))
#define THEN(DONE) DONE; NEXT()
#define THEN_CHECK(DONE) DONE; NEXT_CHECK()
	// (a stored base is stored as it was; a loaded one wins over the moved one)
#define MOVE_LOAD(DONE) if (op->d) { r[op->b] = moved; } DONE; NEXT()
#define MOVE_LOAD_CHECK(DONE) if (op->d) { r[op->b] = moved; } DONE; NEXT_CHECK()
#define MOVE_STORE(DONE) DONE; if (op->d) { r[op->b] = moved; } NEXT()
#define MOVE_STORE_CHECK(DONE) DONE; if (op->d) { r[op->b] = moved; } NEXT_CHECK()
#define EACH(N, MOVE) \
	N##_AT_I: N(AT_I, THEN) \
	N##_AT_I_CHECK: N(AT_I, THEN_CHECK) \
	N##_AT_R: N(AT_R, THEN) \
	N##_AT_R_CHECK: N(AT_R, THEN_CHECK) \
	N##_AT_A: N(address, MOVE) \
	N##_AT_A_CHECK: N(address, MOVE##_CHECK)
	EACH(LOAD32, MOVE_LOAD)
	EACH(LOAD8, MOVE_LOAD)
	EACH(STORE32, MOVE_STORE)
	EACH(STORE8, MOVE_STORE)

	// The time
DO_WAIT:
	now += op->rel;
	NEXT();
DO_CHECK:
	CHECK();
	NEXT();
DO_JUMP:
	now += op->d;
	op = RELATIVE(op, op->rel);
	GO();
	// To a check
DO_JUMP_CHECK:
	now += op->d;
	op = RELATIVE(op, op->rel);
	CHECK();
	NEXT();

	// Values
DO_SET:
	r[op->a] = op->imm;
	NEXT();
DO_CARRY:
	carry = op->imm;
	NEXT();
DO_M_SET:
	m = op->imm;
	NEXT();
DO_M_REG:
	m = r[op->a];
	NEXT();
	// A word in RAM at an address known when compiling
DO_LITERAL:
	now += op->d;
	r[op->a] = t->ram[op->imm];
	NEXT();

	// Shifts by a constant, 1 to 32 but for LSL and ROR (1 to 31), and with the carry they leave
#define SHIFTED(TO, COMPUTE) { uint32_t const x = r[op->b]; uint32_t const by = op->c; (void) by; TO = COMPUTE; } NEXT();
#define SHIFTED_C(TO, COMPUTE, CARRY) { uint32_t const x = r[op->b]; uint32_t const by = op->c; (void) by; TO = COMPUTE; carry = (CARRY) & 1; } NEXT();
#define BY_LSL (x << by)
#define BY_LSR ((uint32_t) ((uint64_t) x >> by))
#define BY_ASR ((uint32_t) ((int64_t) (int32_t) x >> by))
DO_LSL: SHIFTED(m, BY_LSL)
DO_LSR: SHIFTED(m, BY_LSR)
DO_ASR: SHIFTED(m, BY_ASR)
DO_ROR: SHIFTED(m, opsRor(x, by))
DO_RRX: SHIFTED(m, x >> 1 | carry << 31)
DO_LSL_C: SHIFTED_C(m, BY_LSL, x >> (32 - by))
DO_LSR_C: SHIFTED_C(m, BY_LSR, x >> (by - 1))
DO_ASR_C: SHIFTED_C(m, BY_ASR, x >> (by - 1))
DO_ROR_C: SHIFTED_C(m, opsRor(x, by), x >> (by - 1))
DO_RRX_C: SHIFTED_C(m, x >> 1 | carry << 31, x)
DO_MOV_LSL: SHIFTED(r[op->a], BY_LSL)
DO_MOV_LSR: SHIFTED(r[op->a], BY_LSR)
DO_MOV_ASR: SHIFTED(r[op->a], BY_ASR)
#define MOVED_C(COMPUTE, CARRY) { uint32_t const x = r[op->b]; uint32_t const by = op->c; uint32_t const d = COMPUTE; carry = (CARRY) & 1; n = z = d; r[op->a] = d; } NEXT();
DO_MOV_LSL_S: MOVED_C(BY_LSL, x >> (32 - by))
DO_MOV_LSR_S: MOVED_C(BY_LSR, x >> (by - 1))
DO_MOV_ASR_S: MOVED_C(BY_ASR, x >> (by - 1))
DO_ADD_LSL:
	r[op->a] = r[op->b] + (r[op->c] << op->d);
	NEXT();
	// m shifted by a register's low byte. An amount of zero keeps the carry. a: whether it is wanted
DO_BY_REG: {
	uint32_t const by = r[op->b] & 0xFF;
	if (by) {
		uint32_t out;
		switch (op->c) {
		case SHIFT_LSL:
			out = by <= 32 ? (uint32_t) ((uint64_t) m << by >> 32) & 1 : 0;
			m = by < 32 ? m << by : 0;
			break;
		case SHIFT_LSR:
			out = by <= 32 ? m >> (by - 1) & 1 : 0;
			m = by < 32 ? m >> by : 0;
			break;
		case SHIFT_ASR:
			out = by < 32 ? m >> (by - 1) & 1 : m >> 31;
			m = (uint32_t) ((int32_t) m >> (by < 32 ? by : 31));
			break;
		default:
			m = opsRor(m, by);
			out = m >> 31;
			break;
		}
		if (op->a) {
			carry = out;
		}
	}
	NEXT();
}

	// Operands the game rewrites, read from the instruction's word as they run
DO_PATCH_IMM: {
	uint32_t const word = t->ram[op->imm], by = word >> 7 & 30;
	m = opsRor(word & 0xFF, by);
	if (op->a && by) {
		carry = m >> 31;
	}
	NEXT();
}
DO_PATCH_LSL: {
	uint32_t const by = t->ram[op->imm] >> 7 & 31, x = r[op->b];
	m = x << by;
	if (op->a && by) {
		carry = x >> (32 - by) & 1;
	}
	NEXT();
}
DO_PATCH_OFFSET: {
	uint32_t const word = t->ram[op->imm];
	m = word >> 23 & 1 ? word & 0xFFF : -(word & 0xFFF);
	NEXT();
}

	// An access's address, and where its base moves to. d: the address is the base as it is; c: m is taken off it
DO_ADDRESS:
	address = op->imm;
	NEXT();
DO_ADDRESS_I: {
	uint32_t const base = r[op->b];
	moved = base + op->imm;
	address = op->d ? base : moved;
	NEXT();
}
DO_ADDRESS_M: {
	uint32_t const base = r[op->b];
	moved = op->c ? base - m : base + m;
	address = op->d ? base : moved;
	NEXT();
}
	// imm's upper half is the time to count before
DO_LDM:
	now += op->imm >> 16;
	if (RARE(!opsTransfer(t, op, true))) {
		goto slow;
	}
	now += FIRST + NEXT * (__builtin_popcount(op->imm & 0xFFFF) - 1) + IDLE;
	NEXT();
DO_STM:
	now += op->imm >> 16;
	if (RARE(!opsTransfer(t, op, false))) {
		goto slow;
	}
	now += FIRST + NEXT * (__builtin_popcount(op->imm & 0xFFFF) - 1);
	NEXT();

	// Multiplies: two bits of the multiplier (c) in each cycle, 16 at most. d and imm: whether something is added, the time before
#define MULTIPLY(S) { \
		uint32_t const by = r[op->c]; \
		int const cycles = (34 - __builtin_clz(by | 1)) & ~1; \
		now += (int32_t) (op->imm & 0xFFFF) + (cycles > 32 ? 32 : cycles); \
		uint32_t const d = r[op->b] * by + (op->imm >> 16 ? r[op->d] : 0); \
		if (S) { \
			LOGIC_FLAGS(); \
		} \
		r[op->a] = d; \
	} \
	NEXT();
DO_MUL: MULTIPLY(0)
DO_MUL_S: MULTIPLY(1)
DO_MRS:
	FLAGS_OUT();
	r[op->a] = op->b ? cpu->spsr : cpu->cpsr;
	NEXT();

	// The exact CPU runs an instruction, known by where the operation after this one is
DO_SLOW:
	now += op->rel;
slow:
	SPILL();
	op = jitHelperSlow(t, (uint8_t*) (uintptr_t) (op + 1));
	FILL();
	GO();
DO_EXACT:
	SPILL();
	return EXIT_EXACT;

	// To the address in a register: b, after an internal cycle; d, the time before
DO_GO: {
	bool const idle = op->b;
	key = r[op->a];
	now += op->d;
	if (RARE((key >> 2 | key << 30) >= (TDO_RAM_SIZE - 0x4000) >> 2)) {
		SPILL();
		op = jitHelperReload(t, key, idle);
		FILL();
		GO();
	}
	now += FIRST + NEXT - (idle ? LATE_ACCESS - LATE_IDLE : 0);
	const struct LookupEntry* const entry = &t->host.lookup[lookupHash(key)];
	if (RARE(entry->key != key)) {
		goto DO_MISS;
	}
	op = entry->entry;
	GO();
}
	// No block for it, or one that went away
DO_MISS:
	SPILL();
	t->host.exitPc = key;
	return EXIT_LOOKUP;
	// A jump that isn't linked yet; its struct Link is in the slot
DO_LINK: {
	struct Link* const link = op[1].pointer;
	SPILL();
	t->host.exitPc = link->targetKey;
	t->host.exitLink = link;
	return EXIT_LINK;
}
DO_LEAVE:
	SPILL();
	t->host.exitPc = op->imm;
	return EXIT_LOOKUP;
	// The block is in the slot
DO_LEAVE_CHECK:
	SPILL();
	t->host.exitPc = op->imm;
	t->host.exitBlock = op[1].pointer;
	return EXIT_CHECK;
	// Takes off again what an instruction made the next fetch cost, and says so
DO_LATE:
	now -= op->rel;
	t->host.late = op->imm;
	NEXT();

	// A word the game keeps rewriting: goes to the operations for the form it holds
DO_FORM_WORD:
	m = t->ram[op->imm];
	NEXT();
DO_FORM:
	if (!((m ^ op->imm) & op[1].data[0])) {
		op = RELATIVE(op, op[1].data[1]);
		GO();
	}
	op += 2;
	GO();

	// A waiting loop goes round again
DO_MARK:
	t->host.idleMark = op->imm;
	NEXT();
	// An idle loop's head: once in each run of the CPU it leaves for the run loop to look at it
DO_HEAD:
	if (t->host.runs != t->host.headRuns) {
		goto DO_LEAVE;
	}
	NEXT();
	// At a waiting loop's start: when the last time round came back the same way with nothing else run, the times round that
	// end before the next thing due are skipped at once. The slots are the loads through registers it doesn't change.
DO_IDLE: {
	int32_t const round = now - t->host.idleTicks;
	bool same = t->host.idleMark == op->imm && t->host.idleRuns == t->host.runs && round > 0 && now < 0;
	for (int i = 1; same && i <= op->a; i++) {
		same = r[op[i].data[0]] + op[i].data[1] < TDO_RAM_SIZE;
	}
	if (same) {
		now += ~now / round * round;
	}
	t->host.idleMark = 1;
	t->host.idleTicks = now;
	t->host.idleRuns = t->host.runs;
	op += 1 + op->a;
	GO();
}
}
