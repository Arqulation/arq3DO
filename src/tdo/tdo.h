/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef TDO_H
#define TDO_H

// The 3DO Interactive Multiplayer: an ARM60, MADAM (memory, DMA, the cel engine, the matrix unit),
// CLIO (interrupts, timers, the expansion bus, the sound DSP) and AMY (the picture).
//
// One clock counts everything: the 25 MHz the chips run on, twice the ARM's. Nothing else decides when
// something happens, so the same inputs always give the same picture and sound.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arm.h"

struct Disc;

enum {
	TDO_CLOCK = 44100 * 568,      // 25.0488 MHz: a sample is 568 ticks, and a line of NTSC 1592
	TDO_DRAM_SIZE = 0x200000,
	TDO_VRAM_SIZE = 0x100000,
	TDO_RAM_SIZE = TDO_DRAM_SIZE + TDO_VRAM_SIZE,
	TDO_ROM_SIZE = 0x100000,
	TDO_NVRAM_SIZE = 0x8000,
	TDO_MAX_WIDTH = 384,
	TDO_MAX_HEIGHT = 288,
	TDO_SAMPLE_RATE = 44100,
	TDO_DSP_INPUTS = 13,
	TDO_MAX_SAMPLES = 1024,       // a field's, in stereo pairs
};

// CLIO's interrupts: the first 32 have a bit in its first pair of registers, the rest in the second.
enum TdoIrq {
	IRQ_VINT0 = 0,
	IRQ_VINT1 = 1,
	IRQ_EXPANSION = 2,
	IRQ_TIMER1 = 10,              // and timer 3 is 9, down to timer 15's 3
	IRQ_DSP = 11,
	IRQ_DSP_OUTPUT = 12,          // the four channels' next buffer has started
	IRQ_DSP_INPUT = 16,           // and the thirteen's
	IRQ_EXPANSION_DMA = 29,
	IRQ_SECOND = 31,              // one of the second set is waiting
	IRQ_PLAYER_BUS = 32,
};

// The pad's buttons, as the player bus carries them
enum {
	TDO_DOWN = 0x1000,
	TDO_UP = 0x0800,
	TDO_RIGHT = 0x0400,
	TDO_LEFT = 0x0200,
	TDO_A = 0x0100,
	TDO_B = 0x0080,
	TDO_C = 0x0040,
	TDO_PLAY = 0x0020,
	TDO_STOP = 0x0010,
	TDO_R = 0x0008,
	TDO_L = 0x0004,
};

struct TdoCpu {
	uint32_t r[16], cpsr, spsr;
	uint32_t bank[6][7];
	uint32_t bankSpsr[6];
	uint32_t prefetch[2];
	uint32_t mode;
	bool irqMasked, fiqMasked, fetchSeq;
	int64_t time;
	uint8_t idle;                 // the last cycle was an internal one
};

struct TdoClio {
	uint32_t vint[2];
	uint32_t cstat;
	uint32_t irq[2], irqEnable[2];
	uint32_t adbio;
	uint16_t timer[16], reload[16];
	uint64_t timerControl;
	uint32_t slack;
	uint32_t dmaEnable;
	uint32_t expansion;           // EXPCTL
	uint32_t transferCount;
	uint32_t select;              // the expansion device picked
	uint8_t poll;                 // the drive's interrupt enables
	uint32_t seed;
	uint32_t plain[0x100];        // the registers that only keep what is written, to 0x3FF
	int64_t timerAt;              // the first tick the timers haven't counted yet
};

struct TdoMadam {
	uint32_t msys, mctl;
	uint32_t regs[0x200];         // the registers that only keep what is written
	int64_t playerAt, expansionAt;
	uint32_t matrixControl, matrixStatus;
	int64_t matrixDone;          // when the matrix unit's process ends
};

// Whether the disc's program has drawn, or switched the DSP on, since the console last started: its system is up. (A state
// of version 1.0 doesn't say)
enum Program { PROGRAM_UNKNOWN, PROGRAM_AWAITED, PROGRAM_STARTED };

