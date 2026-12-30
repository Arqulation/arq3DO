/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The intro, in the manner of arqPSX's and arqSAT's: ARQ and 3DO in Chakra Petch (SIL Open Font License 1.1)
// fade in on two golden plates that turn in together, as a cluster of voices slides into a wide C major chord.
// Then "Open BIOS" comes in from left to right between two plucked notes, and all of it dies away. The plates
// are what the cel engine draws best: one pixel each, stretched to four corners. The sound DSP works the voices
// out by itself. Letters, notes and the DSP's program are from intro/make.py.
//
// The disc loads meanwhile: whatever waits or copies calls introTick, which does something once a field. After
// the intro, or in its place, that is what shows the disc's title picture. Without a disc that starts there is a
// message instead, under the same plates and letters.
//
// The ARM60 has no halfwords and no long multiplies, so there are no 16-bit types here, and no division by
// a constant: tools/mkbios.sh looks for them.

typedef unsigned char uint8_t;
typedef unsigned int uint32_t;
typedef int int32_t;

#include "intro/data.h"

#define REG(a) (*(volatile uint32_t*) (a))
#define MADAM(r) REG(0x03300000 + (r))
#define CLIO(r) REG(0x03400000 + (r))
enum { FIELD = 0x800 };                    // in CLIO's line counter
enum { VCNT = 0x34, FIFO_FLUSH = 0x300, DMA_ON = 0x304, DMA_OFF = 0x308 };
enum { DSP_RESET = 0x17E4, DSP_RUN = 0x17FC, DSP_CODE = 0x1800, DSP_INPUT = 0x3000 };
enum { CEL_START = 0x100, CEL_CONTROL = 0x110, CEL_PITCH = 0x130, CEL_CLIP = 0x134, CEL_FROM = 0x138, CEL_TO = 0x13C };
enum { DMA = 0x400, LIST = 0x580, CEL_NEXT = 0x5A4 };

// The VRAM meanwhile (bios.s clears it before and after)
enum { BUFFERS = 3, FRAME0 = 0x200000, FRAME_BYTES = 384 * 288 * 2, ECHO = 0x2C8000, LISTS = 0x2F0000, LIST_BYTES = 0x400, LIST_COLOURS = 0x34 };
enum { TITLE_LIST = LISTS + BUFFERS * LIST_BYTES };

enum { FRAMES = 480, FADE_IN = 6, SHOWN = 180, REVEAL = 195, FADE_OUT = 390, HIDDEN = 438 };
enum { TITLE_FADE = 32 };
// The letters white, "Open BIOS" a warm grey, a band of eight pixels every BAND_FRAMES / 2, each brightening over
// BAND_FADE
enum { SUB_COLOUR = 0xC8C0B0, BAND_FRAMES = 5, BAND_FADE = 8 };
// ARQ comes down and 3DO up as they fade in, DRIFT pixels each. The plates start turned SHAPE_SWING degrees, larger by
// GROW of 128 and MOVE out toward opposite corners. Where they overlap they add up to a band as high as the letters,
// which is brighter by BLOOM of 128 as the chord arrives, and settles
enum { DRIFT = 36, GROW = 32, MOVE_X = 18, MOVE_Y = 22, BLOOM = 44, BLOOM_FRAMES = 24 };
enum { UPPER = 0x6A5220, LOWER = 0x56421A, BOTH = UPPER + LOWER };
enum { TOP = 74, MIDDLE = TOP + LOGO_H / 2, SUB_TOP = MIDDLE + 73 + 15 };
// A plate's sides and how far its middle is from the letters', in 1/16ths of a pixel; the other is this one turned
// half way round
enum { ACROSS_X = 190 * 16, ACROSS_Y = -27 * 16, DOWN_X = 36 * 16, DOWN_Y = 92 * 16, OFF_X = 20 * 16, OFF_Y = 15 * 16 };
enum { BAND_ACROSS = 110, BAND_DOWN = 81 };    // the overlap's part of each side, of 128

