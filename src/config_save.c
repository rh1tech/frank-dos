/**
 * frank-386 - i386 PC Emulator for RP2350
 *
 * Configuration Save - writes configuration to INI file on SD card.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */

#include "config_save.h"
#include "board_config.h"
#include "hle/hle.h"
#include "ff.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "pc.h"

// Current configuration values (minimal storage)
static int cfg_cpu_gen = 4;
static int cfg_fpu = 0;
static int cfg_redirector = 1;
static bool cfg_changed = false;

// Hardware settings (use build-time defaults)
static int cfg_pcspeaker = 1;
static int cfg_adlib = 1;
static int cfg_soundblaster = 1;
static int cfg_tandy = 0;
static int cfg_covox = 1;
static int cfg_mpu401 = 1;
static int cfg_dss = 0;
static int cfg_mouse = 1;
static int cfg_nes_mouse = 0;
static int cfg_nes_joystick = 0;
static int cfg_usb_joystick = 0;
static int cfg_cpu_freq = FRANK_CPU_MHZ;     /* (kept in the file; the clocks are the board's) */
static int cfg_psram_freq = FRANK_PSRAM_MHZ;
static int cfg_flash_freq = FRANK_FLASH_MHZ;
static int cfg_frk = 1536;
static int cfg_frk_pin = 85, cfg_frk_hot = 2;   /* frank-dos: frk_pin=% of the code cache pinned, frk_hot=fcore's heat (src/frk.h) */          /* frank-dos: frk=KB, the store for .FRK sidecars (jit=4; 0: none) */
static int cfg_boot_sd = 0;     /* frank-dos: boot=sd, the card's own FAT is C: (no hard disk image) */
static int cfg_jit = 4;         /* the CPU core (read at boot): 0 classic, 2 the fast loops, 4 the x86 JIT */
static int cfg_volume = 15;
static int cfg_audio_out = 0;   /* audio.h AUDIO_OUTPUT_*: 3 HDMI, else the I2S DAC */
static int cfg_welcome = 1;     /* the boot screens (ui/welcome.c) */
static int cfg_voltage = -1;  /* -1 = auto (by cpu_freq) */
static int cfg_mouse_invert_y = 0;
static int cfg_mouse_sensitivity = 4;  /* 0..8; 4 = 1x */
static bool cfg_hw_changed = false;

extern PC *pc;


bool config_ensure_dir(void) {
    FILINFO info;
    FRESULT res;

    res = f_mkdir("/.config");
    if (res != FR_OK && res != FR_EXIST) return false;
    res = f_mkdir(CONFIG_CPU_DIR);
    if (res != FR_OK && res != FR_EXIST) return false;
    res = f_mkdir(CONFIG_PLATFORM_DIR);
    if (res != FR_OK && res != FR_EXIST) return false;

    return f_stat(CONFIG_PLATFORM_DIR, &info) == FR_OK && (info.fattrib & AM_DIR);
}

void config_init_from_current(void) {
    // These will be set from PCConfig in main.c
    cfg_changed = false;
}

int config_get_cpu_gen(void) { return cfg_cpu_gen; }
void config_set_cpu_gen(int gen) {
    if (cfg_cpu_gen != gen) {
        cfg_cpu_gen = gen;
        cfg_changed = true;
    }
}

int config_get_fpu(void) { return cfg_fpu; }
void config_set_fpu(int enabled) {
    if (cfg_fpu != enabled) {
        cfg_fpu = enabled;
        cfg_changed = true;
    }
}

int config_get_redirector(void) { return cfg_redirector; }
void config_set_redirector(int enabled) {
    if (cfg_redirector != enabled) {
        cfg_redirector = enabled;
        cfg_changed = true;
    }
}

// Hardware settings
int config_get_pcspeaker(void) { return cfg_pcspeaker; }
void config_set_pcspeaker(int enabled) {
    pc->pcspk_enabled = enabled;
    if (cfg_pcspeaker != enabled) {
        cfg_pcspeaker = enabled;
        cfg_changed = true;
    }
}

int config_get_adlib(void) { return cfg_adlib; }
void config_set_adlib(int enabled) {
    pc->adlib_enabled = enabled;
    if (cfg_adlib != enabled) {
        cfg_adlib = enabled;
        cfg_changed = true;
    }
}

int config_get_soundblaster(void) { return cfg_soundblaster; }
void config_set_soundblaster(int enabled) {
    pc->sb16_enabled = enabled;
    if (cfg_soundblaster != enabled) {
        cfg_soundblaster = enabled;
        cfg_changed = true;
    }
}

int config_get_tandy(void) { return cfg_tandy; }
void config_set_tandy(int enabled) {
    pc->tandy_enabled = enabled;
    if (cfg_tandy != enabled) {
        cfg_tandy = enabled;
        cfg_changed = true;
    }
}

