# arq3DO's roadmap

The 3DO Interactive Multiplayer, from its parts up: an ARM60 at 12.5 MHz, MADAM (memory, DMA, cels, the
matrix unit), CLIO (interrupts, timers, the expansion bus, the sound DSP), AMY (the picture). One 25 MHz clock
counts everything, and nothing the player's machine does shows in the results. The 3DO M2 is different hardware
and isn't planned.

1. **The console's own screens.** (done)
   - The three ROMs tried reach their screens without a disc.
   - Discs start: the ROM checks the disc, restarts, and loads the disc's own system, which runs.
2. **Cels and the matrix unit.** (started: src/tdo/cel.c has every source format, scaled and turned shapes
   and the pixel processor; src/tdo/madam.c has the matrix unit's vector multiplies and projection;
   the six discs tried reach their titles or demos, with sound) The matrix unit's other processes. First games in play: three were
   played with scripted presses, a fighting game, a polygon shooter and a first-person shooter.
3. **Sound, controllers, saves.** (started: src/tdo/dsp.c has the DSP and its DMA channels; the console's own player
   plays audio CDs; a disc can be changed while it runs, which resets the console as the ROMs ask for, and a game's
   second disc that asks for the first starts it when it is put in; the battery's memory is the frontend's save file,
   and a game was carried on from its save; one to eight control pads) Put off until something needs them: the drive's
   commands for playing a disc by itself, which none of the 34 discs tried nor the console's own player sends.
4. **Timing.** What each access costs, the bus shared between the ARM, cels, display and DMA; aborts for memory
   a program may not touch; interpolation in AMY. Then the whole library: all 34 discs
   tried start, and nearly all reach a menu or play within a minute or so of scripted presses.
5. **Speed on the RK3566.** (mostly done) A recompiler laid out like arqGBA's, for 64-bit ARM, 32-bit ARM and x86-64:
   it compiles code in RAM, and leaves the ROM's code and the hardware's registers to the exact CPU, which stays the
   reference. Both give the same pictures, sound and memory. Before it: waiting loops are skipped, decoded instructions
   are kept, and the pixels of a shrunken cel that cover nothing cost little. Cels that lie on their side and
   walls with a slanted top are drawn a column at a time. The sound DSP's program is compiled too
   (src/tdo/dsp-jit.c).
   Where no code may be made, or the host has no backend, a block interpreter runs the same blocks as operations in C, for
   the ARM60 and the sound DSP (`src/tdo/ops`). It takes a third less time than the plain interpreter. `cputest` runs random
   programs on all three and compares everything after each field.
6. **The light gun, mouse and flight stick; then the arcade boards built on the console.** (started: src/tdo/madam.c has
   what each answers the console, as the drivers in the consoles' ROMs and on a disc read it;
   those drivers read all three right, and a light-gun game's menu is played with the gun) The three games of the arcade
   board start and are played: two have two guns, each with its coin slot, start and service buttons; the third has two
   trackballs, which are mice, and a panel, a device of three bytes (number C0) with both players' coins and starts. The
   board's ROM is half a console's, and is taken to be there twice. A home game finds the
   flight stick and has it calibrated, with its throttle felt in the cockpit,
   and another is played with the mouse. A gun works on a PAL console too,
   but the one game tried there reckons with NTSC's lines, so its shots land about 70 lines too low
   and to one side. Gun Timing counts as an NTSC console's gun for such games, and Gun Offset Across and Gun Offset Down move
   where the shots land.

7. **The app of its own.** It builds for 64-bit ARM and x86-64, runs home and arcade discs at the right speed and writes
   the battery's memory to its save file. Its menus are right, with and without
   a game, without a screen and full screen on a handheld's own. The nightly workflow makes the core and
   AppImages for both and an APK for 64-bit Android. It runs on 32-bit ARM too, at three quarters of the speed, but isn't
   packaged for it. Not looked at yet: the APK on Android.

8. **The picture at twice the size.** (src/tdo/cel2x.h; the Resolution option, off by default) Cels are drawn a second time
   at twice the width and height, for the picture alone: the console's memory, timing and states don't know of it. 3D games
   gain most; films, and what a game draws with the CPU, stay as they are. In the slowest second of three such games the big
   cores of a fast handheld keep well above full speed, small ones come to between 63 and 96%.

9. **What the player can change, and what frontends ask for.** The CPU Clock (25% to 400%) counts all other times in more
   or fewer of the CPU's ticks (tdoTicks), so neither the CPU nor its recompiler knows of it; the cel engine goes with
   it. A disc's system times the console while it starts, and some stop if it is faster, so the clock can wait until the
   disc's program first draws or switches the DSP on (TdoCels' program), and does unless told otherwise. The drive can read and seek faster, the picture's edges can be cut off, and cheats (src/tdo/cheats.c) are an
   address and a value. A frame that running ahead throws away isn't made into a picture. Achievements read the DRAM.
   All of it is off by default, and then nothing differs.