// Pitches and levels are logarithms (data.h), so glides go evenly in pitch and fades evenly in decibels
enum { VOICES = 14, CHORD = 12, ENTER = FADE_IN, ARRIVE = SHOWN, RELEASE = 372 };
enum { QUIET = -1701, FALL = 21, PLUCK_FALL = 26, SILENT = -2560 };    // (-40 dB; 30 and 37 dB a second; -60 dB)

// A message: how much higher the plates and letters are, and where its lines go
enum { RAISED = 20, HEAD_TOP = 166, LINE_TOP = 194, LINE_STEP = 13, MESSAGE_FADE = 32, MESSAGE_LIST = 0x2F0000 };

struct Voice { int32_t to; uint32_t left, right; };
static const struct Voice voices[CHORD] = {
	{ NOTE_C1, 0x2400, 0x2400 }, { NOTE_C2, 0x1D40, 0x15C0 }, { NOTE_C2_UP, 0x15C0, 0x1D40 }, { NOTE_G2, 0x15C0, 0x15C0 },
	{ NOTE_C3, 0x1380, 0x1380 }, { NOTE_E3, 0x1140, 0x1140 }, { NOTE_G3, 0x0C00, 0x0F00 }, { NOTE_C4, 0x0C00, 0x0900 },
	{ NOTE_C4_UP, 0x0900, 0x0C00 }, { NOTE_E4, 0x0900, 0x0780 }, { NOTE_G4, 0x0780, 0x0900 }, { NOTE_C5, 0x0600, 0x0600 },
};
static const int32_t cluster[CHORD] = CLUSTER;
// Each voice's glide starts at its own time, and all of them arrive together
static const uint8_t glides[CHORD] = { 20, 27, 34, 41, 24, 31, 38, 21, 28, 35, 42, 25 };
static const struct Pluck { int32_t from, to, at; uint32_t left, right; } plucks[2] = {
	{ NOTE_F4S, NOTE_G4, REVEAL, 0x1200, 0x0D80 },
	{ NOTE_B4, NOTE_C5, REVEAL + 48, 0x0D80, 0x1200 },
};
static const uint32_t echoes[4] = ECHOES;

// bios.s: a display list with its 32 colours at LIST_COLOURS, for the picture at frame, large for the
// whole of a PAL console's screen
extern void display(uint32_t list, uint32_t frame, uint32_t large);
extern const uint8_t font[];              // font.s: 5 by 7 dots, from the space on

static struct {
	uint32_t field;                       // as the counter had it last
	int32_t frame, fifths;
	int32_t pal, plays, shows;            // the intro is on, the title picture is there
	int32_t left, top;                    // where 320 by 240 begin on the screen, 16.16
	int32_t fade;
	uint32_t drawn;                       // the frame buffer that is ready. The one before may still be shown, the third is free
} intro;

// --- Sums

static __attribute__((noinline)) uint32_t divide(uint32_t n, uint32_t d) {
	uint32_t q = 0;
	for (int i = 16; i >= 0; i--) {       // (n below d << 17)
		if (n >= d << i) {
			n -= d << i;
			q |= 1u << i;
		}
	}
	return q;
}

// t of n eased in and out, 0 to 128
static uint32_t ease(int32_t t, int32_t n) {
	uint32_t const x = divide((uint32_t) t * 128, (uint32_t) n);
	return x < 64 ? x * x >> 6 : 128 - ((128 - x) * (128 - x) >> 6);
}

static uint32_t easeOut(int32_t t, int32_t n) {
	uint32_t const x = divide((uint32_t) t * 128, (uint32_t) n);
	return 128 - ((128 - x) * (128 - x) >> 7);
}

static uint32_t exp2(int32_t x) {
	uint32_t const v = exp2Table[x & 255];
	return x < 0 ? v >> -(x >> 8) : v << (x >> 8);
}

