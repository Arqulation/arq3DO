/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "tdo.h"
#include "disc.h"

#include <string.h>
#include <zlib.h>

// The consoles' ROMs, known by their contents (the CRC-32s are the ones MAME 0.289 lists, and those of
// the files they were checked on).
const struct TdoRom tdoRoms[] = {
	{ 0x58242CEE, "fz10", "panafz10.bin", "Panasonic FZ-10", false, false, false },
	{ 0xC8C8FF89, "fz1", "panafz1.bin", "Panasonic FZ-1", false, false, false },
	{ 0xB6F5028B, "goldstar", "goldstar.bin", "Goldstar GDO-101M", false, false, false },
	{ 0xD5CBC509, "try", "sanyotry.bin", "Sanyo TRY (Japan)", false, true, false },
	{ 0xD9493ADC, "fz1j", "panafz1j.bin", "Panasonic FZ-1 (Japan)", false, true, false },
	{ 0x07B50015, "fz10j", "panafz10j.bin", "Panasonic FZ-10 (Japan)", false, true, false },
	{ 0x2495C500, "fz10e", "panafz10e-anvil.bin", "Panasonic FZ-10 (Europe)", true, false, false },
	{ 0xA191E1AA, "fz1e", "panafz1e.bin", "Panasonic FZ-1 (Europe)", true, false, false },
	// The same with the check of a disc's signature taken out, for discs burned at home
	{ 0x230E6FEB, "fz10", "panafz10-norsa.bin", "Panasonic FZ-10, any disc", false, false, false },
	{ 0x82CE67C6, "fz1j", "panafz1j-norsa.bin", "Panasonic FZ-1 (Japan), any disc", false, true, false },
	{ 0x9A186221, "fz10e", "panafz10e-anvil-norsa.bin", "Panasonic FZ-10 (Europe), any disc", true, false, false },
	// The arcade board's is half the size
	{ 0xB832DA9A, "alg", "saot_rom2.bin", "American Laser Games arcade board", false, false, true },
};
const int tdoRomCount = sizeof(tdoRoms) / sizeof(*tdoRoms);

uint32_t tdoRomCrc(const uint8_t* data, size_t size) { return (uint32_t) crc32(0, data, (uInt) size); }

int tdoRomFind(const uint8_t* data, size_t size) {
	if (size != TDO_ROM_SIZE && size != TDO_ROM_SIZE / 2) {
		return -1;
	}
	uint32_t const crc = tdoRomCrc(data, size);
	for (int i = 0; i < tdoRomCount; i++) {
		if (tdoRoms[i].crc == crc) {
			return i;
		}
	}
	return -1;
}

void tdoSetRom(uint32_t* rom, const uint8_t* data, size_t size) {
	memset(rom, 0xFF, TDO_ROM_SIZE);
	bool const half = size == TDO_ROM_SIZE / 2;    // (it is there twice)
	for (size_t i = 0; i + 3 < size && i < TDO_ROM_SIZE; i += 4) {
		rom[i / 4] = (uint32_t) data[i] << 24 | data[i + 1] << 16 | data[i + 2] << 8 | data[i + 3];
		if (half) {
			rom[(i + size) / 4] = rom[i / 4];
		}
	}
}

// arq3DO's own, for who has no console's (src/bios)
void tdoOwnRom(uint32_t* rom, bool intro) {
	static const uint8_t own[] = {
#include "../bios/bios.inc"
	};
	enum { SETTINGS = 0x10, NO_INTRO = 1 };    // (bios.s)
	tdoSetRom(rom, own, sizeof(own));
	rom[SETTINGS / 4] |= intro ? 0 : NO_INTRO;
}

// The characters, beside it (src/bios/kanji): kept with 2 bits a pixel behind the volume's start, the ROM has 4
void tdoOwnKanji(uint32_t* rom) {
	static const uint8_t packed[] = {
#include "../bios/kanji/kanji.inc"
	};
	enum { START = 10372 };                    // (make.py)
	static uint8_t data[TDO_ROM_SIZE];
	uLongf size = sizeof(data);
	if (uncompress(data, &size, packed, sizeof(packed)) != Z_OK) {
		size = START;
	}
	// (from the end, as the pixels grow in place)
	for (size_t i = size; i-- > START;) {
		uint8_t const p = data[i];
		data[START + (i - START) * 2 + 1] = ((p >> 2 & 3) << 4 | (p & 3)) * 5;
		data[START + (i - START) * 2] = ((p >> 6) << 4 | (p >> 4 & 3)) * 5;
	}
	tdoSetRom(rom, data, START + (size - START) * 2);
}

// The arcade games' discs carry nothing that says so: they are known by the numbers in their labels
enum TdoCabinet tdoCabinet(struct Disc* disc) {
	static const struct { uint32_t number; enum TdoCabinet cabinet; } arcade[] = {
		{ 0x165425BD, TDO_CABINET_BALLS }, { 0x31BC5129, TDO_CABINET_GUNS }, { 0x124C4B90, TDO_CABINET_GUNS },
	};
	uint8_t raw[2352 + 96];     // (with its subchannel)
	discReadRaw(disc, 0, raw);
	const uint8_t* const label = raw + 16;
	uint32_t const number = (uint32_t) label[0x48] << 24 | label[0x49] << 16 | label[0x4A] << 8 | label[0x4B];
	for (unsigned i = 0; i < sizeof(arcade) / sizeof(*arcade); i++) {
		if (number == arcade[i].number) {
			return arcade[i].cabinet;
		}
	}
	return TDO_CONSOLE;
}