// The cel engine: what it keeps from one control block to the next
struct TdoCels {
	bool running;
	uint8_t program;              // enum Program
	uint32_t next;                // the control block to come
	uint32_t flags, pre0, pre1, pixc;
	int32_t x, y, hdx, hdy, vdx, vdy, hddx, hddy;
	uint16_t plut[32];
	int64_t cost;
};

struct TdoFifo {
	uint16_t data[8];
	uint8_t first, count;
};

struct TdoDsp {
	uint16_t code[0x200];
	uint16_t ei[0x100], mem[0x100], eo[0x100];  // what the ARM writes; the DSP's own; what the ARM reads
	struct TdoFifo fifo[TDO_DSP_INPUTS];
	uint16_t output[4];
	uint8_t outputHalf[4];
	uint16_t pc, stack[4], base[4];
	uint8_t depth;
	int32_t acc, clock;
	bool carry, zero, negative, over, exact;
	bool running, asleep, locked;
	uint16_t semaphore, semaphoreStatus;
	uint32_t noise;
	int64_t sampleAt;             // when the next sample is due, and the part of a tick past it
};

// One of the DSP's instructions, worked out for where the registers were when it ran last (dsp.c)
struct TdoDspOp {
	uint64_t base;
	uint16_t op, next;            // the instruction's first word, and where the next one is
	uint8_t kind, words;
	bool lookUp;                  // an operand's address is kept in memory
	int32_t times[2], in[2], shift, to;  // the operand that each part of the work takes, or below 0
};

// What the display list set for the lines being drawn
struct TdoVideo {
	uint16_t line;
	uint8_t field;                // 0: the even one
	int64_t lineAt;               // when the next line starts, and the ninths of a tick past it
	bool running;
	uint16_t left;                // lines until the list's next entry
	uint32_t next, control;
	uint32_t current, previous;   // the two frame buffer addresses
	uint16_t row;                 // of the frame buffer
	uint32_t display;             // the display control word
	uint32_t background;
	uint32_t clut[32];
	uint32_t sport[512];          // the VRAM's serial register, and its colour register
	uint32_t color;
};

struct TdoDrive {
	uint8_t command[7], commandLength;
	uint8_t status[16], statusLength, statusRead;
	bool statusReady;             // the command's answer can be read
	int64_t statusAt;
	uint8_t flags, error, speed;
	uint8_t changed;              // the ROM's check of the disc hasn't seen it yet
	uint8_t mediaChanged;
	uint16_t sectorSize;
	bool subcode;                 // 96 bytes of it after each sector
	int32_t lba;                  // the next sector to hand over
	int32_t head;                 // and the next one the head reads: those between are in the drive's buffer
	uint32_t sectors;             // left to hand over
	int64_t sectorAt;             // the head is past the next one
	int64_t handAt;               // the next one from the buffer can be handed over
	uint8_t data[2352 + 96];
	uint16_t dataLength, dataRead;
};

// What can be plugged in, and what the player does with it
enum TdoDeviceKind { TDO_PAD, TDO_MOUSE, TDO_GUN, TDO_STICK, TDO_PANEL };
enum { TDO_PORTS = 8 };
enum { TDO_MOUSE_LEFT = 0x80, TDO_MOUSE_MIDDLE = 0x40, TDO_MOUSE_RIGHT = 0x20, TDO_MOUSE_SHIFT = 0x10 };
// An arcade cabinet's panel: both players' start buttons and coin slots
enum { TDO_PANEL_COIN_1 = 0x20, TDO_PANEL_COIN_2 = 0x10, TDO_PANEL_START_2 = 0x04, TDO_PANEL_START_1 = 0x02, TDO_PANEL_SERVICE = 0x01 };
enum { TDO_GUN_TRIGGER = 0x80, TDO_GUN_SERVICE = 0x40, TDO_GUN_COIN = 0x20, TDO_GUN_START = 0x10, TDO_GUN_HOLSTER = 0x08 };
enum {
	TDO_STICK_FIRE = 0x8000, TDO_STICK_A = 0x4000, TDO_STICK_B = 0x2000, TDO_STICK_C = 0x1000,
	TDO_STICK_UP = 0x800, TDO_STICK_DOWN = 0x400, TDO_STICK_RIGHT = 0x200, TDO_STICK_LEFT = 0x100,
	TDO_STICK_PLAY = 0x80, TDO_STICK_STOP = 0x40, TDO_STICK_L = 0x20, TDO_STICK_R = 0x10,
};
struct TdoDevice {
	enum TdoDeviceKind kind;
	uint32_t buttons;             // TDO_UP and on, or the device's own above
	// Mouse: how far it moved and the console hasn't read yet. Gun: where in the picture it points, 0 to 65535.
	// Stick: 0 to 1023, from the left, from the bottom, and the throttle.
	int x, y, z;
	bool off;                     // (the gun points past the picture)
};