// A colour times level / 128, five bits each
static uint32_t dim(uint32_t c, uint32_t level) {
	uint32_t const r = (c >> 16 & 0xFF) * level >> 10, g = (c >> 8 & 0xFF) * level >> 10, b = (c & 0xFF) * level >> 10;
	return (r > 31 ? 31 : r) << 10 | (g > 31 ? 31 : g) << 5 | (b > 31 ? 31 : b);
}

// --- The picture

enum {
	CCB_LAST = 1 << 30, CCB_ABSOLUTE = 7 << 27, CCB_WHOLE = 0x3F << 21, CCB_BOTH_FACES = 3 << 17,
	CCB_SIGNED = 1 << 10, CCB_BACKGROUND = 1 << 5, CCB_NO_BLACK = 1 << 4,
};
enum { MIX_PLAIN = 0x1F001F00, MIX_ADD = 0x1F801F80, MIX_TAKE = 0x9FC29FC2 };    // (the last with CCB_SIGNED)
enum { DOT = 0x16, FOUR_BITS = 3 };        // a pixel's kind, for the preamble

struct Cel {
	uint32_t flags;
	struct Cel* next;
	const uint32_t *source, *colours;
	int32_t x, y, hdx, hdy, vdx, vdy, hddx, hddy;
	uint32_t mix, pre0, pre1;
};
static struct Cel cels[32];
static uint32_t dots[8][2], greys[3][8], bands[20][8];
static int32_t celCount, dotCount;

static struct Cel* cel(uint32_t flags, const uint32_t* source, uint32_t mix) {
	struct Cel* const c = &cels[celCount++];
	c->flags = CCB_ABSOLUTE | CCB_WHOLE | CCB_BOTH_FACES | CCB_NO_BLACK | flags;
	c->next = c + 1;
	c->source = source;
	c->colours = greys[0];
	c->hddx = c->hddy = 0;
	c->mix = mix;
	return c;
}

// One pixel, stretched: from x, y so far across and so far down (1/16ths)
static void plate(uint32_t colour, uint32_t flags, uint32_t mix, int32_t x, int32_t y, int32_t acrossX, int32_t acrossY,
		int32_t downX, int32_t downY) {
	uint32_t* const dot = dots[dotCount++];
	dot[0] = colour << 16;
	struct Cel* const c = cel(flags, dot, mix);
	c->x = (x << 12) + intro.left;
	c->y = (y << 12) + intro.top;
	c->hdx = acrossX << 16;
	c->hdy = acrossY << 16;
	c->vdx = downX << 12;
	c->vdy = downY << 12;
	c->pre0 = DOT;
	c->pre1 = 1 << 12;
}

static void letters(const uint32_t* source, const uint32_t* colours, uint32_t flags, uint32_t mix, int32_t x, int32_t y,
		uint32_t words, uint32_t width, uint32_t height) {
	struct Cel* const c = cel(flags, source, mix);
	c->colours = colours;
	c->x = (x << 16) + intro.left;
	c->y = (y << 16) + intro.top;
	c->hdx = 1 << 20;
	c->hdy = c->vdx = 0;
	c->vdy = 1 << 16;
	c->pre0 = (height - 1) << 6 | FOUR_BITS;
	c->pre1 = (words - 2) << 24 | 1 << 12 | (width - 1);
}

static void ramp(uint32_t* to, uint32_t colour, uint32_t level) {
	// (17 / 255 of a colour is 1 / 15)
	uint32_t at = 0;
	for (int i = 0; i < 8; i++, at += 34) {
		to[i] = dim(colour, at * level >> 8) << 16 | dim(colour, (at + 17) * level >> 8);
	}
}