int config_get_covox(void) { return cfg_covox; }
void config_set_covox(int enabled) {
    pc->covox_enabled = enabled;
    if (cfg_covox != enabled) {
        cfg_covox = enabled;
        cfg_changed = true;
    }
}

int config_get_mpu401(void) { return cfg_mpu401; }
void config_set_mpu401(int enabled) {
    pc->mpu401_enabled = enabled;
    if (cfg_mpu401 != enabled) {
        cfg_mpu401 = enabled;
        cfg_changed = true;
    }
}

int config_get_dss(void) { return cfg_dss; }
void config_set_dss(int enabled) {
    pc->dss_enabled = enabled;
    if (cfg_dss != enabled) {
        cfg_dss = enabled;
        cfg_changed = true;
    }
}

int config_get_mouse(void) { return cfg_mouse; }
void config_set_mouse(int enabled) {
    pc->mouse_enabled = enabled;
    if (cfg_mouse != enabled) {
        cfg_mouse = enabled;
        cfg_changed = true;
    }
}

int config_get_usb_joystick(void) { return cfg_usb_joystick; }
void config_set_usb_joystick(int enabled) {
    pc->joystick_enabled = enabled || cfg_nes_joystick;
    if (cfg_usb_joystick != enabled) {
        cfg_usb_joystick = enabled;
        cfg_changed = true;
    }
}

int config_get_nes_joystick(void) { return cfg_nes_joystick; }
void config_set_nes_joystick(int enabled) {
    /* Applied live, like the other device toggles: the game port appears
     * or disappears without a restart. With it off, reads of 0x201 fall
     * back to 0xF0, which is what an empty adapter returns. */
    pc->joystick_enabled = enabled || cfg_usb_joystick;
    if (cfg_nes_joystick != enabled) {
        cfg_nes_joystick = enabled;
        cfg_changed = true;
    }
}

int config_get_nes_mouse(void) { return cfg_nes_mouse; }
void config_set_nes_mouse(int enabled) {
    if (cfg_nes_mouse != enabled) {
        cfg_nes_mouse = enabled;
        cfg_changed = true;
    }
    /* NES mouse still needs the emulated i8042 mouse port active */
    if (enabled) pc->mouse_enabled = 1;
}

int config_get_cpu_freq(void) { return cfg_cpu_freq; }
void config_set_cpu_freq(int mhz) {
    if (cfg_cpu_freq != mhz) {
        cfg_cpu_freq = mhz;
        cfg_changed = true;
        cfg_hw_changed = true;
    }
}

int config_get_psram_freq(void) { return cfg_psram_freq; }
void config_set_psram_freq(int mhz) {
    if (cfg_psram_freq != mhz) {
        cfg_psram_freq = mhz;
        cfg_changed = true;
        cfg_hw_changed = true;
    }
}
int config_get_jit(void) { return cfg_jit; }
int config_get_boot_sd(void) { return cfg_boot_sd; }
int config_get_frk(void) { return cfg_frk; }
void config_set_frk(int kb) {
    if (kb != cfg_frk) { cfg_frk = kb; cfg_changed = true; cfg_hw_changed = true; }
}
int config_get_frk_pin(void) { return cfg_frk_pin; }
int config_get_frk_hot(void) { return cfg_frk_hot; }
void config_set_jit(int on) {
    if (cfg_jit != on) {
        cfg_jit = on;
        cfg_changed = true;
        cfg_hw_changed = true;  /* (the CPU's SRAM is chosen at boot) */
    }
}

int config_get_flash_freq(void) { return cfg_flash_freq; }
void config_set_flash_freq(int mhz) {
    if (cfg_flash_freq != mhz) {
        cfg_flash_freq = mhz;
        cfg_changed = true;
        cfg_hw_changed = true;
    }
}
int config_get_volume(void) { return cfg_volume; }
void config_set_volume(int vol) {
    if (cfg_volume != vol) {
        cfg_volume = vol;
        cfg_changed = true;
    }
}
int config_get_audio_out(void) { return cfg_audio_out; }
void config_set_audio_out(int out) {
    if (cfg_audio_out != out) {
        cfg_audio_out = out;
        cfg_changed = true;
        cfg_hw_changed = true;
    }
}
int config_get_welcome(void) { return cfg_welcome; }
void config_set_welcome(int on) {
    if (cfg_welcome != on) {
        cfg_welcome = on;
        cfg_changed = true;
    }
}
int config_get_voltage(void) { return cfg_voltage; }
void config_set_voltage(int v) {
    if (cfg_voltage != v) {
        cfg_voltage = v;
        cfg_changed = true;
        cfg_hw_changed = true;
    }
}
int config_get_mouse_invert_y(void) { return cfg_mouse_invert_y; }
void config_set_mouse_invert_y(int enabled) {
    if (cfg_mouse_invert_y != enabled) {
        cfg_mouse_invert_y = enabled;
        cfg_changed = true;
    }
}