struct Tdo {
	// What a save state holds, to savedEnd
	int64_t now;
	struct TdoCpu cpu;
	struct TdoClio clio;
	struct TdoMadam madam;
	struct TdoCels cels;
	struct TdoDsp dsp;
	struct TdoVideo video;
	struct TdoDrive drive;
	bool overlay;                 // the ROM answers at address 0, until something is written there
	bool abort;                   // the CPU's access is refused: it takes a data abort
	bool reset;                   // the CPU starts again after this instruction
	bool bitten;                  // the watchdog resets everything
	bool plainRam;                // it doesn't, and the memory is set up as it is: 2 MB of DRAM, then the VRAM
	uint8_t nvram[TDO_NVRAM_SIZE];
	uint32_t ram[TDO_RAM_SIZE / 4];  // DRAM, then VRAM; words as the ARM sees them
	uint8_t savedEnd;

	// The rest is put back by whoever loads a state
	int64_t deadline;             // the CPU runs until then
	int64_t timersDue;            // when one of CLIO's timers next goes past 0
	struct {                      // the loop the CPU may be waiting in (cpu.c)
		uint32_t pc;
		bool changed, seen, off;
		struct TdoCpu cpu;
	} loop;
	// The recompiler (jit.h), or NULL; what its code keeps here; and how compiled code depends on each word of RAM
	struct Jit* jit;
	struct {
		void* stack;
		struct LookupEntry* lookup;
		struct Link* exitLink;
		struct Block* exitBlock;
		uint32_t exitPc, exitReason, late;
		uint32_t runs, headRuns;  // times the CPU got to run
		uint32_t idleMark, idleRuns;
		int32_t idleTicks;
	} host;
	uint8_t ramCode[TDO_RAM_SIZE / 4 + 16];
	struct TdoDspOp dspOps[0x200];  // by address; kind 0: not worked out
	uint16_t dspPool[0x400];      // numbers in it, for its block interpreter
	bool dspChanged;              // the DSP's program has, since those were worked out
	// How it differs from the real one, by the player's wish; all 0: not at all
	int faster;                   // the CPU's and the cel engine's clock, in quarters more (or less) than theirs
	int discRate, discSeek;       // the drive reads and seeks this many times as fast (0 too: 1)
	int gunAcross, gunDown;       // where a gun's shots land beside where it points, in dots and lines
	bool gunNtsc;                 // a PAL console's guns count as an NTSC one's
	bool unseen;                  // nobody will see this field: its picture isn't made
	struct TdoSharp* sharp;       // NULL: the picture is only the console's own
	struct DspJit* dspJit;        // its recompiler (dsp-jit.h), or NULL
	uint32_t rom[TDO_ROM_SIZE / 4], kanji[TDO_ROM_SIZE / 4];
	bool hasKanji;
	bool pal;
	struct Disc* disc;
	struct TdoDevice pads[TDO_PORTS];  // each plugged into the one before it
	int padCount;
	uint32_t picture[TDO_MAX_WIDTH * TDO_MAX_HEIGHT];
	int16_t samples[TDO_MAX_SAMPLES * 2];
	int sampleCount;
	uint32_t listLogged;          // (the display list last logged)
	// Given a line of text for each thing worth telling while testing; NULL: none
	void (*log)(const char* text);
};

