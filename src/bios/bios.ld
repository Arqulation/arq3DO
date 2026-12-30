/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
/* .boot runs in the ROM, .main is copied to the top of the DRAM and runs there */
SECTIONS
{
	.boot 0x03000000 : { *(.boot) . = ALIGN(16); }
	.main 0x001F8000 : AT (LOADADDR(.boot) + SIZEOF(.boot)) { *(.main) . = ALIGN(16); }
	main_rom = LOADADDR(.main);
	main_ram = ADDR(.main);
	main_end = ADDR(.main) + SIZEOF(.main);
	/DISCARD/ : { *(.text) *(.data) *(.bss) *(.ARM.attributes) *(.note*) }
}
