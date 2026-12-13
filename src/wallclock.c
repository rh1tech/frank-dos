/*
 * FRANK DOS — the wall clock (wallclock.h)
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "wallclock.h"

#include <stdio.h>
#include <string.h>

#include "ff.h"

#if PICO_ON_DEVICE
#include "board_config.h"
#include "config_save.h"
#include "pico/time.h"
#include "hardware/structs/watchdog.h"
#include "frank/rtc.h"
static frank_rtc_t rtc;
static bool have_rtc;
static uint64_t now_us(void) { return time_us_64(); }
#else
#include <time.h>
static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
#endif

#if PICO_ON_DEVICE
#define CLOCK_FILE CONFIG_PLATFORM_DIR "/clock.txt"
#endif
/* the restart's record: scratch 1 the time, scratch 3 it again with this
 * (frank-sdk keeps 0, 5 and 6, frank_launch 2, the boot ROM 4..7) */
#define SCRATCH_T 1
#define SCRATCH_K 3
#define SCRATCH_MAGIC 0x7C10C4A5u
#define SAVE_EVERY (10u * 60u)

static uint32_t base;          /* the time at now_us() == 0 */
static int source = WC_BUILD;
static uint32_t last_sec, last_save;

/* days since 1980-01-01 <-> a date (Howard Hinnant's civil algorithms) */
static int32_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = y / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int32_t)doe - 719468 - 3652;   /* (3652: 1970 -> 1980) */
}

void wallclock_split(uint32_t t, wallclock_tm_t *tm) {
    const uint32_t days = t / 86400u, s = t % 86400u;
    tm->hour = s / 3600u;
    tm->min = s / 60u % 60u;
    tm->sec = s % 60u;
    tm->wday = (days + 2) % 7;      /* 1980-01-01 was a Tuesday */
    const int32_t z = (int32_t)days + 3652 + 719468;
    const int32_t era = z / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    tm->day = doy - (153 * mp + 2) / 5 + 1;
    tm->mon = mp < 10 ? mp + 3 : mp - 9;
    tm->year = (uint16_t)(yoe + era * 400 + (tm->mon <= 2));
}

