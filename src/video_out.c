/*
 * FRANK DOS — the emulated VGA's picture on frank-sdk's video.
 *
 * frank/video.h's pairs mode: 640x480, each row 320 indices, each index two
 * output pixels of the two colours its table entry has. One table serves
 * every VGA mode: text cells and EGA's 640 pixels as (colour, colour) of the
 * 16, doubled modes (320 pixels: 13h, Mode X, EGA 320, CGA) as the same colour
 * twice. The renderers (from frank-dos's own PIO HDMI driver, after xrip's
 * pico-286) read the VGA memory in the line interrupt on core 1; the frame's
 * registers are latched at vertical sync, as a VGA latches its start address
 * at the start of the retrace (DnCraptor's murm386 bc81b95), and the table is
 * remade after the vblank when the mode or the palette changed.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */
#pragma GCC optimize("O3")

#include "video_out.h"

#include <stdio.h>
#include <string.h>
#include <arm_acle.h>

#include "pico.h"
#include "hardware/sync.h"
#include "hardware/timer.h"
#include "frank/video.h"

#include "vga.h"
#include "gfx_mem.h"
#include "ui/osd.h"
#include "ui/font8x16.h"

#define ROW_PIXELS FRANK_VIDEO_PAIRS_W      /* 320 indices, 640 pixels */
#define N_LINES_VISIBLE FRANK_VIDEO_PAIRS_H  /* 480 */
#define DEFAULT_ACTIVE_START 40             /* 400-line modes, centred */
#define DEFAULT_ACTIVE_END 440

/* ---- the VGA memory and the state the renderers read ---- */

#if GFX_SPLIT
/* (the low 193 KB here, the rest in PSRAM: gfx_mem.h) */
uint8_t gfx_buffer[GFX_LO_BYTES] __attribute__((aligned(4)));
#if TCORE_ENABLE
volatile uint32_t gfx_near = GFX_LO_BYTES;
#endif
#else
uint8_t gfx_buffer[GFX_BYTES] __attribute__((aligned(4)));
#endif

VGAState *vga_state;
volatile uint32_t frame_update_request;

/* the frame's registers, latched at vertical sync */
static uint16_t frame_vram_offset;
static uint8_t frame_pixel_panning;
static int frame_line_compare = -1;

/* the mode: 0 blank, 1 text, 2 graphics; the graphics kind (vga.c's
 * vga_get_graphics_mode, 2 split into 2 = EGA 640 and 6 = EGA 320) */
static int current_mode = 1;
static int gfx_submode = 3;
static int gfx_width = 320, gfx_height = 200;
static int gfx_line_offset = 40;    /* words per line (CRTC 13h) */
static int active_start = DEFAULT_ACTIVE_START, active_end = DEFAULT_ACTIVE_END;

/* text */
static int text_cols = 80;
static int text_stride_cells = 80;  /* cells per row (CRTC 13h * 2) */
static int text_char_h = 16;        /* scan lines a character */
static unsigned text_line_shift;    /* 1: each glyph line twice (200-line text, DnCraptor's e5132d2) */
static bool text_blink = true;      /* attribute bit 7 blinks (else a bright background) */
static int cursor_x = -1, cursor_y = -1, cursor_start, cursor_end = 15;
static int cursor_blink_state = 1;

/* Spread 8 bits of a byte into bit 0 of each nibble (EGA planes to pixels) */
#if FRANK_DOS_SCRATCH
static uint32_t __scratch_x("spread8_lut") spread8_lut[256];
#else
static uint32_t spread8_lut[256];       /* (PIO HDMI has the scratch banks) */
#endif

/* ---- the table: entry i is (pa[i], pb[i]) ---- */

static uint8_t pa[256 * 3] __attribute__((section(".psram_bss"))), pb[256 * 3] __attribute__((section(".psram_bss")));
static bool osd_was_visible;
static int pal_mode = -1;           /* what the table is made for */
static uint8_t pal16_now[48];

static const uint8_t cga16[16][3] = {
    {0, 0, 0},    {0, 0, 170},   {0, 170, 0},   {0, 170, 170},
    {170, 0, 0},  {170, 0, 170}, {170, 85, 0},  {170, 170, 170},
    {85, 85, 85}, {85, 85, 255}, {85, 255, 85}, {85, 255, 255},
    {255, 85, 85}, {255, 85, 255}, {255, 255, 85}, {255, 255, 255},
};

