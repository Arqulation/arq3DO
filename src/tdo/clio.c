/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// CLIO: interrupts, the sixteen timers, the beam's position, the expansion bus the drive is on, and the way
// to the sound DSP (dsp.c).
//
// What the registers do is from MAME 0.289's notes and from what the consoles' own ROMs do with them; the
// comments say where something was worked out here.

#include "tdo.h"

#include <string.h>

enum {
	REG_REVISION = 0x00,
	REG_VINT0 = 0x08,
	REG_VINT1 = 0x0C,
	REG_CSTAT = 0x28,
	REG_WATCHDOG = 0x2C,
	REG_HCNT = 0x30,
	REG_VCNT = 0x34,
	REG_SEED = 0x38,
	REG_RANDOM = 0x3C,
	REG_IRQ0 = 0x40,              // set, then clear, as all the pairs are
	REG_IRQ0_ENABLE = 0x48,
	REG_IRQ1 = 0x60,
	REG_IRQ1_ENABLE = 0x68,
	REG_ADBIO = 0x84,
	REG_TIMERS = 0x100,           // to 0x17F: a counter and its reload, sixteen times
	REG_TIMER_CONTROL = 0x200,    // set and clear for timers 0-7, then for 8-15
	REG_SLACK = 0x220,
	REG_FIFO_FLUSH = 0x300,
	REG_DMA_SET = 0x304,
	REG_DMA_CLEAR = 0x308,
	REG_EXPANSION_SET = 0x400,
	REG_EXPANSION_CLEAR = 0x404,
	REG_TRANSFER_COUNT = 0x40C,
	REG_CHANGED = 0x410,          // two devices whose disc changed
	REG_SELECT = 0x500,           // to 0x53F, and so are the next three
	REG_POLL = 0x540,
	REG_COMMAND = 0x580,
	REG_DATA = 0x5C0,
};

// The expansion bus's control bits
// Why the ARM started, as the ROMs look for it (1 is the power switch)
enum { CSTAT_POWER = 0x01, CSTAT_WATCHDOG = 0x02, CSTAT_RESTART = 0x10, CSTAT_DISC_DONE = 0x20, CSTAT_DISC_CHECK = 0x40 };
enum { EXPANSION_ARM = 0x80, EXPANSION_BUSY = 0x400, EXPANSION_DMA = 0x800, EXPANSION_WRITABLE = 0xCA80 };
enum { DMA_ENABLE_EXPANSION = 1 << 20 };
// A device's poll register: three interrupt enables, and what they are for
enum { POLL_STATUS = 0x10, POLL_DATA = 0x20, POLL_RESET = 0x08, POLL_MEDIA = 0x80 };

enum { TIMER_ON = 1, TIMER_RELOAD = 2, TIMER_CASCADE = 4 };

// The timers' tick is the slack register's count and 64 more, at 25 MHz: the 336 the ROMs write there makes
// it 16 us exactly.
static int64_t tick(const struct Tdo* t) { return tdoTicks(t, t->clio.slack + 64); }

void clioReset(struct Tdo* t, bool watchdog) {
	t->clio.cstat = watchdog ? CSTAT_WATCHDOG : CSTAT_POWER;
	t->clio.vint[0] = t->clio.vint[1] = 0x7FF;
	t->clio.slack = 336;
	t->clio.expansion = EXPANSION_ARM;
	t->clio.timerAt = tick(t);
	t->timersDue = TDO_NEVER;
}

// The second set's requests are one of the first set's
static void second(struct Tdo* t) {
	if (t->clio.irq[1] & t->clio.irqEnable[1]) {
		t->clio.irq[0] |= 1u << IRQ_SECOND;
	} else {
		t->clio.irq[0] &= ~(1u << IRQ_SECOND);
	}
}

void clioIrq(struct Tdo* t, enum TdoIrq irq) {
	t->clio.irq[irq >> 5] |= 1u << (irq & 31);
	second(t);
}

