/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef TDO_JIT_H
#define TDO_JIT_H

// The recompiler, laid out like arqGBA's: jit.c has what doesn't depend on the host (blocks, links, code that changes,
// the run loop, idle loops), a64/backend.c writes the host's code, and nojit.c stands in where there is no backend.

#include "tdo.h"

struct Jit;

bool jitAvailable(void);
// Without memory for it, or on a host with no backend, t->jit stays NULL and the exact CPU runs everything
void jitInit(struct Tdo* t);
void jitDeinit(struct Tdo* t);
// Runs until t->deadline, exactly as cpuRun does
void jitRunLoop(struct Tdo* t);
// All of the memory changed, or how it is laid out: a reset, a loaded state, MADAM's memory register
void jitFlush(struct Tdo* t);
#endif
