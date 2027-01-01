/**
 * frank-386 - i386 PC Emulator for RP2350
 *
 * Main entry point for the RP2350 platform.
 * Initializes hardware, loads configuration, and starts the emulator.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdcache.h"
#include "qmi.h"
#include "fdos/psram_layout.h"
#include "wallclock.h"
#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/watchdog.h"
#include "hardware/irq.h"
#include "hardware/structs/psm.h"

#include "frank/platform.h"
#include "frank/flash.h"
#include "frank/psram.h"
#include "frank/storage.h"
#include "frank/input.h"
#include "frank/audio.h"

#include "board_config.h"
#include "jit16.h"
#include "frk.h"
#include "gfx_mem.h"
#include "video_out.h"
#include "board_io.h"
#include "ff.h"
#include "audio.h"

#include "pc.h"
#include "hle/boot.h"
#include "hle/hle.h"
#include "fdos/dosrt.h"
#include "ini.h"
#include "debug.h"
#include "diskui.h"
#include "ui/setup.h"
#include "ui/welcome.h"
#include "config_save.h"
#include "ui/osd.h"
#include "profile_subsys.h"
#include "codeprofile.h"
#include "pcsample.h"
#include "autotype.h"
#include "disk.h"
#include "adlib.h"
#include "bbprofile.h"
#include "gameport.h"
#include "ems.h"
#if TCORE_ENABLE
#include "tcore/tcore.h"
#endif

//=============================================================================
// Version Information
//=============================================================================

// Version is defined in CMakeLists.txt from version.txt
#ifndef FRANK_DOS_VERSION_MAJOR
#define FRANK_DOS_VERSION_MAJOR 1
#endif
#ifndef FRANK_DOS_VERSION_MINOR
#define FRANK_DOS_VERSION_MINOR 0
#endif

//=============================================================================
// Global State
//=============================================================================

PC *pc = NULL;
/* the one FIL main.c's boot and console helpers share (none runs inside
 * another): 600 bytes of SRAM each, eight times over before */
static FIL util_fil;

static PCConfig config;
volatile bool initialized = false;

/*
 * Interpreter throughput, always compiled.
 *
 * SUBSYS_PROFILE cannot answer "is this faster?" — it puts two DWT reads
 * inside the 409-iteration AdLib loop and measurably slows the machine,
 * so any absolute number from it is worthless. This counter touches the
 * hot path once per pc_step(), i.e. once per 4096 guest instructions,
 * which is free.
 *
 * g_mips is thousandths of a MIP (1650 == 1.650 MIPS), sampled over the
 * last window. Read it over SWD; it needs no console.
 */
volatile uint32_t g_mips __attribute__((used));
volatile uint32_t g_mips_clk __attribute__((used));
/*
 * Cumulative average since emulation started.
 *
 * The windowed figure swings ~10% as the Wolf3D demo's scene complexity
 * changes, which would drown any single-digit optimisation. The
 * cumulative average over a deterministic boot path (autotype drives the
 * same keys, the demo is recorded playback) is repeatable to well under
 * a percent, so it is the one to A/B against.
 */
volatile uint32_t g_mips_avg __attribute__((used));
static uint32_t tp_steps;
static uint64_t tp_t0;
static uint64_t tp_t_start;
static uint64_t tp_cyc_start, tp_cyc0;

static inline void throughput_tick(void) {
    /*
     * Count instructions actually retired, not pc_step() calls.
     *
     * A pc_step() on a halted guest returns immediately without running
     * its 4096-instruction budget, so estimating from step counts made
     * an idle DOS prompt look like 9 MIPS. cpu->cycle is incremented per
     * decoded instruction in cpu_exec1, which is exact and immune to
     * that. Read once per 2000 steps, so it costs nothing.
     */
    if (++tp_steps < 2000u) return;
    tp_steps = 0;

    const uint64_t now = time_us_64();
    const uint64_t cyc = (uint64_t)(unsigned long)cpui386_get_cycle(pc->cpu);

    if (tp_t_start == 0) { tp_t_start = now; tp_cyc_start = cyc; tp_t0 = now; tp_cyc0 = cyc; return; }

    const uint64_t all_us = now - tp_t_start;
    if (all_us) g_mips_avg = (uint32_t)(((cyc - tp_cyc_start) * 1000ull) / all_us);

    const uint64_t win_us = now - tp_t0;
    if (win_us) g_mips = (uint32_t)(((cyc - tp_cyc0) * 1000ull) / win_us);
    g_mips_clk = clock_get_hz(clk_sys) / 1000000u;

    tp_t0 = now; tp_cyc0 = cyc;
    cp_report((uint32_t)(win_us / 1000ull));
    bb_report();
}

// Flag to track if the video runs (for error display)
static volatile bool vga_initialized = false;

//=============================================================================
// Error Display
//=============================================================================

/**
 * Display a fatal error screen (red box on black background).
 * Halts execution after displaying the message.
 * Can only display errors if VGA is initialized.
 */
static void show_error_screen(const char *title, const char *message, const char *detail) {
    if (!vga_initialized) {
        // VGA not ready, just print to serial and halt
        printf("FATAL ERROR: %s\n", title);
        printf("  %s\n", message);
        if (detail) printf("  %s\n", detail);
        while (1) { sleep_ms(1000); }
    }

    // Initialize OSD for error display
    osd_init();
    osd_clear();

    // Fill screen with black
    uint8_t black_attr = OSD_ATTR(OSD_WHITE, OSD_BLACK);
    osd_fill(0, 0, OSD_COLS, OSD_ROWS, ' ', black_attr);

    // Draw red error box in center
    int box_w = 60;
    int box_h = 10;
    int box_x = (OSD_COLS - box_w) / 2;
    int box_y = (OSD_ROWS - box_h) / 2;

    uint8_t error_attr = OSD_ATTR(OSD_WHITE, OSD_RED);
    uint8_t text_attr = OSD_ATTR(OSD_YELLOW, OSD_RED);

    // Fill box background
    osd_fill(box_x, box_y, box_w, box_h, ' ', error_attr);

    // Draw box border
    osd_draw_box_titled(box_x, box_y, box_w, box_h, title, error_attr);

    // Print message
    int msg_y = box_y + 3;
    osd_print(box_x + 3, msg_y, message, text_attr);

    // Print detail if provided
    if (detail && detail[0]) {
        osd_print(box_x + 3, msg_y + 2, detail, error_attr);
    }

    // Print hint at bottom
    osd_print(box_x + 3, box_y + box_h - 2, "Please check hardware and restart.", error_attr);

    osd_show();

    // Also print to serial
    printf("FATAL ERROR: %s\n", title);
    printf("  %s\n", message);
    if (detail) printf("  %s\n", detail);

    // Halt
    while (1) {
        sleep_ms(1000);
    }
}

/**
 * Display a warning screen (yellow box) but continue execution.
 */
static void show_warning_screen(const char *title, const char *message, int delay_ms) {
    if (!vga_initialized) {
        printf("WARNING: %s - %s\n", title, message);
        return;
    }

    osd_init();
    osd_clear();

    // Fill screen with black
    uint8_t black_attr = OSD_ATTR(OSD_WHITE, OSD_BLACK);
    osd_fill(0, 0, OSD_COLS, OSD_ROWS, ' ', black_attr);

    // Draw yellow warning box
    int box_w = 60;
    int box_h = 8;
    int box_x = (OSD_COLS - box_w) / 2;
    int box_y = (OSD_ROWS - box_h) / 2;

    uint8_t warn_attr = OSD_ATTR(OSD_BLACK, OSD_YELLOW);

    osd_fill(box_x, box_y, box_w, box_h, ' ', warn_attr);
    osd_draw_box_titled(box_x, box_y, box_w, box_h, title, warn_attr);
    osd_print(box_x + 3, box_y + 3, message, warn_attr);

    osd_show();

    printf("WARNING: %s - %s\n", title, message);
    sleep_ms(delay_ms);

    osd_hide();
}

//=============================================================================
// Platform HAL Implementation
//=============================================================================

/**
 * The guest's clock: microseconds, standing still while it is paused.
 */
static volatile bool uticks_stopped;
static volatile uint32_t uticks_at;         /* (its value then) */
static volatile uint32_t uticks_behind;     /* the pauses so far */
uint32_t __not_in_flash_func(get_uticks)(void) {
    return uticks_stopped ? uticks_at : time_us_32() - uticks_behind;
}

/**
 * Allocate memory (uses PSRAM for large allocations).
 */
void *pcmalloc(long size) {
    return malloc(size);
}

/**
 * Load ROM file from SD card to memory.
 */