// The plate, or for sign 1 the other one, k of 128 of the way out
static void placed(uint32_t colour, int32_t sign, int32_t k) {
	int32_t const cosine = shapeTurn[k * 2], sine = -shapeTurn[k * 2 + 1], grow = 128 + (GROW * k >> 7);
#define TURN_X(x, y) (((x) * cosine - (y) * sine >> 14) * grow >> 7)
#define TURN_Y(x, y) (((x) * sine + (y) * cosine >> 14) * grow >> 7)
	int32_t const acrossX = TURN_X(ACROSS_X, ACROSS_Y), acrossY = TURN_Y(ACROSS_X, ACROSS_Y);
	int32_t const downX = TURN_X(DOWN_X, DOWN_Y), downY = TURN_Y(DOWN_X, DOWN_Y);
	int32_t const x = 160 * 16 + sign * (TURN_X(OFF_X, OFF_Y) + (MOVE_X * 16 * k >> 7));
	int32_t const y = MIDDLE * 16 + sign * (TURN_Y(OFF_X, OFF_Y) + (MOVE_Y * 16 * k >> 7));
	plate(colour, 0, MIX_ADD, x - (acrossX + downX >> 1), y - (acrossY + downY >> 1), acrossX, acrossY, downX, downY);
}

static uint32_t textLevel(int32_t f) {
	if (f < FADE_IN || f >= HIDDEN) {
		return 0;
	}
	if (f < SHOWN) {
		return ease(f - FADE_IN, SHOWN - FADE_IN);
	}
	return f < FADE_OUT ? 128 : ease(HIDDEN - f, HIDDEN - FADE_OUT);
}

// The colours of a display list, all of them level / 128 as bright. They have eight bits each, so what fades this way
// keeps its hue, as five wouldn't let it
static void brightness(uint32_t list, uint32_t level) {
	for (uint32_t i = 0; i < 32; i++) {
		REG(list + LIST_COLOURS + i * 4) = i << 24 | ((i << 3 | i >> 2) * level >> 7) * 0x010101;
	}
}

static void logo(int32_t out, uint32_t bloom, uint32_t level) {
	// The letters: what is under them is taken away by as much as each pixel covers and they have faded in, then
	// their grey is added, so that their soft edges and their fade mix with the gold
	int32_t const drift = DRIFT * out >> 7, left = (320 - LOGO_INK) / 2;
	// (Exactly so where the plates overlap, as they do in the end; further out the letters are mostly on one of them)
	ramp(greys[0], BOTH, (128 + bloom - ((uint32_t) out >> 1)) * level >> 7);
	ramp(greys[1], 0xFFFFFF, level);
	for (int pass = 0; pass < 2; pass++) {
		uint32_t const flags = pass ? 0 : CCB_SIGNED, mix = pass ? MIX_ADD : MIX_TAKE;
		letters(lettersFirst, greys[pass], flags, mix, left, TOP - drift, FIRST_WORDS, LOGO_SPLIT, LOGO_H);
		letters(lettersSecond, greys[pass], flags, mix, left + LOGO_SPLIT, TOP + drift, SECOND_WORDS, LOGO_INK - LOGO_SPLIT, LOGO_H);
	}
}

static void drawCels(uint32_t frame, int32_t large) {
	cels[celCount - 1].flags |= CCB_LAST;
	MADAM(CEL_CONTROL) = 2u << 28 | 1 << 22 | 1 << 20;    // (the lowest blue bits as they are)
	MADAM(CEL_PITCH) = large ? 0x2424 : 0x1414;       // 384 or 320 to a line
	MADAM(CEL_CLIP) = large ? 287 << 16 | 383 : 239 << 16 | 319;
	MADAM(CEL_FROM) = frame;
	MADAM(CEL_TO) = frame;
	MADAM(CEL_NEXT) = (uint32_t) cels;
	MADAM(CEL_START) = 1;
}

