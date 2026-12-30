#!/bin/sh
# Copyright (c) 2026 Magnominus
#
# SPDX-License-Identifier: GPL-2.0-or-later

# tools/mkbios.sh [bios.bin]: builds arq3DO's own boot ROM (src/bios) into src/bios/bios.inc, the bytes the
# console starts from without a ROM file, and into bios.bin if one is named. Needs binutils for ARM
# (arm-linux-gnueabi-as, or ARM=prefix); only for whoever changes the ROM, as the bytes are kept with the source.
set -e
[ -z "$1" ] || OUT=$(realpath "$1")
cd "$(dirname "$0")/../src/bios"
P=${ARM:-arm-linux-gnueabi-}
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
for f in bios font; do
	"${P}as" -EB -march=armv3 -I . $DEFS "$f.s" -o "$T/$f.o"
done
"${P}ld" -EB -T bios.ld "$T/bios.o" "$T/font.o" -o "$T/bios.elf"
"${P}objcopy" -O binary "$T/bios.elf" "$T/bios.bin"
{
	echo "// Made by tools/mkbios.sh from bios.s and font.s: arq3DO's own boot ROM"
	od -An -v -tx1 "$T/bios.bin" | sed 's/ \([0-9a-f][0-9a-f]\)/0x\1,/g; s/^/\t/'
} > bios.inc
"${P}size" -A "$T/bios.elf" | grep -E '^\.(boot|main)'
[ -z "$OUT" ] || cp "$T/bios.bin" "$OUT"
[ -z "$KEEP" ] || cp "$T/bios.elf" "$KEEP"