static bool leap(unsigned y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

bool wallclock_join(const wallclock_tm_t *tm, uint32_t *t) {
    static const uint8_t mdays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (tm->year < 1980 || tm->year > 2099 || tm->mon < 1 || tm->mon > 12 || tm->day < 1 ||
        tm->day > mdays[tm->mon - 1] + (tm->mon == 2 && leap(tm->year)) || tm->hour > 23 ||
        tm->min > 59 || tm->sec > 59)
        return false;
    *t = (uint32_t)days_from_civil(tm->year, tm->mon, tm->day) * 86400u + tm->hour * 3600u +
         tm->min * 60u + tm->sec;
    return true;
}

uint32_t wallclock_now(void) { return base + (uint32_t)(now_us() / 1000000u); }
int wallclock_source(void) { return source; }

const char *wallclock_chip(void) {
#if PICO_ON_DEVICE
    return have_rtc ? frank_rtc_chip_name(rtc.chip) : NULL;
#else
    return NULL;
#endif
}

static void start_at(uint32_t t) { base = t - (uint32_t)(now_us() / 1000000u); }

static bool build_time(uint32_t *t) {
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const char *d = __DATE__, *h = __TIME__;
    wallclock_tm_t tm = { 0 };
    tm.mon = 1;
    for (int i = 0; i < 12; i++)
        if (!strncmp(d, months + 3 * i, 3)) tm.mon = i + 1;
    tm.day = (d[4] == ' ' ? 0 : d[4] - '0') * 10 + (d[5] - '0');
    tm.year = (d[7] - '0') * 1000 + (d[8] - '0') * 100 + (d[9] - '0') * 10 + (d[10] - '0');
    tm.hour = (h[0] - '0') * 10 + (h[1] - '0');
    tm.min = (h[3] - '0') * 10 + (h[4] - '0');
    tm.sec = (h[6] - '0') * 10 + (h[7] - '0');
    return wallclock_join(&tm, t);
}

/* "YYYY-MM-DD HH:MM:SS" */
static bool parse(const char *s, uint32_t *t) {
    unsigned y, mo, d, h, mi, se;
    if (sscanf(s, "%u-%u-%u %u:%u:%u", &y, &mo, &d, &h, &mi, &se) != 6) return false;
    wallclock_tm_t tm = { (uint16_t)y, (uint8_t)mo, (uint8_t)d, (uint8_t)h, (uint8_t)mi, (uint8_t)se, 0 };
    return wallclock_join(&tm, t);
}

#if PICO_ON_DEVICE
static bool load_saved(uint32_t *t) {
    FIL f;
    char s[32];
    UINT got = 0;
    if (f_open(&f, CLOCK_FILE, FA_READ) != FR_OK) return false;
    f_read(&f, s, sizeof s - 1, &got);
    f_close(&f);
    s[got] = 0;
    return parse(s, t);
}

static void save(uint32_t t) {
    FIL f;
    char s[32];
    UINT put;
    wallclock_tm_t tm;
    wallclock_split(t, &tm);
    snprintf(s, sizeof s, "%04u-%02u-%02u %02u:%02u:%02u\n", tm.year, tm.mon, tm.day, tm.hour, tm.min, tm.sec);
    if (!config_ensure_dir() || f_open(&f, CLOCK_FILE, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) return;
    f_write(&f, s, strlen(s), &put);
    f_close(&f);
    last_save = t;
}
#else
/* (the host runner: the Mac's clock, nothing saved) */
static bool load_saved(uint32_t *t) {
    const time_t now = time(NULL);
    const struct tm *l = localtime(&now);
    wallclock_tm_t tm = { (uint16_t)(l->tm_year + 1900), (uint8_t)(l->tm_mon + 1), (uint8_t)l->tm_mday,
                          (uint8_t)l->tm_hour, (uint8_t)l->tm_min, (uint8_t)l->tm_sec, 0 };
    return wallclock_join(&tm, t);
}
static void save(uint32_t t) { last_save = t; }
#endif

static void mark(uint32_t t) {
#if PICO_ON_DEVICE
    watchdog_hw->scratch[SCRATCH_T] = t;
    watchdog_hw->scratch[SCRATCH_K] = t ^ SCRATCH_MAGIC;
#endif
    last_sec = t;
}

void wallclock_init(void) {
    uint32_t t = 0, saved = 0;
    const bool have_saved = load_saved(&saved);
    build_time(&t);
    source = WC_BUILD;
    if (have_saved && saved > t) {
        t = saved;
        source = WC_SAVED;
    }
#if PICO_ON_DEVICE
    const uint32_t st = watchdog_hw->scratch[SCRATCH_T];
    if ((watchdog_hw->scratch[SCRATCH_K] ^ SCRATCH_MAGIC) == st && st >= t) {
        t = st + 1;     /* (the second or so the restart took) */
        source = WC_RESTART;
    }
    have_rtc = frank_rtc_init_board(&rtc) != FRANK_RTC_NONE;
    if (have_rtc) {
        frank_rtc_time_t r;
        bool lost = true;
        uint32_t ct;
        if (frank_rtc_read(&rtc, &r, &lost) && !lost) {
            wallclock_tm_t tm = { r.year, r.mon, r.day, r.hour, r.min, r.sec, 0 };
            if (wallclock_join(&tm, &ct)) {
                t = ct;
                source = WC_CHIP;
            }
        }
    }
#endif
    start_at(t);
    mark(t);
    last_save = t;
}

void wallclock_set(uint32_t t) {
    start_at(t);
    mark(t);
#if PICO_ON_DEVICE
    if (have_rtc) {
        wallclock_tm_t tm;
        wallclock_split(t, &tm);
        if (tm.year >= 2000) {
            const frank_rtc_time_t r = { tm.year, tm.mon, tm.day, tm.hour, tm.min, tm.sec };
            frank_rtc_set(&rtc, &r);
        }
    }
#endif
    save(t);   /* (with a chip too: the time a board without its battery starts from) */
}

void wallclock_report(void) {
    static const char *const from[] = {"the build", "the card", "the restart", "the chip"};
    wallclock_tm_t tm;
    wallclock_split(wallclock_now(), &tm);
    printf("clock: %04u-%02u-%02u %02u:%02u:%02u, from %s at boot; chip: %s\n", tm.year, tm.mon, tm.day,
           tm.hour, tm.min, tm.sec, from[source], wallclock_chip() ? wallclock_chip() : "none");
#if PICO_ON_DEVICE
    uint32_t t;
    if (load_saved(&t)) {
        wallclock_split(t, &tm);
        printf("clock: " CLOCK_FILE ": %04u-%02u-%02u %02u:%02u:%02u\n", tm.year, tm.mon, tm.day, tm.hour,
               tm.min, tm.sec);
    } else {
        printf("clock: no " CLOCK_FILE "\n");
    }
#endif
}

void wallclock_tick(void) {
    const uint32_t t = wallclock_now();
    if (t == last_sec) return;
    mark(t);
#if PICO_ON_DEVICE
    if (have_rtc) return;
#endif
    if (t - last_save >= SAVE_EVERY) save(t);
}

/* FatFs's file times */
DWORD get_fattime(void) {
    wallclock_tm_t tm;
    wallclock_split(wallclock_now(), &tm);
    return (DWORD)(tm.year - 1980) << 25 | (DWORD)tm.mon << 21 | (DWORD)tm.day << 16 |
           (DWORD)tm.hour << 11 | (DWORD)tm.min << 5 | (DWORD)(tm.sec / 2);
}
