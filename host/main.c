/*
 * FRANK DOS on the host: the firmware's machine (CPU core, devices, native
 * BIOS, native FreeDOS kernel) in an SDL window, for debugging DOS without
 * the board.
 *
 *   frankdos-host [-sd DIR] [-hda IMG] [-hdb IMG] [-fda IMG] [-fdb IMG] [-sdboot]
 *                 [-type TEXT] [-typeat SECONDS] [-shot FILE.ppm SECONDS] [-headless]
 *                 [-quitat SECONDS] [-frk DIR] [-frkonly NAME] [-frkcheck]
 *
 * -frk DIR: each program DOS loads is run by the second core (src/fcore)
 * and its blocks translated to Thumb-2 as the board's jit=4 would; when it
 * ends (or at "frk", or on quitting) they go to DIR/NAME.FRK, the sidecar
 * to copy next to NAME.EXE on the card (src/xjit/xj_frk.inc). -frkonly
 * NAME: that program's only, and the runner quits once it is written. -frkcheck: a program's NAME.FRK next to it is
 * read as the board would, and each block made now compared with it.
 *
 * DIR stands in for the SD card (default ./sd); the images are under DIR/386,
 * as on a card set up for frank-386. stdin takes the firmware's console
 * commands without the ~C ...~ wrapping: "type TEXT" (\r is Enter, {N} a raw
 * keycode), "screen", "regs", "shot FILE.ppm", "snap FILE" (the guest, for
 * tools/cpubench's replay on the M33), "quit".
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */
#include <SDL.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "machine.h"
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

static volatile int fb_dirty;

static void redraw(void *opaque, int x, int y, int w, int h)
{
	(void)opaque; (void)x; (void)y; (void)w; (void)h;
	fb_dirty = 1;
}

static void audio_cb(void *user, Uint8 *stream, int len)
{
	(void)user;
	int16_t *s = (int16_t *)stream;
	for (int i = 0; i < len / 4; i++)
		mix_one(&s[2 * i], &s[2 * i + 1]);
}

