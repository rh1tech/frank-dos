/*
 * FRANK DOS — the emulated VGA's picture on frank-sdk's video (video_out.c).
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "vga.h"

/* the output, the line renderers as its rows; on core 1, before video_out_start */
void video_out_init(void);
/* starts the output, its interrupt on the calling core (core 1) */
void video_out_start(void);
/* the emulated VGA to show (after vga_init) */
void video_out_set_vga_state(VGAState *s);
/* the frame's work after the vblank: mode, cursor, the colour table (core 1, often) */
void video_out_process_deferred(void);
void video_out_prefetch(void);         /* (core 1's loop, as often as it can) */
extern VGAState *vga_state;
