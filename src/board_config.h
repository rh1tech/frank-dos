/*
 * FRANK DOS — what the firmware needs to know of the board beyond frank-sdk's
 * board header (pins, clocks, the console: frank-sdk/boards/<id>.yaml).
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */
#ifndef BOARD_CONFIG_H
#define BOARD_CONFIG_H

#ifndef FRANK_HOST_BUILD
#include "pico.h"           /* (PICO_BOARD's header: FRANK_BOARD_ID, FRANK_TARGET_*) */
#endif

/* the guest's RAM: the PSRAM from its start (the host build maps it elsewhere) */
#ifndef FRANK_PSRAM_BASE
#define FRANK_PSRAM_BASE 0x11000000u
#endif
#define PSRAM_BASE FRANK_PSRAM_BASE
#define PSRAM_BASE_ADDR PSRAM_BASE
#if EMULATE_LTEMS
#define PSRAM_SIZE (6 * 1024 * 1024)
#else
#define PSRAM_SIZE (8 * 1024 * 1024)
#endif
#define PSRAM_SIZE_BYTES PSRAM_SIZE

/* the guest */
#ifndef EMU_MEM_SIZE_MB
#define EMU_MEM_SIZE_MB 4
#endif
#ifndef EMU_VGA_MEM_SIZE_KB
#define EMU_VGA_MEM_SIZE_KB 256
#endif
#ifndef EMU_CPU_GEN
#define EMU_CPU_GEN 4
#endif

/* the settings' directory on the card, by board: the names the boards had
 * before frank-sdk (NA was NX, Z0 was Z2), so a card keeps its settings */
#if defined(FRANK_TARGET_NA) || defined(FRANK_TARGET_NB)
#define CONFIG_PLATFORM_NAME "NX"
#elif defined(FRANK_TARGET_Z0)
#define CONFIG_PLATFORM_NAME "Z2"
#elif defined(FRANK_BOARD_ID)
#define CONFIG_PLATFORM_NAME FRANK_BOARD_ID
#else
#define CONFIG_PLATFORM_NAME "HOST"
#endif

#define CONFIG_CPU_DIR      "/.config/dos"
#define CONFIG_PLATFORM_DIR CONFIG_CPU_DIR "/" CONFIG_PLATFORM_NAME
#define CONFIG_FILE_PATH    CONFIG_PLATFORM_DIR "/config.ini"
/* Where config.ini lived before the per-platform directory: still read when
 * CONFIG_FILE_PATH does not exist (cards set up for v1.05 and earlier) */
#define CONFIG_LEGACY_DIR   "frankdos"
#define CONFIG_LEGACY_PATH  CONFIG_LEGACY_DIR "/config.ini"

#endif // BOARD_CONFIG_H
