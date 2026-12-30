/*
 * FRANK DOS — the welcome (see welcome.h).
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 *
 * frank-dev's (src/sys/welcome.c there), on the OSD's 80x25 cells. Screen
 * one, the self test: the FRANK wordmark at the top left (FRANK Next 2's
 * silkscreen, logo.h, in grey tiles of its own), the versions, the board,
 * then the parts as they come up, the memory counted up, "Press Ctrl+Alt+F12 to
 * run Setup", and the firmware's ID string at the bottom, 4 s in all.
 * Screen two, the system configuration: a double-framed table in two
 * columns across the whole screen, the way the 1989 AMI BIOS showed it. It
 * is POST's, on DOS's own text screen: DOS boots on below it.
 */
#include "welcome.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "pico.h"
#include "pico/stdlib.h"
#include "frank/platform.h"
#include "frank/psram.h"
#include "frank/input.h"
#include "frank/storage.h"

#include "osd.h"
#include "logo.h"
#include "board_io.h"
#include "config_save.h"
#include "audio.h"
#include "hle/hle.h"
#include "gfx_mem.h"

#define A_TEXT  0x07
#define A_BRITE 0x0F

/* the font and the logo the line IRQ reads, in SRAM: the VGA memory's top
 * 16 KB, which nothing uses before DOS runs (cleared again after) */
#define SCRATCH_BYTES 16384u
#define SCRATCH (gfx_buffer + GFX_LO_BYTES - SCRATCH_BYTES)

static int y;               /* the next self-test line */
static bool on, skipped;
static uint32_t t_begin;    /* (time_us_32) the first screen up */
#define WELCOME_MS 4000

/* ---- facts ---- */

static const char *chip_name(void) {
#if defined(PICO_RP2350A) && PICO_RP2350A
    return "RP2350A";
#else
    return "RP2350B";
#endif
}

static unsigned flash_kb(void) {
#ifdef PICO_FLASH_SIZE_BYTES
    return PICO_FLASH_SIZE_BYTES / 1024;
#else
    return 16384;
#endif
}

static const char *keyboard_name(void) {
    switch (frank_input_keyboard()) {
        case FRANK_KBD_USB: return "USB";
        case FRANK_KBD_PS2: return "PS/2";
        default: return "None";
    }
}

static const char *console_name(void) { return FRANK_CONSOLE_USB ? "USB CDC" : "UART0"; }

static const char *core_name(void) {
    switch (config_get_jit()) {
        case 0: return "Classic";
        case 4: return "x86 JIT";
        case 5: return "Turbo";
        default: return "Fast loops";
    }
}

/* the card: its file system and size */
static void card_info(char *out, int cap) {
    DWORD fre;
    FATFS *f;
    if (f_getfree("", &fre, &f) != FR_OK) {
        snprintf(out, (size_t)cap, "None");
        return;
    }
    const unsigned long mb = (unsigned long)((unsigned long long)(f->n_fatent - 2) * f->csize * 512 >> 20);
    snprintf(out, (size_t)cap, "%s %lu MB", f->fs_type == FS_EXFAT ? "exFAT" : f->fs_type == FS_FAT32 ? "FAT32" : "FAT", mb);
}

/* a disk image: its size (and C:'s name below the table) */
static void disk_info(int i, char *out, int cap) {
    const char *path;
    uint32_t kb;
    if (!int13_image_info(i, &path, &kb)) {
        snprintf(out, (size_t)cap, i == 2 && config_get_boot_sd() ? "SD card" : "None");
        return;
    }
    if (kb >= 10240) snprintf(out, (size_t)cap, "%lu MB", (unsigned long)(kb / 1024));
    else snprintf(out, (size_t)cap, "%lu KB", (unsigned long)kb);
}

