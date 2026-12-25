/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The CD drive (Matsushita's CR-560-B): commands of seven bytes in, an answer of a few bytes out, and
// sectors as they come round. The commands are from MAME 0.289's notes on it and what the ROMs expect.
//
// TODO (milestone 3): CD audio, subcode, the tray, and seek times.

#include "tdo.h"
#include "disc.h"

#include <string.h>

enum {
	FLAG_DOOR = 0x80,             // it is closed
	FLAG_DISC = 0x40,
	FLAG_SPINNING = 0x20,
	FLAG_ERROR = 0x10,
	FLAG_DOUBLE = 0x02,
	FLAG_READY = 0x01,
};
enum {
	ANSWER_TIME = TDO_CLOCK / 1000000 * 256,
	ERROR_NOT_READY = 0x03,
	ERROR_ADDRESS = 0x05,
};

void driveReset(struct Tdo* t) {
	struct TdoDrive* const d = &t->drive;
	d->statusAt = d->sectorAt = TDO_NEVER;
	d->sectorSize = 2048;
	d->speed = 1;
	d->mediaChanged = d->changed = t->disc != NULL;
	d->flags = FLAG_DOOR | (t->disc ? FLAG_DISC | FLAG_SPINNING | FLAG_READY : 0);
}

// What the drive was doing and had to say is dropped
void driveStop(struct Tdo* t) {
	struct TdoDrive* const d = &t->drive;
	d->statusAt = d->sectorAt = TDO_NEVER;
	d->statusReady = false;
	d->commandLength = 0;
	d->sectors = 0;
	d->dataLength = d->dataRead = 0;
}

void driveDisc(struct Tdo* t) {
	struct TdoDrive* const d = &t->drive;
	d->flags = FLAG_DOOR | (d->flags & FLAG_DOUBLE) | (t->disc ? FLAG_DISC | FLAG_SPINNING | FLAG_READY : 0);
	d->sectors = 0;
	d->sectorAt = TDO_NEVER;
	d->dataLength = d->dataRead = 0;
	d->mediaChanged = d->changed = true;
}

static void leadOut(struct Tdo* t, uint8_t msf[3], struct Toc* toc) {
	discToc(t->disc, toc);
	LBA_to_AMSF((int32_t) toc->tracks[100].lba, &msf[0], &msf[1], &msf[2]);
}

static bool needDisc(struct Tdo* t) {
	if (t->disc) {
		return true;
	}
	t->drive.flags |= FLAG_ERROR;
	t->drive.error = ERROR_NOT_READY;
	return false;
}

static int64_t sectorTime(const struct Tdo* t) { return TDO_CLOCK / 75 / t->drive.speed; }

// Fills in the answer after its first byte, the command; returns its length without the flags at the end
static int answer(struct Tdo* t, uint8_t* out) {
	struct TdoDrive* const d = &t->drive;
	const uint8_t* const in = d->command;
	struct Toc toc;
	uint8_t msf[3];
	switch (in[0]) {
	case 0x02:
		d->flags |= t->disc ? FLAG_SPINNING | FLAG_READY : 0;
		return 0;
	case 0x03:
		d->flags &= ~FLAG_SPINNING;
		return 0;
	case 0x09:
		if (in[1] == 0) {
			int const size = in[3] << 8 | in[4];
			d->sectorSize = size > 0 && size <= (int) sizeof(d->data) ? size : 2048;
		} else if (in[1] == 3) {
			d->speed = in[2] & 0x80 ? 2 : 1;
			d->flags = (d->flags & ~FLAG_DOUBLE) | (d->speed == 2 ? FLAG_DOUBLE : 0);
		}
		return 0;
	case 0x0B:
		d->sectors = 0;
		d->sectorAt = TDO_NEVER;
		d->dataLength = d->dataRead = 0;
		return 0;
	case 0x10:
		if (needDisc(t)) {
			// By minute, second and frame, or by sector
			d->lba = in[4] & 1 ? in[1] << 16 | in[2] << 8 | in[3] : AMSF_to_LBA(in[1], in[2], in[3]);
			d->sectors = in[5] << 8 | in[6];
			d->dataLength = d->dataRead = 0;
			d->flags |= FLAG_SPINNING;
			d->sectorAt = d->sectors ? t->cpu.time + ANSWER_TIME + sectorTime(t) : TDO_NEVER;
		}
		return 0;
	case 0x80:
		out[0] = 0xAA;
		out[1] = 0x55;
		return 2;
	case 0x82:
		memset(out, 0, 8);
		out[1] = d->error;
		d->error = 0;
		d->flags &= ~FLAG_ERROR;
		return 8;
	case 0x83:
		memcpy(out, (const uint8_t[]) { 0x00, 0x10, 0x00, 0x01, 0, 0, 0, 0, 0, 0 }, 10);
		return 10;
	case 0x85: case 0x8D:
		if (needDisc(t)) {
			leadOut(t, msf, &toc);
			memcpy(out, (const uint8_t[]) { 0, msf[0], msf[1], msf[2], 0, 0 }, 6);
			return 6;
		}
		return 0;
	case 0x8B:
		if (needDisc(t)) {
			leadOut(t, msf, &toc);
			memcpy(out, (const uint8_t[]) { toc.disc_type, toc.first_track, toc.last_track, msf[0], msf[1], msf[2] }, 6);
			return 6;
		}
		return 0;
	case 0x8C:
		if (needDisc(t)) {
			leadOut(t, msf, &toc);
			int const track = in[2];
			if (track > toc.last_track || (track && track < toc.first_track)) {
				d->flags |= FLAG_ERROR;
				d->error = ERROR_ADDRESS;
				return 0;
			}
			struct TocTrack const* const e = &toc.tracks[track ? track : 100];
			LBA_to_AMSF((int32_t) e->lba, &msf[0], &msf[1], &msf[2]);
			memcpy(out, (const uint8_t[]) { 0, (uint8_t) (e->adr << 4 | e->control), (uint8_t) (track ? track : toc.first_track),
				track ? 0 : toc.last_track, msf[0], msf[1], msf[2], 0 }, 8);
			return 8;
		}
		return 0;
	}
	return 0;
}

void driveCommand(struct Tdo* t, uint8_t value) {
	struct TdoDrive* const d = &t->drive;
	d->command[d->commandLength++] = value;
	// An abort is one byte alone
	if (d->commandLength < 7 && d->command[0] != 0x08) {
		return;
	}
	d->commandLength = 0;
	const uint8_t* const in = d->command;
	tdoLog(t, "drive %02x %02x %02x %02x %02x %02x %02x", in[0], in[1], in[2], in[3], in[4], in[5], in[6]);
	d->statusReady = false;
	d->statusRead = 0;
	if (in[0] == 0x08) {
		d->sectors = 0;
		d->sectorAt = TDO_NEVER;
	}
	d->status[0] = in[0];
	int const length = answer(t, d->status + 1);
	d->status[length + 1] = d->flags;
	d->statusLength = (uint8_t) (length + 2);
	// A read's answer comes after its last sector
	d->statusAt = in[0] == 0x10 && d->sectors ? TDO_NEVER : t->cpu.time + ANSWER_TIME;
	tdoDue(t, driveNext(t));
}

uint8_t driveStatus(struct Tdo* t) {
	struct TdoDrive* const d = &t->drive;
	if (!d->statusReady) {
		return 0;
	}
	uint8_t const value = d->status[d->statusRead++ & 15];
	d->statusReady = d->statusRead < d->statusLength;
	return value;
}

uint8_t driveData(struct Tdo* t) {
	struct TdoDrive* const d = &t->drive;
	return driveHasData(t) ? d->data[d->dataRead++] : 0;
}

void driveRun(struct Tdo* t) {
	struct TdoDrive* const d = &t->drive;
	if (t->now >= d->statusAt) {
		d->statusAt = TDO_NEVER;
		d->statusReady = true;
		clioDrive(t);
	}
	if (t->now >= d->sectorAt) {
		d->sectorAt += sectorTime(t);
		if (driveHasData(t)) {
			return;               // (the last one hasn't been taken: the disc comes round again)
		}
		if (!d->sectors || !t->disc) {
			d->sectorAt = TDO_NEVER;
			return;
		}
		uint8_t raw[2352 + 96];
		discReadRaw(t->disc, d->lba++, raw);
		// A data sector's own bytes come after its sync and header
		memcpy(d->data, d->sectorSize == 2048 ? raw + 16 : raw, d->sectorSize);
		d->dataLength = d->sectorSize;
		d->dataRead = 0;
		if (!--d->sectors) {
			d->statusAt = t->now + ANSWER_TIME;
		}
		tdoLog(t, "sector %d: %02x %02x %02x %02x %02x %02x %02x %02x", d->lba - 1, d->data[0], d->data[1], d->data[2], d->data[3],
			d->data[4], d->data[5], d->data[6], d->data[7]);
		clioDrive(t);
	}
}
