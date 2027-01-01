/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "libretro.h"
#include "archive.h"
#include "disc.h"
#include "files.h"
#include "options.h"
#include "controls.h"
#include "tdo/tdo.h"
#include "tdo/jit.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static retro_environment_t environ_cb;
static retro_video_refresh_t video_cb;
static retro_audio_sample_batch_t audio_batch_cb;
static retro_input_poll_t input_poll_cb;
static retro_input_state_t input_state_cb;
static retro_log_printf_t logger;

static struct Tdo tdo;
static struct TdoCheats cheats;
static bool loaded;

// --- The options

// (every list of values is its option's own, so a macro)
#define GUN_OFFSETS { \
	{ "-80", NULL }, { "-72", NULL }, { "-64", NULL }, { "-56", NULL }, { "-48", NULL }, { "-40", NULL }, { "-32", NULL }, { "-28", NULL }, { "-24", NULL }, { "-20", NULL }, { "-16", NULL }, { "-14", NULL }, { "-12", NULL }, \
	{ "-10", NULL }, { "-8", NULL }, { "-6", NULL }, { "-4", NULL }, { "-2", NULL }, { "0", NULL }, { "2", NULL }, { "4", NULL }, { "6", NULL }, { "8", NULL }, { "10", NULL }, { "12", NULL }, { "14", NULL }, \
	{ "16", NULL }, { "20", NULL }, { "24", NULL }, { "28", NULL }, { "32", NULL }, { "40", NULL }, { "48", NULL }, { "56", NULL }, { "64", NULL }, { "72", NULL }, { "80", NULL }, \
	{ NULL, NULL } }
// The edges'
#define CROPS { { "0", NULL }, { "1", NULL }, { "2", NULL }, { "3", NULL }, { "4", NULL }, { "5", NULL }, { "6", NULL }, \
			{ "7", NULL }, { "8", NULL }, { "10", NULL }, { "12", NULL }, { "14", NULL }, { "16", NULL }, { "20", NULL }, \
			{ "24", NULL }, { NULL, NULL } }
static struct retro_core_option_v2_definition optionDefinitions[] = {
	{ "arq_3do_bios", "Console", NULL,
		"Whose console it is, by its ROM in the system folder. Auto takes the first one found, in this order. Without any, arq3DO's own BIOS starts the disc, as a European console if one is chosen here. Arcade games use their own board's. Applies on Restart.",
		NULL, "system", { { "auto", "Auto" }, { "fz10", "Panasonic FZ-10" }, { "fz1", "Panasonic FZ-1" }, { "goldstar", "Goldstar GDO-101M" },
			{ "try", "Sanyo TRY (Japan)" }, { "fz1j", "Panasonic FZ-1 (Japan)" }, { "fz10j", "Panasonic FZ-10 (Japan)" },
			{ "fz10e", "Panasonic FZ-10 (Europe)" }, { "fz1e", "Panasonic FZ-1 (Europe)" }, { NULL, NULL } }, "auto" },
	{ "arq_3do_fast_boot", "Fast Boot", NULL,
		"Skips the intro of arq3DO's own BIOS, which is used when there is no console's ROM. Applies on Restart.",
		NULL, "system", { { "Off", NULL }, { "On", NULL }, { NULL, NULL } }, "Off" },
#ifdef TDO_JIT
	{ "arq_3do_cpu_core", "CPU Emulation", NULL,
		"Recompiler: fastest. Block Interpreter: slower, without generated code, as on systems that don't allow it. Interpreter: one instruction at a time; slowest. All give the same timing and results.",
		NULL, "system", { { "recompiler", "Recompiler" }, { "blocks", "Block Interpreter" }, { "interpreter", "Interpreter" }, { NULL, NULL } }, "recompiler" },
#endif
	{ "arq_3do_cpu_clock", "CPU Clock", NULL,
		"The speed of the CPU and of the cel engine, which draws, against the real console's. Above 100% makes games with a low frame rate smoother, but takes a faster device, and some games run too fast or break. Below 100% slows them down.",
		NULL, "system", { { "25%", NULL }, { "50%", NULL }, { "75%", NULL }, { "100%", NULL }, { "125%", NULL }, { "150%", NULL },
			{ "175%", NULL }, { "200%", NULL }, { "225%", NULL }, { "250%", NULL }, { "275%", NULL }, { "300%", NULL },
			{ "325%", NULL }, { "350%", NULL }, { "375%", NULL }, { "400%", NULL }, { NULL, NULL } }, "100%" },
	{ "arq_3do_cpu_clock_boot", "CPU Clock During Boot", NULL,
		"100%: the console and the disc's system start at normal speed, and CPU Clock applies once the game draws or plays sound. Some games don't start otherwise. CPU Clock: from power-on.",
		NULL, "system", { { "stock", "100%" }, { "clock", "CPU Clock" }, { NULL, NULL } }, "stock" },
	{ "arq_3do_resolution", "Resolution", NULL,
		"2x draws the shapes games are made of at twice the width and height: slanted edges and textures of 3D games get sharper. Films, and what a game draws dot by dot, stay as they are. It takes a fast device.",
		NULL, "video", { { "1x", NULL }, { "2x", NULL }, { NULL, NULL } }, "1x" },
	{ "arq_3do_crop_top", "Crop Top (lines)", NULL, "Some games leave noise at an edge that TVs hid.", NULL, "video", CROPS, "0" },
	{ "arq_3do_crop_bottom", "Crop Bottom (lines)", NULL, NULL, NULL, "video", CROPS, "0" },
	{ "arq_3do_crop_left", "Crop Left (pixels)", NULL, NULL, NULL, "video", CROPS, "0" },
	{ "arq_3do_crop_right", "Crop Right (pixels)", NULL, NULL, NULL, "video", CROPS, "0" },
	{ "arq_3do_pads", "Controllers", NULL,
		"How many are plugged in, each into the one before it. Some games are for more than two.",
		NULL, "input", { { "1", NULL }, { "2", NULL }, { "3", NULL }, { "4", NULL }, { "5", NULL }, { "6", NULL }, { "7", NULL }, { "8", NULL },
			{ NULL, NULL } }, "2" },
	{ "arq_3do_left_stick_dpad", "Left Stick as D-Pad", NULL, "The left stick presses the D-pad too. Off: the game ignores the left stick.",
		NULL, "input", { { "On", NULL }, { "Off", NULL }, { NULL, NULL } }, "On" },
	{ "arq_3do_deadzone", "Analog Deadzone", NULL, "How far a stick moves before it counts, for the flight stick and aiming a gun.",
		NULL, "input", { { "0%", NULL }, { "5%", NULL }, { "10%", NULL }, { "15%", NULL }, { "20%", NULL }, { "25%", NULL }, { "30%", NULL },
			{ NULL, NULL } }, "15%" },
	{ "arq_3do_gun_input", "Gun Input", NULL,
		"Light Gun takes the frontend's light gun; Touchscreen aims and fires where the screen is touched; Left Stick moves the crosshair, for handhelds.",
		NULL, "input", { { "Light Gun", NULL }, { "Touchscreen", NULL }, { "Left Stick", NULL }, { NULL, NULL } }, "Light Gun" },
	{ "arq_3do_crosshair", "Gun Crosshair", NULL, "A crosshair where each gun points.",
		NULL, "input", { { "On", NULL }, { "Off", NULL }, { NULL, NULL } }, "On" },
	{ "arq_3do_gun_timing", "Gun Timing", NULL,
		"NTSC is for games that aim a gun wrongly on a European (PAL) console because they reckon with an American one's lines. It changes nothing on NTSC consoles.",
		NULL, "input", { { "Console", NULL }, { "NTSC", NULL }, { NULL, NULL } }, "Console" },
	{ "arq_3do_gun_offset_x", "Gun Offset Across (pixels)", NULL,
		"Moves where a gun's shots land, for a game whose shots land beside the crosshair: below 0 to the left, above 0 to the right.",
		NULL, "input", GUN_OFFSETS, "0" },
	{ "arq_3do_gun_offset_y", "Gun Offset Down (lines)", NULL,
		"The same, up and down: below 0 up, above 0 down.",
		NULL, "input", GUN_OFFSETS, "0" },
	{ "arq_3do_mouse_sensitivity", "Mouse Sensitivity", NULL, NULL,
		NULL, "input", { { "25%", NULL }, { "50%", NULL }, { "75%", NULL }, { "100%", NULL }, { "125%", NULL }, { "150%", NULL }, { "200%", NULL },
			{ NULL, NULL } }, "100%" },
	{ "arq_3do_archives", "Archives", NULL,
		"How a disc in a .zip or .7z is read. In Place reads it from the archive as it is (a .7z, or a CHD "
		"inside, goes to RAM). RAM refuses a disc it has no room for; Compressed RAM needs about a quarter "
		"less. Applies when a game next starts.",
		NULL, "media", { { "In Place", NULL }, { "RAM", NULL }, { "RAM, compressed", "Compressed RAM" }, { "Storage", NULL }, { NULL, NULL } }, "In Place" },
	{ "arq_3do_cd_read", "CD Read Speed", NULL, "Loads faster. Films and music that are timed by the disc can go wrong.",
		NULL, "media", { { "1x", NULL }, { "2x", NULL }, { "4x", NULL }, { "8x", NULL }, { NULL, NULL } }, "1x" },
	{ "arq_3do_cd_seek", "CD Seek Speed", NULL, "Goes from one place on the disc to another faster. Instant takes no time for it.",
		NULL, "media", { { "1x", NULL }, { "2x", NULL }, { "4x", NULL }, { "8x", NULL }, { "Instant", NULL }, { NULL, NULL } }, "1x" },
	{ NULL, NULL, NULL, NULL, NULL, NULL, { { NULL, NULL } }, NULL },
};
static struct retro_core_option_v2_category categories[] = {
	{ "system", "System", "The console." },
	{ "video", "Video", "The picture." },
	{ "input", "Input", "The controllers." },
	{ "media", "Media and Saves", "The disc drive." },
	{ NULL, NULL, NULL },
};
static struct retro_core_options_v2 options = { categories, optionDefinitions };

static int number(const char* key, int otherwise) {
	const char* const value = optionValue(environ_cb, key);
	const char* const digits = value && *value == '-' ? value + 1 : value;
	return digits && *digits >= '0' && *digits <= '9' ? atoi(value) : otherwise;
}

static struct Crop crop;
static int cpuClock;           // the CPU Clock option, as Tdo's faster
static bool stockDuringBoot;

static void readOptions(void) {
	optionsRefresh(environ_cb);
	controlsOptions(environ_cb);
	const char* const cpu = optionValue(environ_cb, "arq_3do_cpu_core");
	jitSetCore(&tdo, !cpu ? CORE_RECOMPILER : !strcmp(cpu, "interpreter") ? CORE_INTERPRETER : !strcmp(cpu, "blocks") ? CORE_BLOCKS : CORE_RECOMPILER);
	sharpSet(&tdo, optionIs(environ_cb, "arq_3do_resolution", "2x"));
	int const clock = number("arq_3do_cpu_clock", 100) / 25;
	cpuClock = clock < 1 ? 0 : (clock > 16 ? 16 : clock) - 4;
	stockDuringBoot = !optionIs(environ_cb, "arq_3do_cpu_clock_boot", "clock");
	tdo.discRate = number("arq_3do_cd_read", 1);
	tdo.discSeek = optionIs(environ_cb, "arq_3do_cd_seek", "Instant") ? 10000 : number("arq_3do_cd_seek", 1);
	tdo.gunNtsc = optionIs(environ_cb, "arq_3do_gun_timing", "NTSC");
	tdo.gunAcross = number("arq_3do_gun_offset_x", 0);
	tdo.gunDown = number("arq_3do_gun_offset_y", 0);
	crop = (struct Crop) { number("arq_3do_crop_left", 0), number("arq_3do_crop_right", 0), number("arq_3do_crop_top", 0),
		number("arq_3do_crop_bottom", 0) };
	controlsCrop(&crop);
}

// --- Discs, and swapping them

static char gamePath[4096];   // the one the frontend gave, maybe a list or an archive
static char imagePath[8300];  // and what is opened: itself, or the image in its archive
static struct Archive* archive;
static int listed;            // discs it names
static char added[16][4096];  // and those the frontend adds
static int discs, discIndex;
static unsigned initialIndex; // the disc the frontend left off with
static bool trayOpen;

static void closeDisc(void) {
	if (tdo.disc) {
		discClose(tdo.disc);
		tdo.disc = NULL;
	}
}

static bool setEject(bool eject) {
	if (eject == trayOpen) {
		return true;
	}
	trayOpen = eject;
	closeDisc();
	if (!eject && discIndex < discs) {
		const char* const path = discIndex < listed ? imagePath : added[discIndex - listed];
		tdo.disc = !path[0] ? NULL : discIndex < listed ? discOpenIndex(path, discIndex) : discOpen(path);
	}
	if (loaded) {
		driveDisc(&tdo, eject);
	}
	return true;
}

static bool getEject(void) { return trayOpen; }
static unsigned getImageIndex(void) { return (unsigned) discIndex; }
static unsigned getImages(void) { return (unsigned) discs; }

// (One past the last is no disc)
static bool setImageIndex(unsigned index) {
	if (!trayOpen || index > (unsigned) discs) {
		return false;
	}
	discIndex = (int) index;
	return true;
}

static bool replaceImage(unsigned index, const struct retro_game_info* info) {
	if (index < (unsigned) listed || index >= (unsigned) discs) {
		return false;
	}
	snprintf(added[index - (unsigned) listed], sizeof(*added), "%s", info && info->path ? info->path : "");
	return true;
}

static bool addImage(void) {
	if (discs - listed >= (int) (sizeof(added) / sizeof(*added))) {
		return false;
	}
	added[discs++ - listed][0] = 0;
	return true;
}

static bool setInitialImage(unsigned index, const char* path) {
	(void) path;
	initialIndex = index;
	return true;
}

static const char* pathOf(unsigned index) {
	return index >= (unsigned) discs ? "" : index < (unsigned) listed ? gamePath : added[index - (unsigned) listed];
}

static bool getImagePath(unsigned index, char* path, size_t length) {
	snprintf(path, length, "%s", pathOf(index));
	return path[0] != 0;
}

static bool getImageLabel(unsigned index, char* label, size_t length) {
	const char* const path = pathOf(index);
	const char* const name = strrchr(path, '/');
	if (index < (unsigned) listed && listed > 1) {
		snprintf(label, length, "Disc %u", index + 1);
	} else {
		snprintf(label, length, "%s", name ? name + 1 : path);
	}
	return path[0] != 0;
}

// A disc in a .zip or .7z, read the way the Archives option says
static bool openArchive(const char* path) {
	const char* const where = optionValue(environ_cb, "arq_3do_archives");
	enum ArchiveMode const mode = !where || !strcmp(where, "In Place") ? ARCHIVE_IN_PLACE : !strcmp(where, "RAM, compressed") ? ARCHIVE_RAM_COMPRESSED :
		!strcmp(where, "Storage") ? ARCHIVE_STORAGE : ARCHIVE_RAM;
	const char* folder = NULL;
	if (mode == ARCHIVE_STORAGE && !environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &folder)) {
		folder = NULL;
	}
	char text[512];
	archive = archiveOpen(path, mode, folder, text, sizeof(text));
	if (!archive) {
		arqLoadError(environ_cb, logger, "arq3DO", "%s", text);
		return false;
	}
	snprintf(imagePath, sizeof(imagePath), "%s", archiveImage(archive));
	archiveDescribe(archive, text, sizeof(text));
	struct retro_message message = { text, 600 };
	environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
	if (logger) {
		logger(RETRO_LOG_INFO, "arq3DO: %s\n", text);
	}
	return true;
}

// (for the app's achievements: app/hooks.c)
const char* arq3doImage(void);
const char* arq3doImage(void) { return imagePath; }

static void closeGame(void) {
	closeDisc();
	archiveClose(archive);
	archive = NULL;
}

static bool firstDisc(const char* path) {
	discs = listed = discIndex = 0;
	trayOpen = false;
	if (!path) {
		return true;
	}
	snprintf(gamePath, sizeof(gamePath), "%s", path);
	snprintf(imagePath, sizeof(imagePath), "%s", path);
	if (archiveIs(path) && !openArchive(path)) {
		return false;
	}
	int const count = discCount(imagePath);
	discs = listed = count > 0 ? count : 1;
	discIndex = initialIndex < (unsigned) discs ? (int) initialIndex : 0;
	tdo.disc = discOpenIndex(imagePath, discIndex);
	if (!tdo.disc) {
		arqLoadError(environ_cb, logger, "arq3DO", "the disc can't be read");
		closeGame();
		return false;
	}
	return true;
}

// --- The frontend

void retro_set_environment(retro_environment_t cb) {
	environ_cb = cb;
	bool noGame = true;           // (a 3DO without a disc has its own screens)
	cb(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &noGame);
	arqVfsSetup(cb);
	optionsGive(cb, &options);
	controlsEnvironment(cb);
	static struct retro_disk_control_ext_callback discControl = {
		setEject, getEject, getImageIndex, setImageIndex, getImages, replaceImage, addImage,
		setInitialImage, getImagePath, getImageLabel,
	};
	// (An older frontend takes the first seven alone)
	if (!cb(RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE, &discControl)) {
		cb(RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE, &discControl);
	}
	struct retro_log_callback log;
	logger = cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log) ? log.log : NULL;
}

void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
void retro_set_audio_sample(retro_audio_sample_t cb) { (void) cb; }
void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
void retro_set_input_poll(retro_input_poll_t cb) { input_poll_cb = cb; }
void retro_set_input_state(retro_input_state_t cb) { input_state_cb = cb; }
void retro_init(void) {}
void retro_deinit(void) {
	jitDeinit(&tdo);
	sharpSet(&tdo, false);
}
unsigned retro_api_version(void) { return RETRO_API_VERSION; }
void retro_set_controller_port_device(unsigned port, unsigned device) {
	controlsDevice(port, device);
	controlsDescribe(environ_cb);
}

void retro_get_system_info(struct retro_system_info* info) {
	memset(info, 0, sizeof(*info));
	info->library_name = "arq3DO";
	info->library_version = "1.0.1";
	info->valid_extensions = "cue|chd|ccd|iso|mds|ecm|m3u|zip|7z";
	info->need_fullpath = true;
	info->block_extract = true;
}

void retro_get_system_av_info(struct retro_system_av_info* info) {
	memset(info, 0, sizeof(*info));
	int const scale = tdo.sharp ? 2 : 1;
	int const width = tdoWidth(&tdo) - crop.left - crop.right, height = tdoHeight(&tdo) - crop.top - crop.bottom;
	info->geometry.base_width = width * scale;
	info->geometry.base_height = height * scale;
	info->geometry.max_width = TDO_MAX_WIDTH * 2;
	info->geometry.max_height = TDO_MAX_HEIGHT * 2;
	info->geometry.aspect_ratio = 4.0f / 3.0f * width / tdoWidth(&tdo) * tdoHeight(&tdo) / height;
	info->timing.fps = tdoFieldRate(&tdo);
	info->timing.sample_rate = TDO_SAMPLE_RATE;
}

unsigned retro_get_region(void) { return tdo.pal ? RETRO_REGION_PAL : RETRO_REGION_NTSC; }

void retro_run(void) {
	input_poll_cb();
	bool updated = false;
	if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated) {
		// (A frontend may say so only once, and the values kept from before are asked about again)
		optionsForget();
		bool const was = tdo.sharp != NULL;
		struct Crop const edges = crop;
		readOptions();
		if (was != (tdo.sharp != NULL) || memcmp(&edges, &crop, sizeof(crop))) {
			struct retro_system_av_info info;
			retro_get_system_av_info(&info);
			environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &info.geometry);
		}
	}
	controlsRead(&tdo, input_state_cb);
	cheatsApply(&tdo, &cheats);
	// (Running ahead, most frames are never seen)
	int enabled = RETRO_AV_ENABLE_VIDEO;
	tdo.unseen = environ_cb(RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE, &enabled) && !(enabled & RETRO_AV_ENABLE_VIDEO);
	// (Whether the game has started is the console's state, not this run's: states and running ahead go by it too)
	tdo.faster = stockDuringBoot && tdo.cels.program == PROGRAM_AWAITED ? 0 : cpuClock;
	tdoRunField(&tdo);
	audio_batch_cb(tdo.samples, tdo.sampleCount);
	int const scale = tdo.sharp ? 2 : 1;
	size_t const width = tdoWidth(&tdo) * scale;
	unsigned const shownWidth = width - (crop.left + crop.right) * scale, shownHeight = (tdoHeight(&tdo) - crop.top - crop.bottom) * scale;
	if (tdo.unseen) {
		video_cb(NULL, shownWidth, shownHeight, width * sizeof(uint32_t));
		return;
	}
	controlsDraw(&tdo);
	const uint32_t* const picture = tdo.sharp ? tdo.sharp->picture : tdo.picture;
	video_cb(picture + (crop.top * width + crop.left) * scale, shownWidth, shownHeight, width * sizeof(uint32_t));
}

// --- The ROMs, by their contents whatever the files are called

// The characters' ROM, which the Japanese consoles have beside their own
static const uint32_t kanjiRoms[] = { 0x45F478B1, 0xFF7393DE };

static uint8_t* readRom(const char* path, size_t* size) {
	struct stat about;
	bool const fits = !stat(path, &about) && S_ISREG(about.st_mode) && (about.st_size == TDO_ROM_SIZE || about.st_size == TDO_ROM_SIZE / 2);
	return fits ? arqReadFile(path, size) : NULL;
}

// Looks at every file of a ROM's size in the system folder and its "3do" folder. Finds the console wanted, or
// the first of tdoRoms that is there; -1 when none is.
static int findRoms(const char* wanted) {
	const char* folder = NULL;
	if (!environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &folder) || !folder) {
		return -1;
	}
	int best = -1;
	tdo.hasKanji = false;
	static const char* const within[] = { "", "/3do" };
	for (int w = 0; w < 2; w++) {
		char path[4096];
		snprintf(path, sizeof(path), "%s%s", folder, within[w]);
		DIR* const files = opendir(path);
		for (const struct dirent* e; files && (e = readdir(files));) {
			if (snprintf(path, sizeof(path), "%s%s/%s", folder, within[w], e->d_name) >= (int) sizeof(path)) {
				continue;
			}
			size_t size = 0;
			uint8_t* const data = readRom(path, &size);
			int const which = data ? tdoRomFind(data, size) : -1;
			if (which >= 0 && (best < 0 || which < best) && (strcmp(wanted, "auto") ? !strcmp(wanted, tdoRoms[which].key) : !tdoRoms[which].arcade)) {
				best = which;
				tdoSetRom(tdo.rom, data, size);
			}
			for (unsigned i = 0; data && i < sizeof(kanjiRoms) / sizeof(*kanjiRoms) && !tdo.hasKanji; i++) {
				if (tdoRomCrc(data, size) == kanjiRoms[i]) {
					tdo.hasKanji = true;
					tdoSetRom(tdo.kanji, data, size);
				}
			}
			free(data);
		}
		if (files) {
			closedir(files);
		}
	}
	return best;
}

static const struct TdoRom* usualRom(const char* wanted) {
	for (int i = 0; i < tdoRomCount; i++) {
		if (!strcmp(tdoRoms[i].key, wanted)) {
			return &tdoRoms[i];
		}
	}
	return &tdoRoms[0];
}

static bool ownBios;            // there is no console's ROM

static void ownRom(void) {
	const char* const fast = optionValue(environ_cb, "arq_3do_fast_boot");
	tdoOwnRom(tdo.rom, !fast || strcmp(fast, "On"));
}

