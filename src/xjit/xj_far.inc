/*
 * frank-dos — xjit: translated code run where it lies, in PSRAM. Included
 * by xjit.inc.
 *
 * The code cache is SRAM and holds a tenth of what a big program's sidecar
 * has (xj_frk.inc). Its hottest blocks are pinned there; the others run
 * from the store itself, through the XIP cache: nothing copied, nothing
 * flushed. They are blocks like any other (xj_blks from XJ_BLKS on, in
 * the order of their addresses, xj_far_n of them); what differs:
 *  - a BL reaches 16 MB, and SRAM is 240 MB away: a far block calls the
 *    stubs through veneers at the region's start (LDR PC, the address);
 *  - an exit to a block on the other side is a jump by LDR PC over the
 *    exit's own five halfwords (xj_link);
 *  - they stay through a flush, as the pinned blocks do, so their links
 *    into what goes are noted and undone (xj_link_undo).
 */
#define XJ_FAR_VENEERS 1280u            /* (bytes: 8 a stub) */

static uint8_t *xj_far;                 /* the region (NULL: none) */
static uint32_t xj_far_size;
static unsigned xj_far_n;               /* its blocks in xj_blks (found or not yet) */
uint32_t xj_stat_far, xj_stat_lfull;      /* (blocks run from there; links not made: the log was full) */
uint32_t xj_stat_xlink, xj_stat_undone;  /* (links across, links undone) */

static inline bool xj_isfar(const void *p)
{
	return (uintptr_t)p - (uintptr_t)xj_far < xj_far_size;
}

/* the links into what a flush takes, newest last: where, how many
 * halfwords, what was there */
struct xj_undo { uint16_t *at; uint16_t n, was[5]; };
#define XJ_UNDO 1024u                   /* (Heretic: 51 at once; DOOM813H: past 512) */
static struct xj_undo *xj_undo;
static unsigned xj_nundo;
/* The links into the VGA's memory (frk_pin_vga's blocks) from what stays
 * when that goes back: noted apart, through any flush. */
#define XJ_LENTL 1536u
static struct xj_undo *xj_lentl;
static unsigned xj_nlentl;

static void xj_link_undo(void)
{
	while (xj_nundo) {
		const struct xj_undo *u = &xj_undo[--xj_nundo];
		xj_stat_undone++;
		for (unsigned i = 0; i < u->n; i++)
			u->at[i] = u->was[i];
	}
	XJ_SYNC();
}

/* the links into the VGA's memory undone (far: only those from PSRAM, whose
 * blocks go) */
static void xj_lent_unlink(bool far)
{
	unsigned n = 0;
	for (unsigned i = 0; i < xj_nlentl; i++) {
		const struct xj_undo u = xj_lentl[i];   /* (a place is in it once at most) */
		if (far && !xj_isfar(u.at)) {
			xj_lentl[n++] = u;
			continue;
		}
		for (unsigned k = 0; k < u.n; k++)
			u.at[k] = u.was[k];
	}
	xj_nlentl = n;
	XJ_SYNC();
}

/* [from, to) is written over (xj_kill's exit at a block's start): what was
 * there before must not come back */
static void xj_undo_forget(const uint16_t *from, const uint16_t *to)
{
	for (unsigned i = 0; i < xj_nundo; i++)
		if (xj_undo[i].at < to && from < xj_undo[i].at + xj_undo[i].n)
			xj_undo[i].n = 0;
	for (unsigned i = 0; i < xj_nlentl; i++)
		if (xj_lentl[i].at < to && from < xj_lentl[i].at + xj_lentl[i].n)
			xj_lentl[i].n = 0;
}

/* p is in the part of the cache a flush takes */
static inline bool xj_goes(const uint16_t *p)
{
	return p >= (xj_keep_n > 1 ? xj_keep_free : xj_stubs_end) && p < xj_code + XJ_CODE_BYTES / 2;
}