int load_rom(void *phys_mem, const char *file, uword addr, int backward) {
    /*
     * Static, not on the stack: a FIL carries a 512-byte sector buffer,
     * and core 0's stack (top of SCRATCH_Y, 4 KB shared with the data
     * placed there) is only a few hundred bytes deeper than this boot
     * path. On the stack, main -> init_emulator -> pc_new -> load_rom ->
     * FatFS/printf ran into spread8_lut and corrupted EGA/VGA 640-wide
     * output (PR #9). The same goes for the other boot-time file
     * helpers in this file. Core 0 only, never reentered.
     */
    FIL *const fpp = &util_fil;
    FRESULT res;
    UINT bytes_read;

    static char path[256];
    snprintf(path, sizeof(path), "386/%s", file);

    res = f_open(fpp, path, FA_READ);
    if (res != FR_OK) {
        printf("Failed to open ROM: %s (error %d)\n", path, res);
        return -1;
    }

    FSIZE_t size = f_size(fpp);

    uint8_t *dest;
    if (backward) {
        // Load so ROM ends at addr (for BIOS - should end at 1MB boundary)
        dest = (uint8_t *)phys_mem + addr - size;
        DBG_PRINT("Loading ROM: %s (%lu bytes) at 0x%08lx-0x%08lx (dest=%p)\n",
               file, (unsigned long)size,
               (unsigned long)(addr - size), (unsigned long)(addr - 1), dest);
    } else {
        dest = (uint8_t *)phys_mem + addr;
        DBG_PRINT("Loading ROM: %s (%lu bytes) at 0x%08lx (dest=%p)\n",
               file, (unsigned long)size, (unsigned long)addr, dest);
    }

    res = f_read(fpp, dest, size, &bytes_read);
    if (res != FR_OK || bytes_read != size) {
        f_close(fpp);
        printf("ERROR: Failed to read ROM: %s (error %d, read %u of %lu)\n",
               file, res, bytes_read, (unsigned long)size);
        return -1;
    }

    f_close(fpp);

    // Debug: verify data was written to memory
    DBG_PRINT("  First bytes: %02x %02x %02x %02x %02x %02x %02x %02x\n",
           dest[0], dest[1], dest[2], dest[3],
           dest[4], dest[5], dest[6], dest[7]);
    DBG_PRINT("  Last bytes:  %02x %02x %02x %02x %02x %02x %02x %02x\n",
           dest[size-8], dest[size-7], dest[size-6], dest[size-5],
           dest[size-4], dest[size-3], dest[size-2], dest[size-1]);

    return (int)size;  // Return size on success
}

//=============================================================================
// VGA Redraw Callback - Bridge emulator VGA state to hardware driver
//=============================================================================

static void vga_redraw(void *opaque, int x, int y, int w, int h) {
    (void)opaque;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
    // No action needed - VGA updates are handled in the main loop
}

//=============================================================================
// Keyboard Polling
//=============================================================================

/* the keys down: on the keyboard, and as the guest knows it */
static bool key_down[128], guest_down[128];
/* the key that repeats (frank_input gives one press; a PS/2 keyboard's own
 * repeats are dropped for these) */
#define REPEAT_AFTER_US 400000u
#define REPEAT_EVERY_US 45000u
static int repeat_key;
static uint32_t repeat_at;

/* The guest's clock stops with it (get_uticks): the timer chip made up for
 * a pause with a burst of ticks, and Doom hung there with IRQ 0 in service. */
static void pause_machine(bool on) {
    /* the menus' font in SRAM: the end of the x86 JIT's code cache, which
     * only the CPU uses, put aside meanwhile (the heap may have no 4 KB) */
    static uint8_t aside[4096] __attribute__((section(".psram_bss"), aligned(4)));
    static void *lent;
    if (!pc) return;
    if (on && !lent && (lent = cpu_code_tail(sizeof aside)) != NULL) {
        memcpy(aside, lent, sizeof aside);
        osd_set_scratch(lent, sizeof aside);
    } else if (!on && lent) {
        osd_set_scratch(NULL, 0);
        memcpy(lent, aside, sizeof aside);
        lent = NULL;
    }
    if (on && !uticks_stopped) {
        uticks_at = get_uticks();
        uticks_stopped = true;
    } else if (!on && uticks_stopped) {
        uticks_behind = time_us_32() - uticks_at;
        uticks_stopped = false;
    }
    pc->paused = on;
    audio_set_enabled(!on);
}

// Process a single keycode: the hotkeys and the open sheets first.
// Returns true if the key should go to the emulated keyboard.
static bool process_keycode(int is_down, int keycode) {
    if (keycode > 0 && keycode < 128) key_down[keycode] = is_down;
    /* what the guest has down it gets the release of, a sheet open or not
     * (the hotkey's Ctrl and Alt); no other releases */
    if (!is_down) return keycode > 0 && keycode < 128 && guest_down[keycode];

    // Ctrl+Alt+F12: Setup (frank-dev's), Ctrl+Alt+F11: the disk images
    if ((key_down[KEY_LEFTCTRL] || key_down[KEY_RIGHTCTRL]) && (key_down[KEY_LEFTALT] || key_down[KEY_RIGHTALT]) &&
        (keycode == KEY_F12 || keycode == KEY_F11)) {
        repeat_key = 0;
        if (setup_is_open() || diskui_is_open()) {
            setup_close();
            diskui_close();
            pause_machine(false);
        } else {
            pause_machine(true);
            if (keycode == KEY_F12) setup_open();
            else diskui_open();
        }
        return false;
    }
    if (setup_is_open()) {
        setup_handle_key(keycode, is_down);
        if (!setup_is_open() && !diskui_is_open()) pause_machine(false), repeat_key = 0;
        return false;
    }
    if (diskui_is_open()) {
        diskui_handle_key(keycode, is_down);
        if (!diskui_is_open()) pause_machine(false), repeat_key = 0;
        return false;
    }
    return true;
}

typedef struct {
    int32_t rem_x, rem_y;
    int setting;
} MouseScaleState;

static void mouse_scale_delta(MouseScaleState *st, int16_t *dx, int16_t *dy)
{
    static const uint8_t num[9] = { 1, 1, 1, 2, 1, 3, 2, 3, 4 };
    static const uint8_t den[9] = { 4, 3, 2, 3, 1, 2, 1, 1, 1 };
    int setting = config_get_mouse_sensitivity();

    if (setting < 0 || setting > 8)
        setting = 4;
    if (st->setting != setting) {
        st->setting = setting;
        st->rem_x = st->rem_y = 0;
    }

    if (setting == 4)
        return;

    int32_t ax = st->rem_x + (int32_t)*dx * num[setting];
    int32_t ay = st->rem_y + (int32_t)*dy * num[setting];
    int32_t ox = ax / den[setting];
    int32_t oy = ay / den[setting];
    st->rem_x = ax - ox * den[setting];
    st->rem_y = ay - oy * den[setting];
    *dx = (int16_t)ox;
    *dy = (int16_t)oy;
}

/* a key as from the keyboard, the hotkeys and the sheets included (the
 * console's "~C key [M+]N~"; "type" goes to the guest only) */
static void console_key(int is_down, int keycode) {
    if (process_keycode(is_down, keycode) && pc && pc->kbd) {
        if (keycode > 0 && keycode < 128) guest_down[keycode] = is_down;
        ps2_put_keycode(pc->kbd, is_down, keycode);
    }
}

/* a key of the keyboard: as above, and it repeats while it is down */
static void keyboard_key(int is_down, int keycode) {
    if (is_down && keycode == repeat_key) return;
    if (!is_down && keycode == repeat_key) {
        repeat_key = 0;
    } else if (is_down) {
        const bool once = keycode == KEY_LEFTCTRL || keycode == KEY_RIGHTCTRL || keycode == KEY_LEFTALT ||
                          keycode == KEY_RIGHTALT || keycode == 42 || keycode == 54 ||     /* the Shifts */
                          keycode == 99 || keycode == 119 || keycode >= 125;    /* PrtSc, Pause, Win */
        repeat_key = once ? 0 : keycode;
        repeat_at = time_us_32() + REPEAT_AFTER_US;
    }
    console_key(is_down, keycode);
}

static uint32_t input_polled;           /* when: the CPU's loop and the main loop both come here */
#define INPUT_POLL_US 8000
static void poll_keyboard(void) {
    int is_down, keycode;
    input_polled = time_us_32();
    frank_input_poll();     /* USB host, PS/2, the pads (frank-sdk) */

    while (input_next_key(&is_down, &keycode)) keyboard_key(is_down, keycode);
    if (repeat_key && (int32_t)(time_us_32() - repeat_at) >= 0) {
        repeat_at = time_us_32() + REPEAT_EVERY_US;
        console_key(1, repeat_key);
    }

    // The mouse (PS/2 or USB; not with the pad as the mouse)
    if (pc && config_get_mouse() && !pc->paused) {
        int16_t dx, dy;
        int8_t dz;
        uint8_t buttons;
        if (input_mouse(&dx, &dy, &dz, &buttons) && pc->mouse) {
            static MouseScaleState mouse_scale = { .setting = -1 };
            int16_t my = config_get_mouse_invert_y() ? -dy : dy;
            mouse_scale_delta(&mouse_scale, &dx, &my);
            ps2_mouse_event(pc->mouse, dx, my, dz, buttons);
        }
    }

    /*
     * A pad (NES/SNES or USB) -> the DOS analog joystick (game port 201h).
     * Read every poll rather than only when it moves: the game port is
     * level-sensing, so the stick holds its position while a button is held.
     */
    const uint32_t pad = input_pad();
    if (pc && !pc->paused && (config_get_nes_joystick() || config_get_usb_joystick())) {
        int jx = 0, jy = 0;
        if (pad & FRANK_PAD_LEFT)  jx = -1;
        if (pad & FRANK_PAD_RIGHT) jx =  1;
        if (pad & FRANK_PAD_UP)    jy = -1;
        if (pad & FRANK_PAD_DOWN)  jy =  1;
        /* the two buttons every DOS game expects; the other two of a SNES
         * pad alongside, so either pair works */
        uint8_t jb = 0;
        if (pad & (FRANK_PAD_SOUTH | FRANK_PAD_NORTH)) jb |= 0x01;
        if (pad & (FRANK_PAD_EAST | FRANK_PAD_WEST)) jb |= 0x02;
        gameport_set(jx, jy, jb);
    }

    // The pad as a mouse
    if (pc && pc->mouse && !pc->paused && config_get_nes_mouse()) {
        static uint8_t prev_buttons = 0;
        static uint64_t next_move_us = 0;
        int16_t dx = 0, dy = 0;
        uint8_t buttons = 0;
        /*
         * A pad is level-sensing, unlike a mouse which supplies motion at its
         * own report rate: never one mickey per poll (the poll rate follows
         * the emulation's speed). 60 mickeys a second at 1x, then the
         * sensitivity scaler, so 1/4x..4x works for the pad as well.
         */
        const uint32_t move_mask = FRANK_PAD_LEFT | FRANK_PAD_RIGHT | FRANK_PAD_UP | FRANK_PAD_DOWN;
        if (pad & move_mask) {
            uint64_t now = time_us_64();
            if (!next_move_us || now >= next_move_us) {
                if (pad & FRANK_PAD_LEFT)  dx = -1;
                if (pad & FRANK_PAD_RIGHT) dx =  1;
                if (pad & FRANK_PAD_UP)    dy = -1;
                if (pad & FRANK_PAD_DOWN)  dy =  1;
                next_move_us = now + 16667u; /* ~60 Hz */
            }
        } else {
            next_move_us = 0;
        }
        if (pad & FRANK_PAD_WEST) buttons |= 0x01;   // left (B on a NES pad)
        if (pad & FRANK_PAD_SOUTH) buttons |= 0x02;  // right (A)
        // Button transitions stay immediate even between movement ticks.
        if (dx || dy || buttons != prev_buttons) {
            static MouseScaleState mouse_scale = { .setting = -1 };
            mouse_scale_delta(&mouse_scale, &dx, &dy);
            ps2_mouse_event(pc->mouse, dx, dy, 0, buttons);
        }
        prev_buttons = buttons;
    }
}

