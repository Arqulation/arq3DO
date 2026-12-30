/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The CD drive (Matsushita's CR-560-B): commands of seven bytes in, an answer of a few bytes out, and
// sectors as they come round. The commands are from MAME 0.289's notes on it and what the ROMs expect.
//
// The drive has 32 KB of its own that it reads into, also past what it was asked for, until they are full. So a sector
// taken late, or the next request coming a little after the last, costs a film no turn of the disc. (That it reads on
// by itself is inferred: films that need nearly all of the drive's speed ask for 32 KB at a time)
//
// CD audio is only more sectors: the console's own player reads them with their subcode and plays them through the
// DSP.
//
// TODO: the drive playing a disc by itself (0x0E, 0x0F), and the time a change of speed takes.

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
	HAND_TIME = TDO_CLOCK / 1000000 * 100,        // from one sector of the buffer to the next (a guess)
	BUFFER = 32768,
	ERROR_NOT_READY = 0x03,
	ERROR_ADDRESS = 0x05,
};

// Nothing is asked for any more, and what the buffer has is dropped
static void stopReading(struct TdoDrive* d) {
	d->sectors = 0;
	d->sectorAt = d->handAt = TDO_NEVER;
	d->lba = d->head;
	d->dataLength = d->dataRead = 0;
}

void driveReset(struct Tdo* t) {
	struct TdoDrive* const d = &t->drive;
	d->statusAt = d->sectorAt = d->handAt = TDO_NEVER;
	d->sectorSize = 2048;
	d->subcode = false;
	d->speed = 1;
	d->mediaChanged = d->changed = t->disc != NULL;
	d->flags = FLAG_DOOR | (t->disc ? FLAG_DISC | FLAG_SPINNING | FLAG_READY : 0);
}

// What the drive was doing and had to say is dropped
void driveStop(struct Tdo* t) {
	struct TdoDrive* const d = &t->drive;
	d->statusAt = TDO_NEVER;
	d->statusReady = false;
	d->commandLength = 0;
	stopReading(d);
}

