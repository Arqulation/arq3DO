/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "controls.h"
#include "options.h"
#include "stickdpad.h"

#include <stdlib.h>
#include <string.h>

#define DEVICE_MOUSE RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_MOUSE, 0)
#define DEVICE_GUN RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_LIGHTGUN, 0)
#define DEVICE_STICK RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 0)

struct Button {
	unsigned id;
	uint32_t button;
	const char* name;
};
#define ID(n) RETRO_DEVICE_ID_JOYPAD_##n
static const struct Button padButtons[] = {
	{ ID(UP), TDO_UP, "Up" }, { ID(DOWN), TDO_DOWN, "Down" }, { ID(LEFT), TDO_LEFT, "Left" }, { ID(RIGHT), TDO_RIGHT, "Right" },
	{ ID(Y), TDO_A, "A" }, { ID(B), TDO_B, "B" }, { ID(A), TDO_C, "C" }, { ID(L), TDO_L, "Left Shift" }, { ID(R), TDO_R, "Right Shift" },
	{ ID(START), TDO_PLAY, "P (Play/Pause)" }, { ID(SELECT), TDO_STOP, "X (Stop)" }, { 0, 0, NULL },
};
static const struct Button stickButtons[] = {
	{ ID(UP), TDO_STICK_UP, "Up" }, { ID(DOWN), TDO_STICK_DOWN, "Down" }, { ID(LEFT), TDO_STICK_LEFT, "Left" },
	{ ID(RIGHT), TDO_STICK_RIGHT, "Right" }, { ID(R2), TDO_STICK_FIRE, "Trigger" }, { ID(Y), TDO_STICK_A, "A" },
	{ ID(B), TDO_STICK_B, "B" }, { ID(A), TDO_STICK_C, "C" }, { ID(L), TDO_STICK_L, "Left Shift" }, { ID(R), TDO_STICK_R, "Right Shift" },
	{ ID(START), TDO_STICK_PLAY, "P (Play/Pause)" }, { ID(SELECT), TDO_STICK_STOP, "X (Stop)" }, { 0, 0, NULL },
};
static const struct Button gunButtons[] = {
	{ ID(B), TDO_GUN_TRIGGER, "Trigger" }, { ID(A), TDO_GUN_HOLSTER, "Reload" }, { ID(START), TDO_GUN_START, "Start" }, { 0, 0, NULL },
};
// The arcade cabinets': a gun has its player's coin slot and start button; the trackballs have a panel beside them
static const struct Button cabinetGunButtons[] = {
	{ ID(B), TDO_GUN_TRIGGER, "Trigger" }, { ID(A), TDO_GUN_HOLSTER, "Holster" }, { ID(START), TDO_GUN_START, "Start" },
	{ ID(SELECT), TDO_GUN_COIN, "Coin" }, { ID(L3), TDO_GUN_SERVICE, "Service" }, { 0, 0, NULL },
};
static const struct Button panelButtons[2][8] = {
	{ { ID(START), TDO_PANEL_START_1, "Start" }, { ID(SELECT), TDO_PANEL_COIN_1, "Coin" }, { ID(L3), TDO_PANEL_SERVICE, "Service" },
		{ ID(UP), 0, "Trackball Up" }, { ID(DOWN), 0, "Trackball Down" }, { ID(LEFT), 0, "Trackball Left" }, { ID(RIGHT), 0, "Trackball Right" }, { 0, 0, NULL } },
	{ { ID(START), TDO_PANEL_START_2, "Start" }, { ID(SELECT), TDO_PANEL_COIN_2, "Coin" }, { ID(L3), TDO_PANEL_SERVICE, "Service" },
		{ ID(UP), 0, "Trackball Up" }, { ID(DOWN), 0, "Trackball Down" }, { ID(LEFT), 0, "Trackball Left" }, { ID(RIGHT), 0, "Trackball Right" }, { 0, 0, NULL } },
};
static const struct Button mouseButtons[] = {
	{ ID(B), TDO_MOUSE_LEFT, "Left Button" }, { ID(Y), TDO_MOUSE_MIDDLE, "Middle Button" }, { ID(A), TDO_MOUSE_RIGHT, "Right Button" },
	{ ID(START), TDO_MOUSE_SHIFT, "Shift Button" }, { 0, 0, NULL },
};

static unsigned devices[TDO_PORTS];
static enum TdoCabinet cabinet;
static int ports = 2;
static int deadzone;          // of 32767
static int mouseScale = 100;  // percent
static int mouseRest[TDO_PORTS][2];
static enum { AIM_GUN, AIM_TOUCH, AIM_STICK } aim;
static bool crosshair = true;
static bool stickDpad = true; // a pad's directions, from the left stick too
static int aimAt[TDO_PORTS][2];

