/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "tdo.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

void tdoLog(struct Tdo* t, const char* format, ...) {
	if (!t->log) {
		return;
	}
	char text[256];
	int const length = snprintf(text, sizeof(text), "%12lld %08x ", (long long) t->cpu.time, t->cpu.r[15] - 8);
	va_list args;
	va_start(args, format);
	vsnprintf(text + length, sizeof(text) - length, format, args);
	va_end(args);
	t->log(text);
}

// --- The memory map

enum {
	MAP_ROM = 0x03000000,
	MAP_NVRAM = 0x03140000,
	MAP_DIAGNOSTIC = 0x03180000,
	MAP_SPORT = 0x03200000,
	MAP_MADAM = 0x03300000,
	MAP_CLIO = 0x03400000,
	MAP_UNCLE = 0x0340C000,
};

// The console has two sets of 1 MB of DRAM and one of VRAM, and MADAM's memory register says how large it is
// to take each for: that is how the ROMs find out what is there. Set wrong, a set shows more than once, and the
// VRAM comes where the DRAM is said to end. NULL past the end.
static uint32_t* oddRam(struct Tdo* t, uint32_t address) {
	static const uint8_t sizes[4] = { 0, 1, 4, 16 };
	uint32_t const second = (uint32_t) sizes[t->madam.msys >> 5 & 3] << 20;
	uint32_t const dram = second + ((uint32_t) sizes[t->madam.msys >> 3 & 3] << 20);
	uint32_t const vram = (t->madam.msys & 7) << 20;
	if (address >= dram + vram) {
		return NULL;
	}
	uint32_t const set = address >= dram ? 2 : address >= second;
	return &t->ram[(set << 20 | ((address >= dram ? address - dram : address) & 0xFFFFC)) >> 2];
}

void tdoMemorySet(struct Tdo* t) { t->plainRam = !t->overlay && (t->madam.msys & 0x7F) == 0x29; }

uint32_t tdoRead(struct Tdo* t, uint32_t address) {
	if (t->overlay && address < TDO_DRAM_SIZE) {
		return t->rom[address % TDO_ROM_SIZE >> 2];
	}
	if (address < 0x01000000) {
		uint32_t* const word = oddRam(t, address);
		return word ? *word : 0;
	}
	switch (address >> 16) {
	case 0x0300: case 0x0301: case 0x0302: case 0x0303: case 0x0304: case 0x0305: case 0x0306: case 0x0307:
	case 0x0308: case 0x0309: case 0x030A: case 0x030B: case 0x030C: case 0x030D: case 0x030E: case 0x030F:
		// ADBIO's third output picks the second ROM, with the Japanese machines' characters
		return ((t->clio.adbio & 0x44) == 0x44 ? t->kanji : t->rom)[(address & (TDO_ROM_SIZE - 1)) >> 2];
	case 0x0314: case 0x0315: case 0x0316: case 0x0317:
		return t->nvram[address >> 2 & (TDO_NVRAM_SIZE - 1)];
	case 0x0318: case 0x0319: case 0x031A: case 0x031B:
		return 0;     // (nothing plugged into the diagnostic port)
	case MAP_SPORT >> 16:
		return videoSportRead(t, address & 0xFFFC);
	case MAP_MADAM >> 16:
		return madamRead(t, address & 0xFFFC);
	case MAP_CLIO >> 16:
		if ((address & 0xC000) == (MAP_UNCLE & 0xC000)) {
			return (address & 0xFFFC) == (MAP_UNCLE & 0xFFFF) ? 0x03800000 : 0;
		}
		return clioRead(t, address & 0x3FFC);
	}
	tdoLog(t, "read %08x: nothing there", address);
	return 0;
}