//=============================================================================
// Platform Poll Callback
//=============================================================================

static void platform_poll(void *opaque) {
    (void)opaque;
    /* (every 8 ms, as often as a USB keyboard tells: a round of the USB host is flash code, and pc_step comes
     * by every 4096 instructions: 3% of Heretic's time) */
    if (time_us_32() - input_polled < INPUT_POLL_US)
        return;
    poll_keyboard();
    // VGA update is handled by Core 1, don't call here to avoid contention
}

//=============================================================================
// Configuration Loading
//=============================================================================

static void load_default_config(void) {
    memset(&config, 0, sizeof(config));

    // Guest RAM follows physically detected QSPI PSRAM.
    size_t detected_psram = frank_psram_size();
#if EMULATE_LTEMS
    if (detected_psram >= (2u << 20)) {
        config.mem_size = detected_psram - (2u << 20);
        ems_backing_linear_base = (uint32_t)config.mem_size;
    } else {
        config.mem_size = detected_psram;
        ems_backing_linear_base = 0;
    }
#else
    config.mem_size = detected_psram;
#endif
    config.vga_mem_size = EMU_VGA_MEM_SIZE_KB * 1024;

    // CPU configuration
    config.cpu_gen = EMU_CPU_GEN;
    config.fpu = 0;  // Disabled for initial port

    // Display configuration
    config.width = 640;
    config.height = 400;

    // BIOS files (relative to 386 directory on SD card)
    config.bios = "bios.bin";
    config.vga_bios = "vgabios.bin";

    // No disks by default (set via INI file)
    for (int i = 0; i < 4; i++) {
        config.ata[i] = NULL;
        config.iscd[i] = 0;
    }
    config.fdd[0] = NULL;
    config.fdd[1] = NULL;

    config.redirector = 1;
    config.enable_serial = 0;
    config.vga_force_8dm = 0;
}

/* FRANK DOS's own settings over whatever config.ini was read (a card set up
 * for frank-386 keeps its config.ini): CONFIG_PLATFORM_DIR/frankdos.ini,
 * the [frank-386] keys (jit=, cpu_freq=, psram_freq=, ...) */
static void ini_override(const char *path, int (*fn)(void *, const char *, const char *, const char *)) {
    FIL *const fpp = &util_fil;
    if (f_open(fpp, path, FA_READ) != FR_OK)
        return;
    FSIZE_t size = f_size(fpp);
    char *content = malloc(size + 1);
    UINT n = 0;
    if (content && f_read(fpp, content, size, &n) == FR_OK) {
        content[n] = '\0';
        ini_parse_string(content, fn, NULL);
        DBG_PRINT("  Loaded %s\n", path);
    }
    free(content);
    f_close(fpp);
}

/* frankdos/frankdos.ini, any board's and not in a hidden folder (sdcard/ has
 * it): boot= alone, as Setup's own settings are to win over it */
static int parse_boot_ini(void *user, const char *section, const char *name, const char *value) {
    return strcmp(name, "boot") ? 1 : parse_frank_386_ini(user, section, name, value);
}

static void frankdos_overrides(void) {
    ini_override(CONFIG_LEGACY_DIR "/frankdos.ini", parse_boot_ini);
    ini_override(CONFIG_PLATFORM_DIR "/frankdos.ini", parse_frank_386_ini);
}

/* where the config's disk images are (the directory its names are relative to) */
static const char *image_dir = CONFIG_LEGACY_DIR;

static int load_config_from_sd(const char *filename) {
    // Static to keep the boot path's stack shallow, see load_rom()
    FIL *const fpp = &util_fil;
    FRESULT res;
    static FFDIR dir;
    static FILINFO fno;

    // Debug: List 386 directory contents
    DBG_PRINT("Checking SD card contents...\n");
    res = f_opendir(&dir, "386");
    if (res == FR_OK) {
        DBG_PRINT("  386/ directory found, contents:\n");
        while (f_readdir(&dir, &fno) == FR_OK && fno.fname[0] != 0) {
            DBG_PRINT("    %s%s (%lu bytes)\n",
                   fno.fname,
                   (fno.fattrib & AM_DIR) ? "/" : "",
                   (unsigned long)fno.fsize);
        }
        f_closedir(&dir);
    } else {
        DBG_PRINT("  386/ directory not found (error %d)\n", res);
        // Try root directory
        res = f_opendir(&dir, "");
        if (res == FR_OK) {
            DBG_PRINT("  Root directory contents:\n");
            while (f_readdir(&dir, &fno) == FR_OK && fno.fname[0] != 0) {
                DBG_PRINT("    %s%s\n", fno.fname, (fno.fattrib & AM_DIR) ? "/" : "");
            }
            f_closedir(&dir);
        }
    }

    static char path[256];
    snprintf(path, sizeof(path), CONFIG_PLATFORM_DIR "/%s", filename);

    res = f_open(fpp, path, FA_READ);
    if (res != FR_OK) {
        DBG_PRINT("Config file not found: %s (error %d)\n", path, res);
        snprintf(path, sizeof(path), CONFIG_LEGACY_DIR "/%s", filename);
        res = f_open(fpp, path, FA_READ);
    }
    if (res != FR_OK) {
        /* a card set up for frank-386: its config and images, read-only */
        DBG_PRINT("Config file not found: %s (error %d)\n", path, res);
        snprintf(path, sizeof(path), "386/%s", filename);
        res = f_open(fpp, path, FA_READ);
        if (res == FR_OK)
            image_dir = "386";
    }
    if (res != FR_OK) {
        DBG_PRINT("Config file not found: %s (error %d)\n", path, res);
        return -1;
    }

    DBG_PRINT("Loading config: %s\n", path);

    // Read entire file
    FSIZE_t size = f_size(fpp);
    char *content = malloc(size + 1);
    if (!content) {
        f_close(fpp);
        return -1;
    }

    UINT bytes_read;
    res = f_read(fpp, content, size, &bytes_read);
    f_close(fpp);

    if (res != FR_OK) {
        free(content);
        return -1;
    }

    content[size] = '\0';

    // Parse INI content
    if (ini_parse_string(content, parse_conf_ini, &config) != 0) {
        printf("Failed to parse config\n");
        free(content);
        return -1;
    }

    // Also parse frank-386-specific settings
    ini_parse_string(content, parse_frank_386_ini, NULL);

    free(content);
    frankdos_overrides();
    return 0;
}

//=============================================================================
// Hardware Initialization
//=============================================================================
static void core1_entry(void);
uint32_t core1_stack[512];     /* (file scope: "~C c1stack~" reads its paint) */
static bool init_hardware(void) {
    /* clocks, flash timing, PSRAM: frank-sdk's, before main() */
    const size_t detected_psram = frank_psram_size();
#if GFX_SPLIT
    /* (the VGA memory's top, at the top of the PSRAM: gfx_mem.h) */
    _Static_assert(GFX_HI_ADDR == PSRAM_BASE_ADDR + (8u << 20) - FDOS_ARENA_BYTES - GFX_HI_BYTES,
                   "gfx_mem.h: GFX_HI_ADDR");
    _Static_assert(GFX_PSRAM_BYTES == GFX_HI_BYTES, "jit16.h: GFX_PSRAM_BYTES");
    if (detected_psram >= (8u << 20))
        memset(gfx_hi, 0, GFX_HI_BYTES);
#endif
    if (detected_psram < (1u << 20)) {
        printf("ERROR: no QSPI PSRAM (or under 1 MB)\n");
        return false;
    }

    // The card before the video: its settings may choose the outputs
    const FRESULT res = frank_sd_mount();

    // Load frank-386-specific settings from the per-platform INI
    if (res == FR_OK) {
        FIL *const fpp = &util_fil;
        if (f_open(fpp, CONFIG_FILE_PATH, FA_READ) == FR_OK ||
            f_open(fpp, CONFIG_LEGACY_PATH, FA_READ) == FR_OK ||
            f_open(fpp, "386/config.ini", FA_READ) == FR_OK) {
            FSIZE_t size = f_size(fpp);
            char *content = malloc(size + 1);
            if (content) {
                UINT bytes_read;
                if (f_read(fpp, content, size, &bytes_read) == FR_OK) {
                    content[bytes_read] = '\0';
                    ini_parse_string(content, parse_frank_386_ini, NULL);
                }
                free(content);
            }
            f_close(fpp);
        }
        frankdos_overrides();
    }

    /* (while core 0 is alone; not with jit=4: qmi.c) */
    if (config_get_jit() != 4 && !qmi_flash_short())
        printf("flash: a command for each read\n");

    // Video on core 1 (its line interrupt there), then sound on core 0
    {   /* the heap grown to its end in one go, while core 0 alone allocates */
        extern void heap_grow_all(void);
        heap_grow_all();
    }
    {   /* core 1's stack: 2 KB of main RAM (SCRATCH_Y is core 0's, which the
         * console's sscanf and the kernel's native calls need all of) */
        for (unsigned i = 0; i < count_of(core1_stack); i++) core1_stack[i] = 0xC0DE51ACu;
        multicore_launch_core1_with_stack(core1_entry, core1_stack, sizeof core1_stack);
    }
    while (!vga_initialized) {
        sleep_ms(1);
        __dmb();
    }
    audio_init(config_get_audio_out());
    audio_set_volume(config_get_volume());
    audio_set_enabled(true);
    config_clear_changes();

    if (res != FR_OK) {
        char detail[32];
        snprintf(detail, sizeof(detail), "FatFS error code: %d", res);
        show_error_screen(" SD Card Error ", "Failed to mount SD card.", detail);
        // show_error_screen never returns
    }

    frank_input_init();
    return true;
}

