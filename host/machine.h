/*
 * FRANK DOS on the host: the machine shared by the SDL runner (main.c) and
 * the sidecar app's engine (engine.c). See machine.c.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */
#ifndef HOST_MACHINE_H
#define HOST_MACHINE_H
#include <stdbool.h>
#include <stdint.h>

#include "pc.h"
#include "i8042.h"

#define FB_W 720
#define FB_H 480

extern const char *host_sd_root;        /* (ff_host.c) */
extern uint32_t fb[FB_W * FB_H];        /* 0x00RRGGBB */
extern PC *pc;
extern int quit;                        /* ("quit" on the console) */

/* the images: fda fdb hda hdb, under host_sd_root/386; sdboot: that directory is C: */
bool machine_start(const char *img[4], int sdboot, SimpleFBDrawFunc *redraw);
void mix_one(int16_t *l, int16_t *r);   /* one sample at SOUND_FREQUENCY */
void type_text(const char *t);
void console_line(char *line);          /* one command */
int save_ppm(const char *path);
void console_poll(void);                /* those on stdin (non-blocking) */
void host_faults(void);                 /* (platform.c: a crash says where, and ends) */
void host_timers_run(void);

#endif