static inline uint8_t c6_to_8(uint8_t v) {
    v &= 0x3f;
    return (uint8_t)((v << 2) | (v >> 4));
}

static void set_entry(int i, const uint8_t *a, const uint8_t *b) {
    memcpy(&pa[i * 3], a, 3);
    memcpy(&pb[i * 3], b, 3);
}

/* the 16 colours as pairs: entry a << 4 | b (text, the OSD, EGA 640) */
static void table_16x16(const uint8_t rgb16[16][3]) {
    for (int a = 0; a < 16; a++)
        for (int b = 0; b < 16; b++)
            set_entry(a << 4 | b, rgb16[a], rgb16[b]);
}

static void palette16_rgb(uint8_t out[16][3]) {
    uint8_t p[48];
    vga_get_palette16(vga_state, p);
    for (int i = 0; i < 16; i++)
        for (int c = 0; c < 3; c++) out[i][c] = c6_to_8(p[i * 3 + c]);
}

/* the table for what is shown now; true when it changed */
static bool make_table(void) {
    const bool osd = osd_is_visible();
    int mode = osd ? 100 : current_mode == 2 ? 10 + gfx_submode : current_mode;
    bool dirty = vga_state && vga_is_palette_dirty(vga_state);
    uint8_t p16[48];
    if (vga_state && !osd) {
        vga_get_palette16(vga_state, p16);
        if (memcmp(p16, pal16_now, sizeof p16)) {
            memcpy(pal16_now, p16, sizeof p16);
            dirty = true;
        }
    }
    if (mode == pal_mode && !dirty) return false;
    pal_mode = mode;
    uint8_t rgb16[16][3];
    if (osd) {
        table_16x16(cga16);
        return true;
    }
    palette16_rgb(rgb16);
    switch (mode) {
    case 1:                             /* text */
    case 10 + 2:                        /* EGA 640 */
        table_16x16(rgb16);
        break;
    case 10 + 4:                        /* CGA 640x200: background and foreground, two pixels an index */
        for (int i = 0; i < 4; i++) set_entry(i, rgb16[(i >> 1) & 1], rgb16[i & 1]);
        break;
    case 10 + 1:                        /* CGA 320x200: four colours, doubled */
    case 10 + 6:                        /* EGA 320: sixteen, doubled */
        for (int i = 0; i < 16; i++) set_entry(i, rgb16[i], rgb16[i]);
        break;
    default: {                          /* 256 colours (13h, Mode X), doubled */
        const uint8_t *dac = vga_get_palette(vga_state);
        for (int i = 0; i < 256; i++) {
            uint8_t c[3] = {c6_to_8(dac[i * 3]), c6_to_8(dac[i * 3 + 1]), c6_to_8(dac[i * 3 + 2])};
            set_entry(i, c, c);
        }
        break;
    }
    }
    return true;
}

/* ---- the renderers: a line of the active picture into 320 indices ---- */

#define ob(x) (*output_buffer++ = (uint8_t)(x))

static inline void *__not_in_flash_func(nf_memset)(void *ptr, int value, size_t len) {
    uint32_t v32 = (uint8_t)value * 0x01010101u;
    uint32_t *p32 = ptr;    /* (rows are word-aligned and a multiple of 4) */
    for (size_t i = 0; i < len / 4; i++) p32[i] = v32;
    return ptr;
}

/* 320 bytes, word by word, in SRAM: newlib's memcpy is in flash, and the
 * line IRQ waited on it whenever core 0 kept the flash busy (up to 29 us of
 * a 31.7 us line: late lines, the HDMI output restarted) */
static inline void __not_in_flash_func(copy_row)(uint8_t *dst, const uint8_t *src) {
    uint32_t *d = (uint32_t *)dst;
    const uint32_t *s = (const uint32_t *)src;   /* (both word-aligned: gfx_run's offsets are dwords) */
    for (int i = 0; i < ROW_PIXELS / 4; i++) d[i] = s[i];
}