bool retro_load_game(const struct retro_game_info* game) {
	enum retro_pixel_format format = RETRO_PIXEL_FORMAT_XRGB8888;
	// (Achievements read the DRAM as its words are kept here, in the host's order: what the sets for this machine expect)
	bool achievements = true;
	environ_cb(RETRO_ENVIRONMENT_SET_SUPPORT_ACHIEVEMENTS, &achievements);
	if (!environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format)) {
		return false;
	}
	readOptions();
	if (!firstDisc(game ? game->path : NULL)) {
		return false;
	}
	const char* const option = optionValue(environ_cb, "arq_3do_bios");
	enum TdoCabinet const cabinet = tdo.disc ? tdoCabinet(tdo.disc) : TDO_CONSOLE;
	controlsCabinet(cabinet);
	// (an arcade game runs on nothing but its own board)
	const char* const wanted = cabinet != TDO_CONSOLE ? "alg" : option ? option : "auto";
	int rom = findRoms(wanted);
	if (rom < 0 && cabinet == TDO_CONSOLE && strcmp(wanted, "auto")) {
		rom = findRoms("auto");
	}
	ownBios = rom < 0;
	if (ownBios) {
		ownRom();
	}
	if (logger) {
		logger(RETRO_LOG_INFO, "arq3DO: %s\n", rom < 0 ? "no console's ROM in the system folder: arq3DO's own BIOS" : tdoRoms[rom].name);
	}
	if (!tdo.hasKanji) {
		tdo.hasKanji = ownBios || tdoRoms[rom].kanji;
		if (tdo.hasKanji) {
			tdoOwnKanji(tdo.kanji);
		} else {
			memset(tdo.kanji, 0xFF, sizeof(tdo.kanji));    // (a game before this one may have had it)
		}
	}
	tdo.pal = rom < 0 ? usualRom(wanted)->pal : tdoRoms[rom].pal;
	tdoPower(&tdo);
	loaded = true;
	controlsDescribe(environ_cb);
	return true;
}

bool retro_load_game_special(unsigned type, const struct retro_game_info* info, size_t num) {
	(void) type, (void) info, (void) num;
	return false;
}

void retro_unload_game(void) {
	closeGame();
	loaded = false;
}

// (The battery keeps the NVRAM)
void retro_reset(void) {
	if (ownBios) {
		ownRom();                 // (Fast Boot may have changed)
	}
	uint8_t kept[TDO_NVRAM_SIZE];
	memcpy(kept, tdo.nvram, sizeof(kept));
	tdoPower(&tdo);
	memcpy(tdo.nvram, kept, sizeof(kept));
}

// The console, then what the controllers keep (states from 1.0.1 and before end with the console)
size_t retro_serialize_size(void) { return tdoStateSize() + controlsStateSize(); }

bool retro_serialize(void* data, size_t size) {
	if (!loaded || size < retro_serialize_size()) {
		return false;
	}
	tdoSaveState(&tdo, data);
	controlsSave(&tdo, (uint8_t*) data + tdoStateSize());
	return true;
}

bool retro_unserialize(const void* data, size_t size) {
	if (!loaded || !tdoLoadState(&tdo, data, size)) {
		return false;
	}
	if (size >= retro_serialize_size()) {
		controlsLoad(&tdo, (const uint8_t*) data + tdoStateSize());
	}
	// (Running ahead comes back to nearly the same moment every frame)
	int context = RETRO_SAVESTATE_CONTEXT_NORMAL;
	if (!environ_cb(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT, &context) || context == RETRO_SAVESTATE_CONTEXT_NORMAL) {
		sharpForget(&tdo, 0, TDO_RAM_SIZE);
	}
	return true;
}

static char* cheatCodes[TDO_CHEATS];   // by their number in the frontend's list; NULL: off

void retro_cheat_reset(void) {
	for (int i = 0; i < TDO_CHEATS; i++) {
		free(cheatCodes[i]);
		cheatCodes[i] = NULL;
	}
	cheatsClear(&cheats);
}

void retro_cheat_set(unsigned index, bool enabled, const char* code) {
	if (index >= TDO_CHEATS) {
		return;
	}
	free(cheatCodes[index]);
	cheatCodes[index] = enabled && code ? strdup(code) : NULL;
	cheatsClear(&cheats);
	for (int i = 0; i < TDO_CHEATS; i++) {
		if (cheatCodes[i] && !cheatsAdd(&cheats, cheatCodes[i]) && i == (int) index && logger) {
			logger(RETRO_LOG_WARN, "arq3DO: the cheat \"%s\" isn't an address and a value\n", code);
		}
	}
}

void* retro_get_memory_data(unsigned id) {
	return !loaded ? NULL : id == RETRO_MEMORY_SAVE_RAM ? (void*) tdo.nvram : id == RETRO_MEMORY_SYSTEM_RAM ? (void*) tdo.ram : NULL;
}
size_t retro_get_memory_size(unsigned id) {
	return !loaded ? 0 : id == RETRO_MEMORY_SAVE_RAM ? TDO_NVRAM_SIZE : id == RETRO_MEMORY_SYSTEM_RAM ? TDO_DRAM_SIZE : 0;
}