int config_get_mouse_sensitivity(void) { return cfg_mouse_sensitivity; }
void config_set_mouse_sensitivity(int index) {
    if (index < 0) index = 0;
    if (index > 8) index = 8;
    if (cfg_mouse_sensitivity != index) {
        cfg_mouse_sensitivity = index;
        cfg_changed = true;
    }
}

bool config_hw_changed(void) { return cfg_hw_changed; }
bool config_has_changes(void) { return cfg_changed; }
void config_clear_changes(void) { cfg_changed = false; cfg_hw_changed = false; }

// Write a line to file
static bool write_line(FIL *fp, const char *line) {
    UINT bw;
    FRESULT res = f_write(fp, line, strlen(line), &bw);
    return (res == FR_OK && bw == strlen(line));
}

/* frankdos.ini is read after config.ini and wins: what Setup saves must not be
 * undone by a line there, so those lines go (the rest of the file as it is) */
#define FRANKDOS_INI CONFIG_PLATFORM_DIR "/frankdos.ini"
static void frankdos_ini_yield(void) {
    static const char *const ours[] = {"jit", "frk", "frk_pin", "frk_hot", "audio_out", "welcome"};
    static char ini[2048] __attribute__((section(".psram_bss")));
    FIL fp;
    UINT n = 0, w = 0;
    if (f_open(&fp, FRANKDOS_INI, FA_READ) != FR_OK) return;
    const bool whole = f_size(&fp) < sizeof ini && f_read(&fp, ini, sizeof ini - 1, &n) == FR_OK;
    f_close(&fp);
    if (!whole) return;
    ini[n] = 0;
    size_t k = 0;
    for (char *l = ini; *l; ) {
        char *e = strchr(l, '\n');
        const size_t len = e ? (size_t)(e - l + 1) : strlen(l), key = strcspn(l, "= \t\r\n");
        bool drop = false;
        for (unsigned i = 0; i < sizeof ours / sizeof ours[0]; i++)
            drop |= key == strlen(ours[i]) && !strncmp(l, ours[i], key);
        if (!drop) {
            memmove(ini + k, l, len);
            k += len;
        }
        l += len;
    }
    if (k == n || f_open(&fp, FRANKDOS_INI, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) return;
    f_write(&fp, ini, (UINT)k, &w);
    f_close(&fp);
}

bool config_save_all(void) {
    FIL fp;
    FRESULT res;
    char line[80];

    if (!config_ensure_dir()) return false;

    res = f_open(&fp, CONFIG_FILE_PATH, FA_WRITE | FA_CREATE_ALWAYS);
    if (res != FR_OK) return false;

    // Write [pc] section
    write_line(&fp, "[pc]\n");

//    snprintf(line, sizeof(line), "vga_mem=%dK\n", cfg_vga_kb);
//    write_line(&fp, line);

    // CPU
    snprintf(line, sizeof(line), "cpu=%d\n", cfg_cpu_gen);
    write_line(&fp, line);

    // BIOS files
    write_line(&fp, "bios=bios.bin\n");
    write_line(&fp, "vga_bios=vgabios.bin\n");

    // Fill CMOS
    snprintf(line, sizeof(line), "redirector=%d\n", cfg_redirector);
    write_line(&fp, line);

    // Disks (must be in [pc] section)
    write_line(&fp, "\n; Disk images\n");
    /* (INT 13h's images, and their directory: this file is read before the
     * one they may have come from, 386/config.ini, which implied it) */
    snprintf(line, sizeof(line), "images=%s\n", int13_image_dir());
    write_line(&fp, line);
    for (int i = 0; i < 4; i++) {
        const char *fname = int13_image_name(i);
        if (fname && fname[0]) {
            snprintf(line, sizeof(line), "%s%c=%s\n", i < 2 ? "fd" : "hd", 'a' + (i & 1), fname);
            write_line(&fp, line);
        }
    }

    // FPU (separate section)
    write_line(&fp, "\n[cpu]\n");
    snprintf(line, sizeof(line), "gen=%d\n", cfg_cpu_gen);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "fpu=%d\n", cfg_fpu);
    write_line(&fp, line);

    // Hardware settings (frank-386-specific)
    write_line(&fp, "\n[frank-386]\n");
    snprintf(line, sizeof(line), "pcspeaker=%d\n", cfg_pcspeaker);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "adlib=%d\n", cfg_adlib);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "soundblaster=%d\n", cfg_soundblaster);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "tandy=%d\n", cfg_tandy);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "covox=%d\n", cfg_covox);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "mpu401=%d\n", cfg_mpu401);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "dss=%d\n", cfg_dss);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "mouse=%d\n", cfg_mouse);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "nes_mouse=%d\n", cfg_nes_mouse);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "nes_joystick=%d\n", cfg_nes_joystick);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "usb_joystick=%d\n", cfg_usb_joystick);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "cpu_freq=%d\n", cfg_cpu_freq);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "psram_freq=%d\n", cfg_psram_freq);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "flash_freq=%d\n", cfg_flash_freq);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "jit=%d\n", cfg_jit);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "frk=%d\n", cfg_frk);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "frk_pin=%d\n", cfg_frk_pin);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "frk_hot=%d\n", cfg_frk_hot);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "volume=%d\n", cfg_volume);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "voltage=%d\n", cfg_voltage);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "audio_out=%d\n", cfg_audio_out);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "welcome=%d\n", cfg_welcome);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "mouse_invert_y=%d\n", cfg_mouse_invert_y);
    write_line(&fp, line);
    snprintf(line, sizeof(line), "mouse_sensitivity=%d\n", cfg_mouse_sensitivity);
    write_line(&fp, line);

    f_close(&fp);
    frankdos_ini_yield();
    cfg_changed = false;
    cfg_hw_changed = false;
    return true;
}

