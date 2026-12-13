/**
 * frank-386 - i386 PC Emulator for RP2350
 *
 * VGA OSD (On-Screen Display) - text overlay for disk manager and settings UI.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */

#ifndef VGA_OSD_H
#define VGA_OSD_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* the cells, ch then attribute (video_out.c draws them) */
extern uint8_t osd_buffer[];

// OSD dimensions (full screen, reuses VGA text buffer)
#define OSD_COLS 80
#define OSD_ROWS 25

// OSD colors (CGA-style 4-bit: IRGB for foreground, RGB for background)
#define OSD_BLACK       0x00
#define OSD_BLUE        0x01
#define OSD_GREEN       0x02
#define OSD_CYAN        0x03
#define OSD_RED         0x04
#define OSD_MAGENTA     0x05
#define OSD_BROWN       0x06
#define OSD_LIGHTGRAY   0x07
#define OSD_DARKGRAY    0x08
#define OSD_LIGHTBLUE   0x09
#define OSD_LIGHTGREEN  0x0A
#define OSD_LIGHTCYAN   0x0B
#define OSD_LIGHTRED    0x0C
#define OSD_LIGHTMAGENTA 0x0D
#define OSD_YELLOW      0x0E
#define OSD_WHITE       0x0F

// Make attribute byte from foreground and background colors
#define OSD_ATTR(fg, bg) (((bg) << 4) | (fg))

// Common color schemes
#define OSD_ATTR_NORMAL     OSD_ATTR(OSD_WHITE, OSD_BLUE)
#define OSD_ATTR_HIGHLIGHT  OSD_ATTR(OSD_YELLOW, OSD_BLUE)
#define OSD_ATTR_SELECTED   OSD_ATTR(OSD_BLACK, OSD_GREEN)
#define OSD_ATTR_TITLE      OSD_ATTR(OSD_WHITE, OSD_RED)
#define OSD_ATTR_BORDER     OSD_ATTR(OSD_LIGHTCYAN, OSD_BLUE)
#define OSD_ATTR_DISABLED   OSD_ATTR(OSD_DARKGRAY, OSD_BLUE)

// Initialize OSD system
void osd_init(void);

// Show/hide OSD overlay
void osd_show(void);
void osd_hide(void);
bool osd_is_visible(void);

// Clear OSD buffer
void osd_clear(void);

// Set character at position with attribute
void osd_putchar(int x, int y, char ch, uint8_t attr);

// Print string at position with attribute
void osd_print(int x, int y, const char *str, uint8_t attr);

// Print string centered horizontally at row y
void osd_print_center(int y, const char *str, uint8_t attr);

// Draw a box with single-line border
// x, y = top-left corner, w = width, h = height
void osd_draw_box(int x, int y, int w, int h, uint8_t attr);

// Draw a box with title in the top border
void osd_draw_box_titled(int x, int y, int w, int h, const char *title, uint8_t attr);

// Fill a rectangular region
void osd_fill(int x, int y, int w, int h, char ch, uint8_t attr);

// Get pointer to OSD buffer (for direct manipulation)
// Buffer is OSD_COLS * OSD_ROWS * 2 bytes (char + attr pairs)
uint8_t *osd_get_buffer(void);

// Draw greyscale plasma background effect
// Skips the specified window area (wx, wy, ww, wh)
// seed: varies the plasma pattern (use 0 for static, or frame number for animation)
void osd_draw_plasma_background(int seed, int wx, int wy, int ww, int wh);

/* SRAM for the font and the logo the line IRQ reads (the welcome's: the VGA
 * memory's top, unused before DOS runs); NULL: none (the font then from
 * the heap while the OSD shows, no logo) */
void osd_set_scratch(void *buf, size_t n);
/* a picture in grey tiles over the cells (with a scratch area only): cols x rows tiles of 8x16 pixels,
 * 8 grey nibbles a tile line (the left pixel in the low nibble), tile-major;
 * at cell (x, y). NULL takes it away (osd_hide does too). */
void osd_set_logo(const uint32_t *tiles, int cols, int rows, int x, int y);
/* the logo on a cell row's line (video_out.c, once a line): its first and
 * past-last columns and its pixel pairs from the first column on, a word a
 * cell; false: no logo on that row */
bool osd_logo_span(int row, int glyph_line, int *x0, int *x1, const uint32_t **pairs, int *step);
/* a blinking underline cursor at cell (x, y), as the BIOS screens have it;
 * x < 0: none (osd_hide takes it away too) */
void osd_set_cursor(int x, int y);
extern volatile int osd_cursor_x, osd_cursor_y;
/* the ROM font's line of a character, bit 0 the left pixel */
#include "font8x16.h"
extern const uint8_t *volatile osd_font;
static inline uint8_t osd_glyph_row(uint32_t ch, uint32_t line) { return osd_font[(ch << 4) + line]; }

#endif // VGA_OSD_H
