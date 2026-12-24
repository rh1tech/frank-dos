/*
 * FRANK DOS on the host: the machine itself, shared by the SDL runner
 * (main.c) and the sidecar app's engine (engine.c): its RAM and screen, the
 * sound mixer, the start, the console commands both take on stdin.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */
#include "machine.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "wallclock.h"
#include "frk.h"
#include "i8042.h"
#include "pcspk.h"
#include "adlib.h"
#include "sb16.h"
#include "sn76489.h"
#include "dss.h"
#include "autotype.h"
#include "hle/hle.h"
#include "hle/boot.h"
#include "fdos/dosrt.h"
#include "pico/time.h"

PC *pc;
uint8_t gfx_buffer[256ul << 10];            /* the VGA's RAM (pc.c) */
volatile uint32_t dos_diag_kernel_code;

uint32_t fb[FB_W * FB_H];
static PCConfig config;

/* ---- what the firmware's main.c and dos_api.c give the rest ------------------- */
uint64_t cpu_port_time_us(void) { return time_us_64(); }
uint32_t get_uticks(void) { return time_us_32(); }
void *pcmalloc(long size) { return malloc(size); }

int load_rom(void *phys_mem, const char *file, uword addr, int backward)
{
	(void)phys_mem; (void)file; (void)addr; (void)backward;
	return -1;                              /* (no SeaBIOS: the BIOS is native) */
}


int save_ppm(const char *path)
{
	FILE *f = fopen(path, "wb");
	if (!f)
		return -1;
	fprintf(f, "P6\n%d %d\n255\n", FB_W, FB_H);
	for (int i = 0; i < FB_W * FB_H; i++) {
		uint32_t c = fb[i];
		uint8_t rgb[3] = { (uint8_t)(c >> 16), (uint8_t)(c >> 8), (uint8_t)c };
		fwrite(rgb, 1, 3, f);
	}
	fclose(f);
	return 0;
}

/* ---- sound: the firmware's mixer (drivers/audio/audio.c), pulled by SDL ----- */
int16_t midi_sample(void);

void mix_one(int16_t *l, int16_t *r)
{
	static uint32_t dss_phase;
	static int dss_v;
	if (pc->dss_enabled) {
		dss_phase += 7000;
		if (dss_phase >= 44100) {
			dss_phase -= 44100;
			dss_v = dss_sample();
		}
	}
	int b_v = 0, r_v = 0, l_v = 0;
	if (pc->pcspk_enabled)
		b_v = pcspk_sample(pc->pcspk);
	if (pc->covox_enabled && pc->covox_sample) {
		int16_t s = ((int16_t)pc->covox_sample - 127) << 8;
		r_v += s;
		l_v += s;
	}
	if (pc->tandy_enabled) {
		int16_t s = sn76489_sample();
		r_v += s;
		l_v += s;
	}
	if (pc->adlib_enabled) {
		int16_t s = adlib_getsample(pc->adlib);
		r_v += s;
		l_v += s;
	}
	if (pc->sb16_enabled)
		sb16_getsample(pc->sb16, &r_v, &l_v);
	r_v += dss_v;
	l_v += dss_v;
	if (b_v)
		r_v = l_v = 16384;
	if (r_v > 32767) r_v = 32767;
	if (r_v < -32768) r_v = -32768;
	if (l_v > 32767) l_v = 32767;
	if (l_v < -32768) l_v = -32768;
	*l = (int16_t)l_v;
	*r = (int16_t)r_v;
}

/* "\r" and "\n" as the keys (the board's bench tools send the characters) */
void type_text(const char *t)
{
	static char buf[1024];
	size_t k = 0;
	for (; *t && k < sizeof buf - 1; t++) {
		if (t[0] == '\\' && (t[1] == 'r' || t[1] == 'n')) {
			buf[k++] = '\r';
			t++;
		} else {
			buf[k++] = *t;
		}
	}
	buf[k] = 0;
	autotype_text(buf);
}

/* the guest as it is now, for tools/cpubench's replay on the M33 (bench.c,
 * ARM_REPLAY): a 256-byte header, the x87's state, the low memory */
extern unsigned long fpu_state_size(void);
static int save_snap(const char *path)
{
	CPUI386 *cpu = pc->cpu;
	FILE *f = fopen(path, "wb");
	if (!f)
		return -1;
	uint32_t h[64] = { 0x50414e53, 1 };
	for (int i = 0; i < 8; i++)
		h[2 + i] = cpu->gprx[i].r32;
	h[10] = cpu->next_ip;
	cpu_getflags(cpu);
	h[11] = cpu->flags;
	h[12] = cpu->cpl;
	h[13] = cpu->code16;
	h[14] = cpu->sp_mask;
	h[15] = cpu->cr0;
	h[16] = cpu->cr2;
	h[17] = cpu->cr3;
	h[18] = cpu->idt.base; h[19] = cpu->idt.limit; h[20] = cpu->gdt.base; h[21] = cpu->gdt.limit;
	for (int i = 0; i < 8; i++) {
		h[22 + i * 4] = cpu->seg[i].sel; h[23 + i * 4] = cpu->seg[i].base;
		h[24 + i * 4] = cpu->seg[i].limit; h[25 + i * 4] = cpu->seg[i].flags;
	}
	h[54] = cpu->fpu ? fpu_state_size() : 0;
	h[55] = 0x120000;                       /* (real mode's reach, and the HMA) */
	fwrite(h, 4, 64, f);
	if (cpu->fpu)
		fwrite(cpu->fpu, 1, h[54], f);
	fwrite(cpu->phys_mem, 1, h[55], f);
	fclose(f);
	return 0;
}