static void __time_critical_func(render_text_line)(uint32_t line, uint8_t *output_buffer) {
    const int ch_h = text_char_h;
    line >>= text_line_shift;
    const uint32_t char_row = line / (uint32_t)ch_h;
    const uint32_t glyph_line = line % (uint32_t)ch_h;
    const uint32_t rows = ((uint32_t)(active_end - active_start) >> text_line_shift) / (uint32_t)ch_h;
    const int cols = text_cols;
    const bool double_w = cols == 40;    /* 40 columns: each pixel twice */
    if (char_row >= rows) {
        nf_memset(output_buffer, 0, ROW_PIXELS);
        return;
    }
    /* (B8000h's 32 KB are the first 64 KB here; a start address past the SRAM
     * part shows black: no PSRAM in the line interrupt, scan_run) */
    const uint32_t at = (((uint32_t)frame_vram_offset << 2) + char_row * (uint32_t)text_stride_cells * 4u) & (GFX_BYTES - 1);
    if (at + (uint32_t)cols * 4u > sizeof gfx_buffer) {
        nf_memset(output_buffer, 0, ROW_PIXELS);
        return;
    }
    const uint32_t *text_row = (const uint32_t *)(gfx_buffer + at);
    const uint8_t bg_mask = text_blink ? 0x70 : 0xf0;
    for (int col = 0; col < cols; col++) {
        const uint16_t cell = (uint16_t)text_row[col];
        const uint8_t ch = (uint8_t)cell;
        const uint8_t attr = (uint8_t)(cell >> 8);
        uint8_t glyph;
        if (cursor_blink_state && col == cursor_x && char_row == (uint32_t)cursor_y &&
            glyph_line >= (uint32_t)cursor_start && glyph_line <= (uint32_t)cursor_end) {
            glyph = 0xFF;
        } else {
            const uint8_t *fp = vga_get_font_ptr(vga_state, ch, (attr >> 3) & 1);
            if (fp)
                glyph = __rbit(fp[glyph_line * 4]) >> 24;
            else
                glyph = glyph_line < 16 ? font_8x16[ch * 16 + glyph_line] : 0;
        }
        const uint8_t fg0 = attr & 0x0f, fg1 = fg0 << 4;
        const uint8_t bg1 = attr & bg_mask, bg0 = bg1 >> 4;
        if (!double_w) {
            ob(((glyph & 0x01) ? fg1 : bg1) | ((glyph & 0x02) ? fg0 : bg0));
            ob(((glyph & 0x04) ? fg1 : bg1) | ((glyph & 0x08) ? fg0 : bg0));
            ob(((glyph & 0x10) ? fg1 : bg1) | ((glyph & 0x20) ? fg0 : bg0));
            ob(((glyph & 0x40) ? fg1 : bg1) | ((glyph & 0x80) ? fg0 : bg0));
        } else {
            for (int b = 0; b < 8; b++) {
                const uint8_t on = (glyph >> b) & 1;
                ob((on ? fg1 : bg1) | (on ? fg0 : bg0));
            }
        }
    }
}

/* ---- a graphics line's bytes ----
 * The line interrupt never reads the PSRAM part of the VGA memory: with
 * core 0 keeping the QSPI busy a line took up to 35 us of its 31.7, and the
 * HDMI output restarted (Dangerous Dave 2, whose pages go round all 256 KB).
 * Core 1's loop copies those lines ahead of the scan (video_out_prefetch);
 * one that isn't there in time shows the line before it again. */
#if GFX_SPLIT
#define SCAN_POOL 3072u
static uint32_t scan_pool[SCAN_POOL / 4];
static volatile uint32_t scan_tag[SCAN_POOL / 164];     /* what a slot holds: scan_key */
static const uint32_t *scan_last = scan_pool;
static volatile uint32_t scan_frame, scan_row;          /* the frame, the active line drawn now */
volatile uint32_t video_out_missed;                     /* lines that weren't there */

static __force_inline uint32_t scan_key(uint32_t off) { return off | (scan_frame << 18) | 1u; }
static __force_inline uint32_t scan_size(void) { return gfx_submode == 6 ? 164 : 324; }

static __force_inline const uint8_t *scan_run(uint32_t off, uint32_t src_line) {
    off &= GFX_BYTES - 1;
    const uint32_t n = scan_size();
    if (off + n <= gfx_near) return gfx_buffer + off;
    const uint32_t k = src_line % (SCAN_POOL / n);
    if (scan_tag[k] == scan_key(off)) scan_last = scan_pool + k * (n / 4);
    else video_out_missed++;
    return (const uint8_t *)scan_last;
}
#else
static __force_inline const uint8_t *scan_run(uint32_t off, uint32_t src_line) {
    (void)src_line;
    return gfx_buffer + off;
}
#endif