//=============================================================================
// Emulator Initialization
//=============================================================================

static bool init_emulator(void) {
    // Load configuration
    load_default_config();

    // Try to load config from SD card
    if (load_config_from_sd("config.ini") != 0) {
        DBG_PRINT("Using default configuration\n");
    }

    DBG_PRINT("\nEmulator configuration:\n");
    DBG_PRINT("  Memory: %ld MB\n", config.mem_size / (1024 * 1024));
    DBG_PRINT("  VGA Memory: %ld KB\n", config.vga_mem_size / 1024);
    DBG_PRINT("  CPU: %d86\n", config.cpu_gen);
    DBG_PRINT("  BIOS: %s\n", config.bios ? config.bios : "(none)");
    DBG_PRINT("  VGA BIOS: %s\n", config.vga_bios ? config.vga_bios : "(none)");
    DBG_PRINT("  Floppy A: %s\n", config.fdd[0] ? config.fdd[0] : "(none)");
    DBG_PRINT("  Floppy B: %s\n", config.fdd[1] ? config.fdd[1] : "(none)");

    DBG_PRINT("  QSPI PSRAM: %lu KB; guest RAM: %lu KB\n",
              (unsigned long)(frank_psram_size() / 1024),
              (unsigned long)(config.mem_size / 1024));



    /* the date and time, before the CMOS reads it (the card is mounted) */
    wallclock_init();

    // Create PC instance
    DBG_PRINT("\nCreating PC instance...\n");
#if EXEC1_OVERLAY
    /* the CPU in SRAM: the classic interpreter, the fast loops or the x86 JIT (frankdos.ini jit=0/2/4) */
    cpui386_select_core(config_get_jit());
    DBG_PRINT("CPU: %s\n", config_get_jit() == 5 ? "Turbo" : config_get_jit() == 4 ? "x86 JIT" : config_get_jit() == 2 ? "fast loops" : "classic interpreter");
#endif
    /* the disk images are INT 13h's (hle/int13.c), not an emulated controller's;
     * boot=sd (frankdos.ini): no hard disk image, the SD card is C: */
    extern bool hle_boot_sd;
    extern void netredirect_set_letter(char letter);
    hle_boot_sd = config_get_boot_sd();
    if (hle_boot_sd)
        netredirect_set_letter('C');
    frank_watchdog_feed();
    if (config.images && config.images[0])
        image_dir = config.images;      /* (config.ini's images=: as Setup saved it) */
    int13_set_images(image_dir, config.fdd[0], config.fdd[1], config.ata[0], config.ata[1]);
    for (int i = 0; i < 4; i++)
        config.ata[i] = NULL;
    config.fdd[0] = config.fdd[1] = NULL;
    /* (the native arena is behind the VGA window: fdos/dosrt.h) */
    if (config.mem_size != 8l << 20) {
        printf("ERROR: the native DOS needs 8 MB of PSRAM (have %ld KB)\n", config.mem_size / 1024);
        return false;
    }
    config.mem_size -= FDOS_ARENA_BYTES;
#if GFX_SPLIT
    config.mem_size -= GFX_HI_BYTES;        /* (the VGA memory's top: gfx_mem.h) */
#endif
#if XJIT_ENABLE && EXEC1_OVERLAY
    /* (jit=4 with frk=KB: the .FRK sidecars' store under the block table, src/frk.h) */
    const uint32_t frk_bytes = config_get_jit() == 4 ? ((uint32_t)config_get_frk() + 15u) / 16u * 16384u : 0;
    /* (without sidecars, the translated blocks' second-level store there: xj_l2.inc) */
    const uint32_t l2_bytes = config_get_jit() == 4 && !frk_bytes ? XJ_L2_RING + XJ_L2_TAB : 0;
    const uint32_t xj_bytes = frk_bytes ? XJ_PSRAM_BYTES(XJ_FAR_FOR(frk_bytes)) : XJ_PSRAM_SMALL;
    if (config_get_jit() == 4)
        config.mem_size -= xj_bytes + frk_bytes + l2_bytes;
#endif
#if TCORE_ENABLE
    /* (jit=5: its traces' tables under the VGA memory's top) */
    if (config_get_jit() == 5) {
        const uint32_t top = (uint32_t)config.mem_size;
        config.mem_size -= TCORE_PSRAM + 1024;      /* (+ the native spans' table) */
        tcore_memory((uint8_t *)PSRAM_BASE_ADDR + top - TCORE_PSRAM);
        /* the native applications' stacks there too, so that the guest has all
         * that is below (64 KB free over them: fdos_port.h's FDOS_TOP_GUARD) */
        _Static_assert(TCORE_PSRAM >= (64u << 10) + ARM_ELF_NATIVE_STACK_ARENA_SIZE, "");
        fdos_spans_at = (uint32_t)config.mem_size;
        fdos_stacks_top = top - (64u << 10);
        fdos_stacks_enter = tcore_stacks_enter;
        fdos_stacks_leave = tcore_stacks_leave;
    }
#endif
    pc = pc_new(vga_redraw, platform_poll, NULL, NULL, &config);
#if XJIT_ENABLE && EXEC1_OVERLAY
    if (config_get_jit() == 4)
        xj_psram_init((uint8_t *)PSRAM_BASE_ADDR + (8u << 20) - FDOS_ARENA_BYTES - GFX_PSRAM_BYTES - xj_bytes,
                      XJ_FAR_FOR(frk_bytes));
    if (l2_bytes)
        xj_l2_init((uint8_t *)PSRAM_BASE_ADDR + (8u << 20) - FDOS_ARENA_BYTES - GFX_PSRAM_BYTES - xj_bytes - l2_bytes,
                   XJ_L2_RING, XJ_L2_TAB);
    if (frk_bytes) {
        frk_init((uint8_t *)PSRAM_BASE_ADDR + (8u << 20) - FDOS_ARENA_BYTES - GFX_PSRAM_BYTES - xj_bytes - frk_bytes,
                 frk_bytes);
        extern uint8_t frk_pin_pct, frk_hot;
        frk_pin_pct = (uint8_t)config_get_frk_pin();
        frk_hot = (uint8_t)config_get_frk_hot();
        DBG_PRINT("CPU: %lu KB for .FRK sidecars, %u%% of the code cache pinned, hot at %u\n",
                  (unsigned long)(frk_bytes / 1024), frk_pin_pct, frk_hot);
    }
#endif
    dosrt_psram_init();
    /* (above the HMA, below what XMS never gives out: fdos_2fh.c's native_pool_size()) */
    sdcache_area((uint8_t *)PSRAM_BASE_ADDR + FDOS_XMS_EMB_BASE_PHYS,
                 (uint8_t *)PSRAM_BASE_ADDR + config.mem_size -
                 (fdos_stacks_top ? 0 : (64u << 10) + ARM_ELF_NATIVE_STACK_ARENA_SIZE));
    if (!pc) {
        printf("ERROR: Failed to create PC instance\n");
        return false;
    }

    // Give ISR direct access to VGA register state.
    // From this point the ISR reads cr[], ar[] at the right moment.
    video_out_set_vga_state(pc->vga);

    // Ensure emulator starts unpaused
    pc->paused = 0;

    // Initialize disk UI
    DBG_PRINT("Initializing Disk UI...\n");
    diskui_init();


    // Initialize config save module with current values from PCConfig
    // (these override INI values if not present in [frank-386] section)
    config_set_cpu_gen(config.cpu_gen);
    config_set_fpu(config.fpu);
    config_set_redirector(config.redirector);
    // Hardware settings are loaded from [frank-386] section via parse_frank_386_ini
    config_clear_changes();

    // Apply audio/mouse enable settings from config to PC instance
    // This allows disabling devices for performance improvement
    pc->pcspk_enabled = config_get_pcspeaker();
    pc->adlib_enabled = config_get_adlib();
    pc->sb16_enabled = config_get_soundblaster();
    pc->tandy_enabled = config_get_tandy();
    pc->covox_enabled = config_get_covox();
    pc->mpu401_enabled = config_get_mpu401();
    pc->dss_enabled = config_get_dss();
    pc->mouse_enabled = config_get_mouse() || config_get_nes_mouse();
    pc->joystick_enabled = config_get_nes_joystick() || config_get_usb_joystick();
    DBG_PRINT("  Audio: PC Speaker=%d, Adlib=%d, SB16=%d, MPU401=%d, Tandy=%d, Covox=%d, DSS=%d, Mouse=%d\n",
              pc->pcspk_enabled, pc->adlib_enabled, pc->sb16_enabled, pc->mpu401_enabled,
              pc->tandy_enabled, pc->covox_enabled, pc->dss_enabled, pc->mouse_enabled);

    // No SeaBIOS or VGA BIOS: the machine is brought up natively (hle/boot.c)
    frank_watchdog_feed();
    hle_boot(pc);
    frank_watchdog_feed();

    return true;
}

