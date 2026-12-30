@ Copyright (c) 2026 Magnominus
@
@ SPDX-License-Identifier: GPL-2.0-or-later

@ The disc: its label, its index, and the system it brings

	@ Entries of the index: 32 bytes each, 0x0F first, then the kind
	.equ KIND_SYSTEM, 0x07
	.equ KIND_START, 0x0D          @ the disc's own start-up code: this ROM does its work, but its version counts
	.equ KIND_MISC, 0x10
	.equ KIND_TITLE, 0x14          @ the title picture: 24 bytes, a frame buffer, then a signature
	.equ TITLE_HEAD, 24
	@ Where the system expects things
	.equ MISC_OLD, 0x1E000
	.equ MISC_NEW, 0xE000
	.equ VOLUMES, 0x9BC0           @ newer ones get the information block by way of this
	.equ SERVICES, 0x200
	@ What the service at +0xC says of the television
	.equ NTSC, 0x10101
	.equ PAL, 0x20203

@ Not a 3DO disc: if there is music on it, that is played until the disc is taken out
other_disc:
	bl intro_wait
	bl player
	cmp r0, #0
	ldreq r0, =bad_disc
	ldrne r0, =no_disc
	b message

start_disc:
	mov r0, #0
	mov r1, #1
	ldr r2, =LABEL
	bl drive_read
	cmp r0, #0
	bne 1f
	ldr r4, =LABEL
	ldmia r4, {r0, r1}
	ldr r2, =0x015A5A5A
	cmp r0, r2
	moveq r1, r1, lsr #16
	ldreq r2, =0x5A5A
	cmpeq r1, r2
1:	bne other_disc

	@ The index is right after it
	mov r0, #1
	mov r1, #1
	ldr r2, =SECTOR
	bl drive_read
	cmp r0, #0
	bne unreadable
	ldr r4, =SECTOR
	ldr r5, =index
	mov r6, #64                    @ (a sector holds no more)
