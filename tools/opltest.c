/*
 * The OPL2 synth's samples (src/emu8950), hashed: random notes and patches,
 * 16 and 1..64 samples a call. slot_render.cpp was rewritten for core 1's
 * SRAM; EXPECT is what the renderer before it (pico-emu8950's) gave.
 *
 *     sh tools/opltest.sh
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "emu8950.h"
#ifndef EXPECT
#define EXPECT 0x6d2457058195339fu
#endif

static uint32_t rs;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }

int main(int argc, char **argv)
{
	uint64_t h = 0xcbf29ce484222325u;
	unsigned long heard = 0, total = 0;
	for (uint32_t seed = 1; seed <= 200; seed++) {
		static const uint8_t slots[18] = { 0, 1, 2, 3, 4, 5, 8, 9, 10, 11, 12, 13, 16, 17, 18, 19, 20, 21 };
		static int32_t buf[64];
		OPL *o = OPL_new(3579552, 49716);
		OPL_reset(o);
		rs = seed * 2654435761u;
		OPL_writeReg(o, 1, 0x20);
		for (int i = 0; i < 4000; i++) {
			for (unsigned k = i ? rnd() % 4 : 60; k--;) {
				const unsigned sl = slots[rnd() % 18], ch = rnd() % 9;
				unsigned v = rnd() & 0xff;
				switch (rnd() % 8) {
				case 0: OPL_writeReg(o, 0x20 + sl, v); break;
				case 1: OPL_writeReg(o, 0x40 + sl, rnd() & 1 ? v : v & 0xcf); break;
				case 2: OPL_writeReg(o, 0x60 + sl, v); break;
				case 3: OPL_writeReg(o, 0x80 + sl, v); break;
				case 4: OPL_writeReg(o, 0xe0 + sl, v & 3); break;
				case 5: OPL_writeReg(o, 0xc0 + ch, v & 15); break;
				case 6: OPL_writeReg(o, 0xa0 + ch, v); break;
				default: OPL_writeReg(o, 0xb0 + ch, v & 0x3f); break;
				}
				if (!(rnd() % 64))
					OPL_writeReg(o, 0xbd, v & 0xc0);
			}
			const unsigned n = seed & 1 ? 16 : 1 + rnd() % 64;
			OPL_calc_buffer_linear(o, buf, n);
			for (unsigned j = 0; j < n; j++, total++) {
				h = (h ^ (uint32_t)buf[j]) * 0x100000001b3u;
				heard += buf[j] != 0;
			}
		}
	}
	printf("opltest: %016llx, %lu samples, %lu of them not 0: %s\n", (unsigned long long)h, total, heard,
	       h == EXPECT ? "ok" : "DIFFERENT");
	return h != EXPECT;
}
