/*
 * frank-dos — xjit: the second-level store. Included by xjit.inc after the
 * sidecars (xj_frk.inc).
 *
 * The code cache is SRAM and small: Doom 286 fills it two or three times a
 * second, and every flush meant 16 interpreted runs and a translation
 * (about 24,000 cycles, from flash) for each block again: 40% of its time.
 * So each block translated on the board is copied to a ring in PSRAM too,
 * and after a flush xj_translate takes it from there, once its x86 bytes
 * are found unchanged, and those its flags' liveness looked at past its
 * end (xj_live_at): a copy, and its branches to the stubs aimed again.
 * Such a block was hot once: it can be taken after fewer runs (xj_l2_hot).
 *
 * A record, 4-aligned: struct xj_l2rec, then code[code_hw], meta[ninsn]
 * (xj_mpool's), fix[nfix] (a branch's halfword, its stub's in xj_code),
 * the x86 bytes, the bytes looked at. The table has the newest record's
 * position for a hash of its address; positions only grow (the offset is
 * their low bits), so one that the ring has since run over tells.
 */
struct xj_l2rec {
	uint32_t lin, csbase;
	uint32_t la[2];                 /* the code looked at past the block: linear, */
	uint8_t lan[2];                 /* bytes (0: none) */
	uint8_t mode, ninsn, ehw, nfix;
	uint16_t code_hw, x86_len, pad;
};
_Static_assert(sizeof(struct xj_l2rec) == 28, "xj_l2: a record's layout");
#define XJ_L2_FIX 160u                  /* (branches to stubs in a block: more, and it isn't kept) */

static uint8_t *xj_l2;                  /* the ring (NULL: none) */
static uint32_t xj_l2_size, xj_l2_pos;  /* a power of two; the next record's position */
static uint32_t *xj_l2_tab;             /* (positions; 0: none) */
static unsigned xj_l2_ntab;
bool xj_l2_on;                          /* (~C l2 0~, ~C l2 1~) */
uint8_t xj_l2_hot = 16;         /* (fewer fill the cache with lukewarm code: Doom 286 at 4: 361 flushes a demo, not 83) */
uint32_t xj_stat_l2put, xj_stat_l2get, xj_stat_l2old;

static inline unsigned xj_l2_hashof(uint32_t lin, uint32_t csbase)
{
	return ((lin ^ csbase << 11) * 2654435761u) >> 12 & (xj_l2_ntab - 1);
}

/* the record of the block at lin (its bytes not looked at) */
static const struct xj_l2rec *xj_l2_find(uint32_t lin, uint32_t csbase, uint16_t mode)
{
	if (!xj_l2_on)
		return NULL;
	uint32_t pos = xj_l2_tab[xj_l2_hashof(lin, csbase)];
	if (!pos || xj_l2_pos - pos > xj_l2_size)
		return NULL;
	const struct xj_l2rec *r = (const struct xj_l2rec *)(xj_l2 + (pos & (xj_l2_size - 1)));
	return r->lin == lin && r->csbase == csbase && r->mode == mode ? r : NULL;
}

/* bytes at lin as they were */
static inline bool xj_l2_same(CPUI386 *cpu, uint32_t lin, const uint8_t *p, unsigned n)
{
	return !n || (lin + n <= (uint32_t)cpu->phys_mem_size && !in_iomem(lin) && !in_iomem(lin + n - 1) &&
		      !memcmp(cpu->phys_mem + lin, p, n));
}

/* xj_translate_blk's: bk (at xj_free) from the store, its x86 bytes in
 * *bytes (false: not there, or changed). The cache has room (its caller) */
static bool __attribute__((noinline)) xj_l2_pull(CPUI386 *cpu, struct xj_blk *bk, uint32_t lin, uint32_t csbase,
						 uint16_t mode, uint32_t *bytes)
{
	const struct xj_l2rec *r = xj_l2_find(lin, csbase, mode);
	if (r && xj_nvol && xj_vol_over(lin, r->x86_len, 0) >= 0)
		return false;           /* (it may have a patched constant as it was) */
	if (!r || xj_mfree + r->ninsn > XJ_MPOOL || xj_free + r->code_hw > xj_code + XJ_CODE_BYTES / 2)
		return false;
	const uint16_t *code = (const uint16_t *)(r + 1), *meta = code + r->code_hw, *fix = meta + r->ninsn;
	const uint8_t *x = (const uint8_t *)(fix + 2 * r->nfix);
	if (!xj_l2_same(cpu, lin, x, r->x86_len) || !xj_l2_same(cpu, r->la[0], x + r->x86_len, r->lan[0]) ||
	    !xj_l2_same(cpu, r->la[1], x + r->x86_len + r->lan[0], r->lan[1])) {
		xj_stat_l2old++;
		return false;
	}
	uint16_t *at = xj_free;
	memcpy(at, code, 2u * r->code_hw);
	for (unsigned k = 0; k < r->nfix; k++) {
		uint16_t *s = at + fix[2 * k];
		xe_bw_at(s, xj_code + fix[2 * k + 1], s[1] & 0x4000);
	}
	memcpy(&xj_mpool[xj_mfree], meta, 2u * r->ninsn);
	xj_mstart[bk - xj_blks] = xj_mfree;
	xj_mfree += r->ninsn;
	bk->ehw = r->ehw;
	bk->ninsn = r->ninsn;
	xj_free = at + r->code_hw;
	xj_stat_insns += r->ninsn;
	xj_stat_l2get++;
	*bytes = r->x86_len;
	return true;
}