2:	ldrb r0, [r4]
	cmp r0, #0x0F
	bne 5f
	ldrb r0, [r4, #1]
	mov r1, r5
3:	ldr r2, [r1], #16
	cmp r2, #0
	beq 4f                         @ not one that is needed
	cmp r2, r0
	bne 3b
	ldr r0, [r4]                   @ its version, where it is and how long
	ldr r2, [r4, #8]
	ldr r3, [r4, #12]
	mov r0, r0, lsl #16
	mov r0, r0, lsr #16
	add r2, r2, #1                 @ (counted from the index)
	sub r1, r1, #12
	stmia r1, {r0, r2, r3}
4:	add r4, r4, #32
	subs r6, r6, #1
	bne 2b
5:
	@ Some discs' indexes leave the small file out: it is in the file system all the same
	ldr r4, =index_misc
	ldr r0, [r4, #12]
	cmp r0, #0
	bne 6f
	bl find_misc
	cmp r1, #0
	beq unreadable
	str r0, [r4, #8]
	str r1, [r4, #12]
6:
	@ The system: a few words, then its parts
	ldr r4, =index_system
	bl load_buffer
	cmp r0, #0
	bne unreadable
	ldr r4, =BUFFER
	ldr r5, [r4, #8]               @ the first part's address
	ldr r6, =registers
	cmp r5, #0x10000
	beq 7f
	@ A newer one runs anywhere, and what loaded it says where
	ldr r0, =registers_new
	ldmia r0, {r1-r3, r7-r12}
	stmia r6, {r1-r3, r7-r12}
	ldr r0, =index_start
	ldr r0, [r0, #4]
	cmp r0, #0x200
	ldrlo r5, =0x11C00
	ldrhs r5, =0x11400
	str r5, [r6]
	movhs r0, #1
	ldrhs r1, =INFO
	movhs r2, #0
	ldrhs r3, =VOLUMES
	stmhsia r3, {r0-r2}
	strhs r3, [r6, #8]
	strhs r3, [r6, #28]
	ldrhs r0, =0x101
	strhs r0, [r6, #4]
	strhs r0, [r6, #24]
7:	str r5, [r6, #36]              @ where it starts
	add r0, r4, #16
	ldr r1, [r4, #12]
	mov r2, r5
	bl copy
	ldr r1, [r4, #12]
	add r4, r4, #16
	add r4, r4, r1
	b 9f
8:	add r0, r4, #8
	bl copy
	ldr r1, [r4, #4]
	add r4, r4, #8
	add r4, r4, r1
9:	ldmia r4, {r1, r2}
	cmp r2, #0
	movne r3, r1
	movne r1, r2
	movne r2, r3
	bne 8b

	@ The small file
	ldr r4, =index_misc
	bl load_buffer
	cmp r0, #0
	bne unreadable
	ldr r0, =BUFFER
	ldr r1, [r0, #12]
	ldr r2, [r0, #8]
	cmp r2, #0x10000               @ (on some discs the file is another whole system: then the helper is one
	ldreq r0, =no_misc - 16        @ that does nothing)
	moveq r1, #no_misc_end - no_misc
	add r0, r0, #16
	ldr r2, =registers
	ldr r2, [r2, #12]
	bl copy

	@ The title picture, which not all discs have
	ldr r4, =index_title
	bl load_buffer
	cmp r0, #0
	bne 1f
	ldr r0, =BUFFER
	ldmia r0, {r1, r2}
	ldr r3, =0x01415050            @ "APPSCRN"
	cmp r1, r3
	ldreq r3, =0x5343524E
	cmpeq r2, r3
	bne 1f
	add r0, r0, #TITLE_HEAD
	ldr r2, =TITLE
	mov r1, #TITLE_END - TITLE
	bl copy
	ldr r0, =TITLE
	bl introTitle
	ldr r0, =titled
	str r0, [r0]
1:
	@ The volume's label, the vectors and the services
	ldr r0, =LABEL
	mov r1, #0x84
	ldr r2, =INFO
	bl copy
	ldr r0, =vectors
	mov r1, #vectors_end - vectors
	mov r2, #0
	bl copy
	ldr r0, =services
	mov r1, #services_end - services
	mov r2, #SERVICES
	bl copy
	ldr r0, =lines
	ldr r0, [r0]
	cmp r0, #280
	ldrhi r0, =PAL
	movhi r1, #SERVICES
	strhi r0, [r1, #television - services]
	bls 1f
	ldr r0, =registers             @ (only the old ones start at 0x10000)
	ldr r0, [r0, #36]
	cmp r0, #0x10000
	bne 1f
	ldr r0, =pal_branch
	ldr r0, [r0]
	str r0, [r1, #4]
	ldr r0, =pal
	mov r1, #pal_end - pal
	ldr r2, =SERVICES
	add r2, r2, #pal - services
	bl copy
1:	bl intro_wait
	mov r0, #BUFFER
	ldr r1, =OWN
	bl clear
	mov r0, #SCREEN                @ all but the picture
	ldr r1, =TITLE
	bl clear
	ldr r5, =titled
	ldr r5, [r5]
	cmp r5, #0
	ldrne r0, =TITLE_END
	ldreq r0, =TITLE
	ldrne r1, =TITLE_LIST
	moveq r1, #VRAM_END
	bl clear
	cmp r5, #0
	ldrne r0, =TITLE_LIST_END
	movne r1, #VRAM_END
	blne clear
	ldr r0, =hardware              @ (the timers start again, and nothing waits)
1:	ldmia r0!, {r1, r2}
	cmp r1, #0
	strne r2, [r1]
	bne 1b
	cmp r5, #0
	moveq r0, #MADAM
	moveq r1, #0x10000             @ no picture: the system brings its own
	streq r1, [r0, #8]
	ldr sp, =registers
	ldr pc, =leave

unreadable:
	ldr r0, =bad_read
	b message

@ Reads the file of the index entry r4 into the buffer. r0: 0 if all went well
load_buffer:
	ldr r0, [r4, #8]
	ldr r1, [r4, #12]
	cmp r1, #0
	moveq r0, #1
	moveq pc, lr
	add r1, r1, #0x700
	add r1, r1, #0xFF
	movs r1, r1, lsr #11
	cmp r1, #0x1C0                 @ (more than the buffer holds)
	movhi r0, #1
	movhi pc, lr
	mov r2, #BUFFER
	b drive_read

@ Copies r1 bytes, rounded up to words, from r0 to r2
copy:
	stmfd sp!, {lr}
	cmp r1, #0
	ble 2f
1:	ldr r3, [r0], #4
	str r3, [r2], #4
	tst r1, #0xFC0                 @ (now and then)
	bleq tick
	subs r1, r1, #4
	bgt 1b
2:	ldmfd sp!, {pc}

@ Finds /System/Kernel/misc_code: r0 is its sector, r1 its length, or 0 when it isn't there
find_misc:
	stmfd sp!, {r4, lr}
	ldr r0, =LABEL
	ldr r0, [r0, #0x64]            @ the first copy of the root folder
	ldr r4, =path
1:	mov r1, r4
	bl find
	cmp r1, #0
	beq 3f
2:	ldrb r2, [r4], #1              @ the next name
	cmp r2, #0
	bne 2b
	ldrb r2, [r4]
	cmp r2, #0
	bne 1b
3:	ldmfd sp!, {r4, pc}

@ Looks for the name r1 in the folder whose first block is r0: r0 and r1 as above
find:
	stmfd sp!, {r4-r9, lr}
	mov r4, r0
	mov r5, r1
	mov r6, #0                     @ the folder's block
	mov r9, #64                    @ (at most)
1:	add r0, r4, r6
	mov r1, #1
	ldr r2, =SECTOR
	bl drive_read
	cmp r0, #0
	bne 8f
	ldr r7, =SECTOR
	ldr r8, [r7, #12]              @ where its entries end
	cmp r8, #0x800
	movhi r8, #0x800
	add r8, r8, r7
	ldr r0, [r7, #16]              @ and where they begin
	cmp r0, #0x800
	bhs 8f
	add r7, r7, r0
2:	add r0, r7, #72
	cmp r0, r8
	bhi 6f
	add r0, r7, #32
	mov r1, r5
3:	ldrb r2, [r0], #1
	ldrb r3, [r1], #1
	orr r12, r2, #0x20             @ (some discs' names are in capitals)
	cmp r12, #'a'
	rsbhss r12, r12, #'z'
	orrhs r2, r2, #0x20
	orr r12, r3, #0x20
	cmp r12, #'a'
	rsbhss r12, r12, #'z'
	orrhs r3, r3, #0x20
	cmp r2, r3
	bne 5f
	cmp r2, #0
	bne 3b
	ldr r1, [r7, #16]
	ldr r0, [r7, #68]
	cmp r1, #0
	moveq r1, #1                   @ (a folder may give no length)
	b 9f
5:	ldr r0, [r7, #64]              @ the number of its other copies
	add r7, r7, #72
	cmp r0, #0x200
	bhs 8f
	add r7, r7, r0, lsl #2
	b 2b
6:	ldr r0, =SECTOR
	ldr r6, [r0]                   @ the next block, or -1
	cmp r6, #0
	blt 8f
	subs r9, r9, #1
	bne 1b
8:	mov r1, #0
9:	ldmfd sp!, {r4-r9, pc}
	.ltorg

path:	.asciz "System"
	.asciz "Kernel"
	.asciz "misc_code"
	.byte 0
	.align 2

@ What the index is searched for: kind, version, first sector, length
index:
index_system:	.word KIND_SYSTEM, 0, 0, 0
index_start:	.word KIND_START, 0, 0, 0
index_misc:	.word KIND_MISC, 0, 0, 0
index_title:	.word KIND_TITLE, 0, 0, 0
		.word 0

titled:	.word 0                        @ not 0: it is on the screen

@ r0-r8 as the system finds them, and where it starts
registers:	.word 0x10000, 0x100, INFO, MISC_OLD, CLIO, 1, 0x100, INFO, MISC_OLD, 0x10000
registers_new:	.word 0, 0x100, INFO, MISC_NEW, CLIO, 0x9D00, 0x100, INFO, MISC_NEW

@ Copied to address 0: until the system has its own, everything is returned from
vectors:
	b .
	movs pc, lr                    @ no such instruction
	movs pc, lr                    @ SWI
	subs pc, lr, #4
	subs pc, lr, #4                @ an access that was refused: gone past
	movs pc, lr
	subs pc, lr, #4
	subs pc, lr, #4
	mov r0, r0
vectors_end:

@ Copied to SERVICES: what the system asks of whoever loaded it
services:
	b 1f
	b 2f                           @ is what is at r0 (r1 bytes) signed? 1: yes
	b 1f
	b 3f                           @ what is the hardware numbered r0? Below 0: there is none
	b 4f
	@ Many systems count these before they ask for one, up to the first nought. Without one at +0x14 they take what is
	@ at +0x18 for the count, and call +0x28 too
	.space 0x40 - 5 * 4
1:	mov r0, #0
	mov pc, lr
2:	mov r0, #1
	mov pc, lr
3:	sub r0, r0, #0x10000
	cmp r0, #2
	beq 4f
	sub r0, r0, #0x10000
	cmp r0, #4                     @ 0x20004: the television
	ldreq r0, television
	mvnne r0, #0
	mov pc, lr
4:	mvn r0, #1
	mov pc, lr
television:
	.word NTSC
services_end:

@ Copied after them for the oldest systems on a PAL console, and what they ask of +4 then goes there. They know nothing of
@ PAL: their display list has two dark lines above the picture, and below it shows what comes after it in memory. The
@ others' have 27 there. By the time one asks about its next part, it has made its list, once and for all, near the end of
@ the VRAM: entries of no picture, with twice the same address. The last is for no lines at all, and leads back to the
@ first, whose one bright line would show at the bottom
pal:
	mov r2, #VRAM_END - 0x4000
	ldr r12, two_lines
5:	ldr r3, [r2], #4
	mov r1, #0
	cmp r3, r12
	moveq r1, #27 - 2
	cmp r3, #0x400
	moveq r1, #31
	cmp r1, #0
	beq 6f
	add r1, r1, r3
	ldr r0, [r2]
	ldr r3, [r2, #4]
	cmp r0, r3
	bne 6f
	mov r0, r0, lsr #20
	cmp r0, #SCREEN >> 20
	streq r1, [r2, #-4]
6:	cmp r2, #VRAM_END
	blo 5b
	mov r0, #1
	mov pc, lr
two_lines:
	.word 0x4402
pal_end:
pal_branch:
	.word 0xEA000000 | (pal - services - 12) / 4    @ (b pal, from +4)

no_misc:
	mov pc, lr
	.space 0x7C
no_misc_end:
