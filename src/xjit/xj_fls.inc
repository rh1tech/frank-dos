/*
 * frank-dos — xjit: a sidecar in the board's flash. Included by xj_frk.inc.
 *
 * A big program's sidecar doesn't fit the store in PSRAM, and a program
 * that wants all the memory (Duke Nukem 3D: 6.8 MB) leaves next to none
 * for one. So the first time such a program starts, its sidecar is copied
 * from the card to the flash past the firmware, the hottest FLS_MAX bytes
 * of it, and used from there from then on: the pinned blocks are put in
 * the code cache from it, and the others go to the store in PSRAM as they
 * become hot, one after the other, and run there (xj_far.inc); once it is
 * full everything goes and starts again. Half of the store at most is the
 * run-time store's (xj_l2.inc), for the code the sidecar lacks: a sidecar
 * of more than half the store is used from the flash for that alone.
 *
 * A slot starts at a multiple of FLS_STEP past the firmware: its header's
 * sector (written last: a copy cut short isn't one), then each on a sector
 * of its own the records, the hash (a byte of tag an entry, then the
 * block's number, 16 bits), the bitmap of the blocks that can't be used,
 * and the data, for the PSP in the header (its relocated words done).
 * A new one goes after the newest, or at the start again. The top 512 KB
 * are left alone: frank-kickstart's.
 */
#define FLS_STEP 65536u
#define FLS_MAX  (2u << 20)
#define FLS_TOP  (512u << 10)
#define FLS_MAGIC 0x32534c46u           /* "FLS2" */
struct fls_hdr {
	uint32_t magic, seq, bytes;     /* (the whole slot's) */
	struct frk_hdr h;               /* the sidecar's own */
	uint32_t fsize;
	uint32_t n, hsize, psp;
	uint32_t recs, tags, idx, dead, data;   /* (from the slot's start) */
	uint32_t sum;
};
static const uint8_t *fls_tags;
static const uint16_t *fls_idx;
uint32_t frk_stat_refill;               /* (the store full: all of it went) */
static uint32_t fls_ms;
static uint8_t *fls_end;                /* (of the blocks' part of the store) */
static uint32_t fls_ring;               /* (the run-time store's after it; 0: none) */

static uint32_t fls_sum(const struct fls_hdr *f)
{
	const uint8_t *p = (const uint8_t *)f;
	uint32_t s = 2166136261u;
	for (unsigned i = 0; i < offsetof(struct fls_hdr, sum); i++)
		s = (s ^ p[i]) * 16777619u;
	return s;
}

static const struct fls_hdr *fls_at(uint32_t off)
{
	const struct fls_hdr *f = (const struct fls_hdr *)(uintptr_t)(XIP_BASE + off);
	return f->magic == FLS_MAGIC && f->sum == fls_sum(f) ? f : NULL;
}

static void fls_area(uint32_t *from, uint32_t *to)
{
	/* (__flash_binary_end, the SDK's idea of it, comes before the CPU's
	 * overlays: boards/memmap_frankdos.ld's FLASH_HI) */
	extern char __ovl_xj_lma[], __ovl_xj_size[];
	uint32_t a = frank_flash_free_offset(), end = a + frank_flash_free_size();
	const uint32_t hi = (uint32_t)(uintptr_t)__ovl_xj_lma + (uint32_t)(uintptr_t)__ovl_xj_size - XIP_BASE;
	if (a && a < hi)
		a = hi;
	if (end > frank_flash_size() - FLS_TOP)
		end = frank_flash_size() - FLS_TOP;
	*from = (a + FLS_STEP - 1) & ~(FLS_STEP - 1);
	*to = a && end > *from ? end & ~(FLS_STEP - 1) : *from;
}

static inline uint8_t fls_tagof(uint32_t lin)
{
	return (uint8_t)(1 + ((lin * 2654435761u) >> 24) % 255);        /* (0: a free entry) */
}

/* fn(arg) on a stack in SRAM: DOS runs on one in PSRAM (fdos/dosrt.c),
 * which can't be read while the flash is written */
