/*
 * FRANK DOS — the wall clock: the date and time the guest's CMOS, INT 1Ah,
 * the kernel's CLOCK$ and the card's file times all read.
 *
 * Kept as seconds since 1980-01-01 00:00 (DOS's epoch, local time). At boot
 * from the board's clock chip (frank-sdk's DS3231 or RV-3032), else from the
 * watchdog's scratch registers (a restart), else from the time last saved on
 * the card, else from the build's. Set by DOS (DATE, TIME, INT 1Ah, the
 * CMOS) and Setup: the chip, the card and the scratch registers take it.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint16_t year;   /* 1980..2099 */
    uint8_t mon, day, hour, min, sec;
    uint8_t wday;    /* 0 = Sunday */
} wallclock_tm_t;

/* where the time at boot came from (wallclock_source) */
enum { WC_BUILD, WC_SAVED, WC_RESTART, WC_CHIP };

/* once, with the card mounted, before the PC (its CMOS) is made */
void wallclock_init(void);
uint32_t wallclock_now(void);
void wallclock_set(uint32_t t);
int wallclock_source(void);
/* the chip's name, or NULL without one */
const char *wallclock_chip(void);

void wallclock_split(uint32_t t, wallclock_tm_t *tm);
/* false: not a date the clock keeps */
bool wallclock_join(const wallclock_tm_t *tm, uint32_t *t);

/* the console's "clock": the time, where it came from, the card's copy */
void wallclock_report(void);

/* every timer tick (INT 08h, core 0): the scratch registers each second,
 * the card every ten minutes on a board without a chip */
void wallclock_tick(void);