static void draw(int32_t f, uint32_t buffer) {
	uint32_t const frame = FRAME0 + buffer * FRAME_BYTES;
	celCount = dotCount = 0;
	plate(0, CCB_BACKGROUND, MIX_PLAIN, -32 * 16, -24 * 16, 384 * 16, 0, 0, 288 * 16);
	if (f >= FADE_IN && f < HIDDEN) {
		// Everything fades in with the gold, the letters some more, and everything fades out
		uint32_t level = 128, all = textLevel(f), bloom = 0;
		int32_t out = 0;
		int32_t const half = (SHOWN - FADE_IN) / 2, since = f - SHOWN;
		if (f < SHOWN) {
			level = all;
			out = 128 - (int32_t) level;
			all = f - FADE_IN < half ? ease(f - FADE_IN, half) : 128;
			level = all ? divide(level * 128, all) : 0;
		}
		brightness(LISTS + buffer * LIST_BYTES, all);
		placed(dim(UPPER, 128), -1, out);
		placed(dim(LOWER, 128), 1, out);
		if (since >= 0 && since < BLOOM_FRAMES) {
			bloom = divide((uint32_t) (BLOOM * (BLOOM_FRAMES - since) * (BLOOM_FRAMES - since)), BLOOM_FRAMES * BLOOM_FRAMES);
			int32_t const acrossX = ACROSS_X * BAND_ACROSS / 128, acrossY = ACROSS_Y * BAND_ACROSS / 128;
			int32_t const downX = DOWN_X * BAND_DOWN / 128, downY = DOWN_Y * BAND_DOWN / 128;
			plate(dim(BOTH, bloom), 0, MIX_ADD, 160 * 16 - (acrossX + downX) / 2, MIDDLE * 16 - (acrossY + downY) / 2,
				acrossX, acrossY, downX, downY);
		}
		logo(out, bloom, level);
		for (int32_t b = 0; b < SUB_WORDS; b++) {
			int32_t const t = f - REVEAL - (b * BAND_FRAMES >> 1);
			if (t <= 0) {
				break;
			}
			ramp(bands[b], SUB_COLOUR, (t >= BAND_FADE ? 128 : ease(t, BAND_FADE)) * level >> 7);
			letters(lettersSub + b, bands[b], 0, MIX_ADD, (320 - SUB_W) / 2 + b * 8, SUB_TOP, SUB_WORDS, 8, SUB_H);
		}
	}
	drawCels(frame, intro.pal);
}

// --- The sound

static void soundStart(void) {
	CLIO(DSP_RUN) = 0;
	for (uint32_t i = 0; i < sizeof(dspCode); i += 4) {
		CLIO(DSP_CODE + i) = dspCode[i >> 2];
	}
	for (uint32_t i = 0; i < (MASTER + 2) * 2; i += 4) {
		CLIO(DSP_INPUT + i) = 0;
	}
	uint32_t at = ECHO;
	for (int i = 0; i < 4; i++) {
		// The same memory goes out of one channel and into the other, again and again
		uint32_t const bytes = echoes[i] * 2;
		for (int channel = i; channel < 32; channel += 16) {
			MADAM(DMA + channel * 16) = MADAM(DMA + channel * 16 + 8) = at;
			MADAM(DMA + channel * 16 + 4) = MADAM(DMA + channel * 16 + 12) = bytes - 4;
		}
		at += bytes;
	}
	CLIO(FIFO_FLUSH) = 0xF000F;
	CLIO(DMA_ON) = 0xF000F;
	CLIO(DSP_RESET) = 1;
	CLIO(DSP_RUN) = 1;
}

static void voice(int32_t v, int32_t pitch, int32_t level, uint32_t left, uint32_t right) {
	uint32_t const a = level <= SILENT ? 0 : level ? exp2(level) : 4096;
	CLIO(DSP_INPUT + v * 8) = exp2(pitch);
	CLIO(DSP_INPUT + v * 8 + 4) = (left * a >> 12) << 16 | right * a >> 12;
}

