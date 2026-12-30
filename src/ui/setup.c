/*
 * FRANK DOS — Setup (see setup.h).
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 *
 * frank-dev's settings sheet (src/ui/setup.c there): 38 cells wide, the
 * rows, then the firmware, the board and the memory, then the keys; black on
 * grey, the chosen row white on blue. Drawn with the OSD over the paused
 * machine's screen (its text dimmed; black over graphics).
 */
#include "setup.h"

#include <stdio.h>
#include <string.h>

#include "pico.h"
#include "frank/platform.h"

#include "osd.h"
#include "config_save.h"
#include "diskui.h"
#include "audio.h"
#include "pc.h"
#include "vga.h"
#include "gfx_mem.h"
#include "wallclock.h"

extern PC *pc;

/* colours (the dialog's: black on grey, white for the chosen row) */
#define A_SHEET  0x70
#define A_LABEL  0x70
#define A_VALUE  0x71      /* blue on grey */
#define A_SEL    0x1F      /* white on blue: the row under the bar */
#define A_DIM    0x78
#define A_HINT   0x7E

#define SHEET_W 38
#define LABEL_X 2
#define VALUE_X 17
#define VALUE_W 19

static bool open_now;
static int audio_was;                 /* the sound output as the sheet opened */
static int sel;
static int sx, sy;                    /* the sheet's corner on the screen */
static bool restart_wanted, restart_bootsel;
static bool asking;                   /* "restart now?" in the bottom line */
static bool changed_restart;          /* a change the machine takes at its start */
static int restart_target;            /* the Restart row: 0 the board, 1 BOOTSEL */

/* ---- the rows ---- */

typedef struct {
    const char *label;
    void (*value)(char *out, int cap);
    /* dir: -1 Left, +1 Right, 0 Enter. Returns true when the sheet must close. */
    bool (*change)(int dir);
    bool action;              /* Enter does it (no < > around the value) */
} row_t;

static int cycle(int v, int n, int dir) { return (v + n + dir) % n; }
static const char *on_off(int v) { return v ? "On" : "Off"; }

#if TCORE_ENABLE
static const int cores[] = {5, 4, 2, 0};
static const char *const core_names[] = {"Turbo", "x86 JIT", "Fast loops", "Classic"};
#else
static const int cores[] = {4, 2, 0};
static const char *const core_names[] = {"x86 JIT", "Fast loops", "Classic"};
#endif
#define CORES ((int)(sizeof(cores) / sizeof(cores[0])))
static int core_index(void) {
    for (int i = 0; i < CORES; i++)
        if (cores[i] == config_get_jit()) return i;
    return 0;
}
static void v_core(char *o, int c) { snprintf(o, (size_t)c, "%s", core_names[core_index()]); }
static bool c_core(int dir) {
    config_set_jit(cores[cycle(core_index(), CORES, dir ? dir : 1)]);
    changed_restart = true;
    return false;
}

/* the .FRK sidecars' store: off, its memory is the PC's (Duke Nukem 3D wants it) */
#define FRK_KB 1536
static void v_frk(char *o, int c) { snprintf(o, (size_t)c, "%s", on_off(config_get_frk())); }
static bool c_frk(int dir) {
    (void)dir;
    config_set_frk(config_get_frk() ? 0 : FRK_KB);
    changed_restart = true;
    return false;
}

static void v_cpu(char *o, int c) { snprintf(o, (size_t)c, "%d86", config_get_cpu_gen()); }
static bool c_cpu(int dir) {
    config_set_cpu_gen(3 + cycle(config_get_cpu_gen() - 3, 3, dir ? dir : 1));
    changed_restart = true;
    return false;
}

static void v_fpu(char *o, int c) { snprintf(o, (size_t)c, "%s", config_get_fpu() ? "387" : "None"); }
static bool c_fpu(int dir) {
    (void)dir;
    config_set_fpu(!config_get_fpu());
    changed_restart = true;
    return false;
}