static inline bool frk_fls(void);
/* the exit whose data is at r (its branch aux halfwords before it) goes to
 * tgt from now on. Its branch is the BL just before r, or a B<cond>.W that
 * goes to that BL. */
static void XJ_FUNC(xj_link)(const uint16_t *r, unsigned aux, uint16_t *tgt)
{
	uint16_t *site = (uint16_t *)r - aux, *bl = (uint16_t *)r - 2;
	const bool fs = xj_isfar(site), ft = xj_isfar(tgt);
	const intptr_t d = (intptr_t)tgt - (intptr_t)site;
	unsigned n = 2;
	if (fs != ft) {
		site = bl;
		n = 5;
	} else if (aux != 2 && (d < -1000000 || d > 1000000))
		site = bl;              /* (past a B<cond>.W's reach: it goes to the BL, that on) */
	/* (into PSRAM too, when what is there are copies that go: xj_fls.inc) */
	const bool lent = xj_x1 && !ft && tgt >= xj_code + XJ_CODE_BYTES / 2 && !xj_goes(site) &&
		(fs || site < xj_code + XJ_CODE_BYTES / 2);
	if (lent || (!ft && xj_goes(tgt) && !xj_goes(site)) || (ft && !fs && frk_fls())) {
		if (lent ? xj_nlentl >= XJ_LENTL : !xj_undo || xj_nundo >= XJ_UNDO) {
			xj_stat_lfull++;
			return;         /* (not linked: through the dispatcher every time) */
		}
		struct xj_undo *u = lent ? &xj_lentl[xj_nlentl++] : &xj_undo[xj_nundo++];
		u->at = site;
		u->n = n;
		for (unsigned i = 0; i < n; i++)
			u->was[i] = site[i];
	}
	if (n == 5) {
		xj_stat_xlink++;
		/* LDR.W PC, [PC, #k]: the address in the next aligned word */
		const unsigned k = (uintptr_t)site & 2 ? 3 : 2;
		site[1] = k == 2 ? 0xF000 : 0xF004;
		site[k] = (uint16_t)((uintptr_t)tgt | 1);
		site[k + 1] = (uint16_t)((uintptr_t)tgt >> 16);
		site[0] = 0xF8DF;
	} else if (site == bl)
		xe_bw_at(site, tgt, false);
	else
		xe_bcondw_at(site, site[0] >> 6 & 15, tgt);
	XJ_SYNC();
	xj_stat_link++;
}

static uint16_t *xj_stub_at(unsigned id);
#define XJ_LEAVE_ID 0u                  /* (xj_stub_at's xj_leave) */
#define XJ_TRAPPED_ID 153u              /* (xj_trapped) */
static inline uint16_t *xj_veneer(unsigned id)
{
	return (uint16_t *)(xj_far + 8 * id);
}
static void xj_far_veneers(void)
{
	uint16_t *s;
	for (unsigned id = 0; xj_far && (s = xj_stub_at(id)); id++) {
		uint32_t *v = (uint32_t *)xj_veneer(id);
		v[0] = 0xF000F8DFu;
		v[1] = (uint32_t)(uintptr_t)s | 1;
	}
	XJ_SYNC();
}

/* [at, at + bytes): the region, its blocks' code from XJ_FAR_VENEERS on */
static void xj_far_init(void *at, uint32_t bytes)
{
	xj_far = at;
	xj_far_size = bytes;
	xj_far_n = 0;
	if (xj_stubs_end)
		xj_far_veneers();
}

/* block k of the region: its code at e, code_hw halfwords, its per-
 * instruction halfwords behind them. Not found until xj_far_add. */
static struct xj_blk *xj_far_decl(unsigned k, const uint16_t *e, unsigned code_hw)
{
	const uint32_t off = (uint32_t)(((const uint8_t *)e - xj_far) / 2);
	struct xj_blk *bk = &xj_blks[XJ_BLKS + k];
	*bk = (struct xj_blk){ 0, 0, (uint16_t)off, 0, XJ_DEAD, 0, 0, (uint8_t)(off >> 16) };
	xj_mstart[XJ_BLKS + k] = (uint16_t)code_hw;
	return bk;
}