static void sound(int32_t f) {
	if (f < ENTER) {
		return;
	}
	for (int32_t v = 0; v < CHORD; v++) {
		const struct Voice* const n = &voices[v];
		int32_t pitch = cluster[v], level = 0;
		int32_t const from = glides[v];
		if (f >= ARRIVE) {
			pitch = n->to;
			level = f < RELEASE ? 0 : (RELEASE - 1 - f) * FALL;
		} else {
			level = QUIET - (QUIET * (int32_t) easeOut(f - ENTER, ARRIVE - ENTER) >> 7);
			if (f > from) {
				pitch += (n->to - pitch) * (int32_t) ease(f - from, ARRIVE - from) >> 7;
			}
		}
		voice(v, pitch, level, n->left, n->right);
	}
	for (int32_t k = 0; k < 2; k++) {
		const struct Pluck* const n = &plucks[k];
		int32_t const a = f - n->at;
		if (a >= 0) {
			voice(CHORD + k, n->from + ((n->to - n->from) * (int32_t) ease(a < 8 ? a : 8, 8) >> 7), -PLUCK_FALL * a, n->left, n->right);
		}
	}
	// The last of the echoes goes evenly to nothing
	int32_t const left = FRAMES - 2 - f;
	CLIO(DSP_INPUT + MASTER * 2) = (uint32_t) (left >= 32 ? 0x7FFF : left > 0 ? left << 10 : 0) << 16;
}

// --- What bios.s calls

void introStart(int32_t pal, int32_t plays) {
	intro.field = CLIO(VCNT) & FIELD;
	intro.frame = plays ? 0 : FRAMES;
	intro.pal = pal;
	intro.left = pal ? 32 << 16 : 0;
	intro.top = pal ? 24 << 16 : 0;
	intro.plays = plays;
	intro.shows = 0;
	intro.fade = plays ? 0 : TITLE_FADE - 1;
	intro.fifths = 0;
	intro.drawn = 0;
	if (plays) {
		for (uint32_t i = 0; i < BUFFERS; i++) {
			display(LISTS + i * LIST_BYTES, FRAME0 + i * FRAME_BYTES, (uint32_t) pal);
		}
		soundStart();
	}
}

// The disc's title picture is in memory from now on: a frame buffer, at frame
void introTitle(uint32_t frame) {
	display(TITLE_LIST, frame, 0);
	if (intro.plays) {
		MADAM(LIST) = LISTS + intro.drawn * LIST_BYTES;    // (not yet)
	}
	intro.shows = 1;
}

static void titleFade(void) {
	brightness(TITLE_LIST, (uint32_t) ++intro.fade * (128 / TITLE_FADE));
	MADAM(LIST) = TITLE_LIST;
}

// Does what a field that has begun wants done. Comes back with whether there is more to come
int32_t introTick(void) {
	uint32_t const field = CLIO(VCNT) & FIELD;
	if (field != intro.field) {
		intro.field = field;
		int32_t f = intro.frame;
		if (f < FRAMES) {
			if (f < HIDDEN) {
				MADAM(LIST) = LISTS + intro.drawn * LIST_BYTES;    // (first, as the beam is on its way)
			}
			sound(f);
			// A PAL console has 50 fields where the others have 60
			f++;
			if (intro.pal && ++intro.fifths == 5) {
				intro.fifths = 0;
				f++;
			}
			intro.frame = f;
			if (f <= HIDDEN + 2) {
				intro.drawn = intro.drawn == BUFFERS - 1 ? 0 : intro.drawn + 1;
				draw(f, intro.drawn);
			}
		}
		if (f >= HIDDEN && intro.shows && intro.fade < TITLE_FADE) {
			titleFade();
		}
	}
	return intro.frame < FRAMES || (intro.shows && intro.fade < TITLE_FADE);
}