/* "Dec  7 2026" -> "12/07/26", the ROM-BIOS date's form */
static void bios_date(char *out, int cap) {
    static const char m[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const char *d = __DATE__;
    int mon = 1;
    for (int i = 0; i < 12; i++)
        if (!strncmp(d, m + 3 * i, 3)) mon = i + 1;
    snprintf(out, (size_t)cap, "%02d/%02d/%c%c", mon, (d[4] == ' ' ? 0 : d[4] - '0') * 10 + d[5] - '0', d[9], d[10]);
}

/* ---- waiting ---- */

/* ms of the screen, or until a key; the console and the watchdog served */
static bool screen_wait(int ms) {
    const uint32_t t0 = time_us_32();
    while (time_us_32() - t0 < (uint32_t)ms * 1000u) {
        frank_watchdog_feed();
        frank_crumb_tick();
        frank_console_poll(NULL, NULL);
        frank_input_poll();
        int down, code;
        bool key = false;
        while (input_next_key(&down, &code))
            if (down) key = true;
        if (key) return true;
        sleep_ms(2);
    }
    return false;
}

/* ---- screen one ---- */

void welcome_begin(bool show) {
    on = show;
    skipped = false;
    if (!on) return;
    t_begin = time_us_32();
    osd_set_scratch(SCRATCH, SCRATCH_BYTES);
    osd_fill(0, 0, OSD_COLS, OSD_ROWS, ' ', A_TEXT);
    osd_set_logo(logo_tiles, LOGO_COLS, LOGO_ROWS, 0, 0);
    char s[160];
    snprintf(s, sizeof s, "frank-dos %s, frank-sdk %s", FW_VERSION, FRANK_SDK_VERSION);
    osd_print(0, 5, s, A_TEXT);
    osd_print(0, 6, "FRANK board (" FRANK_BOARD_ID " pinout), RP2350", A_TEXT);
    snprintf(s, sizeof s, "%s Cortex-M33 x2, %d MHz", chip_name(), FRANK_CPU_MHZ);
    osd_print(0, 8, s, A_TEXT);
    /* the ID string at the bottom, as AMI's "62-0100-001169-00101111-..." */
    char date[12];
    bios_date(date, sizeof date);
    snprintf(s, sizeof s, "%s-%s-%s-%dMHZ-%uK-20%c%c%c%c%c%c-FRANKDOS", FW_VERSION, FRANK_BOARD_ID, chip_name(), FRANK_CPU_MHZ,
             (unsigned)(frank_psram_size() / 1024), date[6], date[7], date[0], date[1], date[3], date[4]);
    osd_print(0, OSD_ROWS - 1, s, A_TEXT);
    osd_print(0, OSD_ROWS - 2, "(C) 2026 Mikhail Matveev; FreeDOS: GPL-2.0", A_TEXT);
    y = 9;
    osd_show();
}

void welcome_line(const char *fmt, ...) {
    if (!on) return;
    char s[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s, sizeof s, fmt, ap);
    va_end(ap);
    if (y < OSD_ROWS - 4) osd_print(0, y++, s, A_TEXT);
}

/* the memory, counted up as a BIOS does (a key ends the count) */
static void count_memory(void) {
    const unsigned total = 520 + (unsigned)(frank_psram_size() / 1024);
    const int ly = y++;
    char s[48];
    for (unsigned k = 0; k <= total;) {
        snprintf(s, sizeof s, "%uKB OK", k);
        osd_fill(0, ly, 20, 1, ' ', A_TEXT);
        osd_print(0, ly, s, A_TEXT);
        if (k == total) break;
        if (screen_wait(12)) {
            skipped = true;
            k = total;
            continue;
        }
        k = k + 256 > total ? total : k + 256;
    }
}

/* ---- screen two: POST's, on DOS's own screen ---- */

/* the table as 80-column rows, one after another: the teletype wraps each
 * row at the edge, so no CR LF between them; DOS boots on below it */
#define T_COLS 80
#define T_ROWS 15
static char table[T_ROWS * T_COLS + 1];

static void cell_pair(int x, int yy, int lw, const char *label, const char *value) {
    char s[96];
    snprintf(s, sizeof s, "%-*s: %s", lw, label, value);
    const int n = (int)strlen(s) < T_COLS - x ? (int)strlen(s) : T_COLS - x;
    memcpy(table + yy * T_COLS + x, s, (size_t)n);
}

static void put(int x, int yy, uint8_t ch) { table[yy * T_COLS + x] = (char)ch; }

static void config_table(void) {
    const int w = T_COLS, x = 0, mid = x + w / 2, y0 = 0;
    /* the title, then five rows, a line, five rows */
    const int top = y0 + 3, sep = top + 5, bot = sep + 1, h = bot + 5 - y0 + 1;
    memset(table, ' ', sizeof table - 1);
    table[sizeof table - 1] = 0;
    for (int i = x + 1; i < x + w - 1; i++) {
        put(i, y0, 0xCD);
        put(i, y0 + 2, 0xCD);
        put(i, sep, 0xC4);
        put(i, y0 + h - 1, 0xCD);
    }
    for (int j = y0 + 1; j < y0 + h - 1; j++) put(x, j, 0xBA), put(x + w - 1, j, 0xBA);
    for (int j = y0 + 3; j < y0 + h - 1; j++) put(mid, j, j == sep ? 0xC5 : 0xB3);
    put(x, y0, 0xC9), put(x + w - 1, y0, 0xBB);
    put(x, y0 + 2, 0xCC), put(x + w - 1, y0 + 2, 0xB9);
    put(mid, y0 + 2, 0xD1);
    put(x, sep, 0xC7), put(x + w - 1, sep, 0xB6);
    put(x, y0 + h - 1, 0xC8), put(x + w - 1, y0 + h - 1, 0xBC);
    put(mid, y0 + h - 1, 0xCF);
    const char *title = "FRANK DOS System Configuration";
    memcpy(table + (y0 + 1) * T_COLS + x + (w - (int)strlen(title)) / 2, title, strlen(title));

    char v[48], date[12];
    const int lx = x + 2, rx = mid + 2, lw = 17, rw = 17;
    bios_date(date, sizeof date);
    /* the top half: the machine */
    cell_pair(lx, top, lw, "Main Processor", chip_name());
    snprintf(v, sizeof v, "%d MHz", FRANK_CPU_MHZ);
    cell_pair(lx, top + 1, lw, "Processor Clock", v);
    cell_pair(lx, top + 2, lw, "Display Type", "HDMI 640x480");
    cell_pair(lx, top + 3, lw, "Keyboard", keyboard_name());
    cell_pair(lx, top + 4, lw, "ROM-BIOS Date", date);

    cell_pair(rx, top, rw, "Base Memory Size", "640 KB");
    snprintf(v, sizeof v, "%u KB", (unsigned)(frank_psram_size() / 1024) - 1024);
    cell_pair(rx, top + 1, rw, "Ext. Memory Size", v);
    disk_info(2, v, sizeof v);
    cell_pair(rx, top + 2, rw, "Fixed Disk C:", v);
    disk_info(3, v, sizeof v);
    cell_pair(rx, top + 3, rw, "Fixed Disk D:", v);
    disk_info(0, v, sizeof v);
    cell_pair(rx, top + 4, rw, "Diskette A:", v);

    /* the bottom half: the guest CPU, the clocks and the rest */
    snprintf(v, sizeof v, "%d86, %s", config_get_cpu_gen(), config_get_fpu() ? "387" : "no FPU");
    cell_pair(lx, bot, lw, "Emulated CPU", v);
    cell_pair(lx, bot + 1, lw, "CPU Core", core_name());
    snprintf(v, sizeof v, "%u MB, %d MHz", flash_kb() / 1024, FRANK_FLASH_MHZ);
    cell_pair(lx, bot + 2, lw, "Flash ROM", v);
    snprintf(v, sizeof v, "%u MB, %d MHz", (unsigned)(frank_psram_size() >> 20), FRANK_PSRAM_MHZ);
    cell_pair(lx, bot + 3, lw, "PSRAM", v);
    cell_pair(lx, bot + 4, lw, "SRAM", "520 KB");

    cell_pair(rx, bot, rw, "Sound", audio_output_name());
    card_info(v, sizeof v);
    cell_pair(rx, bot + 1, rw, "SD Card", v);
    cell_pair(rx, bot + 2, rw, "SD Card Drive", config_get_boot_sd() ? "C:" : config_get_redirector() ? "H:" : "None");
    cell_pair(rx, bot + 3, rw, "Serial Port", console_name());
    cell_pair(rx, bot + 4, rw, "Mouse", config_get_mouse() ? "PS/2" : "None");
    hle_set_post_text(table);
}

void welcome_end(void) {
    config_table();         /* (with the welcome off too: it costs no time) */
    if (!on) return;
    count_memory();
    welcome_line("%s", "");
    welcome_line("Press Ctrl+Alt+F12 to run Setup");
    /* the first screen stays 4 s in all, from welcome_begin */
    const int left = WELCOME_MS - (int)((time_us_32() - t_begin) / 1000u);
    if (!skipped && left > 0) screen_wait(left);
    osd_hide();
    osd_set_scratch(NULL, 0);
    memset(SCRATCH, 0, SCRATCH_BYTES);
}
