/*
 * FRANK DOS — the board's input as the emulated PC takes it (board_io.c).
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* the next key event (frank_input_poll() first): a Linux input code */
bool input_next_key(int *is_down, int *keycode);
/* mouse motion since the last call; buttons bit 0 left, 1 right, 2 middle */
bool input_mouse(int16_t *dx, int16_t *dy, int8_t *dz, uint8_t *buttons);
/* the first pad (frank/input.h FRANK_PAD_* bits), any kind */
uint32_t input_pad(void);
bool input_pad_connected(void);
