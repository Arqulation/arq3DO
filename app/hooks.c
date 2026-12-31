/* Copyright (c) 2026 Magnominus
 * SPDX-License-Identifier: GPL-2.0-or-later */

// What arq3DO adds to the shared app (app-hooks.h has what each hook is for).

#include "app-hooks.h"
#include "rc_consoles.h"
#include "rc_hash.h"

// libretro.c's: the disc image that is open, for a game in an archive the one in it
const char* arq3doImage(void);

static uint32_t cheevosConsole(const uint8_t* data, size_t size) {
	(void) data;
	(void) size;
	return RC_CONSOLE_3DO;
}

// The disc read for its hash as the core reads it, and from the archive the core has open already
static void* openTrack(const char* path, uint32_t track) {
	(void) path;
	return appDiscReader.open_track(arq3doImage(), track);
}
static size_t readSector(void* track, uint32_t sector, void* buffer, size_t bytes) {
	return appDiscReader.read_sector(track, sector, buffer, bytes);
}
static void closeTrack(void* track) { appDiscReader.close_track(track); }
static uint32_t firstSector(void* track) { return appDiscReader.first_track_sector(track); }
static struct rc_hash_cdreader discReader = { openTrack, readSector, closeTrack, firstSector, NULL };

const struct AppHooks appHooks = {
	.cheevosConsole = cheevosConsole,
	.cheevosCdreader = &discReader,
};
