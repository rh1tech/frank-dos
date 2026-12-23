/*
 * FRANK DOS — the welcome: frank-dev's two screens in the manner of an old
 * AMIBIOS. The first is the power-on self test: the logo, the firmware and
 * the board, then a line for every part that comes up, as it does, and the
 * memory counted up. The second is the system configuration table, which
 * POST prints on DOS's own screen; DOS boots on below it. A key skips the
 * first.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdbool.h>

/* the first screen's head: the logo, the version, the board (off: does nothing) */
void welcome_begin(bool on);
/* one line of the self test, shown at once */
void welcome_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* the end of the first screen (4 s from welcome_begin), the OSD gone; the
 * second screen handed to POST (hle_set_post_text), shown on DOS's screen */
void welcome_end(void);
