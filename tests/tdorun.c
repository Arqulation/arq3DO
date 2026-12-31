/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// tdorun ROM [-d DISC] [-k KANJI-ROM] [-n FIELDS] [-s NAME.ppm] [-e EVERY] [-l] [-m RAM-DUMP] [-b BUTTONS,FROM,TO] [-a SOUND]
// (ROM can be "own": arq3DO's, or "own-fast": without its intro.) The machine without a frontend: runs so many fields and prints the picture's hash each time it changes.
//   -e EVERY    a picture (NAME-FIELD.ppm) every so many fields; without it, one of the last field
//   -l          the machine's log on stderr
//   -S          the speed over each 300 fields, and the slowest 60 (host time; in percent of the console's; without the time the hashes take)
//   -p EVERY    where the CPU is, every so many fields
//   -a SOUND    the sound: 44,100 Hz, 16-bit stereo, with no header
//   -N FILE     the battery's memory: read before the run if it is there, and written after it
//   -D FIELD,DISC   opens the tray at this field, and closes it with this disc 120 fields later
//   -P KIND,X,Y[,FROM,TO]   a mouse, gun or stick before the pad: the mouse moves so much a field (in these fields alone),
//               the gun points there (0 to 65535), the stick is held there (0 to 1023). Its buttons are the upper 16 bits of -b's
//   -G X,Y[,1]  a gun's shots land so many dots and lines beside where it points; 1: it counts as on an NTSC console
//   -F          the pad is the first in the chain, and those come after it
//   -J          with the recompiler
//   -B          with the block interpreter
//   -E          a European console (PAL), whatever the ROM is
//   -2          draws a picture of twice the size as well
//   -H          a hash of everything a state has, after each field
//   -A FIELDS   run-ahead: after each field a state is taken, so many fields run ahead of it, and it is loaded again
//   -t          hashes the memory too at the end, and checks that a state halfway replays the same

#include "tdo/tdo.h"
#include "tdo/jit.h"
#include "disc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

static struct Tdo t;
static struct TdoDevice devices[3];  // before the pad
static int moving[3][2];             // the fields a mouse moves in
static int deviceCount;
static bool padFirst;         // the pad comes before the others
static bool panel;            // an arcade panel in the pad's place

static struct Press { unsigned held; int from, to; } presses[512];
static int pressCount;

static unsigned pressed(int field) {
	unsigned held = 0;
	for (int i = 0; i < pressCount; i++) {
		held |= field >= presses[i].from && field < presses[i].to ? presses[i].held : 0;
	}
	return held;
}

static void toStderr(const char* text) { fprintf(stderr, "%s\n", text); }

static void picture(const char* name, const uint32_t* dots, int scale) {
	FILE* const f = fopen(name, "wb");
	if (!f) {
		return;
	}
	int const count = tdoWidth(&t) * tdoHeight(&t) * scale * scale;
	fprintf(f, "P6\n%d %d\n255\n", tdoWidth(&t) * scale, tdoHeight(&t) * scale);
	for (int i = 0; i < count; i++) {
		uint32_t const dot = dots[i];
		fwrite((const uint8_t[]) { (uint8_t) (dot >> 16), (uint8_t) (dot >> 8), (uint8_t) dot }, 1, 3, f);
	}
	fclose(f);
}

// With -2, the one at twice the size goes beside it, its name with an x at the end
static int speedClock = 100, clockFrom;
static int programAt;                 // the first field in which the disc's program drew or switched the DSP on
static bool clockStarted;             // only once the disc's program has started
static struct TdoCheats cheats;
static void pictures(const char* name) {
	picture(name, t.picture, 1);
	if (t.sharp) {
		char larger[1040];
		snprintf(larger, sizeof(larger), "%sx", name);
		picture(larger, t.sharp->picture, 2);
	}
}

static bool loadRom(const char* path, uint32_t* rom, int* which) {
	if (!strcmp(path, "own") || !strcmp(path, "own-fast")) {
		tdoOwnRom(rom, !strcmp(path, "own"));
		return true;
	}
	static uint8_t data[TDO_ROM_SIZE + 1];
	FILE* const f = fopen(path, "rb");
	size_t const size = f ? fread(data, 1, sizeof(data), f) : 0;
	if (f) {
		fclose(f);
	}
	if (!size || size > TDO_ROM_SIZE) {
		fprintf(stderr, "%s: not a ROM\n", path);
		return false;
	}
	if (which) {
		*which = tdoRomFind(data, size);
	}
	tdoSetRom(rom, data, size);
	return true;
}

