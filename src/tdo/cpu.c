/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The ARM60 at 12.5 MHz, in big-endian order. The CPU is Arqulators' (cpu/arm) as an ARMv3; here are its
// bus and what each access costs.
//
// The costs are in ticks of 25 MHz. What the display, the sound and the drive take of the bus comes
// on top (tdoBus), and while cels are drawn the CPU stands still.

#include "jit-internal.h"

#include <string.h>

enum { CYCLE = 2, COST_NEXT = 2, COST_OTHER = 5, COST_AFTER_IDLE = 3 };

// MADAM's register 0x0C sets how long the ROM and the slow devices take. A read of the byte-wide ROM is always four
// bytes long.
static int slowCost(struct Tdo* t, uint32_t address, bool seq, bool write) {
	uint32_t const slack = t->madam.regs[3];
	if (address < 0x03100000) {
		return 4 * ((int) (slack & 31) + 2) + 3;
	}
	if (address < 0x03200000) {
		return (int) (slack >> (address & 0x40000 ? 5 : 10) & 31) + 2 + 3;
	}
	if (address < 0x03300000) {
		return write ? 6 : 7;     // the VRAM's serial port
	}
	return !seq ? COST_OTHER : address < 0x03400000 ? 2 : 3;
}

static inline int cost(struct Tdo* t, uint32_t address, bool seq, bool write) {
	bool const idle = t->cpu.idle;
	t->cpu.idle = false;
	if (address < TDO_RAM_SIZE && !t->overlay) {
		return seq ? COST_NEXT : idle ? COST_AFTER_IDLE : COST_OTHER;
	}
	return slowCost(t, address, seq, write);
}

static inline uint32_t rotate(uint32_t v, unsigned by) { return by ? v >> by | v << (32 - by) : v; }

static inline uint32_t busRead(struct Tdo* t, uint32_t address, int size, bool seq) {
	t->cpu.time += cost(t, address, seq, false);
	uint32_t word;
	if (address < TDO_RAM_SIZE && t->plainRam) {
		word = t->ram[address >> 2];
	} else {
		t->loop.changed = true;
		word = tdoRead(t, address & ~3u);
	}
	// A word from an address between words comes rotated; a byte is the one the address names, the top one first
	return size == 4 ? rotate(word, (address & 3) * 8) : word >> (24 - (address & 3) * 8) & 0xFF;
}

static inline void busWrite(struct Tdo* t, uint32_t address, uint32_t value, int size, bool seq) {
	t->cpu.time += cost(t, address, seq, true);
	uint32_t mask = 0xFFFFFFFF;
	if (size == 1) {
		// The byte is on all four lanes
		value = (value & 0xFF) * 0x01010101;
		mask = 0xFF000000 >> (address & 3) * 8;
	}
	if (address < TDO_RAM_SIZE && t->plainRam) {
		uint32_t* const word = &t->ram[address >> 2];
		value = (*word & ~mask) | (value & mask);
		t->loop.changed |= value != *word;
		*word = value;
		if (t->ramCode[address >> 2]) {
			jitWordWritten(t, address & ~3u);
		}
		return;
	}
	t->loop.changed = true;
	tdoWrite(t, address & ~3u, value, mask);
}

static inline bool busAborted(struct Tdo* t) {
	bool const aborted = t->abort;
	t->abort = false;
	if (aborted) {
		tdoLog(t, "data abort");
	}
	return aborted;
}

static inline uint32_t busCode(struct Tdo* t, uint32_t address) {
	return address < TDO_RAM_SIZE && t->plainRam ? t->ram[address >> 2] : tdoRead(t, address & ~3u);
}

// For testing: -DTDO_WATCH=0x1234,0x5678 logs the registers as the CPU gets to these addresses, and with
// -DTDO_TRACE=FROM,TO,STEP also where it is every STEP ticks between those times
#ifdef TDO_WATCH
static void watch(struct Tdo* t, uint32_t address) {
#ifdef TDO_TRACE
	static int64_t const window[] = { TDO_TRACE };
	static int64_t next;
	if (t->cpu.time >= window[0] && t->cpu.time < window[1] && t->cpu.time >= next) {
		next = t->cpu.time + window[2];
		tdoLog(t, "watch trace %06x mode %02x lr %06x sp %06x", address, t->cpu.cpsr & 0xFF, t->cpu.r[14], t->cpu.r[13]);
	}
#endif
	static uint32_t const at[] = { TDO_WATCH };
	for (unsigned i = 0; i < sizeof(at) / sizeof(*at); i++) {
		if (address == at[i]) {
			uint32_t const* const r = t->cpu.r;
			tdoLog(t, "watch %06x line %d.%d: %x %x %x %x %x %x", address, t->video.field, t->video.line, r[0], r[1], r[2], r[3], r[4], r[5]);
		}
	}
}
#else
#define watch(t, address) ((void) 0)
#endif

static inline uint32_t busFetch(struct Tdo* t, uint32_t address) {
	watch(t, address);
	t->cpu.time += cost(t, address, t->cpu.fetchSeq, false);
	t->cpu.fetchSeq = true;
	return busCode(t, address);
}

