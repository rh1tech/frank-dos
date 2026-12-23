/*
 * FRANK DOS's sidecar engine: the host runner without a window, for the
 * sidecar app (sidecar/), which runs itself again as this. The arguments
 * are the runner's (main.c); what a window and a loudspeaker would get goes
 * to stdout in packets, the commands come on stdin as lines (machine.c's).
 *
 * A packet: a type byte, its length (32 bits, little endian), the bytes.
 *   F  a picture: width, height (16 bits each), RGB565 pixels
 *   A  sound: 16-bit stereo at 44.1 kHz
 *   S  status, twice a second: blocks (32 bits), million guest instructions
 *      a second x 10 (32 bits), the recorded program's name (empty: it
 *      isn't running)
 * What the runner prints (the kernel's messages, "frk: wrote ...") goes to
 * stderr.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */
#include "machine.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#include "autotype.h"
#include "fdos/dosrt.h"
#include "frk.h"
#include "hle/boot.h"
#include "pico/time.h"

const char *frk_host_status(unsigned *blocks);

static volatile int fb_dirty = 1, done;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static void redraw(void *opaque, int x, int y, int w, int h)
{
	(void)opaque; (void)x; (void)y; (void)w; (void)h;
	fb_dirty = 1;
}

/* ---- stdin, read by a thread: a pipe has no portable non-blocking read ------ */
#define LINES 64
static char lines[LINES][1024];
static unsigned line_in, line_out;

static void *reader(void *arg)
{
	char buf[1024];
	(void)arg;
	while (fgets(buf, sizeof buf, stdin)) {
		for (;;) {
			pthread_mutex_lock(&lock);
			const bool room = line_in - line_out < LINES;
			if (room)
				strcpy(lines[line_in++ % LINES], buf);
			pthread_mutex_unlock(&lock);
			if (room)
				break;
			sleep_us(2000);
		}
	}
	done = 1;               /* (the app is gone) */
	return NULL;
}

static void commands(void)
{
	char buf[1024];
	for (;;) {
		pthread_mutex_lock(&lock);
		const bool any = line_out != line_in;
		if (any)
			strcpy(buf, lines[line_out++ % LINES]);
		pthread_mutex_unlock(&lock);
		if (!any)
			return;
		console_line(buf);
	}
}

/* ---- stdout, written by another: a slow app doesn't hold the machine up ----- */
#define RATE SOUND_FREQUENCY
#define RING 32768u
static int16_t ring[RING][2];
static volatile unsigned ring_in, ring_out;
static volatile unsigned st_blocks, st_mips;
static char st_name[16];
static FILE *out;

static void packet(char type, const void *a, uint32_t na, const void *b, uint32_t nb)
{
	const uint32_t n = na + nb;
	const uint8_t h[5] = { (uint8_t)type, (uint8_t)n, (uint8_t)(n >> 8), (uint8_t)(n >> 16), (uint8_t)(n >> 24) };
	if (fwrite(h, 1, 5, out) != 5 || fwrite(a, 1, na, out) != na || (nb && fwrite(b, 1, nb, out) != nb))
		done = 1;
}

static void send_picture(void)
{
	static uint16_t px[FB_W * FB_H];
	const uint16_t size[2] = { FB_W, FB_H };
	fb_dirty = 0;
	for (unsigned i = 0; i < FB_W * FB_H; i++) {
		const uint32_t c = fb[i];
		px[i] = (uint16_t)((c >> 8 & 0xf800) | (c >> 5 & 0x07e0) | (c >> 3 & 0x001f));
	}
	packet('F', size, 4, px, sizeof px);
}

static void *writer(void *arg)
{
	unsigned n = 0;
	(void)arg;
	while (!done) {
		sleep_us(33000);
		if (fb_dirty)
			send_picture();
		while (ring_out != ring_in) {
			const unsigned at = ring_out % RING, have = ring_in - ring_out;
			const unsigned k = have < RING - at ? have : RING - at;
			packet('A', ring[at], k * 4, NULL, 0);
			ring_out += k;
		}
		if (++n % 15 == 0) {
			const uint32_t s[2] = { st_blocks, st_mips };
			pthread_mutex_lock(&lock);
			char name[16];
			strcpy(name, st_name);
			pthread_mutex_unlock(&lock);
			packet('S', s, 8, name, (uint32_t)strlen(name));
		}
		fflush(out);
	}
	return NULL;
}

