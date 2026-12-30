/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The music CD player, laid out as arqSAT's: the tracks with their times, and what is playing. The drive gives CD
// audio as sectors of 2352 bytes. They go into a ring in the DRAM, eight at a time, and one of the sound DSP's
// channels goes round it by itself, left and right in turn.
//
// As in intro.c: no 16-bit types and no division by a constant.

typedef unsigned char uint8_t;
typedef unsigned int uint32_t;
typedef int int32_t;

#include "intro/player.h"

#define REG(a) (*(volatile uint32_t*) (a))
#define MADAM(r) REG(0x03300000 + (r))
#define CLIO(r) REG(0x03400000 + (r))
enum { FIELD = 0x800, VCNT = 0x34, FIFO_FLUSH = 0x300, DMA_ON = 0x304, DMA_OFF = 0x308 };
enum { DSP_RESET = 0x17E4, DSP_RUN = 0x17FC, DSP_CODE = 0x1800, DSP_INPUT = 0x3000 };
enum { MCTL = 8, DISPLAY_ON = 0x16000, PLAYER_BUS = 0x8000, DMA = 0x400, DMA_PLAYER_BUS = DMA + 23 * 16 };
enum { POLL = 0x540, COMMAND = 0x580, DATA = 0x5C0, POLL_STATUS = 0x10, POLL_DATA = 0x20 };
enum { DRIVE_DISC = 0x40, DRIVE_ERROR = 0x10, TRACK_DATA = 4 };

enum { SCREEN = 0x200000, LIST = 0x2F0000 };
enum { PAPER = 0x0866, INK = 0x7FFF, PALE = 0x4E73, ACCENT = 0x7F6C, BAR = 0x258F };
enum { LEFT = 16, COLUMNS = 48, ROW = 14, HEAD = 48, TRACKS = 72, SHOWN = 8, STATUS = 196, KEYS = 214 };

enum { RING = 0x100000, SECTOR = 2352, SECTORS = 64, CHUNK = 8, READY = 16, LOW = 3, SILENCE = 6 };
enum { PATIENCE = 180 };                   // fields without a sector, after which the drive has given up

enum {
	PAD_DOWN = 0x1000, PAD_UP = 0x800, PAD_RIGHT = 0x400, PAD_LEFT = 0x200, PAD_A = 0x100, PAD_B = 0x80, PAD_C = 0x40,
	PAD_PLAY = 0x20, PAD_STOP = 0x10, PAD_R = 8, PAD_L = 4,
};
enum { STOPPED, PLAYING, PAUSED };

extern const uint8_t font[];
extern void display(uint32_t list, uint32_t frame, uint32_t large);
extern void soundOff(void);

static struct {
	int32_t first, last;
	uint32_t start[101];                  // by track; the one after the last is where the music ends
	uint8_t data[101];
	int32_t chosen, top;
	int32_t state, sounding;
	uint32_t readAt, end;                 // sectors of the disc
	int32_t asked;                        // still to come of what was asked for; -1: only the answer
	int32_t write, play, held, silent;    // sectors of the ring
	int32_t waited;
	uint32_t shownSecond;
	int32_t shownTrack;
} cd;
static volatile uint32_t padOut[4], padIn[4];
static char line[COLUMNS];

static uint32_t divide(uint32_t n, uint32_t d, uint32_t* rest) {
	uint32_t q = 0;
	for (int i = 16; i >= 0; i--) {       // (n below d << 17)
		if (n >= d << i) {
			n -= d << i;
			q |= 1u << i;
		}
	}
	*rest = n;
	return q;
}

// --- The drive

// Sends a command and takes its answer; returns the drive's flags, the last byte of it, or 0 if none came
static uint32_t ask(uint32_t command, uint32_t second, uint32_t third, uint8_t* answer) {
	uint8_t spare[16];
	uint32_t field = CLIO(VCNT) & FIELD, value = 0;
	int32_t fields = 0, n = 0;
	answer = answer ? answer : spare;
	CLIO(COMMAND) = command;
	CLIO(COMMAND) = second;
	CLIO(COMMAND) = third;
	for (int i = 0; i < 4; i++) {
		CLIO(COMMAND) = command == 0x09 && !second && i < 2 ? (i ? SECTOR & 0xFF : SECTOR >> 8) : 0;
	}
	while (!(CLIO(POLL) & POLL_STATUS)) {
		if ((CLIO(VCNT) & FIELD) != field) {
			field ^= FIELD;
			if (++fields == PATIENCE) {
				return 0;
			}
		}
	}
	while (CLIO(POLL) & POLL_STATUS) {
		value = CLIO(COMMAND) & 0xFF;
		if (n < 16) {
			answer[n++] = (uint8_t) value;
		}
	}
	return value;
}