/* the block just made (nothing linked in it yet) into the store */
static void __attribute__((noinline)) xj_l2_put(CPUI386 *cpu, const struct xj_blk *bk, uint32_t bytes)
{
	const uint16_t *e = xj_entry(bk);
	const unsigned hw = xj_free - e;
	if (xj_nvol && xj_vol_over(bk->lin, bytes, 0) >= 0)
		return;
	if (!xj_l2_on || xj_l2_nfix > XJ_L2_FIX || xj_la_n > 2 || hw > 0xffff)
		return;
	struct xj_l2rec r = { bk->lin, bk->csbase, { 0, 0 }, { 0, 0 }, bk->mode, bk->ninsn, bk->ehw,
			      (uint8_t)xj_l2_nfix, (uint16_t)hw, (uint16_t)bytes, 0 };
	for (unsigned i = 0; i < xj_la_n; i++) {
		if (xj_la[i].n > 255 || xj_la[i].lin + xj_la[i].n > (uint32_t)cpu->phys_mem_size)
			return;
		r.la[i] = xj_la[i].lin;
		r.lan[i] = xj_la[i].n;
	}
	const uint32_t n = (sizeof r + 2u * (hw + r.ninsn + 2u * r.nfix) + bytes + r.lan[0] + r.lan[1] + 3u) & ~3u;
	uint32_t off = xj_l2_pos & (xj_l2_size - 1);
	if (off + n > xj_l2_size) {     /* (a record is in one piece) */
		xj_l2_pos += xj_l2_size - off;
		off = 0;
	}
	if (xj_l2_pos > 0xf0000000u) {
		memset(xj_l2_tab, 0, 4u * xj_l2_ntab);
		xj_l2_pos = xj_l2_size;
	}
	uint8_t *d = xj_l2 + off;
	memcpy(d, &r, sizeof r), d += sizeof r;
	memcpy(d, e, 2u * hw), d += 2u * hw;
	memcpy(d, &xj_mpool[xj_mstart[bk - xj_blks]], 2u * r.ninsn), d += 2u * r.ninsn;
	for (unsigned i = 0; i < r.nfix; i++, d += 4) {
		((uint16_t *)d)[0] = xj_l2_fix[i][0] - (uint16_t)(e - xj_code);
		((uint16_t *)d)[1] = xj_l2_fix[i][1];
	}
	memcpy(d, cpu->phys_mem + r.lin, bytes), d += bytes;
	memcpy(d, cpu->phys_mem + r.la[0], r.lan[0]), d += r.lan[0];
	memcpy(d, cpu->phys_mem + r.la[1], r.lan[1]);
	xj_l2_tab[xj_l2_hashof(r.lin, r.csbase)] = xj_l2_pos;
	xj_l2_pos += n;
	xj_stat_l2put++;
}

void xj_l2_set(bool on)
{
	xj_l2_on = on && xj_l2;
#if FCORE_ENABLE
	fc_hot_runs = xj_l2_on ? xj_l2_hot : XJ_HOT;    /* (what isn't in the store waits on: frk_hot_enough) */
#endif
}

/* the store: at at the ring, then the table (bytes, a power of two each) */
void xj_l2_init(void *at, uint32_t ring, uint32_t tab)
{
	xj_l2 = at;
	xj_l2_size = ring;
	xj_l2_tab = (uint32_t *)(xj_l2 + ring);
	xj_l2_ntab = tab / 4;
	memset(xj_l2_tab, 0, tab);
	xj_l2_pos = ring;               /* (0: a free entry) */
	xj_l2_set(true);
}

#if EXEC1_OVERLAY
/* xjit's tables at `at` (main.c takes them off the guest's memory): with
 * room for far blocks run from a sidecar's store (XJ_PSRAM_BYTES), or for
 * none and no log of links to undo (XJ_PSRAM_SMALL: no block stays through
 * a flush) */
void xj_psram_init(void *at, unsigned far)
{
	const unsigned n = XJ_BLKS + far;
	xj_far_max = far;
	xj_blks = at;
	xj_hash = (uint16_t *)(xj_blks + n);
	xj_heat = (struct xj_heat *)(xj_hash + XJ_HASH);
	xj_mstart = (uint16_t *)(xj_heat + XJ_HEAT);
	xj_mpool = xj_mstart + n;
	xj_pnext = xj_mpool + XJ_MPOOL;
	xj_blen = xj_pnext + n;
	xj_site = (struct xj_site *)(((uintptr_t)(xj_blen + n) + 3) & ~(uintptr_t)3);
	xj_undo = far ? (struct xj_undo *)(xj_site + XJ_SITES) : NULL;
	xj_lentl = far ? xj_undo + XJ_UNDO : NULL;
	memset(at, 0, far ? XJ_PSRAM_BYTES(far) : XJ_PSRAM_SMALL);
}
_Static_assert(sizeof(struct xj_blk) == 16 && sizeof(struct xj_undo) == 16 && (XJ_UNDO + XJ_LENTL) * 16u <= 40u * 1024u,
	       "xjit: a block's share of the tables (jit16.h's XJ_PSRAM_BYTES)");
_Static_assert(6 * XJ_BLKS + sizeof(struct xj_blk) * XJ_BLKS + 2 * XJ_HASH + sizeof(struct xj_heat) * XJ_HEAT +
	       2 * XJ_MPOOL + 4 + sizeof(struct xj_site) * XJ_SITES <= XJ_PSRAM_SMALL, "xjit: its PSRAM without sidecars (jit16.h's XJ_PSRAM_SMALL)");
#endif
