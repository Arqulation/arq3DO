# arq3DO's roadmap

The 3DO Interactive Multiplayer, from its parts up: an ARM60 at 12.5 MHz, MADAM (memory, DMA, cels, the
matrix unit), CLIO (interrupts, timers, the expansion bus, the sound DSP), AMY (the picture). One 25 MHz clock
counts everything, and nothing the player's machine does shows in the results. The 3DO M2 is different hardware
and isn't planned.

1. **The console's own screens.** (nearly done)
   - Two of the three ROMs tried reach their screens without a disc. The third waits for the sound DSP to take a
     value, so it comes with milestone 3.
   - Discs start: the ROM checks the disc, restarts, and loads the disc's own system, which runs.
   - Left: the ROMs time six fields of the picture to tell NTSC from PAL, measure twice too long, and take an NTSC
     console for a PAL one.
2. **Cels and the matrix unit.** (started: src/tdo/cel.c has every source format, scaled and turned shapes
   and the pixel processor; the matrix unit is missing) Every source format, packed and not; the pixel processor; the corner engine's
   stretched and warped drawing; clipping; the matrix multiplies. First games in play.
3. **Sound, controllers, saves.** The DSP and its DMA channels, CD audio, the player bus as it really is, NVRAM
   files, disc changes for games on more than one disc, the other pads.
4. **Timing.** What each access costs, the bus shared between the ARM, cels, display and DMA; aborts for memory
   a program may not touch; interpolation in AMY. Then the whole library.
5. **Speed on the RK3566.** Measure the interpreter first. A recompiler only if the numbers call for it.
6. **The light gun, mouse and flight stick; then the arcade boards built on the console.**

## Not known yet

Each of these is a guess in the code, marked there, until a manual or a test settles it.

- What an access costs the ARM: a cycle, two for a jump, eight for the ROM. The ROMs' delay loops suggest that
  the ROM is much slower.
- The line the display list starts at (5), and so which lines are shown.
- What cel.c lists at its top: words left out of a control block, which pixels a shape covers, the clipping flags.
- What a result of black is written as when the control block doesn't ask for black (now the lowest bit of red).
- Which bits written to CLIO's status register restart the ARM.
- The shape of CLIO's random numbers.
- The first word that the player bus brings in.