void controlsEnvironment(retro_environment_t cb) {
	static const struct retro_controller_description kinds[] = {
		{ "Control Pad", RETRO_DEVICE_JOYPAD }, { "Mouse", DEVICE_MOUSE }, { "Light Gun", DEVICE_GUN }, { "Flight Stick", DEVICE_STICK },
		{ "None", RETRO_DEVICE_NONE },
	};
	static struct retro_controller_info info[TDO_PORTS + 1];
	for (int i = 0; i < TDO_PORTS; i++) {
		info[i] = (struct retro_controller_info) { kinds, sizeof(kinds) / sizeof(*kinds) };
		devices[i] = RETRO_DEVICE_JOYPAD;
	}
	cb(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO, info);
	controlsReset();
}

// What is in a port, as the frontend's devices go; an arcade game's are its cabinet's
static unsigned deviceIn(unsigned port) {
	if (cabinet == TDO_CONSOLE) {
		return devices[port];
	}
	return port > 1 ? RETRO_DEVICE_NONE : cabinet == TDO_CABINET_GUNS ? DEVICE_GUN : DEVICE_MOUSE;
}

static const struct Button* buttonsOf(unsigned port) {
	if (cabinet != TDO_CONSOLE) {
		return cabinet == TDO_CABINET_GUNS ? cabinetGunButtons : panelButtons[port & 1];
	}
	unsigned const device = devices[port];
	return device == DEVICE_MOUSE ? mouseButtons : device == DEVICE_GUN ? gunButtons : device == DEVICE_STICK ? stickButtons : padButtons;
}

void controlsDescribe(retro_environment_t cb) {
	static struct retro_input_descriptor d[TDO_PORTS * 17 + 1];
	int count = 0;
	for (unsigned port = 0; port < TDO_PORTS; port++) {
		if (deviceIn(port) == RETRO_DEVICE_NONE) {
			continue;
		}
		for (const struct Button* b = buttonsOf(port); b->name; b++) {
			d[count++] = (struct retro_input_descriptor) { port, RETRO_DEVICE_JOYPAD, 0, b->id, b->name };
		}
		if (deviceIn(port) == DEVICE_STICK) {
			d[count++] = (struct retro_input_descriptor) { port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X, "Stick X" };
			d[count++] = (struct retro_input_descriptor) { port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y, "Stick Y" };
			d[count++] = (struct retro_input_descriptor) { port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y, "Throttle" };
		} else if (deviceIn(port) == DEVICE_GUN && aim == AIM_STICK) {
			d[count++] = (struct retro_input_descriptor) { port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X, "Aim X" };
			d[count++] = (struct retro_input_descriptor) { port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y, "Aim Y" };
		} else if (deviceIn(port) == RETRO_DEVICE_JOYPAD && stickDpad) {
			d[count++] = (struct retro_input_descriptor) { port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X, "Left / Right" };
			d[count++] = (struct retro_input_descriptor) { port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y, "Up / Down" };
		} else if (cabinet == TDO_CABINET_BALLS) {
			d[count++] = (struct retro_input_descriptor) { port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X, "Trackball X" };
			d[count++] = (struct retro_input_descriptor) { port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y, "Trackball Y" };
		}
	}
	d[count] = (struct retro_input_descriptor) { 0, 0, 0, 0, NULL };
	cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, d);
}

static int number(retro_environment_t cb, const char* key, int otherwise) {
	const char* const v = optionValue(cb, key);
	return v ? atoi(v) : otherwise;
}

void controlsOptions(retro_environment_t cb) {
	int const n = number(cb, "arq_3do_pads", 2);
	ports = n >= 1 && n <= TDO_PORTS ? n : 2;
	deadzone = number(cb, "arq_3do_deadzone", 15) * 32767 / 100;
	mouseScale = number(cb, "arq_3do_mouse_sensitivity", 100);
	const char* const v = optionValue(cb, "arq_3do_gun_input");
	aim = v && !strcmp(v, "Touchscreen") ? AIM_TOUCH : v && !strcmp(v, "Left Stick") ? AIM_STICK : AIM_GUN;
	const char* const c = optionValue(cb, "arq_3do_crosshair");
	crosshair = !c || strcmp(c, "Off");
	const char* const s = optionValue(cb, "arq_3do_left_stick_dpad");
	stickDpad = !s || strcmp(s, "Off");
	controlsDescribe(cb);
}

void controlsDevice(unsigned port, unsigned device) {
	if (port < TDO_PORTS) {
		bool const known = device == DEVICE_MOUSE || device == DEVICE_GUN || device == DEVICE_STICK || device == RETRO_DEVICE_NONE;
		devices[port] = known ? device : RETRO_DEVICE_JOYPAD;
	}
}

