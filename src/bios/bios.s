@ Copyright (c) 2026 Magnominus
@
@ SPDX-License-Identifier: GPL-2.0-or-later

@ arq3DO's own boot ROM, used when there is no console's: it sets the hardware up, reads the disc's label and
@ index, loads the disc's own system and starts it. Meanwhile the intro plays (intro.c), and then the disc's title
@ picture is shown. Without a disc it says so on a plain screen.
@
@ Nothing of a console's ROM is in it, and none was read for it. It was written from arq3DO's own source, the
@ files on the discs, and what a disc's system was seen to be given and to ask for.
@
@ The ARM60 is an ARMv3: no halfwords, no long multiplies, no BX.
@
@ r0-r3 and r12 are a routine's own, r4-r11 are kept.

	.equ CLIO, 0x03400000
	.equ MADAM, 0x03300000
	.equ NVRAM, 0x03140000
	@ CLIO's registers
	.equ CSTAT, 0x28
	.equ CSTAT_DISC, 0x40
	.equ CSTAT_WATCHDOG, 0x02
	.equ ADBIO, 0x84
	.equ VCNT, 0x34
	.equ CHANGED, 0x410
	.equ SELECT, 0x500
	.equ POLL, 0x540
	.equ COMMAND, 0x580
	.equ DATA, 0x5C0
	.equ POLL_STATUS, 0x10
	.equ POLL_DATA, 0x20
	.equ POLL_RESET, 0x08
	.equ POLL_MEDIA, 0x80
	@ The drive's flags, the last byte of each answer
	.equ DRIVE_DISC, 0x40
	.equ DRIVE_ERROR, 0x10

	@ Memory while this runs. The disc's system gets all of it empty, but for what it is given
	.equ BUFFER, 0x00100000        @ a file as it is on the disc
	.equ OWN, 0x001F0000           @ this ROM's part, to the DRAM's end
	.equ LABEL, OWN                @ the disc's label
	.equ SECTOR, OWN + 0x800       @ the index, then a folder's block
	.equ STACK, 0x001F8000         @ and .main from there on
	.equ DRAM_END, 0x00200000
	.equ SCREEN, 0x00200000        @ in the VRAM: the frame buffer
	.equ LIST, 0x002F0000          @ and the display list
	.equ TITLE, 0x002A2000         @ the disc's title picture, and its display list: the system finds them on the screen
	.equ TITLE_END, TITLE + 320 * 240 * 2
	.equ TITLE_LIST, LIST + 0xC00
	.equ TITLE_LIST_END, LIST + 0x1000
	.equ VRAM_END, 0x00300000

	@ A word at the memory's end: this number there says not to play the intro again
	.equ AGAIN, 0x001FFFFC
	.equ AGAIN_KEY, 0x61335244

	.equ INFO, 0x7560              @ what the system is told about the volume

	.equ SYSTEM_STACK, 0xDEC8

	.equ PAPER, 0x0866             @ colours: five bits each of red, green and blue
	.equ INK, 0x7FFF
	.equ PALE, 0x4E73
	.equ ACCENT, 0x7F6C

@ ---------------------------------------------------------------------------------------------------------------
@ In the ROM

	.section .boot, "ax"
	.globl _start
_start:
	@ The ROM is at address 0 too, until something is written there
	ldr pc, =cold
	.ltorg
	.org 0x10
	@ What an emulator may change. Bit 0: no intro
settings:
	.word 0
	.ascii "arq3DO"
	.align 4