bool config_save_disks(void) {
    // For now, save everything (simpler implementation)
    return config_save_all();
}

// INI parser callback for [frank-386] section
int parse_frank_386_ini(void* user, const char* section,
                      const char* name, const char* value) {
    (void)user;

    // Accept both new and legacy section names
    if (strcmp(section, "frank-386") != 0 && strcmp(section, "murm386") != 0) return 1;

    if (strcmp(name, "frk_pin") == 0) {
        cfg_frk_pin = atoi(value) < 0 ? 0 : atoi(value) > 90 ? 90 : atoi(value);
    } else if (strcmp(name, "frk_hot") == 0) {
        cfg_frk_hot = atoi(value) < 0 ? 0 : atoi(value) > 16 ? 16 : atoi(value);
    } else if (strcmp(name, "frk") == 0) {
        cfg_frk = atoi(value);
        if (cfg_frk < 0)
            cfg_frk = 0;
        if (cfg_frk > 4096)
            cfg_frk = 4096;
    } else if (strcmp(name, "boot") == 0) {
        cfg_boot_sd = !strcasecmp(value, "sd");
    } else if (strcmp(name, "pcspeaker") == 0) {
        cfg_pcspeaker = atoi(value);
    } else if (strcmp(name, "adlib") == 0) {
        cfg_adlib = atoi(value);
    } else if (strcmp(name, "soundblaster") == 0) {
        cfg_soundblaster = atoi(value);
    } else if (strcmp(name, "tandy") == 0) {
        cfg_tandy = atoi(value);
    } else if (strcmp(name, "covox") == 0) {
        cfg_covox = atoi(value);
    } else if (strcmp(name, "mpu401") == 0) {
        cfg_mpu401 = atoi(value);
    } else if (strcmp(name, "dss") == 0) {
        cfg_dss = atoi(value);
    } else if (strcmp(name, "mouse") == 0) {
        cfg_mouse = atoi(value);
    } else if (strcmp(name, "usb_joystick") == 0) {
        cfg_usb_joystick = atoi(value);
    } else if (strcmp(name, "nes_joystick") == 0) {
        cfg_nes_joystick = atoi(value);
    } else if (strcmp(name, "nes_mouse") == 0) {
        cfg_nes_mouse = atoi(value);
    } else if (strcmp(name, "cpu_freq") == 0) {
        cfg_cpu_freq = atoi(value);
    } else if (strcmp(name, "psram_freq") == 0) {
        cfg_psram_freq = atoi(value);
    } else if (strcmp(name, "flash_freq") == 0) {
        cfg_flash_freq = atoi(value);
    } else if (strcmp(name, "jit") == 0) {
        cfg_jit = atoi(value);            /* 0 classic, 2 the fast loops, 4 the x86 JIT */
        if (cfg_jit != 0 && cfg_jit != 4)
            cfg_jit = 2;                  /* (1, the old JIT, and 3, the block engine, are gone) */
    } else if (strcmp(name, "volume") == 0) {
        cfg_volume = atoi(value);
    } else if (strcmp(name, "audio_out") == 0) {
        cfg_audio_out = atoi(value) & 3;
    } else if (strcmp(name, "welcome") == 0) {
        cfg_welcome = atoi(value) != 0;
    } else if (strcmp(name, "voltage") == 0) {
        cfg_voltage = atoi(value);
    } else if (strcmp(name, "mouse_invert_y") == 0) {
        cfg_mouse_invert_y = atoi(value);
    } else if (strcmp(name, "mouse_sensitivity") == 0) {
        int v = atoi(value);
        cfg_mouse_sensitivity = v < 0 ? 0 : (v > 8 ? 8 : v);
    }

    return 1;  // Success
}