static uint32_t sectorAt(const uint8_t* msf) {
	uint32_t const at = (msf[0] * 60u + msf[1]) * 75 + msf[2];
	return at < 150 ? 0 : at - 150;
}

// The table of contents. Comes back with whether there is music
static int32_t contents(void) {
	uint8_t a[16];
	int32_t music = 0;
	if (ask(0x8B, 0, 0, a) & DRIVE_ERROR) {
		return 0;
	}
	cd.first = a[2];
	cd.last = a[3];
	if (cd.first < 1 || cd.last < cd.first || cd.last > 99) {
		return 0;
	}
	cd.start[cd.last + 1] = sectorAt(a + 4);
	for (int32_t t = cd.first; t <= cd.last; t++) {
		if (ask(0x8C, 0, (uint32_t) t, a) & DRIVE_ERROR) {
			return 0;
		}
		cd.data[t] = a[2] & TRACK_DATA;
		cd.start[t] = sectorAt(a + 5);
		if (!cd.data[t] && !music) {
			music = t;
		}
	}
	cd.chosen = music;
	return music;
}

static void request(void) {
	uint32_t const left = cd.end - cd.readAt;
	uint32_t const count = left < CHUNK ? left : CHUNK;
	// (volatile: a word, or the compiler takes its upper half alone, which an ARMv3 can't)
	uint32_t const at = *(volatile uint32_t*) &cd.readAt;
	CLIO(COMMAND) = 0x10;
	CLIO(COMMAND) = at >> 16;
	CLIO(COMMAND) = at >> 8 & 0xFF;
	CLIO(COMMAND) = at & 0xFF;
	CLIO(COMMAND) = 1;                    // (a sector's number, not minutes and seconds)
	CLIO(COMMAND) = 0;
	CLIO(COMMAND) = count;
	cd.asked = (int32_t) count;
	cd.waited = 0;
}

// --- The sound

static void ringOn(int32_t on) {
	if (cd.sounding != on) {
		cd.sounding = on;
		CLIO(DSP_INPUT) = on ? 0x7FFFu << 16 : 0;
		CLIO(on ? DMA_ON : DMA_OFF) = 1;
	}
}

static void halt(void) {
	soundOff();
	if (cd.asked) {
		ask(0x0B, 0, 0, 0);
	}
	cd.asked = cd.sounding = 0;
	cd.state = STOPPED;
}

static void start(int32_t track) {
	halt();
	int32_t last = track;
	while (last < cd.last && !cd.data[last + 1]) {
		last++;
	}
	cd.readAt = cd.start[track];
	cd.end = cd.start[last + 1];
	cd.write = cd.play = cd.held = cd.silent = 0;
	for (uint32_t i = 0; i < sizeof(playerCode); i += 4) {
		CLIO(DSP_CODE + i) = playerCode[i >> 2];
	}
	MADAM(DMA) = MADAM(DMA + 8) = RING;
	MADAM(DMA + 4) = MADAM(DMA + 12) = SECTORS * SECTOR - 4;
	CLIO(FIFO_FLUSH) = 1;
	CLIO(DSP_RESET) = 1;
	CLIO(DSP_RUN) = 1;
	cd.state = PLAYING;
}

static void sector(int32_t silent) {
	uint32_t* to = (uint32_t*) (RING + cd.write * SECTOR);
	for (uint32_t* const end = to + SECTOR / 4; to < end; to++) {
		uint32_t word = 0;
		if (!silent) {
			// (The disc has the low byte of each sample first)
			word = (CLIO(DATA) & 0xFF) << 16;
			word |= CLIO(DATA) << 24;
			word |= CLIO(DATA) & 0xFF;
			word |= (CLIO(DATA) & 0xFF) << 8;
		}
		*to = word;
	}
	cd.write = (cd.write + 1) & (SECTORS - 1);
	cd.held++;
}

// Everything that can't wait: called all the time
static void pump(void) {
	if (cd.state == STOPPED) {
		return;
	}
	if (cd.sounding) {
		uint32_t rest;
		int32_t const now = (int32_t) divide(MADAM(DMA) - RING, SECTOR, &rest);
		cd.held -= (now - cd.play) & (SECTORS - 1);
		cd.play = now;
	}
	uint32_t const poll = CLIO(POLL);
	if (cd.asked > 0 && poll & POLL_DATA) {
		sector(0);
		cd.readAt++;
		cd.waited = 0;
		cd.asked = cd.asked == 1 ? -1 : cd.asked - 1;
	} else if (cd.asked && poll & POLL_STATUS) {
		// (before all of it has come, it is an error's)
		int32_t const failed = cd.asked > 0;
		while (CLIO(POLL) & POLL_STATUS) {
			(void) CLIO(COMMAND);
		}
		cd.asked = 0;
		if (failed) {
			halt();
			return;
		}
	} else if (!cd.asked && cd.held <= SECTORS - CHUNK - 2) {
		if (cd.readAt < cd.end) {
			request();
		} else if (cd.silent < SILENCE) {
			sector(1);
			cd.silent++;
		}
	}
	if (cd.silent == SILENCE && cd.held <= LOW) {
		halt();
	} else if (cd.state == PLAYING) {
		// (Too little left: quiet until there is enough again)
		if (cd.held <= LOW) {
			ringOn(0);
		} else if (cd.held >= READY || cd.silent == SILENCE) {
			ringOn(1);
		}
	}
}