void tdoWrite(struct Tdo* t, uint32_t address, uint32_t value, uint32_t mask) {
	if (address < 0x01000000) {
		if (address < TDO_DRAM_SIZE) {
			t->overlay = false;
			tdoMemorySet(t);
		}
		uint32_t* const word = oddRam(t, address);
		if (word) {
			*word = (*word & ~mask) | (value & mask);
			jitChanged(t, (uint32_t) (word - t->ram) * 4, 4);
		}
		return;
	}
	switch (address >> 16) {
	case 0x0310: case 0x0311: case 0x0312: case 0x0313:
		return;       // (the encoder's set-up)
	case 0x0314: case 0x0315: case 0x0316: case 0x0317:
		if (mask & 0xFF) {
			t->nvram[address >> 2 & (TDO_NVRAM_SIZE - 1)] = (uint8_t) value;
		}
		return;
	case 0x0318: case 0x0319: case 0x031A: case 0x031B:
		return;
	case MAP_SPORT >> 16:
		videoSportWrite(t, address & 0xFFFC, value);
		return;
	case MAP_MADAM >> 16:
		madamWrite(t, address & 0xFFFC, value);
		return;
	case MAP_CLIO >> 16:
		if ((address & 0xC000) != (MAP_UNCLE & 0xC000)) {
			clioWrite(t, address & 0x3FFC, value);
		}
		return;
	}
	tdoLog(t, "write %08x = %08x: nothing there", address, value);
}

// --- Running

static void start(struct Tdo* t, bool watchdog) {
	t->overlay = true;
	t->bitten = t->reset = t->abort = false;
	t->cels.program = PROGRAM_AWAITED;
	clioReset(t, watchdog);
	madamReset(t);
	dspReset(t);
	videoReset(t);
	driveReset(t);
	cpuReset(t);
}

static void put(uint8_t* at, uint32_t v) {
	at[0] = (uint8_t) (v >> 24), at[1] = (uint8_t) (v >> 16), at[2] = (uint8_t) (v >> 8), at[3] = (uint8_t) v;
}

// The battery's memory with no files in it. The ROMs' own disc player formats it when it isn't, but games only find
// it unusable. It is a volume like a disc's: a label, then a list of blocks, of which the first holds nothing and
// the second is everything free.
static void formatNvram(uint8_t* nvram) {
	enum { LABEL = 0x84, HEAD = 0x14, FREE = LABEL + HEAD };
	memset(nvram, 0, TDO_NVRAM_SIZE);
	nvram[0] = 1;                                     // a label
	memset(nvram + 1, 0x5A, 5);
	nvram[6] = 2;                                     // its layout: linked blocks
	memcpy(nvram + 0x28, "nvram", 5);
	put(nvram + 0x48, 0xFFFFFFFF);                    // the volume's number
	put(nvram + 0x4C, 1);                             // bytes to a block, and blocks
	put(nvram + 0x50, TDO_NVRAM_SIZE);
	put(nvram + 0x54, 0xFFFFFFFE);                    // the root directory's number, and where it is
	put(nvram + 0x5C, 1);
	put(nvram + 0x64, LABEL);
	uint32_t const blocks[2][5] = {                   // what it is, the next and the last, its size, its head's
		{ 0x855A02B6, FREE, FREE, HEAD, HEAD },
		{ 0x7AA565BD, LABEL, LABEL, TDO_NVRAM_SIZE - FREE, HEAD },
	};
	for (int i = 0; i < 10; i++) {
		put(nvram + LABEL + i * 4, blocks[i / 5][i % 5]);
	}
}

void tdoPower(struct Tdo* t) {
	memset(t, 0, offsetof(struct Tdo, savedEnd));
	sharpForget(t, 0, TDO_RAM_SIZE);
	formatNvram(t->nvram);
	start(t, false);
}

// The watchdog's reset is the same, but for what is in memory
static void watchdogReset(struct Tdo* t) {
	tdoLog(t, "the watchdog resets the console");
	memset(t, 0, offsetof(struct Tdo, nvram));
	start(t, true);
}

static int64_t earlier(int64_t a, int64_t b) { return a < b ? a : b; }