/* Every software reboot goes through frank-sdk's frank_reboot_clean: core 1
 * stopped, the PSRAM out of QPI mode, the boot ROM's clocks and flash timing */
void __attribute__((noreturn)) platform_reboot(bool bootsel) {
    frank_reboot_clean(bootsel);
}

/* "~C type TEXT~": TEXT typed into the guest (autotype's key map) */
static void console_cmd(char *line) {
    char path[200];
    /* (put and get: frank-sdk's, run before this) */
    if (!strncmp(line, "type ", 5))
        autotype_text(line + 5);
    else if (!strncmp(line, "down ", 5) || !strncmp(line, "up ", 3)) {     /* a key held (it repeats), and let go */
        keyboard_key(line[0] == 'd', atoi(strchr(line, ' ')));
    }
    else if (!strncmp(line, "key ", 4)) {      /* "key N", "key M+N" or "key L+M+N": Linux keycodes, all but the last held */
        int k[4], n = 0;
        char *p = line + 4;
        do k[n++] = (int)strtol(p, &p, 10);
        while (*p++ == '+' && n < 4);
        for (int i = 0; i < n; i++) console_key(1, k[i]);
        sleep_ms(30);
        for (int i = n; i--;) console_key(0, k[i]);
        printf("key %d\n", k[n - 1]);
    }
    else if (sscanf(line, "insert %c %199s", &(char){0}, path) == 2 &&
             (line[7] == 'a' || line[7] == 'b' || line[7] == 'A' || line[7] == 'B')) {
        /* a floppy image (a name in the images' directory, 386/) into A: or
         * B: at once, as the Disk Manager does; config.ini saved with it */
        int drive = (line[7] | 0x20) - 'a';
        const bool ok = int13_change_image(drive, path);
        if (ok) config_save_disks();
        printf("insert %c: %s: %s\n", 'A' + drive, path, ok ? "ok" : "failed");
    }
    else if (!strncmp(line, "eject ", 6) &&
             (line[6] == 'a' || line[6] == 'b' || line[6] == 'A' || line[6] == 'B')) {
        /* the floppy out of A: or B:, and config.ini saved without it */
        int drive = (line[6] | 0x20) - 'a';
        int13_change_image(drive, NULL);
        config_save_disks();
        printf("eject %c: saved\n", 'A' + drive);
    }
    else if (sscanf(line, "jit %d", &(int){0}) == 1) {   /* the CPU core, saved: at the next boot */
        const int on = atoi(line + 4);     /* (config_save.h) */
        config_set_jit(JIT_KNOWN(on) ? on : JIT_DEFAULT);
        printf("jit=%d %s\n", config_get_jit(), config_save_all() ? "saved (next boot)" : "not saved");
    }
    else if (sscanf(line, "frkkb %d", &(int){0}) == 1) { /* frk=KB, saved with the other settings: at the next boot */
        const int kb = atoi(line + 6);
        config_set_frk(kb < 0 ? 0 : kb > 4096 ? 4096 : kb);
        printf("frk=%d %s\n", config_get_frk(), config_save_all() ? "saved (next boot)" : "not saved");
    }
    else if (sscanf(line, "cat %199s", path) == 1) {     /* a (small) file from the card */
        FIL *const fp = &util_fil;
        static char buf[256];
        UINT n;
        if (f_open(fp, path, FA_READ) != FR_OK) { printf("cat: no %s\n", path); return; }
        printf("--- %s\n", path);
        while (f_read(fp, buf, sizeof buf, &n) == FR_OK && n) {
            fwrite(buf, 1, n, stdout);
            stdio_flush();
        }
        f_close(fp);
        printf("\n--- end\n");
    }
    else if (sscanf(line, "rm %199s", path) == 1) {      /* a file off the card */
        printf("rm %s: %s\n", path, f_unlink(path) == FR_OK ? "ok" : "failed");
    }
    else if (!strncmp(line, "mouse ", 6)) {      /* "mouse DX DY BUTTONS": the PS/2 mouse moved */
        int dx = 0, dy = 0, b = 0;
        sscanf(line + 6, "%d %d %d", &dx, &dy, &b);
        if (pc && pc->mouse)
            ps2_mouse_event(pc->mouse, dx, dy, 0, b);
    }
    else if (!strcmp(line, "audio")) {        /* the sound path: what the output took, what the mixer made */
        extern volatile uint32_t audio_frames_heard;
        printf("audio: %s, %lu frames played, room for %u, %lu frames not silent\n", audio_output_name(),
               (unsigned long)frank_audio_consumed(), frank_audio_free(), (unsigned long)audio_frames_heard);
    }
    else if (!strcmp(line, "beep")) {          /* half a second of 880 Hz from the PC speaker */
        if (pc) hle_beep(pc, 880, 500);
        printf("beep\n");
    }
    else if (!strcmp(line, "flips") || !strcmp(line, "flips0")) {     /* the guest's page flips: frames a second, a hundred at a time (0: then from 0) */
        extern uint32_t vga_flips, vga_flip_us[32];
        printf("flips: %lu, fps by hundreds:", (unsigned long)vga_flips);
        for (unsigned i = 1; i < 32 && 100 * i < vga_flips; i++) {
            unsigned d = (unsigned)(100000000000ull / (vga_flip_us[i] - vga_flip_us[i - 1] + 1));
            printf(" %u.%02u", d / 1000, d % 1000 / 10);
        }
        printf("\n");
#ifdef VGA_FLIPCRC
        extern uint32_t vga_flip_crc[64];
        for (unsigned i = 0; i < 64 && 20 * i < vga_flips; i++)
            printf("flipcrc %u %08lx\n", i, (unsigned long)vga_flip_crc[i]);
#endif
        if (line[5])
            vga_flips = 0;
    }
    else if (!strcmp(line, "vstat")) {         /* the video line IRQ: its longest run since the last vstat */
#if FRANK_VIDEO_OUT_VGA
        extern volatile uint32_t vga_scan_frames, vga_scan_late, vga_scan_stalls, vga_scan_irq_max_us;
        extern volatile uint32_t video_out_missed __attribute__((weak));
        printf("vstat: vga frame %lu, line IRQ max %lu us, late %lu, stalls %lu, lines repeated %lu\n", (unsigned long)vga_scan_frames,
               (unsigned long)vga_scan_irq_max_us, (unsigned long)vga_scan_late, (unsigned long)vga_scan_stalls,
               &video_out_missed ? (unsigned long)video_out_missed : 0ul);
        vga_scan_irq_max_us = 0;
#else
        extern volatile uint32_t psxv_irq_max_us, psxv_resyncs, psxv_frame_count;
        extern volatile uint32_t psxv_late __attribute__((weak));     /* (HSTX's only) */
        extern volatile uint32_t video_out_missed __attribute__((weak));   /* (GFX_SPLIT's) */
        printf("vstat: frame %lu, line IRQ max %lu us, late %lu, resyncs %lu, lines repeated %lu\n", (unsigned long)psxv_frame_count,
               (unsigned long)psxv_irq_max_us, &psxv_late ? (unsigned long)psxv_late : 0ul, (unsigned long)psxv_resyncs,
               &video_out_missed ? (unsigned long)video_out_missed : 0ul);
        psxv_irq_max_us = 0;
#endif
    }
    else if (!strcmp(line, "screen")) {        /* the text screen, as text */
        hle_screen();
    }
#if XJIT_ENABLE && FCORE_ENABLE
    else if (sscanf(line, "xjhot %d", &(int){0}) == 1) {   /* jit=4: runs before code is translated */
        extern uint8_t fc_hot_runs;
        int n = atoi(line + 6);
        fc_hot_runs = n < 0 ? 0 : n > 254 ? 254 : n;  /* (the count is 8 bits, 255 its last) */
        printf("xjhot %u\n", fc_hot_runs);
    }
    else if (sscanf(line, "xjoff %x", &(unsigned){0}) == 1) {   /* jit=4: instruction groups left to cpu_exec1 (xj_gen.inc's XO_*) */
        extern uint32_t xj_off;
        extern void xj_flush_all(void);
        xj_off = (uint32_t)strtoul(line + 6, NULL, 16);
        xj_flush_all();
        printf("xjoff %lx\n", (unsigned long)xj_off);
    }
    else if (!strcmp(line, "xjring")) {          /* jit=4 debug builds (XJ_DEBUG_IND): the dispatcher's last exits */
        extern void xj_ring_print(void);
        xj_ring_print();
    }
    else if (!strcmp(line, "frk")) {             /* jit=4: the program's .FRK sidecar */
        frk_print();
    }
    else if (!strncmp(line, "frkflash ", 9)) {      /* a sidecar too big for the store: from the flash (0: what fits), from the next program */
        extern bool frk_flash_on;
        frk_flash_on = atoi(line + 9) != 0;
        printf("frkflash %d\n", frk_flash_on);
    }
    else if (!strncmp(line, "frklend ", 8)) {       /* the VGA's unused SRAM for the pinned blocks (mode 13h), from the next program */
        extern uint8_t frk_lend_on;
        frk_lend_on = (uint8_t)atoi(line + 8);
        printf("frklend %d\n", frk_lend_on);
    }
    else if (sscanf(line, "frkfar %d", &(int){0}) == 1) {   /* the blocks not pinned run from PSRAM (0: no; N: after N runs), from the next program */
        extern bool frk_far_on;
        extern uint8_t frk_far_hot;
        int n = atoi(line + 7);
        frk_far_on = n > 0;
        if (n > 0)
            frk_far_hot = (uint8_t)n;
        printf("frkfar %d\n", n);
    }
    else if (sscanf(line, "frkpin %d", &(int){0}) == 1) {   /* the cache's % pinned (from the next program) */
        extern uint8_t frk_pin_pct;
        frk_pin_pct = (uint8_t)atoi(line + 7);
        printf("frkpin %u\n", frk_pin_pct);
    }
    else if (!strcmp(line, "xjzero")) {          /* jit=4: its counters from 0 (not "jit0": that is "jit %d") */
        extern uint32_t xj_stat_blocks, xj_stat_flushes, xj_stat_interp, xj_stat_inval, xj_stat_enter,
            xj_stat_link, xj_stat_smc, xj_stat_slow, xj_stat_ind;
        extern uint32_t fc_stat_jit, fc_stat_jinsn, fc_stat_rare, fc_stat_slow;
        xj_stat_blocks = xj_stat_flushes = xj_stat_interp = xj_stat_inval = xj_stat_enter = 0;
        xj_stat_link = xj_stat_smc = xj_stat_slow = xj_stat_ind = 0;
        fc_stat_jit = fc_stat_jinsn = fc_stat_rare = fc_stat_slow = 0;
        extern uint32_t xj_stat_kill, xj_stat_nosmc;
        xj_stat_kill = xj_stat_nosmc = 0;
        printf("xjzero\n");
    }
#endif
#if XJIT_ENABLE
    else if (sscanf(line, "l2 %d", &(int){0}) == 1) {    /* jit=4: the store past the code cache (xj_l2.inc): 0 off, N on, taken after N runs */
        extern void xj_l2_set(bool on);
        extern uint8_t xj_l2_hot;
        if (atoi(line + 3) > 0)
            xj_l2_hot = (uint8_t)atoi(line + 3);
        xj_l2_set(atoi(line + 3) != 0);
        printf("l2 %d\n", atoi(line + 3));
    }
#endif
    else if (!strcmp(line, "jit")) {             /* the x86 JIT's counters (jit=4) */
#if XJIT_ENABLE
        extern uint32_t xj_stat_blocks, xj_stat_flushes, xj_stat_interp, xj_stat_inval, xj_stat_enter,
            xj_stat_link, xj_stat_smc, xj_stat_slow, xj_stat_ind;
        printf("xj: blocks %lu flushes %lu (by writes %lu, smc %lu) enters %lu links %lu ind %lu interp %lu slow %lu\n",
               (unsigned long)xj_stat_blocks, (unsigned long)xj_stat_flushes, (unsigned long)xj_stat_inval,
               (unsigned long)xj_stat_smc, (unsigned long)xj_stat_enter, (unsigned long)xj_stat_link,
               (unsigned long)xj_stat_ind, (unsigned long)xj_stat_interp, (unsigned long)xj_stat_slow);
        extern uint32_t xj_stat_vol, xj_stat_volfull, xj_stat_trap, xj_stat_trapno, xj_stat_site, xj_stat_tret;
        printf("patched: %lu fields (table full %lu), RETs %lu (%lu not), %lu done, %lu searches\n",
               (unsigned long)xj_stat_vol, (unsigned long)xj_stat_volfull, (unsigned long)xj_stat_trap,
               (unsigned long)xj_stat_trapno, (unsigned long)xj_stat_tret, (unsigned long)xj_stat_site);
        extern uint32_t xj_stat_l2put, xj_stat_l2get, xj_stat_l2old;
        extern bool xj_l2_on;
        printf("l2: %s, %lu blocks put, %lu taken, %lu changed since\n", xj_l2_on ? "on" : "off",
               (unsigned long)xj_stat_l2put, (unsigned long)xj_stat_l2get, (unsigned long)xj_stat_l2old);
#if FCORE_ENABLE
        extern uint32_t fc_stat_jit, fc_stat_jinsn, fc_stat_rare, fc_stat_slow;
        extern uint8_t fc_hot_runs;
        extern uint32_t xj_stat_kill, xj_stat_nosmc;
        printf("fcore: jit entries %lu, %lu insns translated, rare %lu, slow %lu, hot at %u runs; cycle %lu; blocks killed by writes %lu, left to the interpreter %lu\n",
               (unsigned long)fc_stat_jit, (unsigned long)fc_stat_jinsn, (unsigned long)fc_stat_rare,
               (unsigned long)fc_stat_slow, fc_hot_runs, pc ? (unsigned long)pc->cpu->cycle : 0ul,
               (unsigned long)xj_stat_kill, (unsigned long)xj_stat_nosmc);
        /* (diagnostic builds: what cpu_exec1 ran, by opcode, 0F xx at 1xx) */
#if defined(FC_RAREOPS) || defined(XJ_IOPS)
        static const char *const opn[] = { "fc rare:", "xj interp:" };
        const uint32_t *oph[2] = { NULL, NULL };
#ifdef FC_RAREOPS
        extern uint32_t fc_stat_rop[0x200];
        oph[0] = fc_stat_rop;
#endif
#ifdef XJ_IOPS
        extern uint32_t xj_stat_iop[0x200];
        oph[1] = xj_stat_iop;
#endif
        for (int w = 0; w < 2; w++) {
            if (!oph[w])
                continue;
            printf("%s", opn[w]);
            for (int k = 0; k < 0x200; k++)
                if (oph[w][k] > 2000)
                    printf(" %x:%lu", k, (unsigned long)oph[w][k]);
            printf("\n");
        }
#endif
#endif
#endif
#if   JIT16
        extern uint32_t jit_stat_runs, jit_stat_insns, jit_stat_blocks, jit_stat_flushes, jit_stat_bails,
            jit_stat_invals, jit_stat_evicts, jit_stat_rekeys, jit_stat_steps2, jit_stat_recomp;
        extern uint32_t jit_stat_scale;
        printf("jit: scale mask %lu, ", (unsigned long)jit_stat_scale);
        printf("jit: blocks %lu flushes %lu invals %lu evicts %lu rekeys %lu recomp %lu steps2 %lu runs %lu insns %lu bails %lu\n",
               (unsigned long)jit_stat_blocks, (unsigned long)jit_stat_flushes, (unsigned long)jit_stat_invals,
               (unsigned long)jit_stat_evicts, (unsigned long)jit_stat_rekeys, (unsigned long)jit_stat_recomp,
               (unsigned long)jit_stat_steps2, (unsigned long)jit_stat_runs, (unsigned long)jit_stat_insns,
               (unsigned long)jit_stat_bails);
        extern uint32_t jit_stat_restores, jit_stat_stored, jit_stat_stalerec;
        printf("jit: store: stored %lu restored %lu stale %lu\n", (unsigned long)jit_stat_stored,
               (unsigned long)jit_stat_restores, (unsigned long)jit_stat_stalerec);
#else
        printf("jit: not in this build\n");
#endif
    }
    else if (!strcmp(line, "ps") || !strcmp(line, "ps0")) {    /* the PC sampler (PC_SAMPLE builds) */
#if PC_SAMPLE
        if (line[2])
            ps_clear();
        else
            ps_report(300);
#else
        printf("ps: not in this build (-DPC_SAMPLE=ON)\n");
#endif
    }
#if TCORE_ENABLE
    else if (!strcmp(line, "tc")) {                  /* jit=5: the traces, the stack */
        if (config_get_jit() == 5)
            tcore_report();
        else
            printf("tc: jit=%d\n", config_get_jit());
    }
#endif
#if PC_SAMPLE
    else if (!strncmp(line, "ts", 2)) {              /* by trace: "ts", "ts EIP" */
        extern void ts_report(const char *arg);
        ts_report(line[2] ? line + 3 : "");
    }
#endif
    else if (!strcmp(line, "pd")) {                  /* (PC_SAMPLE builds) what data the core waited for */
#if PC_SAMPLE
        extern void pd_report(int top);
        pd_report(400);
#endif
    }
    else if (!strcmp(line, "gps")) {                 /* the guest's hottest code (PC_SAMPLE builds, jit=0) */
#if PC_SAMPLE
        ps_greport(40);
#else
        printf("gps: not in this build (-DPC_SAMPLE=ON)\n");
#endif
    }
    else if (!strcmp(line, "ophist") || !strcmp(line, "ophist0")) {   /* the opcode histogram (-DEXEC1_OPHIST=1) */
#if EXEC1_OPHIST
        extern uint32_t exec1_ophist[2][256];
        if (line[6]) {
            memset(exec1_ophist, 0, sizeof exec1_ophist);
        } else {
            for (int m = 0; m < 2; m++) {
                uint64_t total = 0;
                for (int i = 0; i < 256; i++)
                    total += exec1_ophist[m][i];
                printf("ophist %s: %llu\n", m ? "protected" : "real", (unsigned long long)total);
                for (int i = 0; i < 256; i++)
                    if (exec1_ophist[m][i])
                        printf("op %d %02x %lu\n", m, i, (unsigned long)exec1_ophist[m][i]);
            }
        }
#else
        printf("ophist: not in this build (-DEXEC1_OPHIST=1)\n");
#endif
    }
    else if (!strcmp(line, "fxstats") || !strcmp(line, "fxstats0")) {   /* the fast loop's fallbacks (FX_STATS builds) */
#ifdef FX_STATS
        extern unsigned fx_stats[0x400];
        static long cyc0;
        if (line[7]) {
            memset(fx_stats, 0, sizeof fx_stats);
            cyc0 = pc->cpu->cycle;
        } else {
            unsigned long total = 0;
            for (int i = 0; i < 0x3f0; i++)
                total += fx_stats[i];
            printf("fxstats: %lu fallbacks, %u in slices fx_mode refused, of %ld instructions\n", total,
                   fx_stats[0x3ff], pc->cpu->cycle - cyc0);
            for (int i = 0; i < 0x400; i++)
                if (fx_stats[i] * 1000ull > total)   /* (over 0.1% of them) */
                    printf("fx %03x %u\n", i, fx_stats[i]);
        }
#else
        printf("fxstats: not in this build (-DFX_STATS)\n");
#endif
    }
    else if (!strcmp(line, "membench")) {      /* a read's cost: SRAM, PSRAM in the XIP cache, PSRAM missing it */
        extern uint8_t gfx_buffer[];        /* (SRAM already: read only) */
        volatile uint8_t *const areas[3] = { gfx_buffer, (volatile uint8_t *)PSRAM_BASE_ADDR + 0x7A0000u,
                                             (volatile uint8_t *)PSRAM_BASE_ADDR };
        static const uint32_t spans[3] = { 4096u, 4096u, 8u << 20 };
        static const char *const names[3] = { "SRAM", "PSRAM, cached", "PSRAM, random 8 MB" };
        const uint32_t n = 1u << 20, mhz = clock_get_hz(clk_sys) / 1000000u;
        for (int k = 0; k < 3; k++) {
            uint32_t acc = 0, idx = 1;
            for (uint32_t i = 0; i < 4096u; i++)    /* (warm) */
                acc += areas[k][i % spans[k]];
            uint64_t t0 = time_us_64();
            for (uint32_t i = 0; i < n; i++) {
                idx = idx * 1664525u + 1013904223u;
                acc += areas[k][idx & (spans[k] - 1)];
            }
            uint64_t us = time_us_64() - t0;
            printf("membench: %-20s %lu.%02lu cycles a read (loop included) acc %lu\n", names[k],
                   (unsigned long)(us * mhz / n), (unsigned long)(us * mhz * 100u / n % 100), (unsigned long)acc);
        }
    }
    else if (!strncmp(line, "qmi", 3))
        qmi_report(line[3] ? line + 4 : "");
    else if (!strcmp(line, "cds")) {             /* the kernel's drives */
        extern void fdos_dump_cds(void);
        fdos_dump_cds();
    }
    else if (sscanf(line, "dbg21 %d", &(int){0}) == 1) {  /* log the next N INT 21h calls */
        extern int fdos_dbg21_left, fdos_dbg_intcall;
        fdos_dbg21_left = fdos_dbg_intcall = atoi(line + 6);
    }
    else if (sscanf(line, "dbg13 %d", &(int){0}) == 1) {  /* log the next N INT 13h requests */
        extern int int13_dbg_left;
        int13_dbg_left = atoi(line + 6);
    }
    else if (!strcmp(line, "regs")) {          /* the guest's CPU and the BIOS's counters */
        hle_report();
    }
    else if (!strcmp(line, "beep")) {          /* PIT 2 and the speaker: the sound path */
        hle_beep(pc, 880, 1000);
        printf("beep done\n");
    }
    else if (!strcmp(line, "clock"))              /* the date and time (wallclock.c) */
        wallclock_report();
    else if (!strcmp(line, "sdc"))                /* the sector cache (sdcache.c) */
        sdcache_report();
    else if (!strcmp(line, "mem")) {           /* the SRAM heap's room (platform_rp2350.c) */
        extern void heap_report(void);
        heap_report();
    }
#ifdef SDIO_PIN_CMD
    else if (!strcmp(line, "sd")) {           /* where the card's time went, the caches */
        extern void sd_stats_report(void);
        sd_stats_report();
    }
    else if (!strcmp(line, "sdbench")) {      /* the card's raw speeds (sd_sdio.c) */
        extern void sd_bench(void);
        sd_bench();
    }
#endif
    else if (sscanf(line, "dbgxms %d", &(int){0}) == 1) {   /* the next N XMS driver calls, logged */
        extern int fdos_dbg_xms;
        fdos_dbg_xms = atoi(line + 7);
        printf("dbgxms %d\n", fdos_dbg_xms);
    }
    else if (!strncmp(line, "peek ", 5)) {           /* guest memory: "peek SEG:OFF [N]", hex */
        unsigned seg = 0, off = 0, n = 64;
        if (sscanf(line + 5, "%x:%x %u", &seg, &off, &n) >= 2) {
            uint32_t lin = ((uint32_t)seg << 4) + off;
            if (n > 512) n = 512;
            for (unsigned i = 0; i < n; i++) {
                if (!(i & 15)) printf("%s%04x:%04x ", i ? "\n" : "", seg, (off + i) & 0xffff);
                printf(" %02x", lin + i < (uint32_t)pc->cpu->phys_mem_size ? pc->cpu->phys_mem[lin + i] : 0xff);
            }
            printf("\n");
        }
    }
    else if (sscanf(line, "rd %199s", path) == 1) {     /* a file read through FatFs, timed */
        FIL *const fp = &util_fil;
        enum { RD_BUF = 4096 };
        uint8_t *buf = malloc(RD_BUF);      /* (for the command only: SRAM is tight) */
        if (!buf) { printf("rd: no memory\n"); return; }
        if (f_open(fp, path, FA_READ) != FR_OK) { printf("rd: no %s\n", path); free(buf); return; }
        uint64_t t0 = time_us_64();
        UINT n, total = 0;
        while (f_read(fp, buf, RD_BUF, &n) == FR_OK && n) total += n;
        uint64_t us = time_us_64() - t0;
        f_close(fp);
        free(buf);
        printf("rd %s: %u bytes in %llu ms, %llu KB/s\n", path, total, us / 1000,
               (unsigned long long)total * 1000000 / 1024 / (us + 1));
    }
    else
        printf("? %s\n", line);
}