// The sector that is heard
static uint32_t heard(void) {
	uint32_t const at = cd.readAt + (uint32_t) cd.silent - (uint32_t) cd.held;
	return at < cd.end ? at : cd.end - 1;
}

static int32_t trackOf(uint32_t at) {
	int32_t t = cd.first;
	while (t < cd.last && at >= cd.start[t + 1]) {
		t++;
	}
	return t;
}

// --- The screen

static void clearLine(void) {
	for (int i = 0; i < COLUMNS; i++) {
		line[i] = ' ';
	}
}

static int32_t put(int32_t at, const char* s) {
	while (*s) {
		line[at++] = *s++;
	}
	return at;
}

static int32_t putNumber(int32_t at, uint32_t n, int32_t digits) {
	uint32_t rest;
	uint32_t const tens = divide(n, 10, &rest);
	if (tens || digits > 1) {
		at = putNumber(at, tens, digits - 1);
	}
	line[at] = (char) ('0' + rest);
	return at + 1;
}

static int32_t putTime(int32_t at, uint32_t sectors) {
	uint32_t rest;
	uint32_t const seconds = divide(sectors, 75, &rest), minutes = divide(seconds, 60, &rest);
	at = putNumber(at, minutes, 2);
	line[at] = ':';
	return putNumber(at + 1, rest, 2);
}

// The line's letters at y on a ground of their own, so that nothing has to be wiped first
static void showLine(int32_t y, uint32_t ink, uint32_t ground) {
	for (int32_t row = 0; row < ROW - 1; row++, y++) {
		volatile uint8_t* to = (volatile uint8_t*) (SCREEN + (y >> 1) * 1280 + (LEFT - 4) * 4 + (y & 1) * 2);
		int32_t const dots = row - 3;
		for (int32_t i = -4; i < COLUMNS * 6 + 2; i++, to += 4) {
			to[0] = (uint8_t) (ground >> 8);
			to[1] = (uint8_t) ground;
		}
		if (dots < 0 || dots > 6) {
			continue;
		}
		to -= (COLUMNS * 6 + 2) * 4;
		for (int32_t c = 0; c < COLUMNS; c++, to += 6 * 4) {
			uint32_t const bits = font[(line[c] - ' ') * 7 + dots];
			for (int32_t i = 0; i < 5; i++) {
				if (bits >> (4 - i) & 1) {
					to[i * 4] = (uint8_t) (ink >> 8);
					to[i * 4 + 1] = (uint8_t) ink;
				}
			}
		}
	}
	clearLine();
	pump();
}

static void showTracks(void) {
	int32_t const now = cd.state == STOPPED ? 0 : trackOf(heard());
	if (cd.chosen < cd.top) {
		cd.top = cd.chosen;
	} else if (cd.chosen >= cd.top + SHOWN) {
		cd.top = cd.chosen - SHOWN + 1;
	}
	for (int32_t i = 0; i < SHOWN; i++) {
		int32_t const t = cd.top + i;
		if (t <= cd.last) {
			if (t == now) {
				put(1, ">");
			}
			putNumber(put(3, "Track "), (uint32_t) t, 2);
			if (cd.data[t]) {
				put(COLUMNS - 5, "data");
			} else {
				putTime(COLUMNS - 6, cd.start[t + 1] - cd.start[t]);
			}
		}
		showLine(TRACKS + i * ROW, t <= cd.last && cd.data[t] ? PALE : INK, t == cd.chosen ? BAR : PAPER);
	}
	cd.shownTrack = now;
}

static void showStatus(void) {
	if (cd.state != STOPPED) {
		uint32_t rest;
		uint32_t const at = heard();
		int32_t const t = trackOf(at);
		uint32_t const from = at - cd.start[t];
		putTime(putNumber(put(1, cd.state == PLAYING ? "Playing track " : "Paused at track "), (uint32_t) t, 2) + 2, from);
		cd.shownSecond = divide(from, 75, &rest);
	}
	showLine(STATUS, INK, PAPER);
}