// The picture at twice the width and height (cel2x.h), and what it is made of: by half words of memory
struct TdoSharp {
	uint16_t quad[TDO_RAM_SIZE / 2][4], was[TDO_RAM_SIZE / 2];
	bool touched[TDO_RAM_SIZE / 2];
	uint32_t list[TDO_RAM_SIZE / 2], count;   // the ones the cel being drawn has touched
	// Where the cel being drawn writes and reads: the half words of the screen's corner, if all it reaches is in one piece
	uint32_t writeAt, readAt;
	bool straight;
	uint32_t picture[TDO_MAX_WIDTH * TDO_MAX_HEIGHT * 4];
};
// Values kept in memory for the player (cheats.c)
enum { TDO_CHEATS = 256 };
struct TdoCheat { uint32_t address, value; int size; };
struct TdoCheats { struct TdoCheat all[TDO_CHEATS]; int count; };
void cheatsClear(struct TdoCheats* c);
bool cheatsAdd(struct TdoCheats* c, const char* code);   // false: it can't be read, and nothing of it is taken
void cheatsApply(struct Tdo* t, const struct TdoCheats* c);

void sharpSet(struct Tdo* t, bool on);
void sharpForget(struct Tdo* t, uint32_t from, uint32_t size);

// ---- tdo.c: the machine

// All time is counted in the CPU's ticks. With a faster CPU nothing changes for it: everything else takes more of them.
// (What takes the bus from it, too, so that it gets as much more done as its clock says)
static inline int64_t tdoTicks(const struct Tdo* t, int64_t ticks) { return ticks * (4 + t->faster) >> 2; }
void tdoPower(struct Tdo* t);     // the ROMs, disc and region set by then
void tdoRunField(struct Tdo* t);  // one field: 1/60 s, or 1/50
int tdoWidth(const struct Tdo* t);
int tdoHeight(const struct Tdo* t);
double tdoFieldRate(const struct Tdo* t);
size_t tdoStateSize(void);
void tdoSaveState(const struct Tdo* t, void* data);
// (The picture at twice the size keeps what it has for memory that is as it was: that is what running ahead wants.
// After going somewhere else entirely, sharpForget)
bool tdoLoadState(struct Tdo* t, const void* data, size_t size);
// Something else has the memory for so many ticks, and the CPU waits
static inline void tdoBus(struct Tdo* t, int ticks) { t->cpu.time += (ticks * (4 + t->faster) + 2) >> 2; }
void tdoLog(struct Tdo* t, const char* format, ...) __attribute__((format(printf, 2, 3)));

// The CPU's bus. Bytes are in big-endian order: byte 0 of a word is its top one.
uint32_t tdoRead(struct Tdo* t, uint32_t address);
void tdoWrite(struct Tdo* t, uint32_t address, uint32_t value, uint32_t mask);
// After overlay or MADAM's memory register changed
void tdoMemorySet(struct Tdo* t);
// Something is due at when: the CPU stops for it
static inline void tdoDue(struct Tdo* t, int64_t when) {
	if (when < t->deadline) {
		t->deadline = when;
	}
}
#define TDO_NEVER INT64_MAX
// DRAM and VRAM as DMA reaches them
static inline uint32_t* tdoRam(struct Tdo* t, uint32_t address) {
	address &= 0x3FFFFC;
	return &t->ram[(address >= TDO_RAM_SIZE ? address - TDO_VRAM_SIZE : address) >> 2];
}

// Written by something other than the CPU: the recompiler may have code from there
void jitWordWritten(struct Tdo* t, uint32_t offset);
void jitChanged(struct Tdo* t, uint32_t offset, uint32_t size);
void jitFlush(struct Tdo* t);
static inline void tdoPut(struct Tdo* t, uint32_t address, uint32_t value) {
	uint32_t* const word = tdoRam(t, address);
	*word = value;
	if (t->ramCode[word - t->ram]) {
		jitWordWritten(t, (uint32_t) (word - t->ram) * 4);
	}
}

// ---- cpu.c: the ARM60

void cpuReset(struct Tdo* t);
void cpuLoaded(struct Tdo* t);
void cpuRun(struct Tdo* t);       // until t->deadline

// ---- clio.c

