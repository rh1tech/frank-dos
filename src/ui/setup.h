/*
 * FRANK DOS — Setup: the settings sheet on Ctrl+Alt+F12 (frank-dev's, over the
 * paused machine): rows of "Setting  < value >", Up and Down pick one, Left
 * and Right change it, Enter acts, Esc leaves. Changes apply at once and are
 * saved when the sheet closes; the ones the machine takes only at its start
 * ask for a restart then.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdbool.h>

void setup_open(void);
bool setup_is_open(void);
void setup_close(void);
/* a key (a Linux input code) while it is open */
void setup_handle_key(int keycode, bool is_down);
/* asked to restart the board (to BOOTSEL when *bootsel) */
bool setup_restart_requested(bool *bootsel);