// The ticks still to come before the one that takes a timer past 0: until then they only count down
static int64_t quietTicks(const struct TdoClio* c) {
	int64_t least = TDO_NEVER;
	for (int i = 0; i < 16; i++) {
		if ((c->timerControl >> i * 4 & (TIMER_ON | TIMER_CASCADE)) == TIMER_ON && c->timer[i] < least) {
			least = c->timer[i];
		}
	}
	return least;
}

// Counts the ticks up to now, but for one that takes a timer past 0 and those after it: that is for clioTimers
void clioTimersCount(struct Tdo* t, int64_t now) {
	struct TdoClio* const c = &t->clio;
	if (now < c->timerAt) {
		return;
	}
	int64_t const passed = (now - c->timerAt) / tick(t) + 1, quiet = quietTicks(c), count = passed < quiet ? passed : quiet;
	for (int i = 0; i < 16; i++) {
		if ((c->timerControl >> i * 4 & (TIMER_ON | TIMER_CASCADE)) == TIMER_ON) {
			c->timer[i] = (uint16_t) (c->timer[i] - count);
		}
	}
	c->timerAt += count * tick(t);
}

// Works out when a timer next goes past 0
void clioTimersSet(struct Tdo* t) {
	int64_t const quiet = quietTicks(&t->clio);
	t->timersDue = quiet == TDO_NEVER ? TDO_NEVER : t->clio.timerAt + quiet * tick(t);
	tdoDue(t, t->timersDue);
}

// The tick at t->timersDue
void clioTimers(struct Tdo* t) {
	struct TdoClio* const c = &t->clio;
	clioTimersCount(t, t->timersDue);
	bool carry = false;           // the timer before went past 0 in this tick
	for (int i = 0; i < 16; i++) {
		unsigned const control = c->timerControl >> i * 4 & 15;
		bool const counts = (control & TIMER_ON) && (!(control & TIMER_CASCADE) || carry);
		carry = false;
		if (!counts || c->timer[i]--) {
			continue;
		}
		carry = true;
		if (control & TIMER_RELOAD) {
			c->timer[i] = c->reload[i];
		} else {
			c->timerControl &= ~((uint64_t) TIMER_ON << i * 4);
		}
		// Only the odd ones have an interrupt
		if (i & 1) {
			clioIrq(t, IRQ_TIMER1 - (i >> 1));
		}
	}
	c->timerAt += tick(t);
	clioTimersSet(t);
}

// --- The expansion bus

// Only the drive is on the bus. Nobody answers for the other numbers, and the CPU's access ends in a data abort:
// the ROMs count the devices by catching it. 0x8F is everybody at once, which always answers.
static bool nobody(struct Tdo* t) {
	int const device = t->clio.select & 0x8F;
	t->abort |= device && device != 0x8F;
	return device;
}

static uint8_t poll(const struct Tdo* t) {
	return t->clio.poll | (t->drive.statusReady ? POLL_STATUS : 0) | (driveHasData(t) ? POLL_DATA : 0) |
		(t->drive.mediaChanged ? POLL_MEDIA : 0);
}

void clioDrive(struct Tdo* t) {
	if ((t->drive.statusReady && (t->clio.poll & 1)) || (driveHasData(t) && (t->clio.poll & 2))) {
		clioIrq(t, IRQ_EXPANSION);
	}
	if (driveHasData(t)) {
		madamExpansionStart(t);
	}
}

static void expansionDma(struct Tdo* t) {
	if ((t->clio.dmaEnable & DMA_ENABLE_EXPANSION) && (t->clio.expansion & EXPANSION_DMA)) {
		t->clio.expansion = (t->clio.expansion & ~EXPANSION_ARM) | EXPANSION_BUSY;
		madamExpansionStart(t);
	} else {
		t->clio.expansion = (t->clio.expansion & ~EXPANSION_BUSY) | EXPANSION_ARM;
		t->madam.expansionAt = TDO_NEVER;
	}
}

// --- Registers

static uint32_t changed(uint32_t old, uint32_t bits, bool clear) { return clear ? old & ~bits : old | bits; }