// Waiting: a loop that comes round with every register as it was, having changed nothing in memory and touched no
// hardware, does the same again until something else happens. The turns that end before the next thing due are
// counted instead of run, so that nothing comes out differently. One try each time the CPU gets to run.
static void waiting(struct Tdo* t) {
	struct TdoCpu* const cpu = &t->cpu;
	if (!t->loop.seen) {
		t->loop.seen = true;
		t->loop.cpu = *cpu;
		return;
	}
	t->loop.off = true;
	int64_t const turn = cpu->time - t->loop.cpu.time, left = t->deadline - 1 - cpu->time;
	if (left >= turn && cpu->idle == t->loop.cpu.idle && !memcmp(cpu, &t->loop.cpu, offsetof(struct TdoCpu, time))) {
		cpu->time += left / turn * turn;
	}
}

static inline void jumped(struct Tdo* t, uint32_t pc) {
	if (t->loop.off) {
		return;
	}
	if (pc != t->loop.pc || t->loop.changed) {
		t->loop.pc = pc;
		t->loop.changed = t->loop.seen = false;
		return;
	}
	waiting(t);
}

// The instructions decoded last, each in the slot its address picks. A slot says what it was decoded from, so nothing
// has to clear it when the code changes. (cpuReset puts 1 in slot 0, where no instruction can be: an empty slot
// would pass for the one at 0.)
#define DECODED 4096
static struct Inst decoded[DECODED];

#define ARM(name) arm60_##name
#define ARM_V3 1
#define ARM_FIQ 1
#define ARM_CTX struct Tdo*
#define ARM_CPU_TYPE struct TdoCpu
#define ARM_CPU(t) (&(t)->cpu)
#define ARM_READ busRead
#define ARM_WRITE busWrite
#define ARM_FETCH(t, address, thumb) busFetch(t, address)
#define ARM_IDLE(t) ((void) ((t)->cpu.time += CYCLE, (t)->cpu.idle = true))
#define ARM_CODE16(t, address) 0
#define ARM_CODE32(t, address) busCode(t, address)
#define ARM_JUMPED(t, pc) jumped(t, pc)
#define ARM_FETCH_NEEDED(t, pc, thumb) true
#define ARM_BLOCK_ADDRESS(t, address) ((address) & ~3u)
#define ARM_IRQ_TAKEN(t, pc) ((void) 0)
#define ARM_DECODED(t, address) (&decoded[(address) >> 2 & (DECODED - 1)])
// CLIO's only line is the FIQ
#define ARM_IRQ_LINE(t) false
#define ARM_FIQ_LINE(t) clioFiqLine(t)
#define ARM_ABORTED(t) busAborted(t)
#define ARM_STEP_HOOK(t) ((void) 0)
#define ARM_STEP_TRAP(t, pc) ((void) 0)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "arm-psr.inc"
#include "arm-flags.inc"
#include "arm-decode.inc"
#include "arm-step.inc"
#include "arm-run.inc"
#pragma GCC diagnostic pop

void cpuReset(struct Tdo* t) {
	struct TdoCpu* const cpu = &t->cpu;
	memset(cpu, 0, sizeof(*cpu));
	decoded[0].address = 1;
	jitFlush(t);
	cpu->mode = MODE_SUPERVISOR;
	cpu->cpsr = MODE_SUPERVISOR | PSR_I | PSR_F;
	cpu->r[15] = 0;
	arm60_stepReload(t);
}

void cpuLoaded(struct Tdo* t) {
	arm60_Loaded(t);
	jitFlush(t);
}

// The ARM60's reset is an exception like the others: r14 has where it was
void cpuRestart(struct Tdo* t) {
	struct TdoCpu* const cpu = &t->cpu;
	if (!t->reset) {
		return;
	}
	t->reset = false;
	t->cels.program = PROGRAM_AWAITED;
	t->overlay = true;
	tdoMemorySet(t);
	tdoLog(t, "restart, for %02x", t->clio.cstat);
	uint32_t const from = cpu->r[15] - 4;
	arm60_stepException(t, MODE_SUPERVISOR, 0, from);
	cpu->cpsr |= PSR_F;
	cpu->irqMasked = cpu->fiqMasked = true;
}

void cpuStep(struct Tdo* t) {
	arm60_step(t);
	cpuRestart(t);
}

// For the recompiler
void cpuDecode(struct Inst* in, uint32_t address, uint32_t opcode) { arm60_decodeArm(in, address, opcode); }
bool cpuEndsBlock(const struct Inst* in) { return arm60_instEndsBlock(in); }
// Runs the instruction in RAM at an address, its fetch done and its condition met
void cpuExecute(struct Tdo* t, uint32_t address) {
	struct Inst* const in = ARM_DECODED(t, address);
	uint32_t const opcode = t->ram[address >> 2];
	if (in->address != address || in->opcode != opcode || in->thumb) {
		arm60_decodeArm(in, address, opcode);
	}
	arm60_stepExecute(t, in);
}
void cpuReload(struct Tdo* t) { arm60_stepReload(t); }
uint32_t cpuCode(struct Tdo* t, uint32_t address) { return busCode(t, address); }

void cpuRun(struct Tdo* t) {
	if (t->jit) {
		jitRunLoop(t);
		return;
	}
	t->loop.pc = 1;               // (nowhere)
	t->loop.off = t->loop.seen = false;
	while (t->cpu.time < t->deadline) {
		if (t->cels.running) {
			celRun(t);
		} else {
			cpuStep(t);
		}
	}
}