static __force_inline uint32_t linear_src_line(uint32_t line) { return (gfx_height > 200) ? line : (line >> 1); }
static __force_inline uint32_t linear_off(uint32_t src_line) {
    const uint32_t off = gfx_line_offset, stride = off > 0 ? off << 1 : 80u;
    const uint32_t a = frame_line_compare >= 0 && src_line >= (uint32_t)frame_line_compare
                           ? (src_line - frame_line_compare) * stride
                           : frame_vram_offset + src_line * stride;
    return (a & 0xFFFF) << 2;
}

/* the line of a 256-colour mode, linear (13h: chain 4) */
static void __time_critical_func(render_gfx_line_from_sram)(uint32_t line, uint8_t *output_buffer) {
    const uint32_t src_line = linear_src_line(line);
    if (src_line >= (uint32_t)(gfx_height > 0 ? gfx_height : 200)) {
        nf_memset(output_buffer, 0, ROW_PIXELS);
        return;
    }
    copy_row(output_buffer, scan_run(linear_off(src_line), src_line));
}

static __force_inline uint32_t planar256_src_line(uint32_t line) {
    return (gfx_height * 2 <= active_end - active_start) ? (line >> 1) : line;
}
static __force_inline uint32_t planar256_off(uint32_t line, uint32_t src_line) {
    const int active_lines = active_end - active_start;
    const uint32_t stride = gfx_line_offset > 0 ? (uint32_t)gfx_line_offset * 2u : 80u;
    uint32_t base;
    /* the line compare is in display lines (as `line`) */
    if (frame_line_compare >= 0 && (int)line >= frame_line_compare) {
        const uint32_t lc_src = (gfx_height * 2 <= active_lines) ? (uint32_t)frame_line_compare >> 1
                                                                 : (uint32_t)frame_line_compare;
        base = (src_line - lc_src) * stride;
    } else {
        base = frame_vram_offset + src_line * stride;
    }
    return (base & 0xFFFF) << 2;
}

/* Mode X (256 colours, unchained): the planes are interleaved by dword */
static void __time_critical_func(render_gfx_line_vga_planar256)(uint32_t line, uint8_t *output_buffer) {
    const uint32_t src_line = planar256_src_line(line);
    if (src_line >= (uint32_t)gfx_height) {
        nf_memset(output_buffer, 0, ROW_PIXELS);
        return;
    }
    copy_row(output_buffer, scan_run(planar256_off(line, src_line), src_line));
}

/* the OSD (src/ui/osd.c), the whole screen: 80x25 cells of the 16 colours */
static void __time_critical_func(osd_render_line)(uint32_t line, uint8_t *output_buffer) {
    const uint32_t char_row = line >> 4, glyph_line = line & 15;
    if (char_row >= OSD_ROWS) {
        nf_memset(output_buffer, 0, ROW_PIXELS);
        return;
    }
    /* the row's cells from PSRAM once a character row (16 lines), not every
     * line: under core 0's flash traffic at boot each read waited (late
     * lines, the HDMI output restarted) */
    static uint32_t row_cache[OSD_COLS * 2 / 4];
    static uint32_t cached_row = ~0u;
    if (glyph_line == 0 || cached_row != char_row) {
        const uint32_t *src = (const uint32_t *)&osd_buffer[char_row * OSD_COLS * 2];
        for (int i = 0; i < OSD_COLS * 2 / 4; i++) row_cache[i] = src[i];
        cached_row = char_row;
    }
    const uint8_t *row_data = (const uint8_t *)row_cache;
    /* the logo's columns, the font, once a line; a cell as one word: its 8
     * pixels as 4 pairs, each pair (2 glyph bits, bit 0 the left pixel) from
     * the cell's 4 combinations of its colours */
    int lx0 = OSD_COLS, lx1 = OSD_COLS, lstep = 0;
    const uint32_t *lp = NULL;
    if (!osd_logo_span((int)char_row, (int)glyph_line, &lx0, &lx1, &lp, &lstep))
        lx0 = lx1 = OSD_COLS;
    const uint8_t *font = osd_font + glyph_line;
    uint32_t *out = (uint32_t *)output_buffer;
    for (int col = 0; col < OSD_COLS; col++) {
        if (col >= lx0 && col < lx1) {
            out[col] = lp[(col - lx0) * lstep];     /* a logo tile: four pixel pairs of greys */
            continue;
        }
        const uint32_t ch = row_data[col * 2], attr = row_data[col * 2 + 1];
        const uint32_t g = font[ch << 4];
        const uint32_t fg = attr & 0x0f, bg = attr >> 4;
        const uint32_t pair[4] = { bg << 4 | bg, fg << 4 | bg, bg << 4 | fg, fg << 4 | fg };
        out[col] = pair[g & 3] | pair[(g >> 2) & 3] << 8 | pair[(g >> 4) & 3] << 16 | pair[g >> 6] << 24;
    }
    /* the cursor: VGA's underline (lines 14-15), 262 ms on, 262 ms off */
    const int cx = osd_cursor_x;
    if (cx >= 0 && cx < OSD_COLS && char_row == (uint32_t)osd_cursor_y && glyph_line >= 14 &&
        ((time_us_32() >> 18) & 1)) {
        const uint32_t fg = row_data[cx * 2 + 1] & 0x0f;
        out[cx] = (fg << 4 | fg) * 0x01010101u;
    }
}

