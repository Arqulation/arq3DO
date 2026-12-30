/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The sound DSP's block interpreter: its recompiler's blocks (dsp-jit.c) as rows of operations that one function in C runs.
//
// An operation finds everything it reads and writes by how far it is into the machine: the DSP's memory, numbers from the
// program, which are kept in a pool there, and a place for what nobody wants. So one form of it does for all of them. The
// accumulator and the operands have the DSP's 20 bits at the top of 32, as in the other backends.

#include "../dsp-jit.h"

#include <stddef.h>
#include <string.h>

union DspOp {
	struct {
		const void* run;
		int32_t m[2], x, y, to;
		uint32_t n;
	};
	uint8_t size[32];
};
_Static_assert(sizeof(union DspOp) == 32, "operations are 32 bytes");

enum { POOL = sizeof(((struct Tdo*) 0)->dspPool) / 2, UNWANTED = 0, KEPT = 1, FIRST_NUMBER = 5 };  // (four are kept at most)
#define POOL_AT(i) ((int32_t) (offsetof(struct Tdo, dspPool) + (size_t) (i) * 2))
#define DSP_AT(field) ((int32_t) (offsetof(struct Tdo, dsp) + offsetof(struct TdoDsp, field)))

// The arithmetic: what it does to x and y, its carry and its overflow (in the top bit)
#define UNARY(X) \
	X(MOVE, x, 0, 0) \
	X(CARRY, x + (carry << 16), v < x, 0) \
	X(BORROW, x - ((carry ^ 1) << 16), carry || x >= 0x10000, 0) \
	X(INCREASE, x + 0x1000, 0, ~x & v) \
	X(DECREASE, x - 0x1000, 0, x & ~v) \
	X(NOT, ~x & TOP, 0, 0)
#define BINARY(X) \
	X(ADD, x + y, v < x, ~(x ^ y) & (x ^ v)) \
	X(SUBTRACT, x - y, x >= y, (x ^ y) & (x ^ v)) \
	X(AND, x & y, 0, 0) X(NAND, ~(x & y) & TOP, 0, 0) \
	X(OR, x | y, 0, 0) X(NOR, ~(x | y) & TOP, 0, 0) \
	X(XOR, x ^ y, 0, 0) X(XNOR, ~(x ^ y) & TOP, 0, 0)
// Where x and y come from: M memory, A the accumulator, P the product
#define SOURCES(X, ...) X(M, M, __VA_ARGS__) X(M, A, __VA_ARGS__) X(M, P, __VA_ARGS__) X(A, M, __VA_ARGS__) X(A, A, __VA_ARGS__) \
	X(A, P, __VA_ARGS__) X(P, M, __VA_ARGS__) X(P, A, __VA_ARGS__) X(P, P, __VA_ARGS__)
// A branch's conditions, by its bits 10 to 12, then those of the third kind
#define PAIRS(X) X(0, 1) X(1, OVER) X(2, NEGATIVE) X(3, NEGATIVE && OVER) X(4, 1) X(5, ZERO) X(6, carry) X(7, carry && ZERO)
#define SINGLES(X) X(0, NEGATIVE != OVER) X(1, NEGATIVE != OVER || ZERO) X(2, NEGATIVE == OVER) X(3, NEGATIVE == OVER && !ZERO) \
	X(4, carry && !ZERO) X(5, !carry || ZERO) X(6, EXACT) X(7, !EXACT)
#define OTHERS(X) X(MULTIPLY) X(MULTIPLY_ACC) X(LEFT) X(RIGHT) X(RIGHT_LOGICAL) X(HOLD) X(COPY) X(LOAD) X(STORE) X(BASE) \
	X(END) X(CALL) X(RETURN) X(ASLEEP)

enum {
#define X(N, ...) OP_##N##_M, OP_##N##_M_S, OP_##N##_A, OP_##N##_A_S, OP_##N##_P, OP_##N##_P_S,
	UNARY(X)
#undef X
	// 0 - y
	OP_NEGATE_M, OP_NEGATE_M_S, OP_NEGATE_A, OP_NEGATE_A_S, OP_NEGATE_P, OP_NEGATE_P_S,
#define EACH(A, B, N) OP_##N##_##A##B, OP_##N##_##A##B##_S,
#define X(N, ...) SOURCES(EACH, N)
	BINARY(X)
#undef X
#undef EACH
#define X(K, passes) OP_IF_##K, OP_UNLESS_##K,
	PAIRS(X)
#undef X
#define X(K, passes) OP_WHEN_##K,
	SINGLES(X)
#undef X
#define X(N) OP_##N,
	OTHERS(X)
#undef X
	OPS
};

static const void* const* opsTable;