/* ---- keyboard: SDL scancodes to the Linux key codes ps2_put_keycode takes --- */
static int sdl_to_linux(SDL_Scancode sc)
{
	switch (sc) {
	case SDL_SCANCODE_ESCAPE: return 1;
	case SDL_SCANCODE_1: return 2; case SDL_SCANCODE_2: return 3; case SDL_SCANCODE_3: return 4;
	case SDL_SCANCODE_4: return 5; case SDL_SCANCODE_5: return 6; case SDL_SCANCODE_6: return 7;
	case SDL_SCANCODE_7: return 8; case SDL_SCANCODE_8: return 9; case SDL_SCANCODE_9: return 10;
	case SDL_SCANCODE_0: return 11; case SDL_SCANCODE_MINUS: return 12; case SDL_SCANCODE_EQUALS: return 13;
	case SDL_SCANCODE_BACKSPACE: return 14; case SDL_SCANCODE_TAB: return 15;
	case SDL_SCANCODE_Q: return 16; case SDL_SCANCODE_W: return 17; case SDL_SCANCODE_E: return 18;
	case SDL_SCANCODE_R: return 19; case SDL_SCANCODE_T: return 20; case SDL_SCANCODE_Y: return 21;
	case SDL_SCANCODE_U: return 22; case SDL_SCANCODE_I: return 23; case SDL_SCANCODE_O: return 24;
	case SDL_SCANCODE_P: return 25; case SDL_SCANCODE_LEFTBRACKET: return 26; case SDL_SCANCODE_RIGHTBRACKET: return 27;
	case SDL_SCANCODE_RETURN: return 28; case SDL_SCANCODE_LCTRL: return 29;
	case SDL_SCANCODE_A: return 30; case SDL_SCANCODE_S: return 31; case SDL_SCANCODE_D: return 32;
	case SDL_SCANCODE_F: return 33; case SDL_SCANCODE_G: return 34; case SDL_SCANCODE_H: return 35;
	case SDL_SCANCODE_J: return 36; case SDL_SCANCODE_K: return 37; case SDL_SCANCODE_L: return 38;
	case SDL_SCANCODE_SEMICOLON: return 39; case SDL_SCANCODE_APOSTROPHE: return 40; case SDL_SCANCODE_GRAVE: return 41;
	case SDL_SCANCODE_LSHIFT: return 42; case SDL_SCANCODE_BACKSLASH: return 43;
	case SDL_SCANCODE_Z: return 44; case SDL_SCANCODE_X: return 45; case SDL_SCANCODE_C: return 46;
	case SDL_SCANCODE_V: return 47; case SDL_SCANCODE_B: return 48; case SDL_SCANCODE_N: return 49;
	case SDL_SCANCODE_M: return 50; case SDL_SCANCODE_COMMA: return 51; case SDL_SCANCODE_PERIOD: return 52;
	case SDL_SCANCODE_SLASH: return 53; case SDL_SCANCODE_RSHIFT: return 54; case SDL_SCANCODE_KP_MULTIPLY: return 55;
	case SDL_SCANCODE_LALT: return 56; case SDL_SCANCODE_SPACE: return 57; case SDL_SCANCODE_CAPSLOCK: return 58;
	case SDL_SCANCODE_F1: return 59; case SDL_SCANCODE_F2: return 60; case SDL_SCANCODE_F3: return 61;
	case SDL_SCANCODE_F4: return 62; case SDL_SCANCODE_F5: return 63; case SDL_SCANCODE_F6: return 64;
	case SDL_SCANCODE_F7: return 65; case SDL_SCANCODE_F8: return 66; case SDL_SCANCODE_F9: return 67;
	case SDL_SCANCODE_F10: return 68; case SDL_SCANCODE_NUMLOCKCLEAR: return 69; case SDL_SCANCODE_SCROLLLOCK: return 70;
	case SDL_SCANCODE_KP_7: return 71; case SDL_SCANCODE_KP_8: return 72; case SDL_SCANCODE_KP_9: return 73;
	case SDL_SCANCODE_KP_MINUS: return 74; case SDL_SCANCODE_KP_4: return 75; case SDL_SCANCODE_KP_5: return 76;
	case SDL_SCANCODE_KP_6: return 77; case SDL_SCANCODE_KP_PLUS: return 78; case SDL_SCANCODE_KP_1: return 79;
	case SDL_SCANCODE_KP_2: return 80; case SDL_SCANCODE_KP_3: return 81; case SDL_SCANCODE_KP_0: return 82;
	case SDL_SCANCODE_KP_PERIOD: return 83; case SDL_SCANCODE_F11: return 87; case SDL_SCANCODE_F12: return 88;
	case SDL_SCANCODE_KP_ENTER: return 96; case SDL_SCANCODE_RCTRL: return 97; case SDL_SCANCODE_KP_DIVIDE: return 98;
	case SDL_SCANCODE_PRINTSCREEN: return 99; case SDL_SCANCODE_RALT: return 100;
	case SDL_SCANCODE_HOME: return 102; case SDL_SCANCODE_UP: return 103; case SDL_SCANCODE_PAGEUP: return 104;
	case SDL_SCANCODE_LEFT: return 105; case SDL_SCANCODE_RIGHT: return 106; case SDL_SCANCODE_END: return 107;
	case SDL_SCANCODE_DOWN: return 108; case SDL_SCANCODE_PAGEDOWN: return 109; case SDL_SCANCODE_INSERT: return 110;
	case SDL_SCANCODE_DELETE: return 111; case SDL_SCANCODE_PAUSE: return 119;
	default: return 0;
	}
}