void controlsCabinet(enum TdoCabinet which) { cabinet = which; }

void controlsReset(void) {
	memset(mouseRest, 0, sizeof(mouseRest));
	for (int i = 0; i < TDO_PORTS; i++) {
		aimAt[i][0] = aimAt[i][1] = 32768;
	}
}

// What the controllers keep from one field to the next. Without it a state would play on differently: after each frame
// that running ahead takes back, and for one of two players in netplay.
struct Kept {
	int32_t mouse, x, y;          // there is one, and its way that the console hasn't read yet
	int32_t rest[2], aim[2];
};

size_t controlsStateSize(void) { return sizeof(struct Kept) * TDO_PORTS; }

void controlsSave(const struct Tdo* t, void* data) {
	for (int i = 0; i < TDO_PORTS; i++) {
		const struct TdoDevice* const d = &t->pads[i];
		bool const mouse = d->kind == TDO_MOUSE;
		struct Kept const k = { mouse, mouse ? d->x : 0, mouse ? d->y : 0, { mouseRest[i][0], mouseRest[i][1] }, { aimAt[i][0], aimAt[i][1] } };
		memcpy((uint8_t*) data + i * sizeof(k), &k, sizeof(k));
	}
}

static int within(int v, int most) { return v < 0 ? 0 : v > most ? most : v; }

static int way(int v) { return v < -65535 ? -65535 : v > 65535 ? 65535 : v; }

void controlsLoad(struct Tdo* t, const void* data) {
	for (int i = 0; i < TDO_PORTS; i++) {
		struct Kept k;
		memcpy(&k, (const uint8_t*) data + i * sizeof(k), sizeof(k));
		if (k.mouse) {
			t->pads[i] = (struct TdoDevice) { .kind = TDO_MOUSE, .x = way(k.x), .y = way(k.y) };
		} else if (t->pads[i].kind == TDO_MOUSE) {
			t->pads[i] = (struct TdoDevice) { .kind = TDO_PAD };
		}
		for (int j = 0; j < 2; j++) {
			mouseRest[i][j] = k.rest[j] % 100;
			aimAt[i][j] = within(k.aim[j], 65535);
		}
	}
}

// A stick's axis, -32767 to 32767: the deadzone taken out, and the rest stretched over the range
static int axis(retro_input_state_t state, unsigned port, unsigned index, unsigned id) {
	int const v = state(port, RETRO_DEVICE_ANALOG, index, id);
	int const far = abs(v) > 32767 ? 32767 : abs(v);
	if (far <= deadzone) {
		return 0;
	}
	int const out = (far - deadzone) * 32767 / (32767 - deadzone);
	return v < 0 ? -out : out;
}

static void readMouse(struct TdoDevice* d, unsigned port, retro_input_state_t state) {
	int moved[2] = { state(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_X), state(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_Y) };
	if (cabinet == TDO_CABINET_BALLS) {
		// A trackball turns with the stick or the directions too, this far a field at most
		enum { TURN = 16 };
		static const unsigned back[2] = { ID(LEFT), ID(UP) }, on[2] = { ID(RIGHT), ID(DOWN) };
		static const unsigned axes[2] = { RETRO_DEVICE_ID_ANALOG_X, RETRO_DEVICE_ID_ANALOG_Y };
		for (int i = 0; i < 2; i++) {
			moved[i] += axis(state, port, RETRO_DEVICE_INDEX_ANALOG_LEFT, axes[i]) * TURN / 32767;
			moved[i] += state(port, RETRO_DEVICE_JOYPAD, 0, on[i]) ? TURN : 0;
			moved[i] -= state(port, RETRO_DEVICE_JOYPAD, 0, back[i]) ? TURN : 0;
		}
	}
	int whole[2];
	for (int i = 0; i < 2; i++) {
		int const v = moved[i] * mouseScale + mouseRest[port][i];
		whole[i] = v / 100;
		mouseRest[port][i] = v - whole[i] * 100;
	}
	d->x += whole[0];
	d->y += whole[1];
	d->buttons |= state(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_LEFT) ? TDO_MOUSE_LEFT : 0;
	d->buttons |= state(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_MIDDLE) ? TDO_MOUSE_MIDDLE : 0;
	d->buttons |= state(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_RIGHT) ? TDO_MOUSE_RIGHT : 0;
}

static struct Crop cut;
void controlsCrop(const struct Crop* crop) { cut = *crop; }

// A place on the picture as it is shown, from -32768 to 32767, on the whole one, from 0
static int onPicture(int at, int before, int after, int size) {
	return within((int) (((int64_t) (at + 32768) * (size - before - after) + ((int64_t) before << 16)) / size), 65535);
}