/* CGA 320x200x4: two bits a pixel, even lines at 0, odd at 2000h (odd/even) */
static void __time_critical_func(render_gfx_line_cga)(uint32_t line, uint8_t *output_buffer) {
    const uint32_t src_line = line >> 1;
    if (src_line >= 200) {
        nf_memset(output_buffer, 0, ROW_PIXELS);
        return;
    }
    const uint32_t cga_bank = (src_line & 1) ? 0x2000 : 0x0000;
    uint32_t cga_line_offset;
    if (frame_line_compare >= 0 && src_line >= (uint32_t)frame_line_compare)
        cga_line_offset = cga_bank + (src_line - frame_line_compare) * 80;
    else
        cga_line_offset = frame_vram_offset + cga_bank + (src_line >> 1) * 80;
    cga_line_offset &= 0xFFFF;
    /* odd/even: the byte pairs spread over the planes (VGA address = (a & ~1) << 1 | (a & 1)) */
    uint32_t cga_addr = cga_line_offset;
    for (int i = 0; i < 80; i++, cga_addr++) {
        const uint8_t byte = gfx_buffer[((cga_addr & ~1u) << 1) | (cga_addr & 1)];
        ob((byte >> 6) & 3);
        ob((byte >> 4) & 3);
        ob((byte >> 2) & 3);
        ob(byte & 3);
    }
}

/* CGA 640x200x2: a bit a pixel in plane 0, banks as above */
static void __time_critical_func(render_gfx_line_cga2)(uint32_t line, uint8_t *output_buffer) {
    const uint32_t src_line = line >> 1;
    if (src_line >= 200) {
        nf_memset(output_buffer, 0, ROW_PIXELS);
        return;
    }
    const uint32_t bank_offset = (src_line & 1) ? 0x2000 : 0x0000;
    uint32_t offset;
    if (frame_line_compare >= 0 && src_line >= (uint32_t)frame_line_compare)
        offset = bank_offset + (src_line - frame_line_compare) * 80;
    else
        offset = frame_vram_offset + bank_offset + (src_line >> 1) * 80;
    offset &= 0xFFFF;
    const uint32_t base_addr = offset * 4;
    for (int i = 0; i < 80; i++) {
        const uint8_t byte = gfx_buffer[base_addr + i * 4];
        ob(((byte >> 7) << 1) | ((byte >> 6) & 1));
        ob((((byte >> 5) & 1) << 1) | ((byte >> 4) & 1));
        ob((((byte >> 3) & 1) << 1) | ((byte >> 2) & 1));
        ob((((byte >> 1) & 1) << 1) | (byte & 1));
    }
}

/* 4 plane bytes [P3|P2|P1|P0] into 8 nibbles (the pixels' colour indices) */
static __force_inline uint32_t ega_pack8_from_planes(const uint32_t ega_planes) {
    return spread8_lut[(uint8_t)ega_planes] | spread8_lut[(uint8_t)(ega_planes >> 8)] << 1 |
           spread8_lut[(uint8_t)(ega_planes >> 16)] << 2 | spread8_lut[(uint8_t)(ega_planes >> 24)] << 3;
}

