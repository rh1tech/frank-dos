/**
 * frank-386 - i386 PC Emulator for RP2350
 *
 * VGA OSD (On-Screen Display) - text overlay for disk manager and settings UI.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */

#include "osd.h"
#include "font8x16.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <pico.h>
#include <pico/stdlib.h>

/* the cells (the emulation is paused while the OSD shows) */
/* (in PSRAM: the line IRQ reads it only while the machine is paused or not up) */
uint8_t osd_buffer[OSD_COLS * OSD_ROWS * 2] __attribute__((aligned(4), section(".psram_bss")));

static bool osd_visible = false;
volatile int osd_cursor_x = -1, osd_cursor_y = -1;

void osd_set_cursor(int x, int y) {
    osd_cursor_y = y;
    osd_cursor_x = x;
}

// Box drawing characters (CP437)
#define BOX_TL  0xDA  // Top-left corner
#define BOX_TR  0xBF  // Top-right corner
#define BOX_BL  0xC0  // Bottom-left corner
#define BOX_BR  0xD9  // Bottom-right corner
#define BOX_H   0xC4  // Horizontal line
#define BOX_V   0xB3  // Vertical line

/* the logo area (osd_set_logo): grey tiles instead of cells */
static int logo_x = -1, logo_y = -1, logo_cols, logo_rows;

void osd_init(void) {
    osd_clear();
    osd_visible = false;
}

/* What the line IRQ reads, all in SRAM: from flash or PSRAM each line
 * waited on core 0's traffic (late lines, the HDMI output restarted).
 * The font: a copy while the OSD shows, from osd_set_scratch's area or the
 * heap, else font_8x16 itself. The logo: its lines already turned into
 * pixel pairs, in the scratch area only (no logo without one). */
const uint8_t *volatile osd_font = font_8x16;
static uint8_t *font_ram;           /* (the heap's copy) */
static uint8_t *scratch;            /* osd_set_scratch's */
static size_t scratch_n;
static const uint32_t *logo_lines;  /* [(row * cols + col) * 16 + line]: 4 pair indices */

void osd_set_scratch(void *buf, size_t n) {
    scratch = buf;
    scratch_n = n;
    if (!buf) {
        logo_lines = NULL;
        logo_x = -1;
        if (osd_font != font_8x16 && osd_font != font_ram)
            osd_font = font_8x16;
    }
}

void osd_show(void) {
    if (scratch && scratch_n >= sizeof font_8x16) {
        if (osd_font != scratch) {
            memcpy(scratch, font_8x16, sizeof font_8x16);
            osd_font = scratch;
        }
    } else if (!font_ram && (font_ram = malloc(sizeof font_8x16)) != NULL) {
        memcpy(font_ram, font_8x16, sizeof font_8x16);
        osd_font = font_ram;
    }
    osd_visible = true;     /* (video_out.c draws it with the 16 colours) */
}

void osd_hide(void) {
    osd_visible = false;    /* (and the guest's palette from the next frame) */
    logo_x = -1;
    osd_cursor_x = -1;
    osd_font = font_8x16;
    sleep_ms(2);            /* (a line being drawn with the copy is done) */
    if (font_ram) {
        free(font_ram);
        font_ram = NULL;
    }
}

bool __time_critical_func(osd_is_visible)(void) {
    return osd_visible;
}

void osd_clear(void) {
    // Fill with spaces and default attribute
    for (int i = 0; i < OSD_COLS * OSD_ROWS; i++) {
        osd_buffer[i * 2] = ' ';
        osd_buffer[i * 2 + 1] = OSD_ATTR_NORMAL;
    }
}

void osd_putchar(int x, int y, char ch, uint8_t attr) {
    if (x < 0 || x >= OSD_COLS || y < 0 || y >= OSD_ROWS) return;

    int idx = (y * OSD_COLS + x) * 2;
    osd_buffer[idx] = (uint8_t)ch;
    osd_buffer[idx + 1] = attr;
}

void osd_print(int x, int y, const char *str, uint8_t attr) {
    while (*str && x < OSD_COLS) {
        osd_putchar(x++, y, *str++, attr);
    }
}

void osd_print_center(int y, const char *str, uint8_t attr) {
    int len = strlen(str);
    int x = (OSD_COLS - len) / 2;
    if (x < 0) x = 0;
    osd_print(x, y, str, attr);
}

void osd_draw_box(int x, int y, int w, int h, uint8_t attr) {
    if (w < 2 || h < 2) return;

    // Corners
    osd_putchar(x, y, BOX_TL, attr);
    osd_putchar(x + w - 1, y, BOX_TR, attr);
    osd_putchar(x, y + h - 1, BOX_BL, attr);
    osd_putchar(x + w - 1, y + h - 1, BOX_BR, attr);

    // Top and bottom edges
    for (int i = 1; i < w - 1; i++) {
        osd_putchar(x + i, y, BOX_H, attr);
        osd_putchar(x + i, y + h - 1, BOX_H, attr);
    }

    // Left and right edges
    for (int i = 1; i < h - 1; i++) {
        osd_putchar(x, y + i, BOX_V, attr);
        osd_putchar(x + w - 1, y + i, BOX_V, attr);
    }
}