/* the console: frank-sdk's protocol ("~BOOT~", "~RST~", "~C name~" with its
 * built-in commands), the rest of "~C ...~" console_cmd's */
static void console_line(const char *line) {
    static char l[256];
    strncpy(l, line, sizeof l - 1);
    l[sizeof l - 1] = 0;
    console_cmd(l);
}

static void console_poll(void) {
    frank_console_poll(NULL, console_line);
}

#define MIXER_TICK_US (1000000 / SOUND_FREQUENCY) /* 22: 45.45 kHz */
static bool __not_in_flash_func(timer_callback0)(repeating_timer_t *rt) {
    /* The timer ticks in whole microseconds; skip a tick now and then so
     * the mixer averages SOUND_FREQUENCY exactly (HDMI audio takes 44.1 kHz,
     * and the sound devices assume it). */
    static uint32_t phase;
    phase += MIXER_TICK_US * SOUND_FREQUENCY;
    if (phase >= 1000000) {
        phase -= 1000000;
        audio_mix_frame(rt->user_data);
    }
    return true;
}

/* Core 1: the video (its line interrupt here), then the sound mixer's timer
 * and the OPL2 synth */
#ifdef FLS_MPU
#include "hardware/structs/mpu.h"
#endif
static volatile bool quiet_want, quiet_on;

