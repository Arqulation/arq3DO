/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ARQ_3DO_CONTROLS_H
#define ARQ_3DO_CONTROLS_H

#include "libretro.h"
#include "tdo/tdo.h"

// The control ports: which device is in each, what the player does with it, and the guns' crosshairs

void controlsEnvironment(retro_environment_t cb);   // tells the frontend the devices there are
void controlsDescribe(retro_environment_t cb);      // and what their buttons are called
void controlsOptions(retro_environment_t cb);
void controlsDevice(unsigned port, unsigned device);
void controlsCabinet(enum TdoCabinet cabinet);      // an arcade game has its cabinet's controls, whatever the ports say
struct Crop { int left, right, top, bottom; };
void controlsCrop(const struct Crop* crop);         // what is cut off the picture's edges: a gun is aimed at the rest
void controlsReset(void);
// What they keep from one field to the next, for a save state
size_t controlsStateSize(void);
void controlsSave(const struct Tdo* t, void* data);
void controlsLoad(struct Tdo* t, const void* data);
void controlsRead(struct Tdo* t, retro_input_state_t state);
void controlsDraw(struct Tdo* t);                   // the crosshairs, over the finished picture

#endif
