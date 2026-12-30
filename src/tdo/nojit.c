/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// Stands in for the recompiler on hosts it has no backend for: the exact CPU runs everything.

#include "jit.h"

bool jitAvailable(void) { return false; }
void jitSetCore(struct Tdo* t, enum TdoCore core) { (void) t; (void) core; }
void jitDeinit(struct Tdo* t) { (void) t; }
void jitRunLoop(struct Tdo* t) { (void) t; }
void jitFlush(struct Tdo* t) { (void) t; }
void jitChanged(struct Tdo* t, uint32_t offset, uint32_t size) { (void) t; (void) offset; (void) size; }
void jitWordWritten(struct Tdo* t, uint32_t offset) { (void) t; (void) offset; }