int main(int argc, char** argv) {
	const char *disc = NULL, *kanji = NULL, *shot = NULL, *dump = NULL, *sound = NULL, *nvram = NULL, *second = NULL;
	int secondAt = -1;
	int fields = 600, every = 0, option;
	bool replay = false, speed = false, recompiler = false, blocks = false, states = false, twice = false, european = false;
	int ahead = 0;
	int sample = 0;

	while ((option = getopt(argc, argv, "2G:d:k:n:s:e:m:b:ltA:Sp:a:N:D:JBHFEP:C:R:K:V:")) != -1) {
		switch (option) {
		case 'd': disc = optarg; break;
		case 'k': kanji = optarg; break;
		case 'n': fields = atoi(optarg); break;
		case 's': shot = optarg; break;
		case 'e': every = atoi(optarg); break;
		case 'm': dump = optarg; break;
		case 'b':
			if (pressCount < 512) {
				struct Press* const b = &presses[pressCount++];
				sscanf(optarg, "%x,%d,%d", &b->held, &b->from, &b->to);
			}
			break;
		case 'l': t.log = toStderr; break;
		case 'p': sample = atoi(optarg); break;
		case 'a': sound = optarg; break;
		case 'N': nvram = optarg; break;
		case 'D':
			secondAt = atoi(optarg);
			second = strchr(optarg, ',');
			break;
		case 't': replay = true; break;
		case 'A': ahead = atoi(optarg); break;
		case 'S': speed = true; break;
		case 'J': recompiler = true; break;
		case 'B': blocks = true; break;
		case '2': twice = true; break;
		case 'C':                                                 // the clock, in percent, and from which field on
			speedClock = atoi(optarg);
			clockFrom = strchr(optarg, ',') ? atoi(strchr(optarg, ',') + 1) : 0;
			clockStarted = strstr(optarg, ",started") != NULL;
			break;
		case 'R': t.discRate = atoi(optarg); break;
		case 'K': t.discSeek = atoi(optarg); break;
		case 'V':
			if (!cheatsAdd(&cheats, optarg)) {
				fprintf(stderr, "no cheat: %s\n", optarg);
				return 1;
			}
			break;
		case 'G': { int ntsc = 0; sscanf(optarg, "%d,%d,%d", &t.gunAcross, &t.gunDown, &ntsc); t.gunNtsc = ntsc; break; }
		case 'F': padFirst = true; break;
		case 'E': european = true; break;
		case 'P': {
			char kind = 0;
			struct TdoDevice d = { 0 };
			int from = 0, to = 1 << 30;
			sscanf(optarg, "%c%*[a-z],%d,%d,%d,%d", &kind, &d.x, &d.y, &from, &to);
			d.kind = kind == 'm' ? TDO_MOUSE : kind == 'g' ? TDO_GUN : TDO_STICK;
			if (kind == 'p') {
				panel = true;
			} else if (deviceCount < 3) {
				moving[deviceCount][0] = from;
				moving[deviceCount][1] = to;
				devices[deviceCount++] = d;
			}
			break;
		}
		case 'H': states = true; break;
		default: return 2;
		}
	}
	int which = -1;
	if (optind >= argc || !loadRom(argv[optind], t.rom, &which) || (kanji && !loadRom(kanji, t.kanji, NULL))) {
		return 2;
	}
	printf("ROM: %s\n", which >= 0 ? tdoRoms[which].name : strncmp(argv[optind], "own", 3) ? "not one of the known ones" : "arq3DO's own");
	t.pal = european || (which >= 0 && tdoRoms[which].pal);
	t.hasKanji = kanji;
	if (!kanji && !strncmp(argv[optind], "own", 3)) {
		tdoOwnKanji(t.kanji);
		t.hasKanji = true;
	}
	if (disc && !(t.disc = discOpen(disc))) {
		fprintf(stderr, "%s: not a disc\n", disc);
		return 2;
	}
	t.padCount = deviceCount + 1;
	sharpSet(&t, twice);
	jitSetCore(&t, recompiler ? CORE_RECOMPILER : blocks ? CORE_BLOCKS : CORE_INTERPRETER);
	tdoPower(&t);
	FILE* const kept = nvram ? fopen(nvram, "rb") : NULL;
	if (kept) {
		printf("%zu bytes in the battery's memory\n", fread(t.nvram, 1, sizeof(t.nvram), kept));
		fclose(kept);
	}
	uint8_t* const state = malloc(tdoStateSize());
	uint8_t* const whole = malloc(tdoStateSize());
	uint32_t last = 0, all = 0, allFromHalf = 0;
	FILE* const pcm = sound ? fopen(sound, "wb") : NULL;
	clock_t const start = clock();
	clock_t second60 = start, part = start, slowest = 0;
	int slowestAt = 0;
	clock_t apart = 0;            // spent on the hashes, which isn't the console's
	for (int pass = 0; pass < (replay ? 2 : 1); pass++) {
		for (int i = pass ? fields / 2 : 0; i < fields; i++) {
			if (i == fields / 2 && !pass) {
				tdoSaveState(&t, state);
				allFromHalf = all = 0;
			}
			if (second && !pass && (i == secondAt || i == secondAt + 120)) {
				if (t.disc) {
					discClose(t.disc);
				}
				t.disc = i == secondAt ? NULL : discOpen(second + 1);
				driveDisc(&t, i == secondAt);
			}
			unsigned const held = pressed(i);
			t.pads[padFirst ? 0 : t.padCount - 1].buttons = held & 0xFFFF;
			t.pads[padFirst ? 0 : t.padCount - 1].kind = panel ? TDO_PANEL : TDO_PAD;
			for (int k = 0; k < deviceCount; k++) {
				struct TdoDevice* const d = &t.pads[k + padFirst];
				bool const moves = devices[k].kind == TDO_MOUSE;
				d->kind = devices[k].kind;
				d->buttons = deviceCount == 1 ? held >> 16 : k < 2 ? held >> (16 + 8 * k) & 0xFF : 0;
				if (!moves || (i >= moving[k][0] && i < moving[k][1])) {
					d->x = moves ? d->x + devices[k].x : devices[k].x;
					d->y = moves ? d->y + devices[k].y : devices[k].y;
				}
				d->z = 512;
			}
			t.faster = i >= clockFrom && (t.cels.program != PROGRAM_AWAITED || !clockStarted) ? speedClock / 25 - 4 : 0;
			cheatsApply(&t, &cheats);
			tdoRunField(&t);
			if (t.cels.program == PROGRAM_STARTED && !programAt) {
				programAt = i;
			}
			clock_t const ran = clock();
			uint32_t const hash = (uint32_t) crc32(0, (const uint8_t*) t.picture, tdoWidth(&t) * tdoHeight(&t) * 4);
			all = (uint32_t) crc32(all, (const uint8_t*) &hash, 4);
			all = (uint32_t) crc32(all, (const uint8_t*) t.samples, t.sampleCount * 4);
			if (pcm && !pass) {
				fwrite(t.samples, 4, t.sampleCount, pcm);
			}
			apart += clock() - ran;
			if (hash != last && !pass) {
				printf("field %5d  %08x  pc %08x\n", i, hash, t.cpu.r[15] - 4);
			}
			last = hash;
			if (states && !pass) {
				tdoSaveState(&t, whole);
				printf("state %5d  %08x\n", i, (uint32_t) crc32(0, whole, tdoStateSize()));
			}
			if (speed && !pass && i % 60 == 59) {
				clock_t const now = clock() - apart;
				if (now - second60 > slowest) {
					slowest = now - second60;
					slowestAt = i - 59;
				}
				second60 = now;
				if (i % 300 == 299) {
					printf("speed %5d: %.0f%%\n", i - 299, 300 / 59.94 * CLOCKS_PER_SEC / (double) (now - part) * 100);
					part = now;
				}
			}
			if (ahead) {
				tdoSaveState(&t, whole);
				for (int k = 0; k < ahead; k++) {
					tdoRunField(&t);
				}
				tdoLoadState(&t, whole, tdoStateSize());
				sharpForget(&t, 0, TDO_RAM_SIZE);
			}
			if (sample && !pass && i % sample == 0) {
				printf("at %d: pc %08x lr %08x cpsr %08x\n", i, t.cpu.r[15] - 4, t.cpu.r[14], t.cpu.cpsr);
			}
			if (shot && every && !pass && i % every == 0) {
				char name[512];
				snprintf(name, sizeof(name), "%s-%05d.ppm", shot, i);
				pictures(name);
			}
		}
		uint32_t const memory = (uint32_t) crc32(all, (const uint8_t*) t.ram, sizeof(t.ram));
		if (pass) {
			printf(memory == allFromHalf ? "the state replays the same\n" : "the state replays DIFFERENTLY\n");
		} else {
			allFromHalf = memory;
			printf("the disc's program draws or sounds from field %d on\n", programAt);
			printf("end: pc %08x cpsr %08x, everything %08x, %.2f s\n", t.cpu.r[15] - 4, t.cpu.cpsr, memory, (double) (clock() - start) / CLOCKS_PER_SEC);
			if (speed && slowest) {
				printf("slowest: %.0f%% from field %d\n", 60 / 59.94 * CLOCKS_PER_SEC / (double) slowest * 100, slowestAt);
			}
			if (replay) {
				tdoLoadState(&t, state, tdoStateSize());
				sharpForget(&t, 0, TDO_RAM_SIZE);
				all = 0;
			}
		}
	}
	FILE* const battery = nvram ? fopen(nvram, "wb") : NULL;
	if (battery) {
		fwrite(t.nvram, 1, sizeof(t.nvram), battery);
		fclose(battery);
	}
	if (pcm) {
		fclose(pcm);
	}
	if (shot && !every) {
		pictures(shot);
	}
	FILE* const f = dump ? fopen(dump, "wb") : NULL;
	for (int i = 0; f && i < TDO_RAM_SIZE / 4; i++) {
		uint32_t const w = __builtin_bswap32(t.ram[i]);
		fwrite(&w, 4, 1, f);
	}
	// Then the DSP: its code, what the ARM gives it, its own memory, what the ARM gets
	uint16_t const* const parts[] = { t.dsp.code, t.dsp.ei, t.dsp.mem, t.dsp.eo };
	for (int i = 0; f && i < 0x500; i++) {
		uint16_t const v = i < 0x200 ? parts[0][i] : parts[(i - 0x100) >> 8][i & 0xFF];
		fwrite((const uint8_t[]) { (uint8_t) (v >> 8), (uint8_t) v }, 1, 2, f);
	}
	if (f) {
		fclose(f);
	}
	jitDeinit(&t);
	return 0;
}