void osd_draw_box_titled(int x, int y, int w, int h, const char *title, uint8_t attr) {
    osd_draw_box(x, y, w, h, attr);

    // Draw title centered in top border
    int title_len = strlen(title);
    int title_x = x + (w - title_len - 4) / 2;
    if (title_x < x + 1) title_x = x + 1;

    osd_putchar(title_x, y, ' ', attr);
    osd_print(title_x + 1, y, title, attr);
    osd_putchar(title_x + 1 + title_len, y, ' ', attr);
}

void osd_fill(int x, int y, int w, int h, char ch, uint8_t attr) {
    for (int row = y; row < y + h && row < OSD_ROWS; row++) {
        for (int col = x; col < x + w && col < OSD_COLS; col++) {
            osd_putchar(col, row, ch, attr);
        }
    }
}

uint8_t *osd_get_buffer(void) {
    return osd_buffer;
}

// Fast integer sine approximation for plasma effect (returns -127 to 127)
static int8_t fast_sin(int angle) {
    static const int8_t sin_table[65] = {
        0, 3, 6, 9, 12, 16, 19, 22, 25, 28, 31, 34, 37, 40, 43, 46,
        49, 51, 54, 57, 60, 62, 65, 67, 70, 72, 75, 77, 79, 81, 83, 85,
        87, 89, 91, 93, 94, 96, 97, 99, 100, 101, 103, 104, 105, 106, 107, 108,
        108, 109, 110, 110, 111, 111, 112, 112, 112, 112, 113, 113, 113, 113, 113, 113, 113
    };
    angle = angle & 255;
    int quadrant = angle >> 6;
    int idx = angle & 63;

    switch (quadrant) {
        case 0: return sin_table[idx];
        case 1: return sin_table[64 - idx];
        case 2: return -sin_table[idx];
        default: return -sin_table[64 - idx];
    }
}

void osd_draw_plasma_background(int seed, int wx, int wy, int ww, int wh) {
    static const char shade_chars[] = {' ', '\xB0', '\xB1', '\xB2', '\xDB'};

    for (int y = 0; y < OSD_ROWS; y++) {
        for (int x = 0; x < OSD_COLS; x++) {
            // Skip the window area
            if (x >= wx && x < wx + ww && y >= wy && y < wy + wh) {
                continue;
            }

            // Plasma formula with multiple sine waves
            int v1 = fast_sin(x * 8 + seed);
            int v2 = fast_sin(y * 14 + seed * 2);
            int v3 = fast_sin((x + y) * 5 + seed);
            int v4 = fast_sin((x - y) * 7 - seed * 2);

            // Normalize to 0-4 range for shade index
            int value = (v1 + v2 + v3 + v4 + 512) >> 8;
            if (value > 4) value = 4;
            if (value < 0) value = 0;

            char ch = shade_chars[value];
            osd_putchar(x, y, ch, OSD_ATTR(OSD_DARKGRAY, OSD_BLACK));
        }
    }
}

/* a grey level (0..15) as one of the 16 colours' greys */
static inline uint32_t grey16(uint32_t n) {
    return n < 3 ? 0 : n < 8 ? 8 : n < 13 ? 7 : 15;
}

void osd_set_logo(const uint32_t *tiles, int cols, int rows, int x, int y) {
    logo_x = -1;
    const size_t need = sizeof font_8x16 + (size_t)cols * rows * 16 * 4;
    if (!tiles || !scratch || scratch_n < need)
        return;
    /* tile-major: [(row * cols + col) * 16 + line], 8 grey nibbles, the left
     * pixel low; to 4 pair indices a line */
    uint32_t *out = (uint32_t *)(scratch + sizeof font_8x16);
    for (int i = 0; i < cols * rows * 16; i++) {
        const uint32_t t = tiles[i];
        uint32_t w = 0;
        for (int k = 0; k < 4; k++)
            w |= (grey16((t >> (8 * k)) & 15) << 4 | grey16((t >> (8 * k + 4)) & 15)) << (8 * k);
        out[i] = w;
    }
    logo_lines = out;
    logo_cols = cols;
    logo_rows = rows;
    logo_y = y;
    logo_x = x;
}

bool __time_critical_func(osd_logo_span)(int row, int glyph_line, int *x0, int *x1, const uint32_t **pairs, int *step) {
    if (logo_x < 0 || row < logo_y || row >= logo_y + logo_rows)
        return false;
    *x0 = logo_x;
    *x1 = logo_x + logo_cols;
    *pairs = logo_lines + (row - logo_y) * logo_cols * 16 + glyph_line;
    *step = 16;
    return true;
}
