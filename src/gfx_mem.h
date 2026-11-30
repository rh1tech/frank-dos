/*
 * frank-dos: the VGA's 256 KB (gfx_buffer). GFX_SPLIT builds keep the low
 * 192 KB in SRAM and the top 64 KB in PSRAM, under the native arena (main.c
 * takes it off the guest's memory): the SRAM goes to the CPU's overlay (the
 * jit=4 code cache). Below 192 KB: mode 13h, text, three Mode X/Y pages of
 * 320x200 (Wolf3D's and DOS Doom's third page ends at 190.5 KB), font slots
 * 0-5. Above it: a fourth page, 320x240 page flipping, font slots 6-7, the
 * end of a 640x400 VBE screen. Everything that addresses VGA memory by its
 * offset goes through gfx_at(); a renderer's line through gfx_run(), which
 * fetches lines in PSRAM by DMA a line ahead (drivers/vga/gfx_fetch.c):
 * read in the line IRQ itself, they made the HDMI output lose sync.
 */
#ifndef GFX_MEM_H
#define GFX_MEM_H
#include <stdint.h>

#define GFX_BYTES (256u << 10)
#ifndef GFX_SPLIT
#define GFX_SPLIT 0
#endif

#if GFX_SPLIT
#define GFX_LO_BYTES (192u << 10)       /* (three Mode X/Y pages of 320x200 end at 190.5 KB) */
#define GFX_HI_BYTES (GFX_BYTES - GFX_LO_BYTES)
/* (PSRAM: 8 MB - the native arena's 256 KB - these 64 KB; main.c checks it) */
#define GFX_HI_ADDR 0x117B0000u
extern uint8_t gfx_buffer[GFX_LO_BYTES];
#define gfx_hi ((uint8_t *)GFX_HI_ADDR)

/* [a, a + n) all in SRAM or all in PSRAM */
#define GFX_ONE_PIECE(a, n) ((a) >= GFX_LO_BYTES || (a) + (n) <= GFX_LO_BYTES)

/* the byte at offset off (below GFX_BYTES) */
static inline __attribute__((always_inline)) uint8_t *gfx_at(uint32_t off)
{
	return off < GFX_LO_BYTES ? gfx_buffer + off : gfx_hi + (off - GFX_LO_BYTES);
}

/* n bytes from offset off, wrapping at 256 KB, for a renderer's line (the
 * scanout's line IRQ, core 1): where they are, or a copy. Lines reaching
 * into PSRAM are fetched by DMA a line ahead (drivers/vga/gfx_fetch.c):
 * read from PSRAM in the IRQ itself, a line of them took too long and the
 * HDMI output lost sync. tmp: n bytes for a copy. */
const uint8_t *gfx_run(uint32_t off, uint32_t n, uint8_t *tmp);
void gfx_fetch_init(void);      /* (the renderer's init: a DMA channel) */
void gfx_fetch_hint(uint32_t off);      /* (vblank: the next frame starts at off) */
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
static inline void gfx_fetch_init(void) {}
static inline void gfx_fetch_hint(uint32_t off) { (void)off; }
#endif

#endif