cold:
	msr cpsr_cxsf, #0xD3           @ supervisor, no interrupts
	@ A system that finds its disc changed starts the ARM again, and only that. Everything has to: the watchdog does it
	mov r0, #MADAM
	mov r1, #0x29                  @ 2 MB of DRAM and 1 MB of VRAM
	str r1, [r0, #4]
	ldr r2, =AGAIN
	mov r0, #CLIO
	ldr r1, [r0, #CSTAT]
	tst r1, #CSTAT_DISC
	movne r1, #0
	strne r1, [r0, #CSTAT]
	movne r1, #0xC8
	strne r1, [r0, #ADBIO]
1:	bne 1b
	@ That, or a disc put in while the screen asked for one: no intro. r11 is kept for main
	tst r1, #CSTAT_WATCHDOG
	ldrne r11, =AGAIN_KEY
	ldreq r11, [r2]
	mov r1, #0
	str r1, [r2]
	mov r0, #MADAM
	ldr r1, =0x178906              @ how long the ROM takes
	str r1, [r0, #0xC]
	mov r1, #0
	str r1, [r1]                   @ the DRAM is at address 0 from now on
	ldr r0, =main_rom
	ldr r1, =main_ram
	ldr r2, =main_end
1:	ldmia r0!, {r3-r10}
	stmia r1!, {r3-r10}
	cmp r1, r2
	blo 1b
	ldr sp, =STACK
	ldr pc, =main
	.ltorg


@ The end, with r13 at the registers the system wants (r0-r8, then where it starts): wipes this ROM's part of
@ the memory, and goes there
	.globl leave
leave:
	ldmia sp, {r0-r8, lr}
	ldr r9, =OWN
	mov r11, #0
1:	.rept 8
	str r11, [r9], #4
	.endr
	cmp r9, #DRAM_END
	blo 1b
	mov r9, #0
	mov r10, #0
	mov r12, #0
	ldr r13, =SYSTEM_STACK         @ (the system's first calls need one)
	ldr r12, =0x600000D3
	msr cpsr_cxsf, r12
	mov r12, #0
	mov pc, lr
	.ltorg

@ ---------------------------------------------------------------------------------------------------------------
@ In the DRAM

	.section .main, "ax"
main:
	ldr r0, =hardware
1:	ldmia r0!, {r1, r2}            @ an address, and what goes there
	cmp r1, #0
	strne r2, [r1]
	bne 1b
	@ All memory but this ROM's own
	mov r0, #0
	ldr r1, =OWN
	bl clear
	mov r0, #SCREEN
	mov r1, #VRAM_END
	bl clear
	bl battery
	bl region
	cmp r0, #280
	movls r0, #0
	movhi r0, #1
	ldr r1, =AGAIN_KEY
	cmp r11, r1
	ldrne r1, =settings
	ldrne r1, [r1]
	eorne r1, r1, #1
	andne r1, r1, #1
	moveq r1, #0
	bl introStart
	bl drive_open
	bl drive_flags
	tst r0, #DRIVE_DISC
	ldreq r0, =no_disc
	beq message
	b start_disc

@ Shows a message (r0) and waits until the disc is another: then everything starts again
message:
	mov r4, r0
	bl intro_wait
	ldr r0, =LIST
	mov r1, #SCREEN
	mov r2, #0
	bl display
	mov r0, r4
	bl show
	bl drive_flags
	and r4, r0, #DRIVE_DISC
1:	mov r0, #30
	bl wait_fields
	bl drive_flags
	and r0, r0, #DRIVE_DISC
	cmp r0, r4
	beq 1b
	cmp r0, #0
	ldreq r0, =no_disc             @ taken out
	beq message
	mov r0, #60
	bl wait_fields
	ldr r0, =AGAIN
	ldr r1, =AGAIN_KEY
	str r1, [r0]
	ldr pc, =cold

@ Lets the intro do what a new field wants done. Keeps all registers, so that it can go into any loop
tick:
	stmfd sp!, {r0-r3, r12, lr}
	bl introTick
	ldmfd sp!, {r0-r3, r12, pc}

@ Waits until the intro is over
intro_wait:
	stmfd sp!, {lr}
1:	bl introTick
	cmp r0, #0
	bne 1b
	bl introEnd
	ldmfd sp!, {pc}

@ r0 to r1 becomes 0
clear:
	stmfd sp!, {r4-r9, lr}
	mov r2, #0
	mov r3, #0
	mov r4, #0
	mov r5, #0
	mov r6, #0
	mov r7, #0
	mov r8, #0
	mov r9, #0
1:	stmia r0!, {r2-r9}
	cmp r0, r1
	blo 1b
	ldmfd sp!, {r4-r9, pc}

@ The battery's memory, a byte to a word: made an empty volume if it isn't one. That is a label like a disc's and a list
@ of blocks, the first of which holds nothing and the second all that is free
battery:
	stmfd sp!, {r4, lr}
	ldr r0, =NVRAM
	ldr r1, [r0]
	ldr r2, [r0, #4]
	and r1, r1, #0xFF
	and r2, r2, #0xFF
	cmp r1, #1
	cmpeq r2, #0x5A
	ldmeqfd sp!, {r4, pc}
	mov r1, #0
	add r2, r0, #0x20000
1:	str r1, [r0], #4
	cmp r0, r2
	blo 1b
	ldr r4, =volume
2:	ldmia r4!, {r1, r2}            @ where a word goes, and the word; the last is where nothing is
	cmp r1, #0
	ldmltfd sp!, {r4, pc}
	ldr r0, =NVRAM
	add r0, r0, r1, lsl #2
	mov r3, #4
3:	mov r2, r2, ror #24            @ (the top byte first)
	str r2, [r0], #4
	subs r3, r3, #1
	bne 3b
	b 2b

@ ---- The picture

@ The number of lines says which television it is for: r0 and "lines" the last one's number
region:
	mov r3, #CLIO
	mov r0, #0
	mov r12, #2                    @ (the first field may have begun already)
	ldr r1, [r3, #VCNT]
1:	ldr r2, [r3, #VCNT]
	eor r1, r1, r2
	tst r1, #0x800
	mov r1, r2
	subne r12, r12, #1
	mov r2, r2, lsl #21
	mov r2, r2, lsr #21
	cmp r2, r0
	movhi r0, r2
	cmp r12, #0
	bne 1b
	ldr r1, =lines
	str r0, [r1]
	mov pc, lr

@ Makes a display list at r0, and shows it: dark lines, then those of the frame buffer at r1, which is 320 by 240, or
@ 384 by 288 if r2 isn't 0 (for PAL)
	.globl display
display:
	cmp r2, #0
	ldrne r12, =0x00A10000 | 33 << 9 | 288
	ldreq r12, =0x00210000 | 33 << 9 | 240
	movne r2, #16
	bne 1f
	ldr r2, =lines
	ldr r2, [r2]
	cmp r2, #280
	mov r2, #16
	movhi r2, #40                  @ (PAL shows 288)
1:
	add r3, r0, #0x20
	str r2, [r0]
	str r3, [r0, #12]
	@ The picture's entry: its address, and 32 colours that go up evenly
	str r12, [r3]
	str r1, [r3, #4]
	str r1, [r3, #8]
	add r2, r0, #0x200
	str r2, [r3, #12]
	mov r1, #0xE0000000            @ the border's colour
	str r1, [r3, #16]
	add r3, r3, #20
	mov r1, #0
1:	mov r2, r1, lsl #3
	orr r2, r2, r1, lsr #2
	orr r2, r2, r2, lsl #8
	orr r2, r2, r2, lsl #8         @ (the top byte is the next line's)
	bic r2, r2, #0xFF000000
	orr r2, r2, r1, lsl #24
	str r2, [r3], #4
	add r1, r1, #1
	cmp r1, #32
	blo 1b
	@ And dark to the end, then the same again
	mov r1, #0x1F
	str r1, [r0, #0x200]
	str r0, [r0, #0x20C]
	mov r1, #MADAM
	str r0, [r1, #0x580]
	mov r2, #0x16000
	str r2, [r1, #8]
	mov pc, lr

@ Waits for r0 fields to begin
wait_fields:
	mov r3, #CLIO
	ldr r1, [r3, #VCNT]
1:	ldr r2, [r3, #VCNT]
	eor r1, r1, r2
	tst r1, #0x800
	mov r1, r2
	subne r0, r0, #1
	cmp r0, #0
	bne 1b
	mov pc, lr

@ An empty screen with a message: r0 is its heading, a line under it, and another, each ended by a 0
show:
	stmfd sp!, {r4-r9, lr}
	mov r9, r0
	mov r0, #SCREEN
	ldr r1, =PAPER * 0x10001
	add r2, r0, #320 * 240 * 2
1:	str r1, [r0], #4
	cmp r0, r2
	blo 1b
	ldr r0, =name
	mov r1, #64
	mov r2, #5
	ldr r3, =ACCENT
	bl text
	mov r0, r9
	mov r1, #124
	mov r2, #2
	ldr r3, =INK
	bl text
	mov r1, #152
	mov r2, #1
	ldr r3, =PALE
	bl text
	mov r1, #166
	mov r2, #1
	ldr r3, =PALE
	bl text
	ldmfd sp!, {r4-r9, pc}

@ Writes the text at r0 in the middle of the line at r1, r2 dots to each of a letter's, in the colour r3. Leaves r0
@ after its end
text:
	stmfd sp!, {r4-r11, lr}
	mov r4, r0
	mov r5, r1
	mov r6, r2
	mov r7, r3
1:	ldrb r1, [r0], #1
	cmp r1, #0
	bne 1b
	sub r1, r0, r4
	sub r1, r1, #1                 @ its letters, six dots each
	add r1, r1, r1, lsl #1
	mul r2, r1, r6                 @ (half the width)
	rsb r8, r2, #160               @ x
2:	ldrb r9, [r4], #1
	cmp r9, #0
	beq 9f
	ldr r0, =font
	sub r9, r9, #32
	rsb r9, r9, r9, lsl #3
	add r9, r9, r0
	mov r10, #0                    @ the row
3:	ldrb r11, [r9, r10]
	mov r12, #0                    @ the dot
4:	tst r11, #0x10
	beq 7f
	@ A square of r6 by r6 dots
	mla r1, r10, r6, r5
	mov r2, r6
5:	mla r0, r12, r6, r8
	mov r3, r1, lsr #1
	add r3, r3, r3, lsl #2
	add r0, r0, r3, lsl #6         @ (320 words to two lines)
	mov r0, r0, lsl #2
	add r0, r0, #SCREEN
	tst r1, #1
	addne r0, r0, #2
	mov r3, r6
	mov r14, r7, lsr #8
6:	strb r14, [r0]
	strb r7, [r0, #1]
	add r0, r0, #4
	subs r3, r3, #1
	bne 6b
	add r1, r1, #1
	subs r2, r2, #1
	bne 5b
7:	mov r11, r11, lsl #1
	add r12, r12, #1
	cmp r12, #5
	blo 4b
	add r10, r10, #1
	cmp r10, #7
	blo 3b
	add r8, r8, r6, lsl #2
	add r8, r8, r6, lsl #1
	b 2b
9:	mov r0, r4
	ldmfd sp!, {r4-r11, pc}
	.ltorg

@ ---- The drive: seven bytes out, a few in, the last of which are its flags

@ Lets go of what it was doing, and sets it to double speed and sectors of 2048 bytes
drive_open:
	stmfd sp!, {lr}
	mov r3, #CLIO
	mov r0, #0
	str r0, [r3, #SELECT]
	mov r0, #POLL_RESET | POLL_MEDIA
	str r0, [r3, #POLL]
	mov r0, #0
	str r0, [r3, #POLL]
	ldr r0, [r3, #CHANGED]         @ (reading it is what takes note of the disc)
	ldr r0, =drive_errors
	bl drive_ask
	ldr r0, =drive_spin
	bl drive_ask
	ldr r0, =drive_double
	bl drive_ask
	ldr r0, =drive_data
	bl drive_ask
	ldmfd sp!, {pc}

@ r0: the drive's flags, with its last error forgotten
drive_flags:
	ldr r0, =drive_errors

@ Sends the command at r0; r0 is the last byte of the answer, or 0 when there is none
drive_ask:
	stmfd sp!, {lr}
	bl drive_send
	bl drive_answer
	ldmfd sp!, {pc}

drive_send:
	mov r3, #CLIO
	mov r2, #7
1:	ldrb r1, [r0], #1
	str r1, [r3, #COMMAND]
	subs r2, r2, #1
	bne 1b
	mov pc, lr

@ Waits for the bits r0 in the drive's poll register, or some seconds. Comes back with those that are set; 0: none came
drive_wait:
	stmfd sp!, {lr}
	mov r3, #CLIO
	mov r12, #0x200                @ fields
	ldr r1, [r3, #VCNT]
1:	bl tick
	ldr r2, [r3, #POLL]
	ands r2, r2, r0
	movne r0, r2
	ldmnefd sp!, {pc}
	ldr r2, [r3, #VCNT]
	eor r1, r1, r2
	tst r1, #0x800
	mov r1, r2
	beq 1b
	subs r12, r12, #1
	bne 1b
	mov r0, #0
	ldmfd sp!, {pc}

drive_answer:
	stmfd sp!, {lr}
	mov r0, #POLL_STATUS
	bl drive_wait
	cmp r0, #0
	beq 2f
	mov r0, #0
1:	ldr r1, [r3, #POLL]
	tst r1, #POLL_STATUS
	ldrne r0, [r3, #COMMAND]
	bne 1b
2:	and r0, r0, #0xFF
	ldmfd sp!, {pc}

@ Reads r1 sectors from r0 on to r2. r0: 0 if all went well, and the flags say so
drive_read:
	stmfd sp!, {r4-r7, lr}
	mov r4, r1
	mov r5, r2
	ldr r2, =command
	mov r3, #0x10
	strb r3, [r2]
	mov r3, r0, lsr #16
	strb r3, [r2, #1]
	mov r3, r0, lsr #8
	strb r3, [r2, #2]
	strb r0, [r2, #3]
	mov r3, #1                     @ (a sector's number, not minutes and seconds)
	strb r3, [r2, #4]
	mov r3, r1, lsr #8
	strb r3, [r2, #5]
	strb r1, [r2, #6]
	mov r0, r2
	bl drive_send
1:	mov r0, #POLL_DATA | POLL_STATUS
	bl drive_wait
	tst r0, #POLL_DATA             @ (an answer before the data is an error's)
	beq 8f
	mov r6, #2048
2:	ldr r0, [r3, #DATA]
	ldr r1, [r3, #DATA]
	ldr r2, [r3, #DATA]
	ldr r7, [r3, #DATA]
	and r1, r1, #0xFF
	and r2, r2, #0xFF
	and r7, r7, #0xFF
	orr r0, r1, r0, lsl #8
	orr r0, r2, r0, lsl #8
	orr r0, r7, r0, lsl #8
	str r0, [r5], #4
	subs r6, r6, #4
	bne 2b
	subs r4, r4, #1
	bne 1b
	bl drive_answer
	tst r0, #DRIVE_ERROR
	moveq r0, #0
	movne r0, #1
	ldmfd sp!, {r4-r7, pc}
8:	cmp r0, #0
	blne drive_answer
	mov r0, #1
	ldmfd sp!, {r4-r7, pc}
	.ltorg

	.include "disc.s"

@ ---- What doesn't change

drive_errors:	.byte 0x82, 0, 0, 0, 0, 0, 0
drive_spin:	.byte 0x02, 0, 0, 0, 0, 0, 0
drive_double:	.byte 0x09, 3, 0x80, 0, 0, 0, 0
drive_data:	.byte 0x09, 0, 0, 8, 0, 0, 0
command:	.space 7

name:		.asciz "arq3DO"
no_disc:	.asciz "No disc"
		.asciz "Put a 3DO disc in the drive."
		.asciz "It starts by itself."
bad_disc:	.asciz "This isn't a 3DO disc"
		.asciz "Put another one in the drive."
		.asciz "Music CDs need a console's own ROM."
bad_read:	.asciz "The disc can't be read"
		.asciz "Its label is there, but not the system"
		.asciz "it should start with."
	.align 2
lines:		.word 0

	.equ BLOCKS, 0x84              @ in the battery's memory, after its label
	.equ HEAD, 0x14
	.equ FREE, BLOCKS + HEAD
volume:
	.word 0x00, 0x015A5A5A
	.word 0x04, 0x5A5A0200         @ linked blocks
	.ascii "\0\0\0\50nvra\0\0\0\54m\0\0\0"
	.word 0x48, 0xFFFFFFFF         @ its number, the size of a block, how many
	.word 0x4C, 1
	.word 0x50, 0x8000
	.word 0x54, 0xFFFFFFFE         @ its folder's number, and where that is
	.word 0x5C, 1
	.word 0x64, BLOCKS
	.word BLOCKS, 0x855A02B6       @ what a block is, the next, the last, its size, and its head's
	.word BLOCKS + 4, FREE
	.word BLOCKS + 8, FREE
	.word BLOCKS + 12, HEAD
	.word BLOCKS + 16, HEAD
	.word FREE, 0x7AA565BD
	.word FREE + 4, BLOCKS
	.word FREE + 8, BLOCKS
	.word FREE + 12, 0x8000 - FREE
	.word FREE + 16, HEAD
	.word -1, 0

@ The settings a disc's system finds
hardware:
	.word MADAM + 0x218, 0x1F0
	.word CLIO + CSTAT, 0
	.word CLIO + 0x4C, 0xFFFFFFFF  @ no interrupts enabled, none waiting
	.word CLIO + 0x6C, 0xFFFFFFFF
	.word CLIO + 0x44, 0xFFFFFFFF
	.word CLIO + 0x64, 0xFFFFFFFF
	.word CLIO + 0x08, 0x7FF       @ the lines that interrupt
	.word CLIO + 0x0C, 5
	.word CLIO + 0x24, 0xC0050F0F
	.word CLIO + 0x80, 0xBA
	.word CLIO + 0x84, 0x40
	.word CLIO + 0x88, 1
	.word CLIO + 0x308, 0xFFFFFFFF @ no DMA
	.word CLIO + 0x404, 0x800
	.word CLIO + 0x204, 0xFFFFFFFF @ the timers stand still while they are set
	.word CLIO + 0x20C, 0xFFFFFFFF
	.word CLIO + 0x220, 0x150      @ 16 us to a tick
	.word CLIO + 0x100, 0xF423
	.word CLIO + 0x104, 0xF423
	.word CLIO + 0x108, 0xFFFF
	.word CLIO + 0x10C, 0xFFFF
	.word CLIO + 0x110, 0xFFFF
	.word CLIO + 0x114, 0xFFFF
	.word CLIO + 0x118, 0xFFFF
	.word CLIO + 0x11C, 0x3A8
	.word CLIO + 0x170, 0x3D
	.word CLIO + 0x174, 0x3D
	.word CLIO + 0x178, 0xFFFF
	.word CLIO + 0x17C, 0
	.word CLIO + 0x200, 0x00400773
	.word CLIO + 0x208, 0x73000000
	.word 0, 0