static void v_audio(char *o, int c) { snprintf(o, (size_t)c, "%s", config_get_audio_out() == AUDIO_OUTPUT_HDMI ? "HDMI" : "I2S DAC"); }
static bool c_audio(int dir) {
    (void)dir;      /* (setup_close switches) */
    config_set_audio_out(config_get_audio_out() == AUDIO_OUTPUT_HDMI ? AUDIO_OUTPUT_I2S : AUDIO_OUTPUT_HDMI);
    return false;
}

static void v_volume(char *o, int c) { snprintf(o, (size_t)c, "%d", config_get_volume()); }
static bool c_volume(int dir) {
    int v = config_get_volume() + (dir ? dir : 1);
    v = v < 0 ? 0 : v > 16 ? 16 : v;
    config_set_volume(v);
    audio_set_volume((uint8_t)v);
    return false;
}

/* the sound devices: on and off at once */
#define DEVICE(name, get, set, field)                                    \
    static void v_##name(char *o, int c) { snprintf(o, (size_t)c, "%s", on_off(get())); } \
    static bool c_##name(int dir) {                                      \
        (void)dir;                                                       \
        set(!get());                                                     \
        if (pc) pc->field = get();                                       \
        return false;                                                    \
    }
DEVICE(spk, config_get_pcspeaker, config_set_pcspeaker, pcspk_enabled)
DEVICE(adlib, config_get_adlib, config_set_adlib, adlib_enabled)
DEVICE(sb, config_get_soundblaster, config_set_soundblaster, sb16_enabled)
DEVICE(mpu, config_get_mpu401, config_set_mpu401, mpu401_enabled)
DEVICE(tandy, config_get_tandy, config_set_tandy, tandy_enabled)
DEVICE(covox, config_get_covox, config_set_covox, covox_enabled)
DEVICE(dss, config_get_dss, config_set_dss, dss_enabled)

static void v_mouse(char *o, int c) { snprintf(o, (size_t)c, "%s", on_off(config_get_mouse())); }
static bool c_mouse(int dir) {
    (void)dir;
    config_set_mouse(!config_get_mouse());
    if (config_get_mouse()) config_set_nes_mouse(0);
    if (pc) pc->mouse_enabled = config_get_mouse() || config_get_nes_mouse();
    return false;
}

static const char *const speeds[] = {"1/4x", "1/3x", "1/2x", "2/3x", "1x", "3/2x", "2x", "3x", "4x"};
static void v_speed(char *o, int c) { snprintf(o, (size_t)c, "%s", speeds[config_get_mouse_sensitivity() % 9]); }
static bool c_speed(int dir) {
    config_set_mouse_sensitivity(cycle(config_get_mouse_sensitivity() % 9, 9, dir ? dir : 1));
    return false;
}

static void v_invert(char *o, int c) { snprintf(o, (size_t)c, "%s", on_off(config_get_mouse_invert_y())); }
static bool c_invert(int dir) {
    (void)dir;
    config_set_mouse_invert_y(!config_get_mouse_invert_y());
    return false;
}

/* a pad (NES/SNES or USB): the joystick, the mouse, or nothing */
static int pad_role(void) { return config_get_nes_mouse() ? 2 : (config_get_nes_joystick() || config_get_usb_joystick()) ? 1 : 0; }
static void v_pad(char *o, int c) {
    static const char *const roles[] = {"Off", "Joystick", "Mouse"};
    snprintf(o, (size_t)c, "%s", roles[pad_role()]);
}
static bool c_pad(int dir) {
    const int r = cycle(pad_role(), 3, dir ? dir : 1);
    config_set_nes_joystick(r == 1);
    config_set_usb_joystick(r == 1);
    config_set_nes_mouse(r == 2);
    if (r == 2) config_set_mouse(0);
    if (pc) {
        pc->mouse_enabled = config_get_mouse() || config_get_nes_mouse();
        pc->joystick_enabled = r == 1;
    }
    return false;
}