int frank_engine_main(int argc, char **argv)
{
	const char *img[4] = { NULL, NULL, NULL, NULL };
	double quit_s = 0;
	int sdboot = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-sd") && i + 1 < argc) host_sd_root = argv[++i];
		else if (!strcmp(argv[i], "-hda") && i + 1 < argc) img[2] = argv[++i];
		else if (!strcmp(argv[i], "-hdb") && i + 1 < argc) img[3] = argv[++i];
		else if (!strcmp(argv[i], "-sdboot")) sdboot = 1;
		else if (!strcmp(argv[i], "-quitat") && i + 1 < argc) quit_s = atof(argv[++i]);
		else if (!strcmp(argv[i], "-frk") && i + 1 < argc) frk_rec_dir = argv[++i];
		else if (!strcmp(argv[i], "-frkonly") && i + 1 < argc) frk_rec_only = argv[++i];
		else if (!strcmp(argv[i], "-frkcheck")) frk_check_on = true;
		else {
			fprintf(stderr, "engine: %s?\n", argv[i]);
			return 2;
		}
	}
	host_faults();
	/* stdout is the packets'; whatever prints goes to stderr */
	fflush(stdout);
	const int fd = dup(1);
	dup2(2, 1);
#ifdef _WIN32
	_setmode(fd, _O_BINARY);
#endif
	out = fdopen(fd, "wb");
	setvbuf(out, NULL, _IOFBF, 1 << 16);
	setvbuf(stdout, NULL, _IONBF, 0);

	extern bool fc_bypass;
	fc_bypass = !frk_wanted();
	if (!machine_start(img, sdboot, redraw))
		return 1;
	hle_boot(pc);

	pthread_t rd, wr;
	pthread_create(&rd, NULL, reader, NULL);
	pthread_create(&wr, NULL, writer, NULL);

	const uint64_t t0 = time_us_64();
	uint64_t mixed = 0, last = 0, t_st = t0;
	long c_st = pc->cpu->cycle;
	while (!quit && !done) {
		autotype_tick();
		if (hle_cpu_running) {
			for (int i = 0; i < 10; i++) {
				if (!(dosrt_active() && pc->cpu->native_done))
					pc_step(pc);
				dosrt_after_batch();
			}
		} else {
			pc_vga_step(pc);
			sleep_us(500);
		}
		host_timers_run();
		if (pc->reset_request) {
			pc->reset_request = 0;
			hle_boot(pc);
		}
		if (pc->shutdown_state || frk_written)
			break;

		const uint64_t now = time_us_64();
		/* the sound's clock runs whether it is heard or not: the Sound
		 * Blaster's DMA is behind it */
		const uint64_t due = (now - t0) * RATE / 1000000;
		if (due - mixed > RATE / 4)
			mixed = due - RATE / 4;         /* (held up: a debugger, a sleeping laptop) */
		for (; mixed < due; mixed++) {
			int16_t l, r;
			mix_one(&l, &r);
			if (ring_in - ring_out < RING) {
				ring[ring_in % RING][0] = l;
				ring[ring_in % RING][1] = r;
				ring_in++;
			}
		}
		if (now - last < 4000)
			continue;
		last = now;
		commands();
		if (now - t_st >= 500000) {
			unsigned blocks;
			const char *name = frk_host_status(&blocks);
			st_blocks = blocks;
			st_mips = (unsigned)((uint64_t)(pc->cpu->cycle - c_st) * 10 / (now - t_st));
			c_st = pc->cpu->cycle;
			t_st = now;
			pthread_mutex_lock(&lock);
			snprintf(st_name, sizeof st_name, "%s", name ? name : "");
			pthread_mutex_unlock(&lock);
		}
		if (quit_s > 0 && now - t0 >= (uint64_t)(quit_s * 1e6))
			break;
	}
	frk_host_finish();
	done = 1;
	pthread_join(wr, NULL);
	fflush(stderr);
	_exit(0);               /* (the reader still waits on stdin) */
}
