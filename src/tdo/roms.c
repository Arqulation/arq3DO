/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "tdo.h"

#include <string.h>
#include <zlib.h>

// The consoles' ROMs, known by their contents (the CRC-32s are the ones MAME 0.289 lists, and those of
// the files they were checked on).
const struct TdoRom tdoRoms[] = {
	{ 0x58242CEE, "fz10", "panafz10.bin", "Panasonic FZ-10", false, false },
	{ 0xC8C8FF89, "fz1", "panafz1.bin", "Panasonic FZ-1", false, false },
	{ 0xB6F5028B, "goldstar", "goldstar.bin", "Goldstar GDO-101M", false, false },
	{ 0xD5CBC509, "try", "sanyotry.bin", "Sanyo TRY (Japan)", false, true },
	{ 0xD9493ADC, "fz1j", "panafz1j.bin", "Panasonic FZ-1 (Japan)", false, true },
	{ 0x07B50015, "fz10j", "panafz10j.bin", "Panasonic FZ-10 (Japan)", false, true },
	{ 0x2495C500, "fz10e", "panafz10e-anvil.bin", "Panasonic FZ-10 (Europe)", true, false },
	{ 0xA191E1AA, "fz1e", "panafz1e.bin", "Panasonic FZ-1 (Europe)", true, false },
	// The same with the check of a disc's signature taken out, for discs burned at home
	{ 0x230E6FEB, "fz10", "panafz10-norsa.bin", "Panasonic FZ-10, any disc", false, false },
	{ 0x82CE67C6, "fz1j", "panafz1j-norsa.bin", "Panasonic FZ-1 (Japan), any disc", false, true },
	{ 0x9A186221, "fz10e", "panafz10e-anvil-norsa.bin", "Panasonic FZ-10 (Europe), any disc", true, false },
};
const int tdoRomCount = sizeof(tdoRoms) / sizeof(*tdoRoms);

uint32_t tdoRomCrc(const uint8_t* data, size_t size) { return (uint32_t) crc32(0, data, (uInt) size); }

int tdoRomFind(const uint8_t* data, size_t size) {
	if (size != TDO_ROM_SIZE) {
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
	for (size_t i = 0; i + 3 < size && i < TDO_ROM_SIZE; i += 4) {
		rom[i / 4] = (uint32_t) data[i] << 24 | data[i + 1] << 16 | data[i + 2] << 8 | data[i + 3];
	}
}