static void v_hdrive(char *o, int c) { snprintf(o, (size_t)c, "%s", config_get_redirector() ? "H:" : "Off"); }
static bool c_hdrive(int dir) {
    (void)dir;
    config_set_redirector(!config_get_redirector());
    changed_restart = true;
    return false;
}

static void v_welcome(char *o, int c) { snprintf(o, (size_t)c, "%s", config_get_welcome() ? "Shown" : "Skipped"); }
static bool c_welcome(int dir) {
    (void)dir;
    config_set_welcome(!config_get_welcome());
    return false;
}

static void v_disks(char *o, int c) { snprintf(o, (size_t)c, "Enter: the images"); }
static bool c_disks(int dir) {
    if (dir) return false;
    setup_close();
    diskui_open();          /* (the machine stays paused under it) */
    return true;
}

static void v_restart(char *o, int c) { snprintf(o, (size_t)c, "%s", restart_target ? "to BOOTSEL (USB)" : "the board"); }
static bool c_restart(int dir) {
    if (dir) {
        restart_target ^= 1;
        return false;
    }
    if (config_has_changes()) config_save_all();
    restart_wanted = true;
    restart_bootsel = restart_target != 0;
    return true;
}

/* the date and time: Enter edits it in the row (Left/Right a field,
 * Up/Down its value, Enter sets it, Esc leaves it) */
static bool editing;
static int efield;
static wallclock_tm_t etm;
static const uint8_t field_x[5] = {0, 5, 8, 11, 14}, field_w[5] = {4, 2, 2, 2, 2};
void clk_from_wallclock(void);    /* fdos/native_devices.cpp: DOS's day and ticks */
static void v_clock(char *o, int c) {
    wallclock_tm_t tm;
    if (editing) tm = etm;
    else wallclock_split(wallclock_now(), &tm);
    snprintf(o, (size_t)c, "%04u-%02u-%02u %02u:%02u", tm.year, tm.mon, tm.day, tm.hour, tm.min);
}
static bool c_clock(int dir) {
    if (dir) return false;
    wallclock_split(wallclock_now(), &etm);
    etm.sec = 0;
    efield = 0;
    editing = true;
    return false;
}
static void clock_key(int keycode) {
    if (keycode == KEY_ESC) {
        editing = false;
    } else if (keycode == KEY_ENTER) {
        uint32_t t;
        editing = false;
        if (wallclock_join(&etm, &t)) {
            wallclock_set(t);
            clk_from_wallclock();
        }
    } else if (keycode == KEY_LEFT || keycode == KEY_RIGHT) {
        efield = cycle(efield, 5, keycode == KEY_LEFT ? -1 : 1);
    } else if (keycode == KEY_UP || keycode == KEY_DOWN) {
        const int d = keycode == KEY_UP ? 1 : -1;
        switch (efield) {
        case 0: etm.year = (uint16_t)(1980 + cycle(etm.year - 1980, 120, d)); break;
        case 1: etm.mon = (uint8_t)(1 + cycle(etm.mon - 1, 12, d)); break;
        case 2: etm.day = (uint8_t)(1 + cycle(etm.day - 1, 31, d)); break;
        case 3: etm.hour = (uint8_t)cycle(etm.hour, 24, d); break;
        default: etm.min = (uint8_t)cycle(etm.min, 60, d); break;
        }
    }
    /* (the 31st of a shorter month: its last day) */
    static const uint8_t mdays[12] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (etm.year % 4 == 0 && etm.year % 100 != 0) || etm.year % 400 == 0;
    const uint8_t last = etm.mon == 2 && !leap ? 28 : mdays[etm.mon - 1];
    if (etm.day > last) etm.day = last;
}

