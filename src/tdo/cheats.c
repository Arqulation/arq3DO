/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// Cheats: values put into memory before every field.
//
// A code is an address and a value in hexadecimal, "0012A4C8 0063" (or with a colon or an equals sign between them): two
// digits of value are a byte, four a half word, eight a word, in the console's own order. Several are joined by a plus
// sign, a comma or a new line.
#include "jit.h"
#include "tdo.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

void cheatsClear(struct TdoCheats* c) { memset(c, 0, sizeof(*c)); }

static int digits(const char** at, uint32_t* value) {
	int count = 0;
	*value = 0;
	for (; isxdigit((unsigned char) **at); (*at)++, count++) {
		char const one[2] = { **at, 0 };
		*value = *value << 4 | (uint32_t) strtoul(one, NULL, 16);
	}
	return count;
}

bool cheatsAdd(struct TdoCheats* c, const char* code) {
	int const before = c->count;
	for (const char* at = code; *at; ) {
		if (isspace((unsigned char) *at) || *at == '+' || *at == ',' || *at == ';') {
			at++;
			continue;
		}
		struct TdoCheat cheat;
		int const length = digits(&at, &cheat.address);
		while (*at == ' ' || *at == '\t' || *at == ':' || *at == '=') {
			at++;
		}
		int const size = digits(&at, &cheat.value) / 2;
		bool const ends = !*at || isspace((unsigned char) *at) || *at == '+' || *at == ',' || *at == ';';
		if (!length || length > 8 || (size != 1 && size != 2 && size != 4) || !ends || c->count == TDO_CHEATS ||
				cheat.address > (uint32_t) (TDO_RAM_SIZE - size) || cheat.address & (uint32_t) (size - 1)) {
			c->count = before;
			return false;
		}
		cheat.size = size;
		c->all[c->count++] = cheat;
	}
	return c->count > before;
}

void cheatsApply(struct Tdo* t, const struct TdoCheats* c) {
	for (int i = 0; i < c->count; i++) {
		const struct TdoCheat* const cheat = &c->all[i];
		uint32_t* const word = &t->ram[cheat->address >> 2];
		int const shift = (4 - cheat->size - (int) (cheat->address & 3)) * 8;
		uint32_t const mask = (cheat->size == 4 ? 0xFFFFFFFF : (1u << cheat->size * 8) - 1) << shift;
		uint32_t const value = (*word & ~mask) | (cheat->value << shift & mask);
		if (value != *word) {
			*word = value;
			jitChanged(t, cheat->address & ~3u, 4);
		}
	}
}