// Runs the block, and those that follow it while they are there and there is time. Returns how many words that took. Without
// a machine it only tells where each kind is.
static __attribute__((noinline)) int dspOpsRun(struct Tdo* t, const struct DspBlock* block, int left, const void* const** table) {
	static const void* const labels[OPS] = {
#define X(N, ...) &&N##_M, &&N##_M_S, &&N##_A, &&N##_A_S, &&N##_P, &&N##_P_S,
		UNARY(X)
#undef X
		&&NEGATE_M, &&NEGATE_M_S, &&NEGATE_A, &&NEGATE_A_S, &&NEGATE_P, &&NEGATE_P_S,
#define EACH(A, B, N) &&N##_##A##B, &&N##_##A##B##_S,
#define X(N, ...) SOURCES(EACH, N)
		BINARY(X)
#undef X
#undef EACH
#define X(K, passes) &&IF_##K, &&UNLESS_##K,
		PAIRS(X)
#undef X
#define X(K, passes) &&WHEN_##K,
		SINGLES(X)
#undef X
#define X(N) &&DO_##N,
		OTHERS(X)
#undef X
	};
	if (!t) {
		*table = labels;
		return 0;
	}
	struct TdoDsp* const d = &t->dsp;
	uint8_t* const machine = (uint8_t*) t;
	const struct DspPlace* const places = t->dspJit->places;
	int const from = left;
	uint32_t const TOP = 0xFFFFF000;
	uint32_t acc = (uint32_t) d->acc << 12, product = 0, carry = d->carry;
	// The other flags as the last result that set them and its overflow
	uint32_t last = (uint32_t) d->negative << 31 | (uint32_t) !d->zero << 30 | (uint32_t) !d->exact << 12, over = (uint32_t) d->over << 31;
	uint32_t pc;
	const union DspOp* op = block->code;
	left -= block->words;

#define NEGATIVE (last >> 31)
#define OVER (over >> 31)
#define ZERO (!(last & 0xFFFF0000))
#define EXACT (!(last & 0xF000))
#define WORD(at) (*(uint16_t*) (void*) (machine + (at)))
#define M(at) ((uint32_t) WORD(at) << 16)
#define A(at) acc
#define P(at) product
#define GO() goto *op->run
#define NEXT() do { ++op; GO(); } while (0)
	GO();

#define SET_FLAGS(CARRY, OVERFLOW) uint32_t const c = CARRY; over = OVERFLOW; carry = c; last = v
#define RESULT() acc = v; WORD(op->to) = (uint16_t) (v >> 16)
#define EACH(N, FROM, DO, CARRY, OVERFLOW) \
	N##_##FROM: { uint32_t const x = FROM(op->x), v = DO; RESULT(); } NEXT(); \
	N##_##FROM##_S: { uint32_t const x = FROM(op->x), v = DO; SET_FLAGS(CARRY, OVERFLOW); RESULT(); } NEXT();
#define X(N, DO, CARRY, OVERFLOW) EACH(N, M, DO, CARRY, OVERFLOW) EACH(N, A, DO, CARRY, OVERFLOW) EACH(N, P, DO, CARRY, OVERFLOW)
	UNARY(X)
	X(NEGATE, 0 - x, 0, 0)
#undef X
#undef EACH
#define EACH(FROM_X, FROM_Y, N, DO, CARRY, OVERFLOW) \
	N##_##FROM_X##FROM_Y: { uint32_t const x = FROM_X(op->x), y = FROM_Y(op->y), v = DO; RESULT(); } NEXT(); \
	N##_##FROM_X##FROM_Y##_S: { uint32_t const x = FROM_X(op->x), y = FROM_Y(op->y), v = DO; SET_FLAGS(CARRY, OVERFLOW); RESULT(); } NEXT();
#define X(N, DO, CARRY, OVERFLOW) SOURCES(EACH, N, DO, CARRY, OVERFLOW)
	BINARY(X)
#undef X
#undef EACH

DO_MULTIPLY:
	product = (uint32_t) ((int16_t) WORD(op->m[0]) * (int16_t) WORD(op->m[1]) >> 11) << 12;
	NEXT();
DO_MULTIPLY_ACC:
	product = (uint32_t) ((int16_t) WORD(op->m[0]) * ((int32_t) acc >> 16) >> 11) << 12;
	NEXT();

	// The shifter, after the arithmetic
DO_LEFT:
	acc <<= op->n;
	WORD(op->to) = (uint16_t) (acc >> 16);
	NEXT();
DO_RIGHT:
	acc = (uint32_t) ((int32_t) acc >> op->n) & TOP;
	WORD(op->to) = (uint16_t) (acc >> 16);
	NEXT();
DO_RIGHT_LOGICAL:
	acc = acc >> op->n & TOP;
	WORD(op->to) = (uint16_t) (acc >> 16);
	NEXT();
	// Held at the largest or smallest
DO_HOLD:
	acc = !OVER ? acc : NEGATIVE ? 0x7FFFF000 : 0x80000000;
	WORD(op->to) = (uint16_t) (acc >> 16);
	NEXT();

DO_COPY:
	WORD(op->to) = WORD(op->x);
	NEXT();
	// What is more than memory
DO_LOAD:
	WORD(op->to) = dspLoadOther(t, op->n);
	NEXT();
DO_STORE:
	dspStoreOther(t, op->n, WORD(op->x));
	NEXT();
DO_BASE:
	memcpy(d->base, op->m, sizeof(d->base));
	NEXT();

	// The ends of blocks. m: where it goes on
#define X(K, passes) \
	IF_##K: pc = (uint32_t) op->m[(passes) ? 1 : 0]; goto on; \
	UNLESS_##K: pc = (uint32_t) op->m[(passes) ? 0 : 1]; goto on;
	PAIRS(X)
#undef X
#define X(K, passes) WHEN_##K: pc = (uint32_t) op->m[(passes) ? 1 : 0]; goto on;
	SINGLES(X)
#undef X
DO_CALL:
	d->stack[d->depth] = (uint16_t) op->m[0];
	d->depth = (d->depth + 1) & 3;
	pc = (uint32_t) op->m[1];
	goto on;
DO_RETURN:
	d->depth = (d->depth - 1) & 3;
	pc = d->stack[d->depth] & 0x1FF;
	goto on;
DO_END:
	pc = (uint32_t) op->m[0];
on: {
	const struct DspPlace* const at = &places[pc];
	uint64_t base;
	memcpy(&base, d->base, sizeof(base));
	for (int i = 0; i < at->count; i++) {
		if (at->blocks[i].base == base) {
			if (at->blocks[i].words > left) {
				break;
			}
			left -= at->blocks[i].words;
			op = at->blocks[i].code;
			GO();
		}
	}
	goto out;
}
DO_ASLEEP:
	d->asleep = true;
	pc = (uint32_t) op->m[0];
out:
	d->pc = (uint16_t) pc;
	d->acc = (int32_t) acc >> 12;
	d->carry = carry;
	d->over = OVER;
	d->negative = NEGATIVE;
	d->zero = ZERO;
	d->exact = EXACT;
	return from - left;
}

