# arq3DO

An emulator of the 3DO Interactive Multiplayer and the arcade games built on it, as a libretro core and an app of its
own, for ARM and x86 handhelds. Discs start without a console's ROM. [docs/ROADMAP.md](docs/ROADMAP.md) has what is done,
what comes next and what is still a guess.

## Files it can use

None for home discs: arq3DO starts them with a BIOS of its own (src/bios), written for it from scratch, with the
Japanese characters some games need. It plays music CDs as well: A plays, B stops, C pauses, and L and R change the
track. Fast Boot skips its intro.

A console's ROM is used instead when there is one, in the system folder or a folder `3do` in it. It is found by its
contents, so its name doesn't matter; `panafz10.bin`, `panafz1.bin` and `goldstar.bin` are the usual ones. The Japanese
consoles have a second ROM with their characters (`panafz1j-kanji.bin`); without it arq3DO's own are used.

The arcade games of American Laser Games' 3DO board need the board's own ROM, `saot_rom2.bin`, unpacked beside the
others. Select is the coin slot, L3 the service button; the guns are aimed as the Gun Input option says, and a trackball
turns with the left stick, the directions or a mouse.

The left stick presses the pad's directions too, unless Left Stick as D-Pad is off. With a flight stick, or a gun aimed
by the stick, it does that work instead. Where a game's shots land beside the crosshair, Gun Offset Across and Gun
Offset Down set them right; on a PAL
console try Gun Timing at NTSC first.

Discs: `.chd`, `.cue`, `.ccd`, `.iso`, `.mds`, `.ecm`, `.m3u`, or a `.zip` or `.7z` with one inside. The Archives option says
how those two are read.

## Building

```sh
git submodule update --init
cmake -S . -B build && cmake --build build
```

`build/arq_3do_libretro.so` is the core. `-DARQ_3DO_APP=ON` builds the app as well. `build/tdorun` runs the console
without a frontend; `tests/tdorun.c` lists what it takes.

## License

GPL-2.0-or-later (see [LICENSE](LICENSE)). The shared parts in `arqulators` list their own.
The letters of the BIOS's intro are drawn from Chakra Petch, its Japanese characters from Noto Sans CJK (both SIL Open
Font License 1.1; [src/bios/kanji/OFL.txt](src/bios/kanji/OFL.txt) is the latter's).