/* the source line of a planar mode for display line `line` */
static __force_inline uint32_t ega_src_line(uint32_t line, int height) {
    if (height <= 100) return line >> 2;
    if (height <= 200) return line >> 1;
    if (height <= 350) return (line * height) / (uint32_t)(active_end - active_start);
    return line;
}

static __force_inline uint32_t ega_off(uint32_t src_line) {
    const uint32_t gfx_width8 = gfx_width >> 3;
    const uint32_t stride = gfx_line_offset > 0 ? (gfx_line_offset << 1) : gfx_width8;
    uint32_t offset;
    if (frame_line_compare >= 0 && src_line >= (uint32_t)frame_line_compare)
        offset = (src_line - frame_line_compare) * stride;
    else
        offset = frame_vram_offset + src_line * stride;
    return (offset & 0xFFFF) << 2;
}
static __force_inline const uint32_t *ega_line_src(uint32_t src_line) {
    return (const uint32_t *)scan_run(ega_off(src_line), src_line);
}

/* EGA 16 colours, 320 wide: each pixel an index (doubled by its entry) */
static void __time_critical_func(render_gfx_line_ega320)(uint32_t line, uint8_t *output_buffer) {
    const int height = gfx_height > 0 ? gfx_height : 200;
    const uint32_t src_line = ega_src_line(line, height);
    if (src_line >= (uint32_t)height) {
        nf_memset(output_buffer, 0, ROW_PIXELS);
        return;
    }
    const uint32_t *src32 = ega_line_src(src_line);
    const int panning = frame_pixel_panning;
    const uint8_t shift1 = panning << 2, shift2 = 32 - shift1;
    int words = gfx_width >> 3;
    if (words > 40) words = 40;
    uint32_t *out32 = (uint32_t *)output_buffer;
    for (int i = 0; i < words; ++i) {
        uint32_t px = ega_pack8_from_planes(src32[i]);
        if (panning > 0) px = (px << shift1) | (ega_pack8_from_planes(src32[i + 1]) >> shift2);
        /* nibbles, left pixel highest: one byte each */
        *out32++ = (px >> 28) | ((px >> 24) & 15) << 8 | ((px >> 20) & 15) << 16 | ((px >> 16) & 15) << 24;
        *out32++ = ((px >> 12) & 15) | ((px >> 8) & 15) << 8 | ((px >> 4) & 15) << 16 | (px & 15) << 24;
    }
    for (int i = words * 8; i < ROW_PIXELS; i++) ((uint8_t *)out32)[i - words * 8] = 0;
}

/* EGA 16 colours, 640 wide: two pixels an index (a << 4 | b) */
static void __time_critical_func(render_gfx_line_ega640)(uint32_t line, uint8_t *output_buffer) {
    const int height = gfx_height > 0 ? gfx_height : 200;
    const uint32_t src_line = ega_src_line(line, height);
    if (src_line >= (uint32_t)height) {
        nf_memset(output_buffer, 0, ROW_PIXELS);
        return;
    }
    const uint32_t *src32 = ega_line_src(src_line);
    const int panning = frame_pixel_panning;
    const uint8_t shift1 = panning << 2, shift2 = 32 - shift1;
    int words = gfx_width >> 3;
    if (words > 80) words = 80;
    for (int i = 0; i < words; i++) {
        uint32_t px = ega_pack8_from_planes(src32[i]);
        if (panning > 0) px = (px << shift1) | (ega_pack8_from_planes(src32[i + 1]) >> shift2);
        ob(px >> 24);
        ob(px >> 16);
        ob(px >> 8);
        ob(px);
    }
    for (int i = words * 4; i < ROW_PIXELS; i++) ob(0);
}

/* ---- the PSRAM part's lines, ahead of the scan (core 1's loop) ---- */