// A step of a 16-bit shift register, for the random numbers (what the chip's is isn't known)
static uint32_t shuffle(uint32_t v) {
	v = v ? v : 0x0FFF0FFF;
	v ^= v << 13;
	v ^= v >> 17;
	return v ^ v << 5;
}

uint32_t clioRead(struct Tdo* t, uint32_t offset) {
	struct TdoClio* const c = &t->clio;
	if (offset >= REG_TIMERS && offset < REG_TIMERS + 0x80) {
		int const i = (offset - REG_TIMERS) >> 3;
		clioTimersCount(t, t->cpu.time);
		return offset & 4 ? c->reload[i] : c->timer[i];
	}
	switch (offset >= REG_SELECT && offset < REG_DATA + 0x40 ? offset & ~0x3Fu : offset) {
	case REG_REVISION:
		return 0x02020000;
	case REG_CSTAT:
		return c->cstat;
	case REG_HCNT:
		return (uint32_t) (t->cpu.time > t->video.lineAt ? 0 : 1600 - (t->video.lineAt - t->cpu.time) * 4 / (4 + t->faster)) / 2;
	case REG_VCNT:
		return (uint32_t) t->video.field << 11 | t->video.line;
	case REG_SEED:
		return c->seed;
	case REG_RANDOM:
		return (c->seed = shuffle(c->seed)) & 0xFFFF;
	case REG_IRQ0: case REG_IRQ0 + 4:
		return c->irq[0];
	case REG_IRQ0_ENABLE: case REG_IRQ0_ENABLE + 4:
		// (The second set is always let through)
		return c->irqEnable[0] | 1u << IRQ_SECOND;
	case REG_IRQ1: case REG_IRQ1 + 4:
		return c->irq[1];
	case REG_IRQ1_ENABLE: case REG_IRQ1_ENABLE + 4:
		return c->irqEnable[1];
	case REG_ADBIO:
		return c->adbio;
	case REG_TIMER_CONTROL: case REG_TIMER_CONTROL + 4:
		return (uint32_t) c->timerControl;
	case REG_TIMER_CONTROL + 8: case REG_TIMER_CONTROL + 12:
		return (uint32_t) (c->timerControl >> 32);
	case REG_SLACK:
		return c->slack;
	case REG_DMA_SET: case REG_DMA_CLEAR:
		return c->dmaEnable;
	case REG_EXPANSION_SET: case REG_EXPANSION_CLEAR:
		return c->expansion;
	case REG_TRANSFER_COUNT:
		return c->transferCount;
	case REG_CHANGED: {
		// The ROM's check of the disc reads these first: which device it is for
		uint32_t const changed = t->drive.changed ? 0x4000 : 0;
		t->drive.changed = false;
		return changed;
	}
	case REG_CHANGED + 4:
		return 0;
	case REG_SELECT:
		return c->select;
	case REG_POLL:
		return nobody(t) ? 0 : poll(t);
	case REG_COMMAND:
		return nobody(t) ? 0 : driveStatus(t);
	case REG_DATA:
		return nobody(t) ? 0 : driveData(t);
	}
	if (offset >= 0x17D0 && offset < 0x4000) {
		return dspRead(t, offset);
	}
	if (offset < sizeof(c->plain)) {
		return c->plain[offset >> 2];
	}
	tdoLog(t, "clio read %04x", offset);
	return 0;
}

