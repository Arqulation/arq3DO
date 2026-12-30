@ Copyright (c) 2026 Magnominus
@
@ SPDX-License-Identifier: GPL-2.0-or-later

@ The disc: its label, its index, and the system it brings

start_disc:
	ldr r0, =bad_disc
	b message
	.ltorg