/* it's a block from now on (false: no room for its code's pieces' marks) */
static bool xj_far_add(CPUI386 *cpu, unsigned k, uint32_t lin, uint32_t csbase, uint16_t mode,
		       unsigned ninsn, unsigned ehw, uint32_t bytes)
{
	const unsigned i = XJ_BLKS + k;
	struct xj_blk *bk = &xj_blks[i];
	if (!xj_code_mark(cpu, lin, bytes))
		return false;
	struct xj_cpage *c = xj_cpage_find(lin >> 12);
	bk->lin = lin;
	bk->csbase = csbase;
	bk->mode = (uint8_t)mode;
	bk->ninsn = (uint8_t)ninsn;
	bk->ehw = (uint8_t)ehw;
	xj_blen[i] = (uint16_t)bytes;
	xj_pnext[i] = c->head;
	c->head = (uint16_t)i;
	const unsigned h = xj_hashof(lin);
	bk->hnext = xj_hash[h];
	xj_hash[h] = (uint16_t)i;
	xj_used = true;
	xj_stat_far++;
	xj_change++;
	return true;
}

/* everything goes, the region's blocks too (its owner lets go of it) */
static void xj_drop(void)
{
	xj_keep_n = 0;
	xj_far_n = 0;
	xj_nundo = 0;
	xj_lent_back();
	if (xj_stubs_end)
		xj_flush();
}

#ifdef XJ_FAR_TEST
/* tools/cpubench: two blocks of three run from a region the qemu board
 * has as far from the code cache as PSRAM is from SRAM */
static uint8_t *xj_ft_at;
static struct xj_blk *xj_far_test(CPUI386 *cpu, struct xj_blk *bk, uint32_t bytes)
{
	const uint16_t *e = xj_entry(bk);
	const unsigned hw = xj_free - e;
	if (!xj_far) {
		static struct xj_undo undo[XJ_UNDO];
		xj_undo = undo;
		xj_far_init((void *)0x80f00000u, XJ_FAR_TEST);
	}
	if (!xj_far_n)
		xj_ft_at = xj_far + XJ_FAR_VENEERS;
	if (xj_stat_blocks % 3 == 0 || xj_l2_nfix > 160)
		return bk;
	if (xj_far_n >= XJ_FAR_BLKS || xj_ft_at + 2 * (hw + bk->ninsn) + 8 > xj_far + xj_far_size) {
		xj_drop();
		return NULL;
	}
	xj_ft_at += xj_stat_blocks & 2; /* (both alignments) */
	uint16_t *f = (uint16_t *)xj_ft_at;
	memcpy(f, e, 2 * hw);
	memcpy(f + hw, &xj_mpool[xj_mstart[bk - xj_blks]], 2 * bk->ninsn);
	for (unsigned i = 0; i < xj_l2_nfix; i++) {
		uint16_t *s = f + (xj_l2_fix[i][0] - (e - xj_code));
		unsigned id = 0;
		while (xj_stub_at(id) != xj_code + xj_l2_fix[i][1])
			id++;
		xe_bw_at(s, xj_veneer(id), s[1] & 0x4000);
	}
	XJ_SYNC();
	xj_far_decl(xj_far_n, f, hw);
	if (!xj_far_add(cpu, xj_far_n, bk->lin, bk->csbase, bk->mode, bk->ninsn, bk->ehw, bytes)) {
		xj_drop();
		return NULL;
	}
	xj_ft_at += 2 * (hw + bk->ninsn);
	xj_free = (uint16_t *)e;
	xj_mfree -= bk->ninsn;
	xj_stat_blocks++;
	xj_change++;
	return &xj_blks[XJ_BLKS + xj_far_n++];
}
#endif