// The sound DSP stopped and emptied, and its channels
void soundOff(void) {
	CLIO(DSP_RUN) = 0;
	CLIO(DMA_OFF) = 0xF000F;
	CLIO(FIFO_FLUSH) = 0xF000F;
	CLIO(DSP_RESET) = 1;
	for (uint32_t i = 0; i < 0x400; i += 4) {
		CLIO(DSP_CODE + i) = 0;
	}
	for (uint32_t i = 0; i < (MASTER + 2) * 2; i += 4) {
		CLIO(DSP_INPUT + i) = 0;
	}
	for (uint32_t channel = 0; channel < 32; channel++) {
		if ((channel & 15) < 4) {
			for (uint32_t i = 0; i < 16; i += 4) {
				MADAM(DMA + channel * 16 + i) = 0;
			}
		}
	}
}

// Leaves the hardware as it was
void introEnd(void) {
	if (!intro.plays) {
		return;
	}
	soundOff();
	MADAM(CEL_CONTROL) = 0;
	for (uint32_t r = CEL_PITCH; r <= CEL_TO; r += 4) {
		MADAM(r) = 0;
	}
	MADAM(CEL_NEXT) = 0;
	intro.plays = 0;
}

// --- The messages

// The letter's place in lettersHead, or -1 for a space
static int32_t headLetter(uint32_t c) {
	int32_t i = sizeof(headLetters) - 1;
	while (i >= 0 && headLetters[i] != c) {
		i--;
	}
	return i;
}

static int32_t headWidth(uint32_t c) {
	int32_t const i = headLetter(c);
	return i < 0 ? HEAD_SPACE : headWidths[i];
}

// A heading, and two lines under it, each ended by a 0
void messageShow(const uint8_t* s) {
	volatile uint32_t* const frame = (volatile uint32_t*) FRAME0;
	for (uint32_t i = 0; i < 320 * 240 / 2; i++) {
		frame[i] = 0;
	}
	display(MESSAGE_LIST, FRAME0, 0);
	brightness(MESSAGE_LIST, 0);
	celCount = dotCount = 0;
	intro.left = 0;
	intro.top = -(RAISED << 16);
	placed(dim(UPPER, 128), -1, 0);
	placed(dim(LOWER, 128), 1, 0);
	logo(0, 0, 128);
	intro.top = 0;
	int32_t x = 0;
	for (const uint8_t* c = s; *c; c++) {
		x += headWidth(*c);
	}
	x = (320 - x) >> 1;
	for (; *s; x += headWidth(*s++)) {
		int32_t const i = headLetter(*s);
		if (i >= 0) {
			letters(lettersHead + headAt[i], greys[1], 0, MIX_ADD, x, HEAD_TOP, HEAD_WORDS, (uint32_t) (headAt[i + 1] - headAt[i]) * 8, HEAD_H);
		}
	}
	drawCels(FRAME0, 0);
	uint32_t const ink = dim(SUB_COLOUR, 128);
	for (int32_t top = LINE_TOP; top <= LINE_TOP + LINE_STEP; top += LINE_STEP) {
		const uint8_t* const from = ++s;
		while (*s) {
			s++;
		}
		x = 160 - (s - from) * 3;
		for (const uint8_t* c = from; c < s; c++, x += 6) {
			const uint8_t* const dots = &font[(*c - ' ') * 7];
			for (int32_t row = 0; row < 7; row++) {
				// (Two lines to a row of words, the upper one's dots in their upper halves)
				int32_t const y = top + row;
				for (int32_t i = 0; i < 5; i++) {
					if (dots[row] >> (4 - i) & 1) {
						frame[(y >> 1) * 320 + x + i] |= y & 1 ? ink : ink << 16;
					}
				}
			}
		}
	}
	uint32_t field = CLIO(VCNT) & FIELD;
	for (uint32_t level = 0; level <= 128; level += 128 / MESSAGE_FADE) {
		while ((CLIO(VCNT) & FIELD) == field) {
		}
		field ^= FIELD;
		brightness(MESSAGE_LIST, level);
	}
}