void clioWrite(struct Tdo* t, uint32_t offset, uint32_t value) {
	struct TdoClio* const c = &t->clio;
	bool const clear = offset & 4;
	if (offset >= REG_TIMERS && offset < REG_TIMERS + 0x80) {
		int const i = (offset - REG_TIMERS) >> 3;
		clioTimersCount(t, t->cpu.time);
		*(offset & 4 ? &c->reload[i] : &c->timer[i]) = (uint16_t) value;
		clioTimersSet(t);
		return;
	}
	switch (offset >= REG_SELECT && offset < REG_DATA + 0x40 ? offset & ~0x3Fu : offset) {
	case REG_VINT0: case REG_VINT1:
		tdoLog(t, "vint%d = %08x", offset == REG_VINT1, value);
		c->vint[offset == REG_VINT1] = value;
		return;
	case REG_CSTAT:
		// Why the last reset was; a 0 written takes a cause away. Bit 4 starts the ARM again from the ROM, with
		// everything in memory as it was, and with bit 5 that is for a changed disc: a driver that sees one asks for
		// this, and the ROM's check of the disc returns to it.
		c->cstat &= value & (CSTAT_POWER | CSTAT_WATCHDOG | CSTAT_DISC_CHECK);
		if (value & CSTAT_RESTART) {
			c->cstat |= value & CSTAT_DISC_DONE ? CSTAT_DISC_CHECK : 0;
			// ADBIO's lines are let go: the ROM goes on in its own addresses at once, even when the second ROM was picked
			c->adbio = 0;
			t->reset = true;
		}
		return;
	case REG_WATCHDOG:
		return;
	case REG_SEED:
		c->seed = value & 0x0FFF0FFF;
		return;
	case REG_IRQ0: case REG_IRQ0 + 4:
		c->irq[0] = changed(c->irq[0], value, clear);
		break;
	case REG_IRQ0_ENABLE: case REG_IRQ0_ENABLE + 4:
		c->irqEnable[0] = changed(c->irqEnable[0], value, clear);
		break;
	case REG_IRQ1: case REG_IRQ1 + 4:
		c->irq[1] = changed(c->irq[1], value, clear);
		break;
	case REG_IRQ1_ENABLE: case REG_IRQ1_ENABLE + 4:
		c->irqEnable[1] = changed(c->irqEnable[1], value, clear);
		break;
	case REG_ADBIO:
		// The top half of the byte says which of the bottom half's lines CLIO drives
		c->adbio = value & 0xFF;
		// Line 3 driven high makes the watchdog bite, which resets everything: the ROMs do so for a new disc
		if ((value & 0x88) == 0x88) {
			t->bitten = true;
			tdoDue(t, t->cpu.time);
		}
		return;
	case REG_TIMER_CONTROL: case REG_TIMER_CONTROL + 4: case REG_TIMER_CONTROL + 8: case REG_TIMER_CONTROL + 12: {
		uint64_t const bits = (uint64_t) value << (offset & 8 ? 32 : 0);
		clioTimersCount(t, t->cpu.time);
		c->timerControl = clear ? c->timerControl & ~bits : c->timerControl | bits;
		clioTimersSet(t);
		return;
	}
	case REG_SLACK:
		tdoLog(t, "slack = %u", value);
		clioTimersCount(t, t->cpu.time);
		c->slack = value & 0x7FF;
		clioTimersSet(t);
		return;
	case REG_FIFO_FLUSH:
		dspFlush(t, value);
		return;
	case REG_DMA_SET: case REG_DMA_CLEAR:
		// (The clear is the one with bit 2 clear here)
		c->dmaEnable = changed(c->dmaEnable, value, offset == REG_DMA_CLEAR);
		expansionDma(t);
		return;
	case REG_EXPANSION_SET: case REG_EXPANSION_CLEAR:
		c->expansion = changed(c->expansion, value & EXPANSION_WRITABLE, clear);
		expansionDma(t);
		return;
	case REG_TRANSFER_COUNT:
		c->transferCount = value;
		return;
	case REG_SELECT:
		c->select = value & 0xFF;
		return;
	case REG_POLL:
		if (!nobody(t)) {
			c->poll = value & 0x07;
			if (value & POLL_RESET) {
				driveStop(t);
			}
			if (value & POLL_MEDIA) {
				t->drive.mediaChanged = false;
			}
			clioDrive(t);
		}
		return;
	case REG_COMMAND:
		if (!nobody(t)) {
			driveCommand(t, (uint8_t) value);
		}
		return;
	default:
		if (offset < sizeof(c->plain)) {
			c->plain[offset >> 2] = value;
		} else if (offset >= 0x17D0 && offset < 0x4000) {
			dspWrite(t, offset, value);
		} else {
			tdoLog(t, "clio write %04x = %08x", offset, value);
		}
		return;
	}
	second(t);
}
