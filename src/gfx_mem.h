/*
 * frank-dos: the VGA's 256 KB (gfx_buffer). GFX_SPLIT builds keep the low
 * 193 KB in SRAM and the rest in PSRAM, under the native arena (main.c
 * takes 64 KB for it off the guest's memory): the SRAM goes to the CPU's
 * overlay (the jit=4 code cache). Below 193 KB: mode 13h, text, three Mode
 * X/Y pages of 320x200 (DOS Doom's third page, at 8000h, ends at 190.5 KB;
 * Wolf3D's, at 8200h (its pages are 80x208 bytes apart), at 192.5 KB: at
 * 192 KB its last line and a half came from PSRAM and that line blinked),
 * font slots 0-5. Above it: a fourth page, 320x240 page flipping, font
 * slots 6-7, the end of a 640x400 VBE screen: shown, those lines are slow
 * (gfx_run).
 * Everything that addresses VGA memory by its offset goes through gfx_at();
 * a renderer's line through gfx_run().
 */
#ifndef GFX_MEM_H
#define GFX_MEM_H
#include <stdint.h>

#define GFX_BYTES (256u << 10)
#ifndef GFX_SPLIT
#define GFX_SPLIT 0
#endif

#if GFX_SPLIT
#define GFX_LO_BYTES (193u << 10)       /* (Wolf3D's third Mode Y page ends at 192.5 KB) */
#define GFX_HI_BYTES (64u << 10)        /* (the PSRAM part's room; it uses GFX_BYTES - GFX_LO_BYTES of it) */
/* (the top of the 8 MB of PSRAM; main.c checks it) */
#define GFX_HI_ADDR 0x117F0000u
extern uint8_t gfx_buffer[GFX_LO_BYTES];
#define gfx_hi ((uint8_t *)GFX_HI_ADDR)

/* The SRAM past 64 KB is lent to the translator (tcore/tc_arena.c) while the VGA
 * is in a mode that can't reach it: chain 4 (mode 13h), its window at
 * A0000h, no VBE bank. gfx_reclaim (set while it is lent) takes it back,
 * zeroed; the VGA calls it when a register write ends that. */
#define GFX_LEND_FROM (64u << 10)
extern void (*gfx_reclaim)(void);
extern void (*gfx_offer)(void);         /* (the translator's: the memory has been free for a while) */
bool vga_high_free(void);

/* What is in SRAM now: GFX_LO_BYTES of it, or less while the rest is lent to
 * src/tcore (jit=5), which can't give it back at once when a trace runs there:
 * until then that part is in PSRAM too, in one piece with gfx_hi, before it */
#if TCORE_ENABLE
extern volatile uint32_t gfx_near;
#else
#define gfx_near GFX_LO_BYTES
#endif
#define GFX_LENT_BYTES (GFX_LO_BYTES - GFX_LEND_FROM)

/* [a, a + n) all in SRAM or all in PSRAM */
#define GFX_ONE_PIECE(a, n) ((a) >= gfx_near || (a) + (n) <= gfx_near)

/* the byte at offset off (below GFX_BYTES) */
static inline __attribute__((always_inline)) uint8_t *gfx_at(uint32_t off)
{
	return off < gfx_near ? gfx_buffer + off : gfx_hi - GFX_LO_BYTES + off;
}

/* n bytes from offset off, wrapping at 256 KB: where they are, or a copy
 * in tmp (n of its bytes) when they aren't in one piece. A line from the
 * PSRAM part is slow for the scanout's line IRQ (a page of them lost the
 * HDMI sync; a DMA or XIP-stream prefetch did too: core 0 keeps the QSPI
 * busy), so what's displayed must stay below GFX_LO_BYTES. */
static inline __attribute__((always_inline)) const uint8_t *gfx_run(uint32_t off, uint32_t n, uint8_t *tmp)
{
	off &= GFX_BYTES - 1;
	if (off + n <= gfx_near)
		return gfx_buffer + off;
	if (off >= gfx_near && off + n <= GFX_BYTES)
		return gfx_hi - GFX_LO_BYTES + off;
	for (uint32_t i = 0; i < n; i++)
		tmp[i] = *gfx_at((off + i) & (GFX_BYTES - 1));
	return tmp;
}
#else
extern uint8_t gfx_buffer[GFX_BYTES];
#define GFX_ONE_PIECE(a, n) 1
static inline __attribute__((always_inline)) uint8_t *gfx_at(uint32_t off)
{
	return gfx_buffer + off;
}
static inline __attribute__((always_inline)) const uint8_t *gfx_run(uint32_t off, uint32_t n, uint8_t *tmp)
{
	(void)n;
	(void)tmp;
	return gfx_buffer + off;
}

#endif

#endif