/* core 1 while core 0 writes the flash: here, in SRAM, with HDMI's line
 * interrupt (DMA_IRQ_0) alone, whose code and data are in SRAM as well
 * (video_out_sram_only). The mixer's timer waits */
static void __no_inline_not_in_flash_func(core1_quiet)(void) {
    const uint32_t irq = save_and_disable_interrupts();
    const uint32_t e0 = nvic_hw->iser[0], e1 = nvic_hw->iser[1];
    nvic_hw->icer[0] = e0 & ~(1u << DMA_IRQ_0);
    nvic_hw->icer[1] = e1;
    __dsb();
    __isb();
#ifdef FLS_MPU                          /* (a test: a read of the flash or the PSRAM faults) */
    mpu_hw->rnr = 7;
    mpu_hw->rbar = 0x20000000u | 1u << 1;
    mpu_hw->rlar = 0xffffffe0u | 1u;    /* (the rest: open; no default map) */
    mpu_hw->ctrl = 1u;
    __dsb();
    __isb();
#endif
    restore_interrupts(irq);
    quiet_on = true;
    while (quiet_want) tight_loop_contents();
    const uint32_t irq2 = save_and_disable_interrupts();
#ifdef FLS_MPU
    mpu_hw->ctrl = 0;
    __dsb();
    __isb();
#endif
    nvic_hw->iser[0] = e0;
    nvic_hw->iser[1] = e1;
    quiet_on = false;
    restore_interrupts(irq2);
}

/* (xj_fls.inc, core 0) true: core 1 waits in core1_quiet, the picture goes
 * on; false: it can't, stop core 1 as a whole */
bool frk_quiet(bool on);
bool frk_quiet(bool on) {
    if (!on) {
        quiet_want = false;
        while (quiet_on) tight_loop_contents();
        return false;
    }
    if (!video_out_sram_only()) return false;
    quiet_want = true;
    const uint32_t t0 = time_us_32();
    while (!quiet_on)
        if (time_us_32() - t0 > 100000) return frk_quiet(false);
    return true;
}