int quit;

void console_line(char *line)
{
	size_t n = strlen(line);
	while (n && (line[n - 1] == '\n' || line[n - 1] == '\r'))
		line[--n] = 0;
	if (!strncmp(line, "type ", 5)) {
		type_text(line + 5);
	} else if (!strncmp(line, "mouse ", 6)) {      /* "mouse DX DY BUTTONS" */
		int dx = 0, dy = 0, b = 0;
		sscanf(line + 6, "%d %d %d", &dx, &dy, &b);
		ps2_mouse_event(pc->mouse, dx, dy, 0, b);
	} else if (!strncmp(line, "dbg21 ", 6)) {      /* the next N INT 21h calls, on stdout */
		extern int fdos_dbg21_left;
		fdos_dbg21_left = atoi(line + 6);
	} else if (!strcmp(line, "cds")) {
		extern void fdos_dump_cds(void);
		fdos_dump_cds();
	} else if (!strcmp(line, "screen")) {
		hle_screen();
	} else if (!strcmp(line, "regs")) {
		hle_report();
	} else if (!strncmp(line, "shot ", 5)) {
		printf(save_ppm(line + 5) ? "shot: cannot write %s\n" : "shot: %s\n", line + 5);
	} else if (!strncmp(line, "snap ", 5)) {
		printf(save_snap(line + 5) ? "snap: cannot write %s\n" : "snap: %s\n", line + 5);
	} else if (!strcmp(line, "frk")) {        /* the sidecar being recorded, written now */
		frk_host_finish();
	} else if (!strncmp(line, "key ", 4) || !strncmp(line, "down ", 5)) {  /* a Linux key code */
		int k = atoi(strchr(line, ' ') + 1);
		ps2_put_keycode(pc->kbd, 1, k);
		if (line[0] == 'k')
			ps2_put_keycode(pc->kbd, 0, k);
	} else if (!strncmp(line, "up ", 3)) {
		ps2_put_keycode(pc->kbd, 0, atoi(line + 3));
	} else if (!strcmp(line, "quit")) {
		quit = 1;
	} else if (n) {
		printf("commands: type TEXT, mouse DX DY BUTTONS, key N, down N, up N, screen, regs, shot FILE.ppm, snap FILE, frk, quit\n");
	}
	fflush(stdout);
}

void console_poll(void)
{
	static char buf[1024];
	static size_t len;
	char c;
	while (read(0, &c, 1) == 1) {
		if (c == '\n' || len == sizeof buf - 1) {
			buf[len] = 0;
			console_line(buf);
			len = 0;
		} else {
			buf[len++] = c;
		}
	}
}

static void poll(void *opaque) { (void)opaque; }

bool machine_start(const char *img[4], int sdboot, SimpleFBDrawFunc *redraw)
{
	/* the firmware's load_default_config(), and what init_emulator() does next */
	config.mem_size = (8l << 20) - FDOS_ARENA_BYTES;
	if (getenv("FRANK_MEM_LESS"))    /* (KB: the guest's RAM as on a board whose sidecar store takes them) */
		config.mem_size -= atol(getenv("FRANK_MEM_LESS")) << 10;
	config.vga_mem_size = EMU_VGA_MEM_SIZE_KB * 1024;
	config.cpu_gen = 4;
	config.fpu = 1;
	config.width = FB_W;
	config.height = FB_H;
	config.redirector = 1;
	/* -sdboot: the firmware's boot=sd, the SD directory is C: */
	extern bool hle_boot_sd;
	extern void netredirect_set_letter(char letter);
	hle_boot_sd = sdboot;
	if (sdboot)
		netredirect_set_letter('C');
	int13_set_images("386", img[0], img[1], sdboot ? NULL : img[2], sdboot ? NULL : img[3]);

	wallclock_init();		/* (the Mac's clock) */
	pc = pc_new(redraw, poll, NULL, (u8 *)fb, &config);
	if (!pc) {
		fprintf(stderr, "pc_new failed\n");
		return false;
	}
	dosrt_psram_init();
	pc->paused = 0;
	pc->pcspk_enabled = 1;
	pc->adlib_enabled = 1;
	pc->sb16_enabled = 1;
	pc->tandy_enabled = 0;
	pc->covox_enabled = 0;
	pc->mpu401_enabled = 0;
	pc->dss_enabled = 0;
	pc->mouse_enabled = 1;
	return true;
}