static void __attribute__((naked, noinline)) fls_on_sram(void (*fn)(void *), void *arg, void *top)
{
	(void)fn; (void)arg; (void)top;
	__asm volatile ("push {r4, r5, r6, lr}\n"
			"mov r4, sp\n"
			"mrs r5, msplim\n"
			"mov r3, r0\n"
			"mov r0, r1\n"
			"movs r1, #0\n"
			"msr msplim, r1\n"
			"mov sp, r2\n"
			"blx r3\n"
			"mov sp, r4\n"
			"msr msplim, r5\n"
			"pop {r4, r5, r6, pc}\n");
}
struct fls_wr { uint32_t off; const uint8_t *src; frank_flash_result_t rc; frank_flash_mode_t mode; };
static void fls_wr(void *p)
{
	struct fls_wr *w = p;
	w->rc = frank_flash_write_sector(w->off, w->src, w->mode);
}
#define FLS_STACK 2048u                 /* (after the sector's buffer) */

/* the copy's bar on the DOS screen: the picture goes on while the flash is
 * written, when it's text (frk_quiet, main.c) */
extern void frk_say(const char *s);
extern bool frk_quiet(bool on);
static uint32_t fls_total, fls_done, fls_shown;
#define FLS_BAR 40u
static void fls_bar(uint32_t done)
{
	const uint32_t pc = done >= fls_total ? 100 : (uint32_t)((uint64_t)done * 100 / fls_total);
	if (pc == fls_shown)
		return;
	fls_shown = pc;
	char s[FLS_BAR + 16];
	unsigned n = 0;
	s[n++] = '\r';
	for (unsigned i = 0; i < FLS_BAR; i++)
		s[n++] = (char)(i < pc * FLS_BAR / 100 ? 0xdb : 0xb0);
	snprintf(s + n, sizeof s - n, " %3u%%", (unsigned)pc);
	frk_say(s);
}

/* a sector of n bytes (the rest FFh) from src, in PSRAM */
static bool fls_put(uint32_t off, uint8_t *sram, const void *src, uint32_t n)
{
	memset(sram, 0xff, FRANK_FLASH_SECTOR_SIZE);
	memcpy(sram, src, n);
	const bool quiet = frk_quiet(true);
	struct fls_wr w = { off, sram, FRANK_FLASH_ERR_UNSAFE, quiet ? FRANK_FLASH_CORE1_IDLE : FRANK_FLASH_CORE1_LOCKOUT };
	fls_on_sram(fls_wr, &w, sram + FRANK_FLASH_SECTOR_SIZE + FLS_STACK);
	if (quiet)
		frk_quiet(false);
	fls_bar(fls_done += FRANK_FLASH_SECTOR_SIZE);
	const frank_flash_result_t rc = w.rc;
	if (rc < 0)
		printf("frk: flash at %lx: %s\n", (unsigned long)off, frank_flash_result_text(rc));
	return rc >= 0;
}

static bool fls_puts(uint32_t off, uint8_t *sram, const uint8_t *src, uint32_t n)
{
	for (uint32_t i = 0; i < n; i += FRANK_FLASH_SECTOR_SIZE)
		if (!fls_put(off + i, sram, src + i, n - i < FRANK_FLASH_SECTOR_SIZE ? n - i : FRANK_FLASH_SECTOR_SIZE))
			return false;
	return true;
}

#define FLS_UP(x) (((x) + FRANK_FLASH_SECTOR_SIZE - 1) & ~(FRANK_FLASH_SECTOR_SIZE - 1))
static uint32_t fls_layout(struct fls_hdr *f, uint32_t n, uint32_t data)
{
	f->n = n;
	for (f->hsize = 64; f->hsize * 3 < n * 4; f->hsize *= 2)
		;
	f->recs = FRANK_FLASH_SECTOR_SIZE;
	f->tags = f->recs + FLS_UP(24 * n);
	f->idx = f->tags + FLS_UP(f->hsize);
	f->dead = f->idx + FLS_UP(2 * f->hsize);
	f->data = f->dead + FLS_UP((n + 7) / 8);
	return f->bytes = (f->data + data + FLS_STEP - 1) & ~(FLS_STEP - 1);
}

/* the sidecar h of the card into a slot (NULL: no room, or it failed). The
 * store in PSRAM is free meanwhile */
static const struct fls_hdr *fls_install(const struct frk_hdr *h, uint32_t fsize, uint16_t psp, frk_read_fn rd, void *ctx)
{
	uint32_t from, to;
	fls_area(&from, &to);
	uint32_t seq = 0, off = from;
	for (uint32_t o = from; o < to; o += FLS_STEP) {
		const struct fls_hdr *f = fls_at(o);
		if (f && f->seq > seq) {
			seq = f->seq;
			off = o + f->bytes;
		}
	}
	/* the blocks: as many as the room and the hash's building take */
	const uint32_t room = to - from < FLS_MAX ? to - from : FLS_MAX, batch = 24u << 10;
	struct fls_hdr f = { FLS_MAGIC, seq + 1, 0, *h, fsize, 0, 0, psp, 0, 0, 0, 0, 0, 0 };
	uint32_t lo = 0, hi = h->nblk < 60000 ? h->nblk : 60000, dend = 0;
	struct frk_blk r;
	while (lo < hi) {
		const uint32_t k = (lo + hi + 1) / 2;
		uint32_t d = h->data_bytes;
		if (k < h->nblk) {
			if (rd(ctx, sizeof *h + 24 * k, &r, 24))
				return NULL;
			d = r.data;
		}
		if (d <= h->data_bytes && fls_layout(&f, k, d) <= room &&
		    3 * f.hsize + (k + 7) / 8 + batch + 4096 <= frk_size) {
			lo = k;
			dend = d;
		} else
			hi = k - 1;
	}
	if (lo < 64)
		return NULL;
	fls_layout(&f, lo, dend);
	if (off + f.bytes > to)
		off = from;
	/* (SRAM for a sector and the stack: the code cache's end, as frk_attach
	 * has emptied it. The heap has 2 KB left, and malloc panics) */
	uint8_t *sram = (uint8_t *)(((uintptr_t)xj_code + XJ_CODE_BYTES - FRANK_FLASH_SECTOR_SIZE - FLS_STACK) & ~(uintptr_t)7);
	if (sram < (uint8_t *)xj_stubs_end + 16384)
		return NULL;
	const uint32_t t0 = time_us_32();
	printf("frk: %s: %lu of %lu blocks, %lu KB to the flash at %lx\n", frk_name, (unsigned long)lo,
	       (unsigned long)h->nblk, (unsigned long)(f.bytes / 1024), (unsigned long)off);
	char say[96];
	snprintf(say, sizeof say, "%s: first start, copying %lu KB to the flash (about %lu s)\n", frk_name,
		 (unsigned long)(f.bytes / 1024), (unsigned long)(f.bytes / 62000 + 1));
	frk_say(say);
	/* (the sectors fls_put will get: the header twice) */
	fls_total = 2 * FRANK_FLASH_SECTOR_SIZE + FLS_UP(24 * lo) + FLS_UP(dend) + FLS_UP(f.hsize) + FLS_UP(2 * f.hsize) + FLS_UP((lo + 7) / 8);
	fls_done = 0;
	fls_shown = ~0u;
	fls_bar(0);
	sleep_ms(50);           /* (a frame: the picture's text by now) */
	uint8_t *tags = frk_store, *dead = tags + f.hsize, *buf;
	uint16_t *idx = (uint16_t *)(((uintptr_t)dead + (lo + 7) / 8 + 3) & ~(uintptr_t)3);
	buf = (uint8_t *)(idx + f.hsize);
	const uint32_t cap = (uint32_t)(frk_store + frk_size - buf) & ~3u;
	memset(tags, 0, (size_t)(buf - tags));
	bool ok = fls_put(off, sram, sram, 0);
	/* the records */
	for (uint32_t i = 0; ok && i < 24 * lo; i += FRANK_FLASH_SECTOR_SIZE) {
		uint32_t n = 24 * lo - i < FRANK_FLASH_SECTOR_SIZE ? 24 * lo - i : FRANK_FLASH_SECTOR_SIZE;
		ok = !rd(ctx, sizeof *h + i, buf, n) && fls_put(off + f.recs + i, sram, buf, n);
	}
	/* the data, each block looked at and set for this PSP on the way */
	const struct frk_blk *recs = (const struct frk_blk *)(uintptr_t)(XIP_BASE + off + f.recs);
	const uint16_t delta = (uint16_t)(psp - h->base_seg);
	uint32_t base = 0, have = 0, at = 0;    /* (buf holds [base, base + have) of the data, done up to at) */
	frk_psp = psp;
	frk_stat_moved = 0;
	for (uint32_t k = 0; ok && k < lo;) {
		uint32_t n = dend - (base + have);
		if (n > cap - have)
			n = cap - have;
		ok = n && !rd(ctx, sizeof *h + 24 * h->nblk + base + have, buf + have, n);
		have += n;
		for (; ok && k < lo; k++) {
			r = recs[k];
			const uint32_t z = frk_dsize(&r);
			if (r.data != at || at + z > dend)
				ok = false;     /* (malformed) */
			else if (at + z > base + have) {
				ok = z < cap - FRANK_FLASH_SECTOR_SIZE;
				break;
			} else {
				if (!frk_fit(&r, buf + (at - base), delta))
					dead[k / 8] |= (uint8_t)(1u << (k & 7));
				at += z;
				const uint32_t lin = frk_csbase(&r) + r.eip;
				uint32_t e = (lin * 2654435761u) >> 7 & (f.hsize - 1);
				while (tags[e])
					e = (e + 1) & (f.hsize - 1);
				tags[e] = fls_tagof(lin);
				idx[e] = (uint16_t)k;
			}
		}
		const uint32_t out = k == lo ? at - base : (at - base) & ~(FRANK_FLASH_SECTOR_SIZE - 1);
		ok = ok && fls_puts(off + f.data + base, sram, buf, out);
		memmove(buf, buf + out, have - out);
		base += out;
		have -= out;
	}
	ok = ok && fls_puts(off + f.tags, sram, tags, f.hsize) && fls_puts(off + f.idx, sram, (uint8_t *)idx, 2 * f.hsize) &&
		fls_puts(off + f.dead, sram, dead, (lo + 7) / 8);
	f.sum = fls_sum(&f);
	ok = ok && fls_put(off, sram, &f, sizeof f);
	frk_say("\n");
	xj_drop();              /* (should reading the card have run, and translated, something) */
	fls_ms = (time_us_32() - t0) / 1000;
	printf("frk: %s: %s after %lu ms\n", frk_name, ok ? "in the flash" : "not kept in the flash", (unsigned long)fls_ms);
	return ok ? fls_at(off) : NULL;
}