static const row_t rows[] = {
    {"CPU core", v_core, c_core, false},
    {"Sidecars .FRK", v_frk, c_frk, false},
    {"CPU type", v_cpu, c_cpu, false},
    {"FPU", v_fpu, c_fpu, false},
    {"Sound output", v_audio, c_audio, false},
    {"Volume", v_volume, c_volume, false},
    {"PC speaker", v_spk, c_spk, false},
    {"AdLib", v_adlib, c_adlib, false},
    {"Sound Blaster", v_sb, c_sb, false},
    {"MPU-401", v_mpu, c_mpu, false},
    {"Tandy sound", v_tandy, c_tandy, false},
    {"Covox (LPT2)", v_covox, c_covox, false},
    {"Disney Sound", v_dss, c_dss, false},
    {"Mouse", v_mouse, c_mouse, false},
    {"Mouse speed", v_speed, c_speed, false},
    {"Invert mouse Y", v_invert, c_invert, false},
    {"Gamepad", v_pad, c_pad, false},
    {"SD card drive", v_hdrive, c_hdrive, false},
    {"Boot screens", v_welcome, c_welcome, false},
    {"Date and time", v_clock, c_clock, true},
    {"Disk images", v_disks, c_disks, true},
    {"Restart", v_restart, c_restart, false},
};
#define NROWS ((int)(sizeof rows / sizeof rows[0]))

_Static_assert(NROWS + 3 <= OSD_ROWS, "the sheet fits the screen");

/* ---- drawing ---- */

static void put(int x, int y, uint8_t ch, uint8_t a) { osd_putchar(sx + x, sy + y, (char)ch, a); }
static void puts_at(int x, int y, const char *s, uint8_t a) { osd_print(sx + x, sy + y, s, a); }
static void fill(int x, int y, int w, uint8_t ch, uint8_t a) {
    for (int i = 0; i < w; i++) put(x + i, y, ch, a);
}

/* the machine's screen behind the sheet: its text dimmed, or black */
static void backdrop(void) {
    osd_fill(0, 0, OSD_COLS, OSD_ROWS, ' ', 0x00);
    VGAState *v = pc ? pc->vga : NULL;
    if (!v || vga_get_mode(v) != 1) return;
    const int cols = vga_get_text_cols(v);
    const uint32_t start = vga_get_start_addr(v);
    const int stride = vga_get_line_offset(v) * 2;
    for (int y = 0; y < 25; y++)
        for (int x = 0; x < cols && x < OSD_COLS; x++) {
            const uint32_t cell = (start + (uint32_t)(y * stride + x)) * 4u;
            const uint8_t ch = *gfx_at(cell & (GFX_BYTES - 1));
            osd_putchar(x, y, (char)ch, 0x08);
        }
}

static void draw_row(int i, bool s) {
    const row_t *r = &rows[i];
    const int y = 1 + i;
    const uint8_t a = s ? A_SEL : A_LABEL, av = s ? A_SEL : A_VALUE;
    fill(1, y, SHEET_W - 2, ' ', a);
    puts_at(LABEL_X, y, r->label, a);
    char v[40];
    r->value(v, sizeof v);
    char line[48];
    if (r->action) snprintf(line, sizeof line, "%.*s", VALUE_W, v);
    else snprintf(line, sizeof line, "\x1b %.*s \x1a", VALUE_W - 4, v);
    puts_at(VALUE_X, y, line, av);
    if (editing && r->change == c_clock) {     /* the field being changed */
        char f[8];
        snprintf(f, sizeof f, "%.*s", field_w[efield], v + field_x[efield]);
        puts_at(VALUE_X + field_x[efield], y, f, 0x4F);
    }
}