static void readGun(const struct Tdo* t, struct TdoDevice* d, unsigned port, retro_input_state_t state) {
	int* const at = aimAt[port];
	d->off = false;
	if (aim == AIM_STICK) {
		// The whole picture in about a second and a half, held all the way
		at[0] = within(at[0] + axis(state, port, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X) / 45, 65535);
		at[1] = within(at[1] + axis(state, port, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y) / 34, 65535);
	} else if (aim == AIM_TOUCH) {
		if (state(port, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_PRESSED)) {
			at[0] = onPicture(state(port, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_X), cut.left, cut.right, tdoWidth(t));
			at[1] = onPicture(state(port, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_Y), cut.top, cut.bottom, tdoHeight(t));
			d->buttons |= TDO_GUN_TRIGGER;
		}
	} else {
#define GUN(n) state(port, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_##n)
		at[0] = onPicture(GUN(SCREEN_X), cut.left, cut.right, tdoWidth(t));
		at[1] = onPicture(GUN(SCREEN_Y), cut.top, cut.bottom, tdoHeight(t));
		bool const away = GUN(RELOAD) != 0;
		d->off = away || GUN(IS_OFFSCREEN);
		d->buttons |= away || GUN(TRIGGER) ? TDO_GUN_TRIGGER : 0;
		d->buttons |= GUN(AUX_A) ? TDO_GUN_HOLSTER : 0;
		d->buttons |= GUN(START) ? TDO_GUN_START : 0;
		d->buttons |= cabinet == TDO_CABINET_GUNS && GUN(SELECT) ? TDO_GUN_COIN : 0;
#undef GUN
	}
	d->x = at[0];
	d->y = at[1];
}

void controlsRead(struct Tdo* t, retro_input_state_t state) {
	t->padCount = 0;
	uint32_t panel = 0;
	for (unsigned port = 0; port < (cabinet == TDO_CONSOLE ? (unsigned) ports : 2); port++) {
		unsigned const device = deviceIn(port);
		if (device == RETRO_DEVICE_NONE) {
			continue;             // (the next one is plugged in in its place)
		}
		struct TdoDevice* const d = &t->pads[t->padCount++];
		enum TdoDeviceKind const kind = device == DEVICE_MOUSE ? TDO_MOUSE : device == DEVICE_GUN ? TDO_GUN : device == DEVICE_STICK ? TDO_STICK : TDO_PAD;
		if (d->kind != kind) {
			*d = (struct TdoDevice) { .kind = kind };
		}
		d->buttons = 0;
		unsigned const stick = kind == TDO_PAD && stickDpad ? stickDpadHeld(state, port) : 0;
		for (const struct Button* b = buttonsOf(port); b->name; b++) {
			d->buttons |= state(port, RETRO_DEVICE_JOYPAD, 0, b->id) || stick >> b->id & 1 ? b->button : 0;
		}
		if (cabinet == TDO_CABINET_BALLS) {
			panel |= d->buttons;
			d->buttons = 0;       // (a ball has none)
		}
		if (kind == TDO_MOUSE) {
			readMouse(d, port, state);
		} else if (kind == TDO_GUN) {
			readGun(t, d, port, state);
		} else if (kind == TDO_STICK) {
			d->x = (32768 + axis(state, port, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X)) >> 6;
			d->y = (32768 - axis(state, port, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y)) >> 6;
			d->z = (32768 - axis(state, port, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y)) >> 6;
		}
	}
	if (cabinet == TDO_CABINET_BALLS) {
		t->pads[t->padCount++] = (struct TdoDevice) { .kind = TDO_PANEL, .buttons = panel };
	}
	for (int i = t->padCount; i < TDO_PORTS; i++) {
		t->pads[i] = (struct TdoDevice) { .kind = TDO_PAD };   // (unplugged)
	}
}

void controlsDraw(struct Tdo* t) {
	static const uint32_t colors[TDO_PORTS] = { 0xFF3030, 0x30FF30, 0x4080FF, 0xFFFF30, 0xFF30FF, 0x30FFFF, 0xFF9030, 0xFFFFFF };
	int const scale = t->sharp ? 2 : 1, width = tdoWidth(t) * scale, height = tdoHeight(t) * scale;
	uint32_t* const picture = t->sharp ? t->sharp->picture : t->picture;
	for (int i = 0; crosshair && i < t->padCount; i++) {
		const struct TdoDevice* const d = &t->pads[i];
		if (d->kind != TDO_GUN || d->off) {
			continue;
		}
		int const x = d->x * width >> 16, y = d->y * height >> 16;
		for (int j = -5 * scale; j <= 5 * scale; j++) {
			if (j && x + j >= 0 && x + j < width) {
				picture[y * width + x + j] = colors[i];
			}
			if (j && y + j >= 0 && y + j < height) {
				picture[(y + j) * width + x] = colors[i];
			}
		}
	}
}