/* the sidecar h, from its slot, which is made if there is none (false: not
 * used from there) */
static bool fls_load(const struct frk_hdr *h, uint32_t fsize, uint16_t psp, frk_read_fn rd, void *ctx)
{
	uint32_t from, to;
	const struct fls_hdr *f = NULL;
	fls_area(&from, &to);
	for (uint32_t o = from; o < to && !f; o += FLS_STEP) {
		f = fls_at(o);
		if (f && (memcmp(&f->h, h, sizeof *h) || f->fsize != fsize || f->psp != psp || o + f->bytes > to))
			f = NULL;
	}
	if (!f && !(f = fls_install(h, fsize, psp, rd, ctx)))
		return false;
	const uint8_t *b = (const uint8_t *)f;
	frk_blk = (struct frk_blk *)(uintptr_t)(b + f->recs);   /* (never written: frk_off) */
	frk_data = (uint8_t *)(uintptr_t)(b + f->data);
	fls_tags = b + f->tags;
	fls_idx = (const uint16_t *)(b + f->idx);
	frk_hsize = f->hsize;
	frk_psp = psp;
	const uint32_t nd = (f->n + 7) / 8;
	fls_dead = frk_store;
	memcpy(fls_dead, b + f->dead, nd);
	frk_miss = (uint32_t *)(((uintptr_t)frk_store + nd + 3) & ~(uintptr_t)3);
	memset(frk_miss, 0, 8 * FRK_MISS);
	frk_nmiss = 0;
	fls_first = fls_free = (uint8_t *)(frk_miss + 2 * FRK_MISS);
	fls_ring = 1u << 20;
	while (fls_ring + fls_ring / 16 > frk_size / 2)
		fls_ring /= 2;
	if (fls_ring < 128u << 10)
		fls_ring = 0;
	fls_end = (uint8_t *)((uintptr_t)(frk_store + frk_size - fls_ring - fls_ring / 16) & ~(uintptr_t)3);
	frk_n = f->n;
	printf("frk: %s: %u of %lu blocks, from the flash\n", frk_name, frk_n, (unsigned long)h->nblk);
	return true;
}

/* record k's code in the store (room for it: fls_room), its branches not
 * aimed yet */
static bool fls_room(const struct frk_blk *r)
{
	return xj_far_n < xj_far_max && fls_free + 2u * (r->code_hw + r->ninsn) + 4 <= fls_end;
}

static unsigned fls_copy(const struct frk_blk *r)
{
	const unsigned n = 2u * (r->code_hw + r->ninsn);
	memcpy(fls_free, frk_data + r->data, n);
	xj_far_decl(xj_far_n, (const uint16_t *)fls_free, r->code_hw);
	fls_free += (n + 3) & ~3u;
	return xj_far_n++;
}