static void showAll(void) {
	for (volatile uint32_t* p = (volatile uint32_t*) SCREEN; p < (volatile uint32_t*) (SCREEN + 320 * 240 * 2); p++) {
		*p = PAPER * 0x10001;
	}
	clearLine();
	put(1, "arq3DO");
	showLine(HEAD - 24, ACCENT, PAPER);
	put(1, "Music CD");
	int32_t const count = cd.last - cd.first + 1;
	int32_t const at = put(putNumber(COLUMNS - (count < 10 ? 16 : 17), (uint32_t) count, 1), count == 1 ? " track" : " tracks");
	putTime(at + 2, cd.start[cd.last + 1] - cd.start[cd.first]);
	showLine(HEAD, INK, PAPER);
	put(1, "A play  B stop  C pause  L R track");
	showLine(KEYS, PALE, PAPER);
	showTracks();
	showStatus();
}

// --- The pad

static void padAsk(void) {
	MADAM(DMA_PLAYER_BUS) = (uint32_t) padIn;
	MADAM(DMA_PLAYER_BUS + 4) = sizeof(padIn) - 4;
	MADAM(DMA_PLAYER_BUS + 8) = (uint32_t) padOut;
	MADAM(MCTL) = DISPLAY_ON | PLAYER_BUS;
}

// The buttons of the first thing plugged in, if it is a pad
static uint32_t padHeld(void) {
	uint32_t const word = padIn[1];
	return word >> 29 == 4 ? word >> 16 & 0x1FFC : 0;
}

static void step(int32_t by) {
	int32_t t = cd.state == STOPPED ? cd.chosen : trackOf(heard());
	do {
		t += by;
	} while (t >= cd.first && t <= cd.last && cd.data[t]);
	if (t >= cd.first && t <= cd.last) {
		cd.chosen = t;
		if (cd.state != STOPPED) {
			start(t);
		}
	}
}

static void keys(uint32_t pressed) {
	if (pressed & PAD_UP && cd.chosen > cd.first) {
		cd.chosen--;
	}
	if (pressed & PAD_DOWN && cd.chosen < cd.last) {
		cd.chosen++;
	}
	if (pressed & (PAD_L | PAD_LEFT)) {
		step(-1);
	}
	if (pressed & (PAD_R | PAD_RIGHT)) {
		step(1);
	}
	if (pressed & (PAD_B | PAD_STOP)) {
		halt();
	} else if (pressed & (PAD_C | PAD_PLAY) && cd.state != STOPPED) {
		cd.state = cd.state == PLAYING ? PAUSED : PLAYING;
		if (cd.state == PAUSED) {
			ringOn(0);
		}
	} else if (pressed & (PAD_A | PAD_PLAY) && !cd.data[cd.chosen]) {
		start(cd.chosen);
	}
}

// Plays the disc in the drive until it is taken out (1). 0: there is no music on it
int32_t player(void) {
	if (!contents()) {
		return 0;
	}
	ask(0x09, 0, 0, 0);
	cd.state = STOPPED;
	cd.asked = cd.sounding = 0;
	cd.top = cd.first;
	display(LIST, SCREEN, 0);
	showAll();
	padAsk();
	uint32_t field = CLIO(VCNT) & FIELD, before = 0x1FFC, repeat = 0, look = 0;
	for (;;) {
		pump();
		if ((CLIO(VCNT) & FIELD) == field) {
			continue;
		}
		field ^= FIELD;
		uint32_t const held = padHeld();
		uint32_t pressed = held & ~before;
		// Up and down go on while they are held
		repeat = held & before & (PAD_UP | PAD_DOWN) ? repeat + 1 : 0;
		if (repeat >= 24 && !(repeat & 3)) {
			pressed |= held & (PAD_UP | PAD_DOWN);
		}
		before = held;
		padAsk();
		int32_t const state = cd.state;
		if (cd.asked && ++cd.waited == PATIENCE) {
			halt();
		}
		if (pressed) {
			keys(pressed);
		}
		if (++look >= 30 && !cd.asked) {
			look = 0;
			if (!(ask(0x82, 0, 0, 0) & DRIVE_DISC)) {
				halt();
				return 1;
			}
		}
		uint32_t rest;
		int32_t const now = cd.state == STOPPED ? 0 : trackOf(heard());
		if (pressed || now != cd.shownTrack) {
			showTracks();
		}
		if (pressed || state != cd.state || !now != (cd.shownSecond == ~0u)
				|| (now && divide(heard() - cd.start[now], 75, &rest) != cd.shownSecond)) {
			cd.shownSecond = ~0u;
			showStatus();
		}
	}
}