void __not_in_flash_func(video_out_prefetch)(void) {
#if GFX_SPLIT
    static uint32_t frame, next;        /* (next: the active line to look at) */
    if (current_mode != 2 || gfx_submode == 1 || gfx_submode == 4) return;
    if (frame != scan_frame) {
        frame = scan_frame;
        next = 0;
    }
    const uint32_t n = scan_size(), slots = SCAN_POOL / n, lines = (uint32_t)(active_end - active_start);
    for (;;) {
        const uint32_t now = scan_row;
        if (next < now) next = now;
        if (next >= lines) return;
        uint32_t s, s0, off;
        switch (gfx_submode) {
        case 2: case 6: {
            const int h = gfx_height > 0 ? gfx_height : 200;
            s = ega_src_line(next, h), s0 = ega_src_line(now, h), off = ega_off(s);
            break;
        }
        case 5: s = planar256_src_line(next), s0 = planar256_src_line(now), off = planar256_off(next, s); break;
        default: s = linear_src_line(next), s0 = linear_src_line(now), off = linear_off(s); break;
        }
        if (s >= s0 + slots - 1) return;        /* (the slot is still to be shown) */
        next++;
        const uint32_t k = s % slots, key = off | (frame << 18) | 1u;
        if (off + n <= gfx_near || scan_tag[k] == key) continue;
        scan_tag[k] = 0;
        __dmb();
        uint32_t *to = scan_pool + k * (n / 4);
        for (uint32_t i = 0; i < n; i += 4) to[i / 4] = *(const uint32_t *)gfx_at((off + i) & (GFX_BYTES - 1));
        __dmb();
        scan_tag[k] = key;
    }
#endif
}

/* ---- frank_video's callbacks (core 1, the line interrupt) ---- */

static uint8_t row8[ROW_PIXELS] __attribute__((aligned(4)));

static const uint8_t *__time_critical_func(on_row)(uint32_t row) {
    if (row == 0 && vga_state)          /* the active picture begins */
        vga_state->st01 = (vga_state->st01 & ~ST01_V_RETRACE) | ST01_DISP_ENABLE;
    else if (row == N_LINES_VISIBLE - 1 && vga_state)   /* its last line: the blanking from here (as frank-dos's driver had it) */
        vga_state->st01 = (vga_state->st01 | ST01_V_RETRACE) & ~ST01_DISP_ENABLE;
    if (!vga_state) return NULL;
    if (osd_is_visible()) {
        if (row < DEFAULT_ACTIVE_START || row >= DEFAULT_ACTIVE_END) return NULL;
        osd_render_line(row - DEFAULT_ACTIVE_START, row8);
        return row8;
    }
    if (row < (uint32_t)active_start || row >= (uint32_t)active_end) return NULL;
    const uint32_t line = row - active_start;
#if GFX_SPLIT
    scan_row = line;
#endif
    switch (current_mode) {
    case 1:
        render_text_line(line, row8);
        break;
    case 2:
        switch (gfx_submode) {
        case 2: render_gfx_line_ega640(line, row8); break;
        case 6: render_gfx_line_ega320(line, row8); break;
        case 1: render_gfx_line_cga(line, row8); break;
        case 4: render_gfx_line_cga2(line, row8); break;
        case 5: render_gfx_line_vga_planar256(line, row8); break;
        default: render_gfx_line_from_sram(line, row8); break;
        }
        break;
    default:
        return NULL;                    /* blank (the BIOS between modes) */
    }
    return row8;
}

/* vertical sync: the retrace begins; the start address, panning and line
 * compare taken for the next frame (re-read when core 0 changed the start
 * address's high byte meanwhile: separate OUTs) */
static void __time_critical_func(on_vsync)(void) {
    if (!vga_state) return;
    const volatile uint8_t *cr = vga_state->cr;
    uint8_t hi, lo;
    do {
        hi = cr[0x0c];
        lo = cr[0x0d];
    } while (hi != cr[0x0c]);
    frame_vram_offset = (uint16_t)((hi << 8) | lo);
    frame_pixel_panning = vga_state->ar[0x13] & 0x07;
    const int lc = (int)cr[0x18] | (((int)cr[0x07] & 0x10) << 4) | (((int)cr[0x09] & 0x40) << 3);
    frame_line_compare = (lc > 0 && lc < N_LINES_VISIBLE) ? lc : -1;
    frame_update_request = 1;
#if GFX_SPLIT
    scan_row = 0;
    scan_frame++;
#endif
}

/* ---- the frame's work, after the vblank (core 1, out of the line IRQ) ---- */

static void set_mode(int mode) {
    if (mode == 0) return;   /* blank: the BIOS between modes; the renderers show black */
    if (mode == 1) {
        active_start = DEFAULT_ACTIVE_START;
        active_end = DEFAULT_ACTIVE_END;
    }
    current_mode = mode;
}

