/*
 * frank-dos: the renderers' lines of VGA memory when its top is in PSRAM
 * (GFX_SPLIT, src/gfx_mem.h). The line IRQ (core 1) can't wait for PSRAM:
 * a line read from it there took longer than a line, and the HDMI output
 * lost sync. So the next line's bytes come by DMA while this line is sent:
 * consecutive lines are a stride apart (the last step seen, kept across
 * frames), and a run that reaches into PSRAM is copied into one of two SRAM
 * buffers one line ahead. The copy goes through the cached XIP alias, so it
 * sees what core 0 has just written (the XIP cache writes back). A line not
 * predicted (a jump in the middle of a frame) is read directly, as before.
 */
#include "gfx_mem.h"

#if GFX_SPLIT
#include <string.h>
#include "pico.h"
#include "hardware/dma.h"

#define GF_WORDS 96             /* (the longest run: 81 words of EGA with panning) */

static int gf_dma = -1;
static uint32_t gf_ctrl;
static uint32_t gf_buf[2][GF_WORDS];
static uint32_t gf_off[2], gf_n[2];
static bool gf_ok[2];
static int gf_busy = -1;        /* the buffer the DMA is filling */
static uint32_t gf_last = ~0u, gf_step;

void gfx_fetch_init(void)
{
	if (gf_dma >= 0)
		return;
	gf_dma = dma_claim_unused_channel(false);
	if (gf_dma < 0)
		return;
	dma_channel_config c = dma_channel_get_default_config(gf_dma);
	channel_config_set_transfer_data_size(&c, DMA_SIZE_32);
	channel_config_set_read_increment(&c, true);
	channel_config_set_write_increment(&c, true);
	gf_ctrl = channel_config_get_ctrl_value(&c);
}

/* the DMA of the run [off, off + n) into buffer k: its PSRAM part (the SRAM
 * part, if it begins there, is copied when it's used) */
static void __time_critical_func(gf_start)(int k, uint32_t off, uint32_t n)
{
	gf_ok[k] = false;
	if (gf_dma < 0 || n > sizeof gf_buf[k] || ((off | n) & 3) || off + n > GFX_BYTES ||
	    dma_channel_is_busy((uint)gf_dma))
		return;
	uint32_t lo = off < GFX_LO_BYTES ? GFX_LO_BYTES - off : 0;
	dma_channel_hw_t *ch = dma_channel_hw_addr((uint)gf_dma);
	ch->read_addr = (uintptr_t)(gfx_hi + (off + lo - GFX_LO_BYTES));
	ch->write_addr = (uintptr_t)gf_buf[k] + lo;
	ch->transfer_count = (n - lo) / 4;
	ch->ctrl_trig = gf_ctrl;
	gf_busy = k;
	gf_off[k] = off;
	gf_n[k] = n;
	gf_ok[k] = true;
}

/* the frame's first line, before it's asked for (the line before it is
 * the last of the previous frame: no step leads to it). The longest run,
 * so it serves any renderer's line there. */
void __time_critical_func(gfx_fetch_hint)(uint32_t off)
{
	off &= GFX_BYTES - 1;
	uint32_t n = sizeof gf_buf[0];
	if (off + n > GFX_LO_BYTES && off + n <= GFX_BYTES) {
		int k = gf_busy == 0 ? 1 : 0;
		gf_start(k, off, n);
	}
}

const uint8_t *__time_critical_func(gfx_run)(uint32_t off, uint32_t n, uint8_t *tmp)
{
	off &= GFX_BYTES - 1;
	const uint8_t *r = NULL;
	int k = -1;
	if (off + n <= GFX_LO_BYTES)
		r = gfx_buffer + off;
	else {
		for (int i = 0; i < 2; i++)
			if (gf_ok[i] && gf_off[i] == off && gf_n[i] >= n)
				k = i;
		if (k >= 0) {
			if (gf_busy == k)
				while (dma_channel_is_busy((uint)gf_dma))
					tight_loop_contents();
			if (off < GFX_LO_BYTES)
				memcpy(gf_buf[k], gfx_buffer + off, GFX_LO_BYTES - off);
			r = (const uint8_t *)gf_buf[k];
		} else if (off >= GFX_LO_BYTES && off + n <= GFX_BYTES)
			r = gfx_hi + (off - GFX_LO_BYTES);
		else {
			for (uint32_t i = 0; i < n; i++)
				tmp[i] = *gfx_at((off + i) & (GFX_BYTES - 1));
			r = tmp;
		}
	}
	/* the next line's, if it reaches into PSRAM (a new line: doubled lines
	 * ask for the same one twice) */
	if (off != gf_last) {
		uint32_t d = off - gf_last;
		if (gf_last != ~0u && d - 1 < 4096)
			gf_step = d;
		gf_last = off;
		uint32_t nx = off + gf_step;
		if (gf_step && nx + n > GFX_LO_BYTES && nx + n <= GFX_BYTES)
			gf_start(k == 0 ? 1 : 0, nx, n);
	}
	return r;
}
#endif