void driveDisc(struct Tdo* t, bool open) {
	struct TdoDrive* const d = &t->drive;
	d->flags = (open ? 0 : FLAG_DOOR) | (d->flags & FLAG_DOUBLE) | (t->disc ? FLAG_DISC | FLAG_SPINNING | FLAG_READY : 0);
	stopReading(d);
	// (The tray closing is what it reports)
	d->mediaChanged = d->changed = !open;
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

static int64_t sectorTime(const struct Tdo* t) { return tdoTicks(t, TDO_CLOCK / 75 / t->drive.speed) / (t->discRate ? t->discRate : 1); }

static int64_t root(int64_t v) {
	int64_t r = 0;
	for (int64_t bit = (int64_t) 1 << 30; bit; bit >>= 1) {
		r += (r + bit) * (r + bit) <= v ? bit : 0;
	}
	return r;
}

// How far out a sector is, in micrometres from the disc's middle: the spiral goes from 25 mm to 58 mm in 74 minutes
static int64_t radius(int32_t lba) { return root(25000LL * 25000 + (lba > 0 ? lba : 0) * 8225LL); }

// How long until the head has a sector under it, from the one it would read next. A little ahead is only waited for;
// anything else is a seek: 100 ms for the shortest, 320 for a third of the way across and 480 for all of it, the wait
// for the disc to come round included. (320 is the average the drive is said to have; no real one's was measured)
static int64_t seekTime(const struct Tdo* t, int32_t from, int32_t to) {
	enum { WAITED_FOR = 16, STROKE = 33000 };
	if (to >= from && to - from <= WAITED_FOR) {
		return (to - from) * sectorTime(t);
	}
	int64_t const out = radius(to) - radius(from), far = out < 0 ? -out : out;
	int64_t const time = TDO_CLOCK / 10 + TDO_CLOCK / 100 * 38 * root((far < STROKE ? far : STROKE) * STROKE) / STROKE;
	return tdoTicks(t, time) / (t->discSeek ? t->discSeek : 1);
}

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
			// The kind of sector, its size, and with bit 6 its subcode after it
			int const size = in[3] << 8 | in[4];
			d->sectorSize = size > 0 && size <= 2352 ? size : 2048;
			d->subcode = in[5] & 0x40;
			d->head = d->lba;
		} else if (in[1] == 3) {
			d->speed = in[2] & 0x80 ? 2 : 1;
			d->flags = (d->flags & ~FLAG_DOUBLE) | (d->speed == 2 ? FLAG_DOUBLE : 0);
		}
		return 0;
	case 0x0B:
		stopReading(d);
		return 0;
	case 0x10:
		if (needDisc(t)) {
			// By minute, second and frame, or by sector
			int32_t const lba = in[4] & 1 ? in[1] << 16 | in[2] << 8 | in[3] : AMSF_to_LBA(in[1], in[2], in[3]);
			bool const buffered = lba >= d->lba && lba < d->head, goesOn = lba == d->head && d->sectorAt != TDO_NEVER;
			int32_t const from = d->head;
			d->lba = lba;
			d->sectors = in[5] << 8 | in[6];
			d->dataLength = d->dataRead = 0;
			d->flags |= FLAG_SPINNING;
			int64_t const at = t->cpu.time + tdoTicks(t, ANSWER_TIME);
			d->handAt = TDO_NEVER;
			if (d->sectors && buffered) {
				d->handAt = at;
				d->sectorAt = d->sectorAt == TDO_NEVER ? at + sectorTime(t) : d->sectorAt;
			} else if (!goesOn) {
				d->head = lba;
				d->sectorAt = d->sectors ? at + seekTime(t, from, lba) + sectorTime(t) : TDO_NEVER;
			}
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
	case 0x87:
		// Where the last sector read was, by its subcode Q. (The ROM takes ten bytes; their order is a guess: the
		// FZ-10's player asks for them, and shows the right time without them)
		if (needDisc(t)) {
			uint8_t pw[96] = { 0 }, q[12] = { 0 };
			discReadPw(t->disc, d->lba > 0 ? d->lba - 1 : 0, pw);
			for (int i = 0; i < 96; i++) {
				q[i >> 3] |= (pw[i] >> 6 & 1) << (7 - (i & 7));
			}
			out[0] = 0x80;
			out[1] = (uint8_t) (q[0] << 4 | q[0] >> 4);
			static const uint8_t order[] = { 1, 2, 7, 8, 9, 3, 4, 5 };
			for (int i = 0; i < 8; i++) {
				uint8_t const v = q[order[i]];
				out[2 + i] = v == 0xAA ? v : (uint8_t) ((v >> 4) * 10 + (v & 15));
			}
			return 10;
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
		stopReading(d);
	}
	d->status[0] = in[0];
	int const length = answer(t, d->status + 1);
	d->status[length + 1] = d->flags;
	d->statusLength = (uint8_t) (length + 2);
	// A read's answer comes after its last sector
	d->statusAt = in[0] == 0x10 && d->sectors ? TDO_NEVER : t->cpu.time + tdoTicks(t, ANSWER_TIME);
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
	if (!driveHasData(t)) {
		return 0;
	}
	uint8_t const value = d->data[d->dataRead++];
	if (d->dataRead == d->dataLength && d->sectors && d->lba < d->head) {
		d->handAt = (t->cpu.time > t->now ? t->cpu.time : t->now) + tdoTicks(t, HAND_TIME) / (t->discRate ? t->discRate : 1);
		tdoDue(t, d->handAt);
	}
	return value;
}

// A sector goes from the buffer to where the console takes it
static void handOver(struct Tdo* t) {
	struct TdoDrive* const d = &t->drive;
	if (!d->sectors || !t->disc || d->lba >= d->head || driveHasData(t)) {
		return;
	}
	uint8_t raw[2352 + 96];
	discReadRaw(t->disc, d->lba++, raw);
	// The size says what is left out: the sync, the header, and a Mode 2 sector's subheader
	int const from = d->sectorSize > 2340 ? 0 : d->sectorSize > 2336 ? 12 : d->sectorSize == 2048 && raw[15] == 2 ? 24 : 16;
	memcpy(d->data, raw + from, d->sectorSize);
	d->dataLength = d->sectorSize;
	if (d->subcode) {
		memcpy(d->data + d->sectorSize, raw + 2352, 96);
		d->dataLength += 96;
	}
	d->dataRead = 0;
	if (!--d->sectors) {
		d->statusAt = t->now + tdoTicks(t, ANSWER_TIME);
	}
	tdoLog(t, "sector %d: %02x %02x %02x %02x %02x %02x %02x %02x", d->lba - 1, d->data[0], d->data[1], d->data[2], d->data[3],
		d->data[4], d->data[5], d->data[6], d->data[7]);
	clioDrive(t);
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
		int const size = d->sectorSize + (d->subcode ? 96 : 0);
		if (!t->disc) {
			d->sectorAt = TDO_NEVER;
		} else if ((d->head - d->lba + 1) * size <= BUFFER) {
			d->head++;
			d->handAt = d->sectors && d->handAt == TDO_NEVER && !driveHasData(t) ? t->now : d->handAt;
		} else if (!d->sectors) {
			d->sectorAt = TDO_NEVER;  // (full, and nobody asks: it waits there)
		}
	}
	if (t->now >= d->handAt) {
		d->handAt = TDO_NEVER;
		handOver(t);
	}
}
