/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The matrix unit, driven as the system's operamath folio drives it, against the sums done plainly.

#include "tdo/tdo.h"

#include <stdio.h>
#include <stdlib.h>

static struct Tdo* t;
static int failures;

static void check(const char* what, uint32_t got, uint32_t want) {
	if (got != want) {
		printf("%s: %08x, should be %08x\n", what, got, want);
		failures++;
	}
}

static uint32_t seed = 1;

static int32_t number(void) {    // 16.16, up to +-32
	seed = seed * 1103515245 + 12345;
	return (int32_t) (seed >> 10 & 0x3FFFFF) - 0x200000;
}

static void waitForMadam(void) {
	while (madamRead(t, 0x7F8) & 1) {
		t->cpu.time++;
	}
}

int main(void) {
	t = calloc(1, sizeof(*t));
	madamReset(t);
	madamWrite(t, 0x7F4, 0xFFFFFFFF);
	madamWrite(t, 0x7F0, 0x65);

	int32_t m[16], v[100][4];
	for (int size = 3; size <= 4; size++) {
		for (int i = 0; i < 16; i++) {
			m[i] = number();
			madamWrite(t, 0x600 + i * 4, (uint32_t) m[i]);
		}
		for (int k = 0; k < 100; k++) {
			for (int i = 0; i < 4; i++) {
				v[k][i] = number();
			}
		}
		// The next vector goes in while the last one is worked on, whose result is there after the next start
		uint32_t const process = size == 4 ? 1 : 2;
		for (int k = 0; k <= 100; k++) {
			for (int i = 0; i < size && k < 100; i++) {
				madamWrite(t, 0x640 + i * 4, (uint32_t) v[k][i]);
			}
			waitForMadam();
			madamWrite(t, 0x7FC, k < 100 ? process : 0);
			for (int row = 0; row < size && k; row++) {
				int64_t sum = 0;
				for (int i = 0; i < size; i++) {
					sum += (int64_t) m[row * 4 + i] * v[k - 1][i];
				}
				check(size == 4 ? "4 x 4" : "3 x 3", madamRead(t, 0x660 + row * 4), (uint32_t) (sum >> 16));
			}
		}
	}

	// Projection: (2, -3, 4) by N/Z with N = 8 is (4, -6, 4)
	for (int i = 0; i < 12; i++) {
		madamWrite(t, 0x600 + i * 4, i % 5 ? 0 : 0x10000);
	}
	madamWrite(t, 0x680, 8 << 16);
	madamWrite(t, 0x684, 0);
	madamWrite(t, 0x640, 2 << 16);
	madamWrite(t, 0x644, (uint32_t) (-3 * 65536));
	madamWrite(t, 0x648, 4 << 16);
	madamWrite(t, 0x7FC, 3);
	check("N/Z before the banks are exchanged", madamRead(t, 0x698), 2 << 16);
	waitForMadam();
	madamWrite(t, 0x7FC, 0);
	check("x N/Z", madamRead(t, 0x660), 4 << 16);
	check("y N/Z", madamRead(t, 0x664), (uint32_t) (-6 * 65536));
	check("z", madamRead(t, 0x668), 4 << 16);

	// Too big for 16.16: the biggest number there is, by its sign
	madamWrite(t, 0x600, 0x7FFF0000);
	madamWrite(t, 0x7FC, 2);
	waitForMadam();
	madamWrite(t, 0x7FC, 0);
	check("overflow", madamRead(t, 0x660), 0x7FFFFFFF);
	check("its status", madamRead(t, 0x7F8), 0x24);
	free(t);
	printf("%d failures\n", failures);
	return failures != 0;
}