void tdoRunField(struct Tdo* t) {
	uint8_t const field = t->video.field;
	t->sampleCount = 0;
	while (t->video.field == field) {
		int64_t due = earlier(t->video.lineAt, t->timersDue);
		due = earlier(due, earlier(t->madam.playerAt, t->madam.expansionAt));
		due = earlier(due, earlier(t->dsp.sampleAt, driveNext(t)));
		t->deadline = due;
		if (t->cpu.time < due) {
			cpuRun(t);
		}
		// What the CPU did may have made something due sooner
		t->now = due = t->deadline;
		if (due >= t->timersDue) {
			clioTimers(t);
		}
		if (due >= driveNext(t)) {
			driveRun(t);
		}
		if (due >= t->madam.expansionAt) {
			madamExpansion(t);
		}
		if (due >= t->madam.playerAt) {
			madamPlayerBus(t);
		}
		if (due >= t->dsp.sampleAt) {
			dspSample(t);
		}
		if (due >= t->video.lineAt) {
			videoLine(t);
		}
		if (t->bitten) {
			watchdogReset(t);
			break;
		}
	}
	clioTimersCount(t, t->now);
}

int tdoWidth(const struct Tdo* t) { return t->pal ? 384 : 320; }
int tdoHeight(const struct Tdo* t) { return t->pal ? 288 : 240; }

double tdoFieldRate(const struct Tdo* t) {
	return t->pal ? TDO_CLOCK / 1603.0 / 312.5 : TDO_CLOCK / 1592.0 / 262.5;
}

// --- Save states

enum { STATE_MAGIC = 0x33444F31 };

size_t tdoStateSize(void) { return 8 + offsetof(struct Tdo, savedEnd); }

void tdoSaveState(const struct Tdo* t, void* data) {
	uint32_t const head[2] = { STATE_MAGIC, offsetof(struct Tdo, savedEnd) };
	memcpy(data, head, 8);
	memcpy((uint8_t*) data + 8, t, offsetof(struct Tdo, savedEnd));
}

bool tdoLoadState(struct Tdo* t, const void* data, size_t size) {
	uint32_t head[2];
	if (size < tdoStateSize()) {
		return false;
	}
	memcpy(head, data, 8);
	if (head[0] != STATE_MAGIC || head[1] != offsetof(struct Tdo, savedEnd)) {
		return false;
	}
	memcpy(t, (const uint8_t*) data + 8, offsetof(struct Tdo, savedEnd));
	dspForget(t);
	// What a crafted state could leave out of range
	struct TdoDrive* const d = &t->drive;
	d->commandLength %= sizeof(d->command);
	d->statusLength = d->statusLength > sizeof(d->status) ? sizeof(d->status) : d->statusLength;
	d->statusRead = d->statusRead > d->statusLength ? d->statusLength : d->statusRead;
	d->sectorSize = d->sectorSize > 2352 || !d->sectorSize ? 2048 : d->sectorSize;
	d->dataLength = d->dataLength > sizeof(d->data) ? sizeof(d->data) : d->dataLength;
	d->dataRead = d->dataRead > d->dataLength ? d->dataLength : d->dataRead;
	d->speed = d->speed == 2 ? 2 : 1;
	t->clio.slack &= 0x7FF;
	t->clio.select &= 0xFF;
	t->video.field &= 1;
	t->video.line %= 625;
	struct TdoDsp* const s = &t->dsp;
	s->pc &= 0x1FF;
	s->depth &= 3;
	for (int i = 0; i < TDO_DSP_INPUTS; i++) {
		s->fifo[i].first &= 7;
		s->fifo[i].count = s->fifo[i].count > 8 ? 8 : s->fifo[i].count;
	}
	tdoMemorySet(t);
	// Everything due soon after now, and nothing long before it
	int64_t* const times[] = { &t->cpu.time, &t->clio.timerAt, &t->video.lineAt, &s->sampleAt, &t->madam.playerAt, &t->madam.expansionAt, &d->statusAt, &d->sectorAt, &d->handAt };
	if (t->now < 0 || t->now > INT64_MAX / 4) {
		t->now = 0;
	}
	for (unsigned i = 0; i < sizeof(times) / sizeof(*times); i++) {
		bool const canWait = i > 3;
		if (*times[i] < t->now - TDO_CLOCK) {
			*times[i] = t->now;
		} else if (*times[i] > t->now + TDO_CLOCK * 4LL) {
			*times[i] = canWait ? TDO_NEVER : t->now;
		}
	}
	if (t->madam.matrixDone > t->now + 1000) {
		t->madam.matrixDone = t->now;
	}
	clioTimersSet(t);
	cpuLoaded(t);
	return true;
}