10. **A BIOS of its own.** (src/bios, built by tools/mkbios.sh) Discs start without a console's ROM: it sets the hardware up,
   reads the disc's index, puts the disc's own system in memory and starts it, or says on a plain screen that there is
   no disc. It is ARM code that the emulated CPU runs like any ROM. A disc of each of the 18 versions of the system
   starts. A console's ROM is used first when there is one. While the disc loads it plays an intro (intro.c: the cel
   engine draws it, and the sound DSP works its voices out by itself), then it shows the disc's title picture until the
   system takes the screen. Fast Boot leaves the intro out, and so does a disc change. The oldest
   systems, which know nothing of PAL, have their display list corrected for it. The second
   ROM's Japanese characters are Noto Sans CJK's, in a volume laid out as the discs' systems expect it (src/bios/kanji);
   some games start with nothing but a black screen without them. A music CD is played by a player of its own
   (player.c): the sectors go through a ring in memory that one of the sound DSP's channels goes round.

## Not known yet

Each of these is a guess in the code, marked there, until a test settles it.

- How long cels take to draw: cel.c's costs are close to what the bus allows, not measured.
- One ROM takes the console for a PAL one, by timing six fields. While it waits, another task starts the graphics
  (a loop of eight fields) and a program's signature is checked, and neither can be interrupted, so it wakes about
  140 ms late. It is the order in which the tasks start that must differ; the ROM's screens look right all the same.
- What dsp.c lists at its top: carry after a subtraction, the semaphore's lowest bits, how long instructions take.
- The line the display list starts at (5), and so which lines are shown.
- What cel.c lists at its top: a slanted edge's exact pixels, a colour that sets its own multiplier, the "Maria" flag.
- What madam.c lists above the matrix unit: its times, rounding, and a division by zero.
- What a result of black is written as when the control block doesn't ask for black (now the lowest bit of red).
- The watchdog running out by itself, after about four seconds without a write to it: only the forced one is there.
- What the drive answers when asked where it is (command 0x87).
- The drive's 32 KB buffer: that it reads on into it by itself, also past what it was asked for, is inferred from films
  that need nearly all of its speed. How soon it hands over a sector it already has (100 us here) is a guess.
- How long the drive takes to seek: 100 ms for the shortest, 320 for a third of the way across (the average it is
  said to have) and 480 for all of it. Not measured on a real drive, and a change of speed takes no time yet.
- The shape of CLIO's random numbers.
- The first word that the player bus brings in.
- Where a picture 320 dots wide sits on a PAL console, whose own are 384: in the middle here, with black on both sides.
- Where a gun's count starts and the picture's left edge is on a PAL console: no game with PAL numbers of its own was found.
- How bright the picture must be for a gun to see the beam: it always sees it, unless it points past the picture.
- Three lines of noise at the very top of one animated game's pictures: it clears its screens from a third one, whose
  start its own code has written a table over. A television would hide them; not compared with a console.