static union DspOp* emit(struct DspJit* jit, int kind) {
	union DspOp* const op = (union DspOp*) (void*) jit->e.p;
	jit->e.p += sizeof(*op);
	memset(op, 0, sizeof(*op));
	op->run = opsTable[kind];
	op->to = POOL_AT(UNWANTED);
	return op;
}

// Where an operand is
static int32_t place(struct DspJit* jit, int32_t at) {
	if (!(at & NUMBER)) {
		return DSP_AT(ei) + (at & 0x1FF) * 2;
	}
	uint16_t* const pool = jit->t->dspPool;
	int i = FIRST_NUMBER;
	while (i < jit->numbers && pool[i] != (uint16_t) at) {
		i++;
	}
	if (i >= jit->numbers) {
		pool[i] = (uint16_t) at;      // (backendCompile saw to the room)
		jit->numbers = i + 1;
	}
	return POOL_AT(i);
}

// Gives a result to where the instruction wants it: from is what makes it
static void storeResult(struct DspJit* jit, union DspOp* from, int32_t at) {
	unsigned const address = at & 0x3FF;
	if (!(at & OTHER)) {
		if (at & 0x100) {
			from->to = DSP_AT(ei) + (at & 0x1FF) * 2;
		}
	} else if (address >= AT_AUDLOCK && address < AT_OUTPUT + 4) {
		from->to = POOL_AT(KEPT);
		union DspOp* const op = emit(jit, OP_STORE);
		op->x = POOL_AT(KEPT);
		op->n = address;
	} else if (address >= 0x300) {
		from->to = DSP_AT(eo) + (int32_t) (address & 0xFF) * 2;
	}
}