void clioReset(struct Tdo* t, bool watchdog);
uint32_t clioRead(struct Tdo* t, uint32_t offset);
void clioWrite(struct Tdo* t, uint32_t offset, uint32_t value);
void clioIrq(struct Tdo* t, enum TdoIrq irq);
void clioTimers(struct Tdo* t);
void clioTimersCount(struct Tdo* t, int64_t now);
void clioTimersSet(struct Tdo* t);
static inline bool clioFiqLine(const struct Tdo* t) {
	return (t->clio.irq[0] & t->clio.irqEnable[0]) || (t->clio.irq[1] & t->clio.irqEnable[1]);
}
// The drive has an answer or data for the CPU (its interrupt), if the CPU asked to be told
void clioDrive(struct Tdo* t);

// ---- madam.c

void madamReset(struct Tdo* t);
uint32_t madamRead(struct Tdo* t, uint32_t offset);
void madamWrite(struct Tdo* t, uint32_t offset, uint32_t value);
void madamPlayerBus(struct Tdo* t);
void madamExpansion(struct Tdo* t);
void madamExpansionStart(struct Tdo* t);
enum { MADAM_DMA = 0x400, DMA_EXPANSION = 20, DMA_PLAYER_BUS = 23, DMA_DISPLAY = 24 };
// Draws for a while and moves the CPU's time on by what it took, as long as t->cels.running
void celStart(struct Tdo* t);
void celRun(struct Tdo* t);
static inline uint32_t* madamDma(struct Tdo* t, int channel) { return &t->madam.regs[(MADAM_DMA + channel * 16) / 4]; }

// ---- dsp.c: the sound

void dspReset(struct Tdo* t);
void dspSample(struct Tdo* t);
void dspForget(struct Tdo* t);       // its program may have changed    // the stereo sample that is due
void dspFlush(struct Tdo* t, uint32_t channels);
uint32_t dspRead(struct Tdo* t, uint32_t offset);
void dspWrite(struct Tdo* t, uint32_t offset, uint32_t value);

// ---- video.c

void videoReset(struct Tdo* t);
void videoLine(struct Tdo* t);    // the line that starts now
uint32_t videoSportRead(struct Tdo* t, uint32_t offset);
void videoSportWrite(struct Tdo* t, uint32_t offset, uint32_t value);

// ---- drive.c: the CD drive on the expansion bus

void driveReset(struct Tdo* t);
void driveStop(struct Tdo* t);
void driveDisc(struct Tdo* t, bool open);    // the disc was changed, or the tray opened
void driveCommand(struct Tdo* t, uint8_t value);
uint8_t driveStatus(struct Tdo* t);
uint8_t driveData(struct Tdo* t);
void driveRun(struct Tdo* t);     // what is due by now
static inline bool driveHasData(const struct Tdo* t) { return t->drive.dataRead < t->drive.dataLength; }
static inline int64_t driveNext(const struct Tdo* t) {
	const struct TdoDrive* const d = &t->drive;
	int64_t const next = d->sectorAt < d->handAt ? d->sectorAt : d->handAt;
	return d->statusAt < next ? d->statusAt : next;
}

// ---- roms.c

struct TdoRom {
	uint32_t crc;
	const char* key;              // the machine option's value for it
	const char* file;             // what it is usually called
	const char* name;
	bool pal, kanji, arcade;
};
extern const struct TdoRom tdoRoms[];
extern const int tdoRomCount;
// Which ROM this is, or -1; and it put in the machine
uint32_t tdoRomCrc(const uint8_t* data, size_t size);
int tdoRomFind(const uint8_t* data, size_t size);
// The arcade games' cabinets: two guns with their own coin slots, or two trackballs and a panel
enum TdoCabinet { TDO_CONSOLE, TDO_CABINET_GUNS, TDO_CABINET_BALLS };
enum TdoCabinet tdoCabinet(struct Disc* disc);
void tdoSetRom(uint32_t* rom, const uint8_t* data, size_t size);
void tdoOwnRom(uint32_t* rom, bool intro);    // arq3DO's own, which starts discs without a console's
void tdoOwnKanji(uint32_t* rom);              // and its second one, with the Japanese characters

#endif
