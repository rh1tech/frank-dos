/*
 * xjit's decoder (src/xjit/xj_decode.h): random instructions, one line
 * each (mode, bytes, length, unknown); tools/xjtest/xj_decode_check.py
 * compares the lengths with capstone's.
 */
#include <stdio.h>
#include "xjit/xj_decode.h"

static uint32_t rs = 777;
static uint32_t rnd(void)
{
	rs ^= rs << 13;
	rs ^= rs >> 17;
	rs ^= rs << 5;
	return rs;
}

int main(void)
{
	static const uint8_t pfx[] = { 0x66, 0x67, 0x26, 0x2e, 0x36, 0x3e, 0x64, 0x65, 0xf2, 0xf3 };
	for (int n = 0; n < 200000; n++) {
		uint8_t b[16];
		for (int i = 0; i < 16; i++)
			b[i] = rnd();
		int k = 0;
		int np = rnd() % 4 == 0 ? 1 + rnd() % 3 : 0;
		for (int i = 0; i < np; i++)
			b[k++] = pfx[rnd() % sizeof pfx];
		if (rnd() % 5 == 0)
			b[k++] = 0x0f;
		(void)k;
		bool code32 = rnd() & 1;
		xj_insn d;
		xj_decode(&d, b, code32);
		printf("%d ", code32 ? 32 : 16);
		for (int i = 0; i < 16; i++)
			printf("%02x", b[i]);
		printf(" %d %d %03x\n", d.len, d.unknown, d.op);
	}
	return 0;
}
