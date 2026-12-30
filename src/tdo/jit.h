/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef TDO_JIT_H
#define TDO_JIT_H

// The recompiler, laid out like arqGBA's: jit.c has what doesn't depend on the host (blocks, links, code that changes,
// the run loop, idle loops), a64/, a32/ and x64/backend.c write the host's code, ops/ makes operations that a function in C
// runs instead (the block interpreter), and nojit.c stands in where there is neither.

#include "tdo.h"

struct Jit;

bool jitAvailable(void);
// What runs the ARM60, all with the same results. The recompiler is the block interpreter where the host has no backend or
// lets no code be made; the interpreter, one instruction at a time, is t->jit left NULL, as without memory for the others.
enum TdoCore { CORE_INTERPRETER, CORE_BLOCKS, CORE_RECOMPILER };
// May be called between fields; does nothing if it is that already
void jitSetCore(struct Tdo* t, enum TdoCore core);
void jitDeinit(struct Tdo* t);
// Runs until t->deadline, exactly as cpuRun does
void jitRunLoop(struct Tdo* t);
// All of the memory changed, or how it is laid out: a reset, a loaded state, MADAM's memory register
void jitFlush(struct Tdo* t);
#endif