int main(int argc, char **argv)
{
	const char *img[4] = { NULL, NULL, NULL, NULL };    /* fda fdb hda hdb */
	const char *type = NULL, *shot = NULL;
	double shot_s = 0, type_s = 0, quit_s = 0;
	int headless = 0, sdboot = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-sd") && i + 1 < argc) host_sd_root = argv[++i];
		else if (!strcmp(argv[i], "-fda") && i + 1 < argc) img[0] = argv[++i];
		else if (!strcmp(argv[i], "-fdb") && i + 1 < argc) img[1] = argv[++i];
		else if (!strcmp(argv[i], "-hda") && i + 1 < argc) img[2] = argv[++i];
		else if (!strcmp(argv[i], "-hdb") && i + 1 < argc) img[3] = argv[++i];
		else if (!strcmp(argv[i], "-type") && i + 1 < argc) type = argv[++i];
		else if (!strcmp(argv[i], "-typeat") && i + 1 < argc) type_s = atof(argv[++i]);
		else if (!strcmp(argv[i], "-shot") && i + 2 < argc) { shot = argv[++i]; shot_s = atof(argv[++i]); }
		else if (!strcmp(argv[i], "-headless")) headless = 1;
		else if (!strcmp(argv[i], "-sdboot")) sdboot = 1;
		else if (!strcmp(argv[i], "-quitat") && i + 1 < argc) quit_s = atof(argv[++i]);
		else if (!strcmp(argv[i], "-frk") && i + 1 < argc) frk_rec_dir = argv[++i];
		else if (!strcmp(argv[i], "-frkonly") && i + 1 < argc) frk_rec_only = argv[++i];
		else if (!strcmp(argv[i], "-frkcheck")) frk_check_on = true;
		else {
			fprintf(stderr, "usage: %s [-sd DIR] [-hda IMG] [-hdb IMG] [-fda IMG] [-fdb IMG]"
				" [-type TEXT] [-typeat SECONDS] [-shot FILE.ppm SECONDS] [-headless]"
				" [-quitat SECONDS] [-frk DIR] [-frkonly NAME] [-frkcheck]\n", argv[0]);
			return 2;
		}
	}
	/* (sidecars: the second core runs, the translator makes blocks beside it) */
	extern bool fc_bypass;
	fc_bypass = !frk_wanted();
	host_faults();
	setvbuf(stdout, NULL, _IOLBF, 0);
	fcntl(0, F_SETFL, fcntl(0, F_GETFL) | O_NONBLOCK);

	SDL_Window *win = NULL;
	SDL_Renderer *ren = NULL;
	SDL_Texture *tex = NULL;
	if (SDL_Init(headless ? SDL_INIT_AUDIO : SDL_INIT_VIDEO | SDL_INIT_AUDIO) != 0) {
		fprintf(stderr, "SDL: %s\n", SDL_GetError());
		return 1;
	}
	if (!headless) {
		win = SDL_CreateWindow("FRANK DOS (host)", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
				       FB_W * 2, FB_H * 2, SDL_WINDOW_RESIZABLE);
		ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_PRESENTVSYNC);
		SDL_RenderSetLogicalSize(ren, FB_W, FB_H);
		tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, FB_W, FB_H);
	}

	if (!machine_start(img, sdboot, redraw))
		return 1;

	SDL_AudioSpec want = { 0 }, have;
	want.freq = SOUND_FREQUENCY;
	want.format = AUDIO_S16SYS;
	want.channels = 2;
	want.samples = 512;
	want.callback = audio_cb;
	SDL_AudioDeviceID audio = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
	if (audio)
		SDL_PauseAudioDevice(audio, 0);

	hle_boot(pc);

	uint64_t t0 = time_us_64(), last_present = 0;
	while (!quit) {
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
		if (pc->shutdown_state)
			break;

		uint64_t now = time_us_64();
		if (now - last_present < 16000)
			continue;
		last_present = now;
		console_poll();
		if (type && now - t0 >= (uint64_t)(type_s * 1e6)) {
			type_text(type);
			type = NULL;
		}
		if ((quit_s > 0 && now - t0 >= (uint64_t)(quit_s * 1e6)) || frk_written)
			break;
		if (shot && now - t0 >= (uint64_t)(shot_s * 1e6)) {
			save_ppm(shot);
			printf("shot: %s\n", shot);
			shot = NULL;
			if (headless)
				break;
		}
		if (headless)
			continue;
		SDL_Event e;
		while (SDL_PollEvent(&e)) {
			if (e.type == SDL_QUIT)
				quit = 1;
			else if (e.type == SDL_MOUSEMOTION || e.type == SDL_MOUSEBUTTONDOWN || e.type == SDL_MOUSEBUTTONUP) {
				uint32_t st = SDL_GetMouseState(NULL, NULL);
				int b = (st & SDL_BUTTON_LMASK ? 1 : 0) | (st & SDL_BUTTON_RMASK ? 2 : 0) | (st & SDL_BUTTON_MMASK ? 4 : 0);
				int dx = e.type == SDL_MOUSEMOTION ? e.motion.xrel : 0;
				int dy = e.type == SDL_MOUSEMOTION ? e.motion.yrel : 0;
				ps2_mouse_event(pc->mouse, dx, dy, 0, b);      /* (screen Y: it flips it) */
			}
			else if ((e.type == SDL_KEYDOWN || e.type == SDL_KEYUP) && !e.key.repeat) {
				int k = sdl_to_linux(e.key.keysym.scancode);
				if (k)
					ps2_put_keycode(pc->kbd, e.type == SDL_KEYDOWN, k);
			}
		}
		if (fb_dirty) {
			fb_dirty = 0;
			SDL_UpdateTexture(tex, NULL, fb, FB_W * 4);
		}
		SDL_RenderClear(ren);
		SDL_RenderCopy(ren, tex, NULL, NULL);
		SDL_RenderPresent(ren);
	}
	frk_host_finish();
	if (audio)
		SDL_CloseAudioDevice(audio);
	SDL_Quit();
	return 0;
}