static void new_frame(void) {
    if (!vga_state) return;
    int cx, cy, cs, ce, cv;
    vga_get_cursor_info(vga_state, &cx, &cy, &cs, &ce, &cv);
    if (cv) {
        cursor_x = cx, cursor_y = cy, cursor_start = cs, cursor_end = ce;
        cursor_blink_state = vga_get_cursor_blink_phase(vga_state);
    } else {
        cursor_x = cursor_y = -1;
    }
    const int vga_mode = vga_get_mode(vga_state);
    set_mode(vga_mode);
    if (vga_mode == 1) {
        /* the text geometry: columns (CRTC 1), the row stride (CRTC 13h), the
         * cell's height (CRTC 9), the lines shown (CRTC 12h with its overflow
         * bits): 200-line text doubled (DnCraptor's murm386 e5132d2) */
        int cols = vga_get_text_cols(vga_state);
        int stride = vga_get_line_offset(vga_state) * 2;
        if ((cols == 40 || cols == 80) && stride > 0 && stride <= 256) {
            text_cols = cols;
            text_stride_cells = stride;
        }
        int h = vga_get_char_height(vga_state);
        text_char_h = h > 0 && h <= 32 ? h : 16;
        unsigned lines = (vga_state->cr[0x12] | ((vga_state->cr[7] & 2u) << 7) | ((vga_state->cr[7] & 0x40u) << 3)) + 1u;
        unsigned shift = (vga_state->cr[9] >> 7) & 1u;
        if (!shift && lines <= N_LINES_VISIBLE / 2) {
            shift = 1;
            lines *= 2;
        }
        if (lines > N_LINES_VISIBLE) lines = N_LINES_VISIBLE;
        if (lines < 16) lines = 400;
        text_line_shift = shift;
        active_start = (N_LINES_VISIBLE - (int)lines) / 2;
        active_end = active_start + (int)lines;
        text_blink = (vga_state->ar[0x10] & 8) != 0;
    } else if (vga_mode == 2) {
        int w, h;
        int sub = vga_get_graphics_mode(vga_state, &w, &h);
        if (sub == 2 && w <= 320) sub = 6;
        gfx_submode = sub;
        gfx_width = w;
        gfx_height = h;
        const int lo = vga_get_line_offset(vga_state);
        gfx_line_offset = lo > 0 ? lo : w / 8;
        if (h > 400 || (sub == 5 && h > 200)) {
            /* 480 lines: 12h, or Mode X 320x240 doubled */
            active_start = 0;
            active_end = N_LINES_VISIBLE;
        } else {
            active_start = DEFAULT_ACTIVE_START;
            active_end = DEFAULT_ACTIVE_END;
        }
    }
    if (make_table() || osd_was_visible != osd_is_visible()) {
        osd_was_visible = osd_is_visible();
        frank_video_set_pairs(pa, pb, 3);
    }
}

void __not_in_flash_func(video_out_process_deferred)(void) {
    if (!frame_update_request) return;
    frame_update_request = 0;
    new_frame();
}

bool video_out_sram_only(void) {
    if (!vga_state || current_mode != 1 || osd_is_visible()) return false;
    const uint32_t v = vga_state->sr[3];        /* (the font's slots, 32 KB each: vga_get_font_ptr) */
    const uint32_t a = ((v >> 4) & 1) | ((v << 1) & 6), b = ((v >> 5) & 1) | ((v >> 1) & 6);
    return (uintptr_t)vga_state >= SRAM_BASE && (uintptr_t)vga_state < SRAM_END &&
           (a + 1) * 32768u <= GFX_LO_BYTES && (b + 1) * 32768u <= GFX_LO_BYTES &&
           ((uint32_t)frame_vram_offset << 2) + 60u * (uint32_t)text_stride_cells * 4u <= GFX_LO_BYTES;
}

void video_out_set_vga_state(VGAState *s) { vga_state = s; }

void video_out_init(void) {
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t r = 0;
        for (int b = 0; b < 8; b++)
            if (i & (1u << b)) r |= 1u << (4 * b);   /* bit 7, the left pixel, in the top nibble */
        spread8_lut[i] = r;
    }
    frank_video_init();
    frank_video_set_mode(FRANK_VIDEO_PAIRS_W, FRANK_VIDEO_PAIRS_H);
    frank_video_set_row_callback(on_row);
    frank_video_set_vsync_callback(on_vsync);
    table_16x16(cga16);
    pal_mode = 100;
    frank_video_set_pairs(pa, pb, 3);
}

void video_out_start(void) { frank_video_start(); }