static void __not_in_flash_func(core1_entry)(void) {
    frank_flash_core1_init();           /* (parked while core 0 writes the flash: xj_fls.inc) */
    video_out_init();
    video_out_start();
    vga_initialized = true;
    while (!initialized) {
        video_out_process_deferred();   /* (the boot's screens: the OSD) */
        sleep_ms(1);
        __dmb();
    }
    static repeating_timer_t m_timer = { 0 };
    /* a pool of core 1's own: add_repeating_timer_us() takes the default
     * pool, made on core 0 at boot, and the mixer ran in core 0's
     * interrupts (5-8% of the CPU's time, sampled) */
    alarm_pool_t *pool = alarm_pool_create_with_unused_hardware_alarm(4);
    if (pool)
        alarm_pool_add_repeating_timer_us(pool, -MIXER_TICK_US, timer_callback0, pc, &m_timer);
    else
        add_repeating_timer_us(-MIXER_TICK_US, timer_callback0, pc, &m_timer);
    while (1) {
        /* the frame's work (the colour table: a millisecond when a game
         * fades its palette) here, never in an interrupt: there it held
         * HDMI's line interrupt off until the output stopped */
        video_out_process_deferred();
        video_out_prefetch();
#if ADLIB_CORE1
        adlib_core1_poll(pc->adlib);    /* between FIFO refills: 16 samples a call */
#endif
        if (quiet_want) core1_quiet();
        /* (sleep_us() is in flash: 88000 fetches a millisecond at the port
         * that core 0 has the guest's memory from) */
        for (const uint32_t t = timer_hw->timerawl; timer_hw->timerawl - t < 2u;)
            __asm volatile("nop\n nop\n nop\n nop\n nop\n nop\n nop\n nop");
    }
    __unreachable();
}

int main(void) {
    /* clocks, flash timing, PSRAM and the heap came up before main() */
    {   /* what the linker script has in PSRAM: files, the console's lines */
        extern char __cold_bss_start__[], __cold_bss_end__[];
        memset(__cold_bss_start__, 0, (size_t)(__cold_bss_end__ - __cold_bss_start__));
    }
    frank_init(FW_NAME, FW_VERSION);
    /* the boot reads the card (a cold card's first files take seconds): the
     * hardware's longest, fed between the steps and by the main loop */
    frank_watchdog_start(16000);

    /*
     * Core 0's stack grows down from the top of SCRATCH_Y towards the
     * data placed at its bottom. Nothing stops it there by default, and an
     * overflow silently corrupts it (PR #9). Fence the stack off at the end
     * of that data, so an overflow faults where it happens instead. (PIO
     * HDMI: the stack is the top 4 KB of main RAM, above the heap's limit.)
     */
#if FRANK_DOS_SCRATCH
    extern char __scratch_y_end__[];
    uintptr_t stack_limit = ((uintptr_t)__scratch_y_end__ + 7u) & ~7u;
#else
    extern char __StackLimit[];
    uintptr_t stack_limit = (uintptr_t)__StackLimit;
#endif
    __asm volatile ("msr msplim, %0" : : "r" (stack_limit));

    // Initialize hardware
    if (!init_hardware()) {
        printf("\nHardware initialization failed!\n");
        while (true) {
            sleep_ms(1000);
        }
    }

    // Initialize emulator
    if (!init_emulator()) {
        printf("\nEmulator initialization failed!\n");
        while (true) {
            sleep_ms(1000);
        }
    }

    {   /* what pc_new() left of the SRAM heap: the margin SRAM changes eat */
        extern void heap_report(void);
        heap_report();
    }
#if TCORE_ENABLE
    /* jit=5: what nobody took of it is for the traces, but for some KB that
     * may be asked for later */
    if (config_get_jit() == 5) {
        extern void *__real_malloc(size_t size);
        enum { LATER = 3072, STEP = 256 };
        for (size_t n = 32u << 10; n >= 4096u; n -= STEP) {
            void *all = __real_malloc(n + LATER);
            if (!all) continue;
            free(all);
            void *room = __real_malloc(n);
            if (room) tcore_spare(room, (uint32_t)n);
            printf("heap: %u bytes of it for the traces\n", room ? (unsigned)n : 0u);
            break;
        }
    }
#endif

    // Start the core-0 cycle counter before emulation begins.
    prof_init();
    ps_init(clock_get_hz(clk_sys), 10000u);   /* 10 kHz PC sampling */
    prof_mem_bench();

    initialized = true;


    // Show welcome screen
    // The welcome (frank-dev's): the self test, then the configuration
    welcome_begin(config_get_welcome());
    {
        DWORD fre;
        FATFS *f;
        if (f_getfree("", &fre, &f) == FR_OK)
            welcome_line("Checking SD card (%s) .. %s, %lu MB", frank_sd_driver(),
                         f->fs_type == FS_EXFAT ? "exFAT" : f->fs_type == FS_FAT32 ? "FAT32" : "FAT",
                         (unsigned long)((unsigned long long)(f->n_fatent - 2) * f->csize * 512 >> 20));
        else
            welcome_line("Checking SD card (%s) .. not found", frank_sd_driver());
    }
    welcome_line("Sound .. %s", audio_output_name());
    welcome_line("Keyboard .. %s", frank_input_keyboard() == FRANK_KBD_USB ? "USB" :
                                   frank_input_keyboard() == FRANK_KBD_PS2 ? "PS/2" : "none yet");
    for (int i = 0; i < 4; i++) {
        const char *path;
        uint32_t kb;
        if (int13_image_info(i, &path, &kb))
            welcome_line("Disk %c: .. %s, %lu %s", 'A' + i, path, (unsigned long)(kb >= 10240 ? kb / 1024 : kb),
                         kb >= 10240 ? "MB" : "KB");
    }
    if (config_get_redirector())
        welcome_line("SD card as a network drive .. H:");
    {
        static const char *const from[] = { "the build's (set it with DATE and TIME)", "last saved", "kept over the restart", "" };
        wallclock_tm_t tm;
        wallclock_split(wallclock_now(), &tm);
        const int src = wallclock_source();
        welcome_line("Clock .. %04u-%02u-%02u %02u:%02u, %s%s", tm.year, tm.mon, tm.day, tm.hour, tm.min,
                     src == WC_CHIP ? wallclock_chip() : from[src], src == WC_CHIP ? " chip" : "");
    }
    welcome_end();
    hle_beep(pc, 880, 150);     /* the sound path, heard before any guest runs */

    DBG_PRINT("\nStarting emulation...\n");
    frank_boot_ok();

#if THROTTLING
    // Frame rate throttling for audio sync
    // Target ~60fps to match audio processing rate (16666us per frame)
    uint64_t frame_start_time = time_us_64();
    const uint64_t target_frame_time_us = 16666; // 60Hz = 16.666ms per frame
    int frame_step_count = 0;
    const int steps_per_frame = 100; // Number of outer loop iterations per frame
#endif
    // Retrace-based frame submission state
    static int last_vga_mode = -1;

    // Main emulation loop (Core 0)
    while (true) {
        frank_watchdog_feed();
        frank_crumb_tick();
        // Skip CPU execution when paused (disk UI or settings UI active)
        if (pc->paused) {
            // Still poll keyboard to handle UI input
            poll_keyboard();
            console_poll();

            // Animate plasma background for active UI
            if (diskui_is_open())
                diskui_animate();

            sleep_ms(16);  // ~60Hz polling/animation rate
            continue;
        }

        autotype_tick();

        // Run CPU steps - batch multiple steps for efficiency
        if (hle_cpu_running) {
            for (int i = 0; i < 10; i++) {
                /* the FreeDOS kernel waiting on the guest: a batch, then it
                 * looks again (native_done: at once, no guest at all) */
                if (!(dosrt_active() && pc->cpu->native_done))
                    pc_step(pc);
                throughput_tick();
                dosrt_after_batch();
            }
        } else {
            pc_vga_step(pc);    /* the screen without a guest: retrace, redraw */
            sleep_us(500);
        }

        /* the keyboard and the console every 5 ms (by the clock: a round is
         * 0.2 ms in a game, 8 ms and more while DOS's own code runs, as at
         * Volkov Commander's prompt) */
        static uint32_t last_poll;
        if (time_us_32() - last_poll >= 5000) {
            last_poll = time_us_32();
            if (last_poll - input_polled >= INPUT_POLL_US)
                poll_keyboard();
            console_poll();
#if GFX_SPLIT
            /* (mode 13h for 100 ms, not on its way to Mode X: the rest of
             * the VGA's SRAM to the translator) */
            static uint8_t free_for;
            free_for = vga_high_free() ? free_for + (free_for < 20) : 0;
            if (free_for == 20 && gfx_offer && !gfx_reclaim)
                gfx_offer();
            else if (gfx_reclaim) {
                extern uint8_t frk_lend_on;
                static uint8_t lent_for;
                if (config_get_jit() == 4 && frk_lend_on == 2 && ++lent_for % 40 == 0)
                    gfx_reclaim();      /* (~C frklend 2~: a test) */
            }
#endif
        }

        // Check for reset request
        if (pc->reset_request) {
            pc->reset_request = 0;
            hle_boot(pc);
        }

        // Setup's Restart
        bool to_bootsel;
        if (setup_restart_requested(&to_bootsel)) {
            platform_reboot(to_bootsel);
        }

        // Check for shutdown
        if (pc->shutdown_state) {
            break;
        }
#if THROTTLING
        // Frame rate throttling for audio synchronization
        frame_step_count++;
        if (frame_step_count >= steps_per_frame) {
            frame_step_count = 0;
            uint64_t now = time_us_64();
            uint64_t elapsed = now - frame_start_time;

            // If we finished the frame early, wait for the remaining time
            if (elapsed < target_frame_time_us) {
                uint64_t sleep_time = target_frame_time_us - elapsed;
                sleep_us(sleep_time);
            }
            // Reset frame timer for next frame
            frame_start_time = time_us_64();
        }
#endif
    }

    DBG_PRINT("\nEmulation stopped.\n");
    platform_reboot(false);
    __unreachable();
    return 0;
}