static void arithmetic(struct DspJit* jit, const struct DspStep* s) {
	const struct TdoDspOp* const o = &s->o;
	uint32_t const code = o->op;
	unsigned const from[2] = { code >> 10 & 3, code >> 8 & 3 }, alu = code >> 4 & 15;
	unsigned const shift = o->shift >= 0 ? o->shift & 15 : code & 15;
	// In the order they are read, which only matters when reading one does more than read
	int32_t const at[4] = { o->times[0], o->times[1], o->in[0], o->in[1] };
	int32_t where[4] = { 0 };
	bool more = false;
	for (int i = 0; i < 4; i++) {
		more |= at[i] >= 0 && at[i] & OTHER;
	}
	for (int i = 0; i < 4; i++) {
		if (at[i] < 0) {
			continue;
		}
		if (!more || at[i] & NUMBER) {
			where[i] = place(jit, at[i]);
			continue;
		}
		union DspOp* const op = emit(jit, at[i] & OTHER ? OP_LOAD : OP_COPY);
		op->n = at[i] & 0x3FF;
		op->x = at[i] & OTHER ? 0 : place(jit, at[i]);
		op->to = where[i] = POOL_AT(KEPT + i);
	}
	if (at[0] >= 0) {
		union DspOp* const op = emit(jit, at[1] >= 0 ? OP_MULTIPLY : OP_MULTIPLY_ACC);
		op->m[0] = where[0];
		op->m[1] = where[1];
	}

	static const int16_t kinds[16] = { OP_MOVE_M, OP_NEGATE_M, OP_ADD_MM, OP_CARRY_M, OP_SUBTRACT_MM, OP_BORROW_M, OP_INCREASE_M, OP_DECREASE_M,
		OP_MOVE_M, OP_NOT_M, OP_AND_MM, OP_NAND_MM, OP_OR_MM, OP_NOR_MM, OP_XOR_MM, OP_XNOR_MM };
	int source[2];
	for (int i = 0; i < 2; i++) {
		source[i] = at[2 + i] >= 0 ? 0 : from[i] ? 2 : 1;
	}
	bool const binary = alu == 2 || alu == 4 || alu >= 10, flags = s->flags != FLAGS_NONE || shift == 7;
	int const form = binary ? source[0] * 3 + source[1] : source[alu == 1];
	union DspOp* op = emit(jit, kinds[alu] + form * 2 + flags);
	op->x = where[alu == 1 ? 3 : 2];
	op->y = where[3];
	if (shift & 8) {
		unsigned const n = dspShifts[(16 - shift) & 7];
		if (n) {
			op = emit(jit, alu < 8 ? OP_RIGHT : OP_RIGHT_LOGICAL);
			op->n = n;
		}
	} else if (shift == 7) {
		op = emit(jit, OP_HOLD);
	} else if (shift) {
		op = emit(jit, OP_LEFT);
		op->n = dspShifts[shift];
	}
	if (o->to >= 0) {
		storeResult(jit, op, o->to);
	}
}

static const void* opsCompile(struct DspJit* jit, const struct DspPlan* p) {
	uint8_t* const start = jit->e.p;
	// (an instruction takes 8 operations and 4 numbers at most)
	if (jit->e.end - start < (ptrdiff_t) sizeof(union DspOp) * (8 * p->count + 4) || jit->numbers + FIRST_NUMBER + 4 * p->count > POOL) {
		return NULL;
	}
	jit->numbers = jit->numbers ? jit->numbers : FIRST_NUMBER;  // (0 after a flush)
	const uint16_t* base = NULL;
	for (int i = 0; i < p->count; i++) {
		const struct DspStep* const s = &p->step[i];
		if (s->o.kind == ARITHMETIC) {
			arithmetic(jit, s);
		} else if (s->o.kind == MOVE) {
			int32_t const at = s->o.in[0];
			union DspOp* const op = emit(jit, at & OTHER ? OP_LOAD : OP_COPY);
			op->n = at & 0x3FF;
			op->x = at & OTHER ? 0 : place(jit, at);
			storeResult(jit, op, s->o.to);
		} else if (s->o.kind == CONTROL) {
			base = s->base;
		}
	}
	if (base) {
		memcpy(emit(jit, OP_BASE)->m, base, 8);
	}
	uint32_t const code = p->op;
	int const kind = p->end == END_CALL ? OP_CALL : p->end == END_RETURN ? OP_RETURN : p->end == END_ASLEEP ? OP_ASLEEP : p->end != END_IF ? OP_END :
		(code >> 13 & 3) == 3 ? OP_WHEN_0 + (int) (code >> 10 & 7) : OP_IF_0 + 2 * (int) (code >> 10 & 7) + ((code >> 13 & 3) == 2);
	union DspOp* const end = emit(jit, kind);
	end->m[0] = p->next;
	end->m[1] = p->to;
	return start;
}

static void opsInit(struct DspJit* jit) {
	const void* const* table;
	dspOpsRun(NULL, NULL, 0, &table);
	opsTable = table;
}

static int opsEnter(struct Tdo* t, const struct DspBlock* block, int left) { return dspOpsRun(t, block, left, NULL); }

const struct DspBackend dspOpsBackend = { opsInit, opsCompile, opsEnter };
