/*
 * FRANK DOS — the sound devices' mix to frank-sdk's audio (audio.c).
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* the output setting (config: audio_out) */
#define AUDIO_OUTPUT_AUTO 0     /* the board's analog output (I2S or PWM, by a pin probe) */
#define AUDIO_OUTPUT_PWM  1
#define AUDIO_OUTPUT_I2S  2
#define AUDIO_OUTPUT_HDMI 3

/* the output, on core 0 (an I2S IRQ must not be on the video core) */
void audio_init(int output);
void audio_set_output(int output);     /* the same later: from the old output to another */
const char *audio_output_name(void);
/* 0 (silent) .. 16 (full) */
void audio_set_volume(uint8_t vol);
uint8_t audio_get_volume(void);
/* false: silence (the emulation paused) */
void audio_set_enabled(bool on);
/* the mixer: one 44.1 kHz frame of every sound device of pc (core 1's timer) */
void audio_mix_frame(void *pc);