static void draw_all(void) {
    const int h = NROWS + 3;
    /* the double frame with its title */
    fill(1, 0, SHEET_W - 2, 0xCD, A_SHEET);
    fill(1, h - 1, SHEET_W - 2, 0xCD, A_SHEET);
    for (int y = 1; y < h - 1; y++) {
        put(0, y, 0xBA, A_SHEET);
        put(SHEET_W - 1, y, 0xBA, A_SHEET);
    }
    put(0, 0, 0xC9, A_SHEET), put(SHEET_W - 1, 0, 0xBB, A_SHEET);
    put(0, h - 1, 0xC8, A_SHEET), put(SHEET_W - 1, h - 1, 0xBC, A_SHEET);
    puts_at((SHEET_W - 7) / 2, 0, " Setup ", A_SHEET);
    for (int i = 0; i < NROWS; i++) draw_row(i, i == sel);
    /* the firmware and the board */
    const int y = 1 + NROWS;
    put(0, y, 0xC7, A_SHEET);
    fill(1, y, SHEET_W - 2, 0xC4, A_SHEET);
    put(SHEET_W - 1, y, 0xB6, A_SHEET);
    char s[64];
    /* (in the rule: 25 lines hold no more) */
    snprintf(s, sizeof s, " frank-dos %s, %s, %d MHz ", FW_VERSION, FRANK_BOARD_ID, FRANK_CPU_MHZ);
    puts_at((SHEET_W - (int)strlen(s)) / 2, y, s, A_DIM);
    /* the keys, in the bottom line */
    fill(1, h - 1, SHEET_W - 2, 0xCD, A_SHEET);
    const char *hint = asking ? " Restart now? Enter  Esc later "
                     : editing ? " \x1b \x1a field  \x18 \x19 value  Enter sets "
                     : " \x1b \x1a change  Enter  Esc leaves ";
    puts_at((SHEET_W - (int)strlen(hint)) / 2, h - 1, hint, A_HINT);
}

/* ---- open, keys, close ---- */

void setup_open(void) {
    if (open_now) return;
    open_now = true;
    audio_was = config_get_audio_out();
    asking = false;
    changed_restart = false;
    sx = (OSD_COLS - SHEET_W) / 2;
    sy = (OSD_ROWS - (NROWS + 3)) / 2;
    editing = false;
    if (sel < 0 || sel >= NROWS) sel = 0;
    backdrop();
    draw_all();
    osd_show();
}

bool setup_is_open(void) { return open_now; }

void setup_close(void) {
    if (!open_now) return;
    open_now = false;
    if (config_has_changes()) config_save_all();
    if (config_get_audio_out() != audio_was) audio_set_output(config_get_audio_out());
    osd_hide();
}

void setup_handle_key(int keycode, bool is_down) {
    if (!is_down || !open_now) return;
    if (asking) {
        if (keycode == KEY_ENTER) {
            restart_wanted = true;
            restart_bootsel = false;
        }
        if (keycode == KEY_ENTER || keycode == KEY_ESC) {
            asking = false;
            setup_close();
        }
        return;
    }
    if (editing) {
        clock_key(keycode);
        draw_all();
        return;
    }
    bool close = false;
    if (keycode == KEY_ESC) {
        if (changed_restart) {      /* the change takes a restart: ask */
            asking = true;
            draw_all();
            return;
        }
        close = true;
    } else if (keycode == KEY_UP) {
        sel = (sel + NROWS - 1) % NROWS;
    } else if (keycode == KEY_DOWN) {
        sel = (sel + 1) % NROWS;
    } else if (keycode == KEY_LEFT) {
        close = rows[sel].change(-1);
    } else if (keycode == KEY_RIGHT) {
        close = rows[sel].change(1);
    } else if (keycode == KEY_ENTER || keycode == 57 /* space */) {
        close = rows[sel].change(0);
    }
    if (close) {
        setup_close();
        return;
    }
    draw_all();
}

bool setup_restart_requested(bool *bootsel) {
    if (!restart_wanted) return false;
    restart_wanted = false;
    if (bootsel) *bootsel = restart_bootsel;
    return true;
}
