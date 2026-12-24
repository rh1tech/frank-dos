/*
 * frank-dos — xjit: .FRK sidecars (src/frk.h). Included by xjit.inc after
 * the code generator.
 *
 * A sidecar holds the blocks a program ran, translated by the host runner
 * (XJ_AOT) the way the board's translator would, hottest first. The board
 * reads it into a store in PSRAM when DOS loads the program, and
 * xj_translate takes a block from there when the program reaches it and
 * its x86 bytes are what they were on the host: a copy and a few
 * branches aimed at this build's stubs, instead of 16 cold runs and a
 * translation. After the copy the block is an ordinary one: linked, killed
 * by writes, flushed with the cache (and copied again).
 *
 * The file (little-endian; the store holds it the same way):
 *   struct frk_hdr
 *   struct frk_blk[nblk]        hottest first
 *   data, a block's after the one before (4-aligned):
 *     code[code_hw]             its Thumb halfwords, unlinked, branches to
 *                               the stubs aimed at the host's
 *     meta[ninsn]               the per-instruction halfwords (xj_mpool's)
 *     fix[nfix][2]              { halfword, kind << 12 | arg }:
 *                                 FX_BL, FX_BW: a BL / B.W to stub arg
 *                                 FX_MOVW: a MOVW of the relocated word at
 *                                 byte arg of the block's x86 bytes
 *                                 FX_VOL: no change to the code; the
 *                                 constant or disp at byte arg & 3ff (1
 *                                 byte, 2 with 400, 4 with 800) is one the
 *                                 program patches, read each time
 *                                 (xjit.inc's xj_vol)
 *     rel[nrel]                 bytes of the x86 bytes that start a word
 *                               the DOS loader relocated
 *     bytes[x86_len]            the x86 bytes, as loaded at base_seg
 *
 * Blocks are the real-mode ones in the program's memory block, kept by
 * their CS relative to the PSP: at another load segment the relocated
 * words (rel) and the MOVWs made from them (FX_MOVW) get the difference.
 * A block with a relocated word the translator copied some other way
 * (FB_FIXED) is used at the host's load segment only.
 *
 * Protected-mode blocks (a DOS extender's program, and the extender) are
 * kept by their linear address: the extender loads the program itself, at
 * the same place each time for the same memory size. Somewhere else, their
 * bytes aren't found and the board translates as it would without.
 */

#define FRK_MAGIC 0x314b5246u           /* "FRK1" */
/* (bump with any change to what translated code expects of the runtime:
 * the stubs' order or shape, xj_exit, xj_idata, xj_meta) */
#define FRK_ABI 5
#ifndef XJ_SRC_HASH
#define XJ_SRC_HASH 0u                  /* (the build's hash of src/xjit: CMake's) */
#endif

struct frk_hdr {
	uint32_t magic;
	uint16_t abi, hdr_bytes;
	uint8_t maxi, kind;             /* XJ_MAXI; 0 EXE, 1 COM */
	uint16_t nstubs;
	uint16_t off_seg, off_xj;       /* xj_abi.h's */
	uint16_t base_seg, pad;         /* the PSP's segment on the host */
	uint32_t src;                   /* XJ_SRC_HASH */
	uint32_t ident;                 /* the program's (task.c: a CRC of its header) */
	uint32_t nblk, data_bytes;
	uint32_t pad2;
};
struct frk_blk {
	uint32_t eip, runs, data;       /* data: from the data's start */
	uint16_t cs_rel, code_hw, x86_len;
	uint8_t mode, ninsn, ehw, flags, nfix, nrel;
};
_Static_assert(sizeof(struct frk_hdr) == 40 && sizeof(struct frk_blk) == 24, "xj_frk: the file's layout");
enum { FX_BL = 1, FX_BW, FX_MOVW, FX_VOL };
#define FXV_AT(arg) ((arg) & 0x3ffu)
#define FXV_N(arg)  ((arg) & 0x800 ? 4u : (arg) & 0x400 ? 2u : 1u)
#define FXV(at, n)  ((at) | ((n) == 4 ? 0x800 : (n) == 2 ? 0x400 : 0))
#define FB_FIXED 0x01                   /* (only at base_seg) */
#define FB_FAR   0x04                   /* (the store: it runs from there, xj_far.inc; once: a write that kills it spoils it) */
#define FB_CSH   4                      /* (bits 4..6: a protected-mode CS base's bits 20..22) */
#define FB_DEAD  0x80                   /* (the store: its bytes weren't found, or it's malformed) */

/* the stubs a block branches to, by number: xj_init's */
#define XJ_NSTUBS (3 + 36 + 36 + 18 + 18 + 8 + 8 + 6 + 16 + 4 + 1)
#if !XJ_AOT
_Static_assert(XJ_TRAPPED_ID == XJ_NSTUBS - 1, "xj_far: xj_trapped's number");
_Static_assert(8 * XJ_NSTUBS <= XJ_FAR_VENEERS, "xj_far: its stubs' veneers");
#endif
static uint16_t *xj_stub_at(unsigned id)
{
	if (id < 3)
		return id == 0 ? xj_leave : id == 1 ? xj_interp : xj_budget;
	id -= 3;
	if (id < 36)
		return (&xj_ld[0][0][0])[id];
	id -= 36;
	if (id < 36)
		return (&xj_st[0][0][0])[id];
	id -= 36;
	if (id < 18)
		return (&xj_ldm[0][0])[id];
	id -= 18;
	if (id < 18)
		return (&xj_stm[0][0])[id];
	id -= 18;
	if (id < 8)
		return (&xj_push[0][0][0])[id];
	id -= 8;
	if (id < 8)
		return (&xj_pop[0][0][0])[id];
	id -= 8;
	if (id < 6)
		return xj_rmseg_stub[id];
	id -= 6;
	if (id < 16)
		return xj_ind[id];
	id -= 16;
	if (id < 4)
		return id < 2 ? xj_fst[id] : id == 2 ? xj_fpush : xj_fpop;
	return id == 4 ? xj_trapped : NULL;
}

static inline uint32_t frk_dsize(const struct frk_blk *r)
{
	return (2u * r->code_hw + 2u * r->ninsn + 4u * r->nfix + 2u * r->nrel + r->x86_len + 3u) & ~3u;
}

/* ---- the store ---- */

static uint8_t *frk_store;
static uint32_t frk_size;
static unsigned frk_n, frk_hsize;       /* blocks in the store (0: none), its hash's entries */
static uint16_t frk_psp;
static struct frk_blk *frk_blk;
static uint8_t *frk_data;
static uint32_t *frk_hash;              /* (block + 1, 0: free) */
static char frk_name[13];
/* (after the hash: the last blocks the store didn't have) */
#define FRK_MISS 16u
#define FRK_TAIL (8u * FRK_MISS)
static uint32_t *frk_miss;
static unsigned frk_nmiss;
uint32_t frk_stat_fresh;
uint32_t frk_stat_pull, frk_stat_vfail, frk_stat_moved, frk_stat_prefill, frk_stat_pinhw;
/* the cache's share (%) for the hottest blocks, put back after every flush
 * (~C frkpin N~); fcore's heat with a sidecar (~C frkhot N~): code already
 * in the cache is entered after that many runs, code not in it still waits
 * for XJ_HOT (frk_hot_enough) */
uint8_t frk_pin_pct = 85, frk_hot = 2;
static unsigned frk_npin;               /* (records [0, frk_npin) are pinned; set by the first prefill) */
static bool frk_pins_known;
static bool frk_gave_up;                /* (the pins, frk_thrash) */
static uint32_t frk_thr_n;
static uint8_t frk_pin_now;             /* (frk_pin_pct, or less after a frk_thrash) */
static bool frk_xwant;                  /* (the VGA's unused SRAM is there for more pins: frk_pin_vga) */
static bool frk_pm_on, frk_early;       /* (its 32-bit code runs; a prefill: the code may not be there yet) */
/* real mode: pinned blocks weren't there at the prefill (a packed program
 * unpacks itself first); how many were asked for since */
static bool frk_late;
static uint32_t frk_nlate;
#if !XJ_AOT && EXEC1_OVERLAY
#define FRK_FLASH 1                     /* (xj_fls.inc) */
#else
#define FRK_FLASH 0
#endif
/* the sidecar is in the flash: its records aren't written, the blocks not
 * to be used are fls_dead's, and the store has copies up to fls_free */
#if FRK_FLASH
static uint8_t *fls_dead, *fls_free, *fls_first;        /* (fls_dead NULL: it's in the store) */
#endif
static inline bool frk_fls(void)
{
#if FRK_FLASH
	return fls_dead;
#else
	return false;
#endif
}
static inline bool frk_isoff(const struct frk_blk *r)
{
#if FRK_FLASH
	if (fls_dead)
		return fls_dead[(r - frk_blk) >> 3] >> ((r - frk_blk) & 7) & 1;
#endif
	return r->flags & FB_DEAD;
}
static inline void frk_off(struct frk_blk *r)
{
#if FRK_FLASH
	if (fls_dead) {
		fls_dead[(r - frk_blk) >> 3] |= (uint8_t)(1u << ((r - frk_blk) & 7));
		return;
	}
#endif
	r->flags |= FB_DEAD;
}
static inline bool frk_ispin(const struct frk_blk *r)
{
	return (unsigned)(r - frk_blk) < frk_npin;
}
static inline bool frk_isfar(const struct frk_blk *r)
{
	return !frk_fls() && (r->flags & FB_FAR);
}
#if FRK_FLASH
static const uint8_t *fls_tags;
static const uint16_t *fls_idx;
static inline uint8_t fls_tagof(uint32_t lin);
static unsigned fls_copy(const struct frk_blk *r);
#endif
#if FCORE_ENABLE && !XJ_AOT
static uint8_t frk_saved_hot;
#endif

static inline const uint8_t *frk_bytes(const struct frk_blk *r)
{
	return frk_data + r->data + 2u * r->code_hw + 2u * r->ninsn + 4u * r->nfix + 2u * r->nrel;
}

static inline unsigned frk_hashof(uint32_t lin)
{
	return (lin * 2654435761u) >> 7 & (frk_hsize - 1);
}

static inline uint32_t frk_csbase(const struct frk_blk *r)
{
	if (r->mode & 4)
		return (uint32_t)r->cs_rel << 4 | (uint32_t)(r->flags >> FB_CSH & 7) << 20;
	return ((uint32_t)r->cs_rel + frk_psp) << 4;
}

static struct frk_blk *frk_find(uint32_t lin, uint32_t csbase, uint16_t mode)
{
	if (!frk_n || (csbase & 15) || (!(mode & 4) && (csbase >> 4) < frk_psp))
		return NULL;
#if FRK_FLASH
	if (fls_dead) {
		const uint8_t tag = fls_tagof(lin);
		for (unsigned h = frk_hashof(lin); fls_tags[h]; h = (h + 1) & (frk_hsize - 1)) {
			if (fls_tags[h] != tag)
				continue;
			struct frk_blk *r = &frk_blk[fls_idx[h]];
			const uint32_t cb = frk_csbase(r);
			if (cb == csbase && cb + r->eip == lin && r->mode == mode)
				return frk_isoff(r) ? NULL : r;
		}
		return NULL;
	}
#endif
	for (unsigned h = frk_hashof(lin);; h = (h + 1) & (frk_hsize - 1)) {
		uint32_t e = frk_hash[h];
		if (!e)
			return NULL;
		struct frk_blk *r = &frk_blk[e - 1];
		uint32_t cb = frk_csbase(r);
		if (cb == csbase && cb + r->eip == lin && r->mode == mode)
			return frk_isoff(r) ? NULL : r;
	}
}

static inline bool frk_has(uint32_t lin, uint32_t csbase, uint16_t mode)
{
	return frk_n && frk_find(lin, csbase, mode);
}

/* the block's x86 bytes are in memory at lin as they were on the host */
static bool frk_verify(CPUI386 *cpu, struct frk_blk *r, uint32_t lin)
{
	const uint16_t *fx = (const uint16_t *)(frk_data + r->data + 2u * r->code_hw + 2u * r->ninsn);
	const uint8_t *x = frk_bytes(r);
	bool same = lin + r->x86_len <= (uint32_t)cpu->phys_mem_size && !in_iomem(lin) && !in_iomem(lin + r->x86_len - 1);
	unsigned from = 0, nvol = 0;    /* (the patched constants, in order, aren't compared) */
	for (unsigned k = 0; same && k < r->nfix; k++)
		if (fx[2 * k + 1] >> 12 == FX_VOL) {
			const unsigned b = FXV_AT(fx[2 * k + 1]);
			same = b >= from && !memcmp(cpu->phys_mem + lin + from, x + from, b - from);
			from = b + FXV_N(fx[2 * k + 1]);
			nvol++;
		}
	if (!same || memcmp(cpu->phys_mem + lin + from, x + from, r->x86_len - from)) {
		if (frk_early)
			return false;
		frk_off(r);             /* (rewritten: the translator's from now on) */
		frk_stat_vfail++;
		return false;
	}
	/* a constant found patched here and not on the host: the translator's */
	for (int i = -1; (i = xj_vol_over(lin, r->x86_len, i + 1)) >= 0;) {
		bool has = false;
		for (unsigned k = 0; k < r->nfix; k++)
			has |= fx[2 * k + 1] >> 12 == FX_VOL && lin + FXV_AT(fx[2 * k + 1]) == XV_LIN(xj_vol[i]) &&
				FXV_N(fx[2 * k + 1]) == XV_N(xj_vol[i]);
		if (!has)
			return false;
	}
	for (unsigned k = 0; nvol && k < r->nfix; k++)
		if (fx[2 * k + 1] >> 12 == FX_VOL &&
		    !xj_vol_add(lin + FXV_AT(fx[2 * k + 1]), FXV_N(fx[2 * k + 1])))
			return false;
	return true;
}

/* the block's code at `at`, its branches aimed at the stubs from there */
static uint16_t *frk_top = xj_code + XJ_CODE_BYTES / 2; /* (the end of where they go: frk_pin_vga) */
static void frk_place(uint16_t *at, const struct frk_blk *r)
{
	const uint8_t *d = frk_data + r->data;
	memcpy(at, d, 2u * r->code_hw);
	const uint16_t *fx = (const uint16_t *)(d + 2u * r->code_hw + 2u * r->ninsn);
	for (unsigned k = 0; k < r->nfix; k++) {
		unsigned hw = fx[2 * k], kind = fx[2 * k + 1] >> 12, arg = fx[2 * k + 1] & 0xfff;
		if (kind == FX_BL || kind == FX_BW)
			xe_bw_at(at + hw, xj_stub_at(arg), kind == FX_BL);
	}
}

#if !XJ_AOT
/* xj_translate's: bk (at xj_free) from the store. 1: there, its x86 bytes
 * in *bytes; 0: not in the store (or changed); -1: the cache was full and
 * went */
static int frk_pull(CPUI386 *cpu, struct xj_blk *bk, uint32_t lin, uint32_t csbase, uint16_t mode,
		    uint32_t *bytes)
{
	struct frk_blk *r = frk_find(lin, csbase, mode);
	if (!r || !frk_verify(cpu, r, lin))
		return 0;
	if (xj_free + r->code_hw + 8 > frk_top || xj_mfree + r->ninsn > XJ_MPOOL) {
		xj_flush();
		return -1;
	}
	uint16_t *at = xj_free;         /* (bk->code's) */
	frk_place(at, r);
	const uint16_t *meta = (const uint16_t *)(frk_data + r->data + 2u * r->code_hw);
	for (unsigned i = 0; i < r->ninsn; i++)
		xj_mpool[xj_mfree + i] = meta[i];
	xj_mstart[bk - xj_blks] = xj_mfree;
	xj_mfree += r->ninsn;
	bk->ehw = r->ehw;
	bk->ninsn = r->ninsn;
	xj_free = at + r->code_hw;
	xj_stat_insns += r->ninsn;
	frk_stat_pull++;
	*bytes = r->x86_len;
	return 1;
}

/* the block at lin is a pinned one, and there */
static bool frk_pinned(CPUI386 *cpu, uint32_t lin, uint32_t csbase, uint16_t mode)
{
	struct frk_blk *r = frk_find(lin, csbase, mode);
	return r && frk_ispin(r) && frk_verify(cpu, r, lin);
}

/* the block asked for is a pinned one that wasn't there at the prefill:
 * at the 1st, 4th, 16th... of them the pinned blocks go in again */
static bool frk_late_due(CPUI386 *cpu, uint32_t lin, uint32_t csbase, uint16_t mode)
{
	if (!frk_late || (mode & 4) || !frk_pinned(cpu, lin, csbase, mode))
		return false;
	const uint32_t n = ++frk_nlate;
	return !(n & (n - 1)) && (n & 0x55555555u);
}

/* the block at lin where it lies in the store (NULL: not there, changed,
 * or it is a pinned one: SRAM's) */
bool frk_flash_on = true;               /* (~C frkflash 0~: at the next program) */
bool frk_far_on = true;                 /* (~C frkfar 0~: copied into the cache, as before) */
uint8_t frk_far_hot = 4;                /* (runs before a block is run from there: cold code is fcore's) */
static struct xj_blk *__attribute__((noinline)) frk_far(CPUI386 *cpu, uint32_t lin, uint32_t csbase, uint16_t mode)
{
	struct frk_blk *r = frk_far_on ? frk_find(lin, csbase, mode) : NULL;
	if (!r || frk_ispin(r) || frk_isfar(r) || (!frk_fls() && (unsigned)(r - frk_blk) >= xj_far_n) ||
	    !frk_verify(cpu, r, lin))
		return NULL;
	unsigned k = r - frk_blk;
	uint16_t *at = (uint16_t *)(frk_data + r->data);
	const uint16_t *fx = at + r->code_hw + r->ninsn;
#if FRK_FLASH
	if (fls_dead) {
		k = fls_copy(r);        /* (xj_translate_blk made room) */
		at = xj_entry(&xj_blks[XJ_BLKS + k]);
	}
#endif
	for (unsigned i = 0; i < r->nfix; i++) {
		unsigned kind = fx[2 * i + 1] >> 12, arg = fx[2 * i + 1] & 0xfff;
		if (kind == FX_BL || kind == FX_BW)
			xe_bw_at(at + fx[2 * i], xj_veneer(arg), kind == FX_BL);
	}
	XJ_SYNC();
	if (!frk_fls())
		r->flags |= FB_FAR;
	return xj_far_add(cpu, k, lin, csbase, mode, r->ninsn, r->ehw, r->x86_len) ? &xj_blks[XJ_BLKS + k] : NULL;
}

/* record r into the cache as a block, as xj_translate_blk's end does
 * (false: it can't be, or the cache went) */
static bool __attribute__((noinline)) frk_place_blk(CPUI386 *cpu, struct frk_blk *r, uint32_t lin, uint32_t cb)
{
	if (xj_nblks >= XJ_BLKS || xj_free + 2048 > frk_top)
		return false;
	struct xj_blk *bk = &xj_blks[xj_nblks];
	*bk = (struct xj_blk){ lin, cb, (uint16_t)(xj_free - xj_code), 0, r->mode, 0, 0,
			       (uint8_t)((xj_free - xj_code) >> 16) };
	uint32_t bytes;
	frk_early = true;
	const int got = frk_pull(cpu, bk, lin, cb, r->mode, &bytes);
	frk_early = false;
	if (got <= 0)
		return !got && bk == &xj_blks[xj_nblks];        /* (changed since, or not loaded yet: skip it) */
	if (!xj_code_mark(cpu, lin, bytes)) {
		xj_flush();
		return false;
	}
	struct xj_cpage *c = xj_cpage_find(lin >> 12);
	xj_blen[xj_nblks] = bytes;
	xj_pnext[xj_nblks] = c->head;
	c->head = xj_nblks;
	xj_used = true;
	bk->hnext = xj_hash[xj_hashof(lin)];
	xj_hash[xj_hashof(lin)] = xj_nblks;
	xj_nblks++;
	xj_stat_blocks++;
	xj_change++;
	return true;
}

/* the cache was full again soon after the last flush, FRK_THRASH times in a
 * row: what this program runs isn't what is pinned (Wolf3D draws with code
 * it makes), and the pins only make the cache small. They go, with the
 * blocks run from the store (true: a plain flush then); the sidecar's
 * blocks are copied in when they are hot, as translated ones are. With
 * the sidecar in flash all but the pins' share stays as it is: half of it
 * goes, and again. */
#define FRK_THRASH 12u
#define FRK_THRASH_CYC 6000000u         /* (guest instructions: about a third of a second) */
static uint32_t frk_thr_at;
static bool __attribute__((noinline)) frk_thrash(void)
{
	const uint32_t now = (uint32_t)xj_cpu->cycle;
	frk_thr_n = now - frk_thr_at < FRK_THRASH_CYC ? frk_thr_n + 1 : 0;
	frk_thr_at = now;
	if (!frk_n || !frk_npin || frk_thr_n < FRK_THRASH)
		return false;
#if FRK_FLASH
	if (frk_fls()) {
		if (frk_pin_now < 20)
			return false;
		frk_thr_n = 0;
		frk_pin_now /= 2;
		frk_pins_known = false;
		frk_npin = 0;
#if FRK_LEND
		frk_xwant = xj_x1 != 0;
#endif
		xj_far_n = 0;
		fls_free = fls_first;
		xj_nundo = 0;
		return true;
	}
#endif
	if (frk_pm_on)
		return false;
	for (unsigned k = 0; k < frk_n && !frk_fls(); k++) {
		struct frk_blk *r = &frk_blk[k];
		if (r->flags & FB_FAR)
			r->flags |= FB_DEAD;    /* (linked in place) */
		r->flags &= ~FB_FAR;
	}
	frk_npin = 0;
	xj_far_n = 0;
#if FRK_FLASH
	fls_free = fls_first;
#endif
	xj_nundo = 0;
	frk_gave_up = true;
#if FCORE_ENABLE
	if (frk_hot)
		fc_hot_runs = frk_saved_hot;
#endif
	return true;
}

#if FRK_LEND
/* More pinned blocks, the next hottest, in the VGA's SRAM past 64 KB while
 * the program is in mode 13h (gfx_mem.h): 129 KB, more than the cache has
 * for them. When the VGA takes it back only they go, with what a flush
 * takes: the links into them are noted (xj_lentl). */
uint8_t frk_lend_on = 1;                /* (~C frklend 0~: from the next program; 2: a test, taken back all the time) */
#define FRK_LENDS 8                     /* (times a program: one that flips modes keeps losing them) */
static uint8_t frk_nlend;
static unsigned frk_npin0, frk_mfree0;  /* (the pins, and their instructions' halfwords, before these) */
uint32_t frk_stat_unlent, frk_stat_lent, frk_stat_lentb; /* (blocks and bytes there) */

static void frk_offer(void)
{
	gfx_offer = NULL;
	if (frk_n && frk_npin && frk_npin < frk_n) {
		frk_xwant = true;
		frk_refill = true;
	}
}

static void frk_lent_none(void)
{
	xj_x0 = xj_x1 = 0;
	xj_nlentl = 0;
	if (frk_npin > frk_npin0)
		frk_npin = frk_npin0;
	gfx_reclaim = NULL;
}

/* the blocks there go with a flush of everything: the memory back */
static void xj_lent_back(void)
{
	if (!xj_x1)
		return;
	frk_lent_none();
	memset(gfx_buffer + GFX_LEND_FROM, 0, GFX_LO_BYTES - GFX_LEND_FROM);
	XJ_SYNC();
}

/* the VGA wants it: the other pinned blocks and those in PSRAM stay */
static void __attribute__((noinline)) frk_reclaim(void)
{
	xj_link_undo();
	xj_lent_unlink(false);
	xj_keep_n = xj_x0;
	xj_keep_mfree = frk_mfree0;
	frk_lent_none();
	xj_flush();
	memset(gfx_buffer + GFX_LEND_FROM, 0, GFX_LO_BYTES - GFX_LEND_FROM);
	XJ_SYNC();
	frk_stat_unlent++;
	if (frk_nlend < FRK_LENDS || frk_lend_on == 2)
		gfx_offer = frk_offer;
}

/* frk_prefill's, the pins just put in */
static void frk_pin_vga(CPUI386 *cpu)
{
	frk_xwant = false;
	if (!vga_high_free())
		return;
	uint16_t *was = xj_free, *from = (uint16_t *)(gfx_buffer + GFX_LEND_FROM);
	const unsigned n0 = xj_nblks, m0 = xj_mfree;
	const uint32_t gen = xj_gen, room = (GFX_LO_BYTES - GFX_LEND_FROM) / 2 - 2048;
	uint32_t hw = 0;
	unsigned k = frk_npin0 = frk_npin;
	xj_free = from;
	frk_top = from + (GFX_LO_BYTES - GFX_LEND_FROM) / 2;
	for (; k < frk_n; k++) {
		struct frk_blk *r = &frk_blk[k];
		if (frk_isoff(r) || frk_isfar(r))
			continue;
		if (hw + r->code_hw > room || xj_nblks >= XJ_BLKS * 3 / 4 || xj_mfree + r->ninsn > XJ_MPOOL * 3 / 4)
			break;
		const uint32_t cb = frk_csbase(r), lin = cb + r->eip;
		if (xj_find(lin, cb, r->mode))
			continue;
		if (!frk_place_blk(cpu, r, lin, cb))
			break;
		hw = xj_free - from;
	}
	frk_top = xj_code + XJ_CODE_BYTES / 2;
	if (gen != xj_gen)
		return;                 /* (the code pages' table was full: the pins are as they were) */
	xj_free = was;
	if (xj_nblks == n0) {
		xj_mfree = m0;
		return;
	}
	frk_npin = k;
	xj_x0 = n0;
	xj_nlentl = 0;
	frk_mfree0 = m0;
	frk_nlend += frk_nlend < 255;
	xj_x1 = xj_keep_n = xj_nblks;
	xj_keep_mfree = xj_mfree;
	frk_stat_lent = xj_x1 - xj_x0;
	frk_stat_lentb = 2 * hw;
	gfx_reclaim = frk_reclaim;
}
#endif

/* after a flush (and a load): the pinned blocks into the cache, hottest
 * first, before anything else */
static void frk_prefill(CPUI386 *cpu)
{
	frk_refill = false;
	if (!frk_n || !frk_pin_now || !xj_stubs_end)
		return;
#if FRK_LEND
	if (frk_xwant && xj_keep_n > 1)
		xj_flush();             /* (the pins stay, the rest goes: theirs come next) */
	frk_refill = false;
#endif
	if (!frk_pins_known) {
		/* (the share of the cache, and of the block table and the
		 * per-instruction pool: half of each at most) */
		uint32_t room = (uint32_t)(xj_code + XJ_CODE_BYTES / 2 - xj_stubs_end) * frk_pin_now / 100, hw = 0, ni = 0;
		unsigned k = 0;
		for (; k < frk_n && k < XJ_BLKS / 2; k++) {
			struct frk_blk *r = &frk_blk[k];
			if (frk_isoff(r))
				continue;
			if (hw + r->code_hw > room || ni + r->ninsn > XJ_MPOOL / 2)
				break;
			hw += r->code_hw;
			ni += r->ninsn;
		}
		frk_npin = k;
		frk_stat_pinhw = hw;
		frk_pins_known = true;
	}
	const uint32_t gen = xj_gen;
	const bool fresh = xj_nblks == (xj_keep_n > 1 ? xj_keep_n : 1); /* (right after a flush: they're blocks 1.. and stay) */
	frk_late = false;
	for (unsigned k = 0; k < frk_npin; k++) {
		struct frk_blk *r = &frk_blk[k];
		if (frk_isoff(r))
			continue;
		uint32_t cb = frk_csbase(r), lin = cb + r->eip;
		if (xj_find(lin, cb, r->mode))
			continue;
		const unsigned had = xj_nblks;
		if (!frk_place_blk(cpu, r, lin, cb))
			break;
		if (xj_nblks != had)
			frk_stat_prefill++;
		else if (!(r->mode & 4) && !frk_isoff(r))
			frk_late = true;
	}
	if (gen != xj_gen) {
		/* (they didn't fit, the code pages' table most likely: none
		 * pinned for this program, or every flush would bring another) */
		frk_npin = 0;
		frk_refill = frk_late = false;
	} else if (fresh) {
		xj_keep_n = xj_nblks;
		xj_keep_free = xj_free;
		xj_keep_mfree = xj_mfree;
		xj_nundo = 0;
#if FRK_LEND
		if (frk_xwant)
			frk_pin_vga(cpu);
#endif
	}
}
#endif

/* code not in the cache is made once it has run XJ_HOT times: with a
 * sidecar fcore's own count is frk_hot (so the pinned blocks are entered
 * soon), this counts the rest (xj_heat, by the address's hash) */
#if !XJ_AOT
struct xj_l2rec;
static const struct xj_l2rec *xj_l2_find(uint32_t lin, uint32_t csbase, uint16_t mode);
#endif
static bool frk_hot_enough(uint32_t lin, uint32_t csbase, uint16_t mode)
{
#if FCORE_ENABLE && !XJ_AOT
	if (!fc_hot_runs || fc_hot_runs >= XJ_HOT || xj_l2_find(lin, csbase, mode))
		return true;            /* (in the store past the cache: hot before) */
	struct xj_heat *h = &xj_heat[xj_hashof(lin) & (XJ_HEAT - 1)];
	uint16_t tag = (lin ^ lin >> 16 ^ csbase >> 4 ^ mode << 13) & 0xffff;
	if (h->tag != tag) {
		h->tag = tag;
		h->runs = 1;
		return false;
	}
	unsigned need = XJ_HOT;
	if (frk_n && frk_far_on) {
		const struct frk_blk *r = frk_find(lin, csbase, mode);
		if (r && !frk_ispin(r) && !frk_isfar(r))
			need = frk_far_hot;
	}
	if ((unsigned)++h->runs * fc_hot_runs < need)
		return false;
	h->runs = 0;
	return true;
#else
	(void)lin; (void)csbase; (void)mode;
	return true;
#endif
}

static unsigned frk_hsize_for(unsigned n)
{
	unsigned s = 16;
	while (s < 2 * n)
		s *= 2;
	return s;
}

/* record r's data at d: well formed (false: not, or it is only good at the
 * host's load segment), and for a load segment delta further on */
static bool frk_fit(const struct frk_blk *r, uint8_t *d, uint16_t delta)
{
	uint16_t *code = (uint16_t *)d;
	const uint16_t *fx = (const uint16_t *)(d + 2u * r->code_hw + 2u * r->ninsn);
	const uint16_t *rel = fx + 2u * r->nfix;
	uint8_t *bytes = (uint8_t *)(rel + r->nrel);
	bool ok = r->ninsn && r->ninsn <= XJ_MAXI && r->ehw < r->code_hw && r->x86_len && (r->mode < 8 || r->mode == (7 | XJ_FLAT));
	for (unsigned j = 0; ok && j < r->nfix; j++) {
		unsigned hw = fx[2 * j], kind = fx[2 * j + 1] >> 12, arg = fx[2 * j + 1] & 0xfff;
		ok = hw + 2u <= r->code_hw &&
			(kind == FX_VOL ? FXV_AT(arg) + FXV_N(arg) <= r->x86_len :
			 kind == FX_MOVW ? arg + 2u <= r->x86_len : (kind == FX_BL || kind == FX_BW) && arg < XJ_NSTUBS);
	}
	for (unsigned j = 0; ok && j < r->nrel; j++)
		ok = rel[j] + 2u <= r->x86_len;
	if (!ok || (delta && (r->flags & FB_FIXED) && !(r->mode & 4)))
		return false;
	if (delta) {
		for (unsigned j = 0; j < r->nrel; j++) {
			uint16_t w = (uint16_t)(bytes[rel[j]] | bytes[rel[j] + 1] << 8) + delta;
			bytes[rel[j]] = (uint8_t)w;
			bytes[rel[j] + 1] = (uint8_t)(w >> 8);
		}
		for (unsigned j = 0; j < r->nfix; j++)
			if (fx[2 * j + 1] >> 12 == FX_MOVW) {
				unsigned b = fx[2 * j + 1] & 0xfff;
				xe_movw_at(code + fx[2 * j], bytes[b] | bytes[b + 1] << 8);
			}
		frk_stat_moved += r->nrel != 0;
	}
	return true;
}

#if FRK_FLASH
#include "frank/flash.h"
#include "pico/time.h"
#include "xjit/xj_fls.inc"
#endif

static void frk_fresh(void)
{
#if FRK_LEND
	xj_lent_back();
	frk_xwant = false;
	frk_nlend = 0;
	gfx_offer = frk_lend_on ? frk_offer : NULL;
#endif
	frk_pins_known = false;
	frk_npin = 0;
	frk_gave_up = false;
	frk_thr_n = 0;
	frk_pin_now = frk_pin_pct;
	frk_pm_on = false;
	frk_late = false;
	frk_nlate = 0;
	frk_refill = true;
}

/* the sidecar into the store (frk_n blocks after it; 0: not used) */
static void frk_load(uint16_t psp, int kind, uint32_t ident, frk_read_fn rd, void *ctx, uint32_t fsize)
{
	frk_n = 0;
	struct frk_hdr h;
	if (!frk_store || fsize < sizeof h || rd(ctx, 0, &h, sizeof h)) {
		printf("frk: %s: unreadable\n", frk_name);
		return;
	}
	const char *why = h.magic != FRK_MAGIC ? "not a sidecar" :
		h.abi != FRK_ABI || h.hdr_bytes != sizeof h || h.maxi != XJ_MAXI || h.nstubs != XJ_NSTUBS ||
		h.off_seg != XJB_SEG || h.off_xj != XJB_XJ ? "made for another layout" :
		h.src != XJ_SRC_HASH ? "made by another build of the translator" :
		h.kind != kind || h.ident != ident ? "made for another program" :
		sizeof h + 24ull * h.nblk + h.data_bytes > fsize ? "cut short" : NULL;
	if (why) {
		printf("frk: %s: %s, not used\n", frk_name, why);
		return;
	}
#if FRK_FLASH
	fls_dead = NULL;
	/* (more than half the store: the rest would be too small for the code
	 * it lacks. Doom 286, a demo it wasn't recorded with: 19 frames a
	 * second, not 27) */
	if (frk_flash_on && sizeof h + 24 * h.nblk + h.data_bytes + 4 * frk_hsize_for(h.nblk) + FRK_TAIL > frk_size / 2 &&
	    fls_load(&h, fsize, psp, rd, ctx)) {
		xj_keep_n = 0;
		frk_fresh();
		return;
	}
#endif
	/* the records (half the store at most), then as many blocks' data as
	 * fit with their hash */
	uint32_t nrec = h.nblk;
	if (sizeof h + 24ull * nrec > frk_size / 2)
		nrec = (frk_size / 2 - sizeof h) / 24;
	struct frk_blk *recs = (struct frk_blk *)(frk_store + sizeof h);
	if (rd(ctx, sizeof h, recs, 24 * nrec)) {
		printf("frk: %s: unreadable\n", frk_name);
		return;
	}
	uint8_t *data = (uint8_t *)(recs + nrec);
	const uint32_t room = frk_size - (uint32_t)(data - frk_store);
	unsigned k = 0;
	uint32_t end = 0;
	for (; k < nrec; k++) {
		if (recs[k].data != end)
			break;          /* (not the writer's order: malformed) */
		uint32_t e = end + frk_dsize(&recs[k]);
		if (e + 4ull * frk_hsize_for(k + 1) + FRK_TAIL > room || e > h.data_bytes)
			break;
		end = e;
	}
	if (k && rd(ctx, sizeof h + 24 * h.nblk, data, end)) {
		printf("frk: %s: unreadable\n", frk_name);
		return;
	}
	frk_blk = recs;
	frk_data = data;
	frk_psp = psp;
	frk_hsize = frk_hsize_for(k);
	frk_hash = (uint32_t *)(data + end);
	memset(frk_hash, 0, 4u * frk_hsize);
	frk_miss = frk_hash + frk_hsize;
	memset(frk_miss, 0, 8 * FRK_MISS);
	frk_nmiss = 0;
	xj_keep_n = 0;
	const uint16_t delta = (uint16_t)(psp - h.base_seg);
	frk_stat_moved = 0;
	for (unsigned i = 0; i < k; i++) {
		struct frk_blk *r = &recs[i];
		uint8_t *d = data + r->data;
		r->flags &= ~FB_DEAD;
		if (!frk_fit(r, d, delta)) {
			r->flags |= FB_DEAD;
			continue;
		}
		uint32_t lin = frk_csbase(r) + r->eip;
		unsigned hh = frk_hashof(lin);
		while (frk_hash[hh])
			hh = (hh + 1) & (frk_hsize - 1);
		frk_hash[hh] = i + 1;
	}
#if !XJ_AOT
	xj_far_n = k < xj_far_max ? k : xj_far_max;
	for (unsigned i = 0; i < xj_far_n; i++)
		xj_far_decl(i, (const uint16_t *)(data + recs[i].data), recs[i].code_hw);
#endif
	frk_n = k;
	frk_fresh();
	printf("frk: %s: %u of %lu blocks, %lu KB%s\n", frk_name, k, (unsigned long)h.nblk,
	       (unsigned long)((data + end - frk_store) / 1024), delta ? " (loaded at another segment)" : "");
}

/* the program's name, as NAME.FRK has it */
static void frk_set_name(const char *path)
{
	const char *b = path;
	for (const char *p = path; *p; p++)
		if (*p == '\\' || *p == '/' || *p == ':')
			b = p + 1;
	int n = 0;
	for (; b[n] && b[n] != '.' && n < 8; n++)
		frk_name[n] = b[n] >= 'a' && b[n] <= 'z' ? b[n] - 32 : b[n];
	memcpy(frk_name + n, ".FRK", 5);
}

void frk_print(void)
{
	printf("frk: %s %u blocks in the store (%lu KB), %lu taken, %lu changed since; %lu moved; "
	       "%u pinned (%lu KB, %u%% of the cache)%s, %lu put back; hot at %u; "
	       "%lu flushes kept them, %lu blocks not in the store; hot code asked for %lu found, %lu empty, %lu not\n",
	       frk_n ? frk_name : "-", frk_n, (unsigned long)(frk_size / 1024), (unsigned long)frk_stat_pull,
	       (unsigned long)frk_stat_vfail, (unsigned long)frk_stat_moved, frk_npin,
	       (unsigned long)(frk_stat_pinhw * 2 / 1024), frk_pin_now, frk_gave_up ? " until it was too small" : "",
	       (unsigned long)frk_stat_prefill, frk_hot,
	       (unsigned long)xj_stat_kflush, (unsigned long)frk_stat_fresh, (unsigned long)xj_stat_hot[0],
	       (unsigned long)xj_stat_hot[1], (unsigned long)xj_stat_hot[2]);
#if !XJ_AOT
	printf("frk: %lu blocks run from PSRAM (%s, after %u runs); %u links into the cache noted, %lu not made\n",
	       (unsigned long)xj_stat_far, frk_far_on ? "on" : "off", frk_far_hot, xj_nundo, (unsigned long)xj_stat_lfull);
#endif
#if FRK_LEND
	printf("frk: %u of the pins in the VGA's unused SRAM (last: %lu, %lu KB), %u links to them, given back %lu times\n", xj_x1 - xj_x0,
	       (unsigned long)frk_stat_lent, (unsigned long)(frk_stat_lentb / 1024), xj_nlentl, (unsigned long)frk_stat_unlent);
#endif
#if FRK_FLASH
	if (fls_dead && frk_n)
		printf("frk: from the flash: %u of %u blocks copied, %lu of %lu KB; full %lu times\n", xj_far_n, xj_far_max,
		       (unsigned long)((fls_free - fls_first) / 1024),
		       (unsigned long)((fls_end - fls_first) / 1024), (unsigned long)frk_stat_refill);
#endif
	for (unsigned i = 0; frk_miss && i < FRK_MISS; i++)
		if (frk_miss[2 * i])
			printf("frk: not in it: %04lx:%04lx (PSP %04x)\n", (unsigned long)(frk_miss[2 * i + 1] >> 4),
			       (unsigned long)(frk_miss[2 * i] - frk_miss[2 * i + 1]), frk_psp);
}

#if !XJ_AOT
/* ---- the board ---- */

void xj_l2_set(bool on);
void xj_l2_init(void *at, uint32_t ring, uint32_t tab);

/* no sidecar in the store: the run-time store's (xj_l2.inc) until one comes */
static void frk_lend(bool lend)
{
	uint32_t ring = 1u << 20;
	while (ring + ring / 16 > frk_size)
		ring /= 2;
	frk_miss = NULL;
	if (!lend || ring < 128u << 10)
		xj_l2_set(false);
	else
		xj_l2_init(frk_store, ring, ring / 16);
}

/* a sidecar is in the store: what it leaves is the run-time store's, for
 * the code it lacks (Wolf3D makes its drawers in memory) */
static void frk_lend_rest(void)
{
	uint8_t *at = (uint8_t *)(frk_miss + 2 * FRK_MISS);
	const uint32_t room = frk_size - (uint32_t)(at - frk_store);
	uint32_t ring = 1u << 20;
	while (ring + ring / 16 > room)
		ring /= 2;
	if (ring >= 128u << 10)
		xj_l2_init(at, ring, ring / 16);
}

void frk_init(void *store, uint32_t bytes)
{
	xj_far_init(store, bytes);              /* (the blocks not pinned run from the store) */
	frk_store = (uint8_t *)store + XJ_FAR_VENEERS;
	frk_size = bytes - XJ_FAR_VENEERS;
	frk_n = 0;
	frk_lend(true);
}

bool frk_wanted(void)
{
	return frk_store && xj_on;
}

void frk_reloc_reset(void) {}
void frk_reloc(uint32_t lin) { (void)lin; }

void frk_attach(uint16_t psp, uint16_t paras, int kind, uint32_t ident, const char *name,
		frk_read_fn rd, void *ctx, uint32_t fsize)
{
	(void)paras;
	if (!rd)
		return;         /* (none: a parent's stays; its blocks are checked anyway) */
	frk_set_name(name);
	xj_drop();              /* (the last one's blocks, before the store is written over) */
#if FCORE_ENABLE
	if (frk_n && frk_hot)
		fc_hot_runs = frk_saved_hot;
#endif
	frk_lend(false);
	frk_load(psp, kind, ident, rd, ctx, fsize);
	if (!frk_n)
		frk_lend(true);
#if FCORE_ENABLE
	const uint8_t was_hot = fc_hot_runs;
#endif
	if (frk_n && !frk_fls())
		frk_lend_rest();
#if FRK_FLASH
	else if (frk_n && fls_ring)
		xj_l2_init(fls_end, fls_ring, fls_ring / 16);
#endif
#if FCORE_ENABLE
	if (frk_n && frk_hot) {
		frk_saved_hot = was_hot;
		fc_hot_runs = frk_hot;
	}
#endif
}

void frk_exit(uint16_t psp)
{
	if (frk_n && psp == frk_psp) {
		frk_n = 0;
		xj_drop();
#if FRK_LEND
		gfx_offer = NULL;
#endif
#if FCORE_ENABLE
		if (frk_hot)
			fc_hot_runs = frk_saved_hot;
#endif
		frk_lend(true);
	}
}

#else
/* ---- the host runner: recording, writing, checking ---- */

const char *frk_rec_dir, *frk_rec_only;
bool frk_check_on, frk_written;

/* what xj_translate made of each block, besides its code */
#define XA_SKIP 0x40                    /* (not to be kept: a branch to an unknown address) */
struct xj_aot_info {
	uint32_t runs, fix0, rel0, byt0;
	uint16_t nfix, nrel, code_hw, nbytes;
	uint8_t flags;
};
static struct xj_aot_info xj_aot[XJ_BLKS];
static uint16_t *xa_fix, *xa_relo;      /* (fixups: two halfwords each; relocated words' bytes) */
static uint8_t *xa_byt;
static uint32_t xa_nfix, xa_capfix, xa_nrelo, xa_caprelo, xa_nbyt, xa_capbyt;
/* the block being made: its branches to stubs, its MOVWs of relocated words */
static struct { uint16_t *at; uint16_t ka; } xa_log[512];
static unsigned xa_nlog;
static bool xa_on, xa_bad, xa_fixed;
/* the relocated words' linear addresses: the program's (sorted), the loader's next */
static uint32_t *xa_rel, *xa_prel;
static uint32_t xa_nrel, xa_caprel, xa_nprel, xa_capprel;
static struct { bool on; uint16_t psp, paras; int kind; uint32_t ident; char name[13]; } frk_rec;
static uint32_t frk_ck_same, frk_ck_diff, frk_ck_miss, frk_ck_bytes;

static void *xa_grow(void *p, uint32_t *cap, uint32_t need, size_t el)
{
	if (need <= *cap)
		return p;
	uint32_t c = *cap ? *cap : 4096;
	while (c < need)
		c *= 2;
	p = realloc(p, (size_t)c * el);
	if (!p) {
		fprintf(stderr, "frk: out of memory\n");
		abort();
	}
	*cap = c;
	return p;
}

static void xj_aot_reset(void)
{
	memset(xj_aot, 0, sizeof xj_aot);
	xa_nfix = xa_nrelo = xa_nbyt = 0;
	xa_on = false;
	if (frk_rec.on && xj_stat_insns)
		printf("frk: the host's cache was flushed: %s keeps what runs from now on\n", frk_rec.name);
}

static void xj_aot_begin(void)
{
	xa_on = true;
	xa_nlog = 0;
	xa_bad = xa_fixed = false;
}

static void xj_aot_log(uint16_t *at, unsigned kind, unsigned arg)
{
	if (xa_nlog >= sizeof xa_log / sizeof xa_log[0]) {
		xa_bad = true;
		return;
	}
	xa_log[xa_nlog].at = at;
	xa_log[xa_nlog++].ka = (uint16_t)(kind << 12 | arg);
}

static void xj_aot_branch(uint16_t *at, const void *target, bool link)
{
	if (!xa_on)
		return;
	const uint16_t *tg = target;
	if (tg >= xj_stubs_end || tg < xj_code)
		return;         /* (in the block itself) */
	for (unsigned id = 0; id < XJ_NSTUBS; id++)
		if (xj_stub_at(id) == tg) {
			xj_aot_log(at, link ? FX_BL : FX_BW, id);
			return;
		}
	xa_bad = true;
}

static void xj_aot_movw(uint16_t *at, uint16_t boff)
{
	if (xa_on)
		xj_aot_log(at, FX_MOVW, boff);
}

/* the first relocated word at or after lin */
static uint32_t xa_lb(uint32_t lin)
{
	uint32_t lo = 0, hi = xa_nrel;
	while (lo < hi) {
		uint32_t m = (lo + hi) / 2;
		if (xa_rel[m] < lin)
			lo = m + 1;
		else
			hi = m;
	}
	return lo;
}

/* instruction d at ilin (byte boff of the block) is next: a relocated word
 * that is its immediate is a MOVW (xg_movimm), any other makes the block
 * the host's load segment's */
static void xj_aot_insn(xj_tr *t, const xj_insn *d, uint32_t ilin, uint32_t boff, bool native)
{
	t->rwhich = 0;
	if (!xa_nrel || !native)
		return;         /* (cpu_exec1 reads an interpreted one's bytes) */
	for (uint32_t i = xa_lb(ilin ? ilin - 1 : 0); i < xa_nrel && xa_rel[i] < ilin + d->len; i++) {
		uint32_t s = xa_rel[i];
		int which = 0;
		if (s >= ilin && s + 2 == ilin + d->len && !t->rwhich) {
			if ((d->op == 0x9a || d->op == 0xea) && d->osz == 2)
				which = 2;
			else if (((d->op >= 0xb8 && d->op <= 0xbf) || d->op == 0xc7 || d->op == 0x68) && d->immsz == 2)
				which = 1;
		}
		if (which) {
			t->rwhich = which;
			t->roff = boff + (s - ilin);
		} else
			xa_fixed = true;
	}
}

static void xj_aot_insn_done(xj_tr *t)
{
	if (t->rwhich)
		xa_fixed = true;        /* (the word wasn't copied by xg_movimm) */
	t->rwhich = 0;
}

static void frk_check(CPUI386 *cpu, struct xj_blk *bk, uint32_t bytes);

/* bk is made (its code up to xj_free): what the sidecar needs of it */
static void xj_aot_end(CPUI386 *cpu, struct xj_blk *bk, uint32_t bytes)
{
	xa_on = false;
	struct xj_aot_info *a = &xj_aot[bk - xj_blks];
	*a = (struct xj_aot_info){ 0 };
	const uint16_t *e = xj_entry(bk);
	a->code_hw = (uint16_t)(xj_free - e);
	if (xa_bad || xa_nlog > 255 || xj_free - e > 0xffff)
		a->flags |= XA_SKIP;
	xa_fix = xa_grow(xa_fix, &xa_capfix, 2 * (xa_nfix + xa_nlog), 2);
	a->fix0 = xa_nfix;
	for (unsigned k = 0; k < xa_nlog; k++) {
		xa_fix[2 * xa_nfix] = (uint16_t)(xa_log[k].at - e);
		xa_fix[2 * xa_nfix++ + 1] = xa_log[k].ka;
	}
	a->nfix = (uint16_t)xa_nlog;
	/* the relocated words in its bytes (one across its edge: the host's only) */
	uint32_t lin = bk->lin;
	a->rel0 = xa_nrelo;
	for (uint32_t i = xa_lb(lin ? lin - 1 : 0); i < xa_nrel && xa_rel[i] < lin + bytes; i++) {
		uint32_t s = xa_rel[i];
		if (s < lin || s + 2 > lin + bytes) {
			xa_fixed = true;
			continue;
		}
		xa_relo = xa_grow(xa_relo, &xa_caprelo, xa_nrelo + 1, 2);
		xa_relo[xa_nrelo++] = (uint16_t)(s - lin);
		a->nrel++;
	}
	if (a->nrel > 255)
		a->flags |= XA_SKIP;
	xa_byt = xa_grow(xa_byt, &xa_capbyt, xa_nbyt + bytes, 1);
	a->byt0 = xa_nbyt;
	memcpy(xa_byt + xa_nbyt, cpu->phys_mem + lin, bytes);
	xa_nbyt += bytes;
	a->nbytes = (uint16_t)bytes;
	if (xa_fixed)
		a->flags |= FB_FIXED;
	if (frk_check_on && frk_n)
		frk_check(cpu, bk, bytes);
}

/* the blocks bk goes on to, made too (a branch not taken on the host, the
 * code after a CALL, a block's fall-through), and theirs, depth steps on:
 * the board's blocks start where its own run leads them, and a block
 * there that the host never made is translated on the board */
#define XA_SUCC_DEPTH 12
static void xj_aot_succ_n(CPUI386 *cpu, struct xj_blk *bk, int depth)
{
	const uint32_t csbase = bk->csbase, ipmask = bk->mode & 1 ? 0xffffffffu : 0xffff;
	const uint16_t mode = bk->mode;
	uint32_t eip = bk->lin - csbase;
	for (int i = 0; i + 1 < bk->ninsn; i++)
		eip = (eip + (xj_meta(bk, i)[1] & XM_LEN)) & ipmask;
	const uint8_t *p = xj_code_at(cpu, csbase + eip);
	if (!p)
		return;
	xj_insn d;
	xj_decode(&d, p, mode & 1);
	uint32_t to[2][2];
	int n = 0;
	bool fall = true;
	if (xj_ends(&d)) {
		switch (d.op) {
		case 0x70 ... 0x7f: case 0x180 ... 0x18f: case 0xe0 ... 0xe3: case 0xe8:
			to[n][0] = csbase;
			to[n++][1] = xj_target(&d, eip, ipmask);
			break;
		case 0xe9: case 0xeb:
			to[n][0] = csbase;
			to[n++][1] = xj_target(&d, eip, ipmask);
			fall = false;
			break;
		case 0x9a: case 0xea:
			if (!(mode & 4)) {
				to[n][0] = (uint32_t)d.imm2 << 4;
				to[n++][1] = d.imm & 0xffff;
			}
			fall = d.op == 0x9a;
			break;
		case 0xc2: case 0xc3: case 0xca: case 0xcb: case 0xcf:
			fall = false;
			break;
		case 0xff:
			fall = d.reg != 4 && d.reg != 5;
			break;
		}
	}
	if (fall) {
		to[n][0] = csbase;
		to[n++][1] = (eip + d.len) & ipmask;
	}
	const uint32_t gen = xj_gen;
	for (int i = 0; i < n && gen == xj_gen; i++) {
		uint32_t cb = to[i][0], lin = cb + to[i][1];
		if (xj_find(lin, cb, mode) || xj_block_len(cpu, lin, cb, mode) <= 0)
			continue;
		struct xj_blk *nb = xj_translate(cpu, lin, cb, mode);
		if (nb && nb->ninsn && depth > 1 && gen == xj_gen)
			xj_aot_succ_n(cpu, nb, depth - 1);
	}
}

static void xj_aot_succ(CPUI386 *cpu, struct xj_blk *bk)
{
	xj_aot_succ_n(cpu, bk, XA_SUCC_DEPTH);
}

/* ---- the file ---- */

/* where block i goes on without a branch taken (false: nowhere), and how
 * much of its count goes there: all (a block cut short) or half (a
 * conditional branch's other way) */
static bool xa_fall(unsigned i, uint32_t *fall, bool *half)
{
	const struct xj_blk *bk = &xj_blks[i];
	const struct xj_aot_info *a = &xj_aot[i];
	uint32_t off = 0;
	for (int k = 0; k + 1 < bk->ninsn; k++)
		off += xj_meta(bk, k)[1] & XM_LEN;
	if (off >= a->nbytes)
		return false;
	uint8_t buf[16] = { 0 };
	memcpy(buf, xa_byt + a->byt0 + off, a->nbytes - off < 16 ? a->nbytes - off : 16);
	xj_insn d;
	xj_decode(&d, buf, bk->mode & 1);
	*half = false;
	if (xj_ends(&d)) {
		switch (d.op) {
		case 0x70 ... 0x7f: case 0x180 ... 0x18f: case 0xe0 ... 0xe3:
			*half = true;
			break;
		default:
			return false;   /* (a CALL's return comes by RET: counted) */
		}
	}
	*fall = (bk->lin - bk->csbase + off + d.len) & (bk->mode & 1 ? 0xffffffffu : 0xffff);
	return true;
}

/* fcore counts a block only when a branch is taken to it: the code after a
 * branch not taken, or after a block cut at XJ_MAXI, gets its share of the
 * block before it */
static void xa_spread_runs(const unsigned *ix, unsigned n)
{
	for (int pass = 0; pass < 8; pass++) {
		bool changed = false;
		for (unsigned k = 0; k < n; k++) {
			const struct xj_blk *bk = &xj_blks[ix[k]];
			uint32_t fall;
			bool half;
			if (!xj_aot[ix[k]].runs || !xa_fall(ix[k], &fall, &half))
				continue;
			struct xj_blk *to = xj_find(bk->csbase + fall, bk->csbase, bk->mode);
			if (!to)
				continue;
			uint32_t r = xj_aot[ix[k]].runs >> half, *tr = &xj_aot[to - xj_blks].runs;
			if (*tr < r) {
				*tr = r;
				changed = true;
			}
		}
		if (!changed)
			break;
	}
}

static uint32_t xa_runs(unsigned i) { return xj_aot[i].runs; }
static int xa_cmp(const void *a, const void *b)
{
	uint32_t ra = xa_runs(*(const unsigned *)a), rb = xa_runs(*(const unsigned *)b);
	return ra != rb ? (ra < rb ? 1 : -1) : (*(const unsigned *)a < *(const unsigned *)b ? -1 : 1);
}

static bool frk_rec_wanted(const char *name)
{
	if (!frk_rec_only)
		return true;
	char want[13];
	strncpy(want, frk_name, sizeof want);
	frk_set_name(frk_rec_only);
	bool same = !strcmp(frk_name, name);
	strncpy(frk_name, want, sizeof want);
	return same;
}

static void frk_write(void)
{
	frk_rec.on = false;
	if (!frk_rec_wanted(frk_rec.name))
		return;
	unsigned *ix = malloc(sizeof *ix * XJ_BLKS), n = 0, hot = 0;
	uint64_t insns = 0;
	for (unsigned i = 1; i < xj_nblks; i++) {
		const struct xj_blk *bk = &xj_blks[i];
		const struct xj_aot_info *a = &xj_aot[i];
		if (!bk->ninsn || xj_isdead(bk) || (a->flags & XA_SKIP) || !a->code_hw || (bk->csbase & 15) ||
		    (bk->mode & 4 ? bk->csbase >> 23 != 0 : (bk->csbase >> 4) < frk_rec.psp ||
		     (bk->csbase >> 4) >= (uint32_t)frk_rec.psp + frk_rec.paras))
			continue;
		ix[n++] = i;
		hot += a->runs != 0;
		insns += bk->ninsn;
	}
	xa_spread_runs(ix, n);
	hot = 0;
	for (unsigned k = 0; k < n; k++)
		hot += xj_aot[ix[k]].runs != 0;
	qsort(ix, n, sizeof *ix, xa_cmp);
	if (getenv("FRK_DEBUG"))
		printf("frk: %u blocks made, %lu flushes, %lu killed by writes\n", xj_nblks - 1,
		       (unsigned long)xj_stat_flushes, (unsigned long)xj_stat_kill);
	static char path[1024];
	snprintf(path, sizeof path, "%s/%s", frk_rec_dir, frk_rec.name);
	FILE *f = fopen(path, "wb");
	if (!f) {
		printf("frk: %s: can't write\n", path);
		free(ix);
		return;
	}
	struct frk_hdr h = { FRK_MAGIC, FRK_ABI, sizeof h, XJ_MAXI, (uint8_t)frk_rec.kind, XJ_NSTUBS, XJB_SEG, XJB_XJ,
			     frk_rec.psp, 0, XJ_SRC_HASH, frk_rec.ident, n, 0, 0 };
	struct frk_blk *recs = calloc(n ? n : 1, sizeof *recs);
	uint32_t data = 0;
	unsigned fixed = 0;
	for (unsigned k = 0; k < n; k++) {
		const struct xj_blk *bk = &xj_blks[ix[k]];
		const struct xj_aot_info *a = &xj_aot[ix[k]];
		recs[k] = (struct frk_blk){ bk->lin - bk->csbase, a->runs, data, (uint16_t)((bk->csbase >> 4) - (bk->mode & 4 ? 0 : frk_rec.psp)),
					    a->code_hw, a->nbytes, (uint8_t)bk->mode, bk->ninsn, bk->ehw,
					    (uint8_t)((a->flags & FB_FIXED) | (bk->mode & 4 ? bk->csbase >> 20 << FB_CSH : 0)), (uint8_t)a->nfix, (uint8_t)a->nrel };
		fixed += (a->flags & FB_FIXED) != 0;
		data += frk_dsize(&recs[k]);
	}
	h.data_bytes = data;
	fwrite(&h, sizeof h, 1, f);
	fwrite(recs, sizeof *recs, n, f);
	for (unsigned k = 0; k < n; k++) {
		const unsigned i = ix[k];
		const struct xj_blk *bk = &xj_blks[i];
		const struct xj_aot_info *a = &xj_aot[i];
		long at = ftell(f);
		fwrite(xj_entry(bk), 2, a->code_hw, f);
		fwrite(&xj_mpool[xj_mstart[i]], 2, bk->ninsn, f);
		fwrite(&xa_fix[2 * a->fix0], 4, a->nfix, f);
		fwrite(&xa_relo[a->rel0], 2, a->nrel, f);
		fwrite(&xa_byt[a->byt0], 1, a->nbytes, f);
		static const uint8_t zero[4];
		fwrite(zero, 1, (size_t)(frk_dsize(&recs[k]) - (ftell(f) - at)), f);
	}
	fclose(f);
	frk_written = frk_rec_only != NULL;
	printf("frk: wrote %s: %u blocks (%u run, %u at this load segment only), %llu instructions, %lu KB\n", path, n,
	       hot, fixed, (unsigned long long)insns, (unsigned long)((sizeof h + 24ull * n + data) / 1024));
	free(recs);
	free(ix);
}

/* ---- checking: a block made now against the sidecar's ---- */

static void frk_check(CPUI386 *cpu, struct xj_blk *bk, uint32_t bytes)
{
	struct frk_blk *r = frk_find(bk->lin, bk->csbase, bk->mode);
	if (!r) {
		if (getenv("FRK_DEBUG") && frk_ck_miss < 40)
			printf("frk: check: not in it: %04x:%04lx (PSP %04x) mode %u, %u instructions\n",
			       (unsigned)(bk->csbase >> 4), (unsigned long)(bk->lin - bk->csbase), frk_psp, bk->mode, bk->ninsn);
		frk_ck_miss++;
		return;
	}
	if (r->x86_len != bytes || !frk_verify(cpu, r, bk->lin)) {
		frk_ck_bytes++;
		return;
	}
	const struct xj_aot_info *a = &xj_aot[bk - xj_blks];
	uint16_t *e = xj_entry(bk);
	bool same = r->ninsn == bk->ninsn && r->ehw == bk->ehw && r->code_hw == a->code_hw;
	if (same) {
		static uint16_t save[0x10000];
		memcpy(save, e, 2u * a->code_hw);
		frk_place(e, r);
		same = !memcmp(save, e, 2u * a->code_hw) &&
			!memcmp(&xj_mpool[xj_mstart[bk - xj_blks]], frk_data + r->data + 2u * r->code_hw, 2u * r->ninsn);
		if (!same && frk_ck_diff < 5) {
			printf("frk: check: %04x:%04lx differs:", (unsigned)(bk->csbase >> 4), (unsigned long)(bk->lin - bk->csbase));
			for (unsigned k = 0; k < a->code_hw; k++)
				if (save[k] != e[k]) {
					printf(" hw %u %04x/%04x", k, save[k], e[k]);
					break;
				}
			printf("\n");
		}
		memcpy(e, save, 2u * a->code_hw);
	}
	if (same)
		frk_ck_same++;
	else
		frk_ck_diff++;
}

/* ---- the kernel's calls ---- */

bool frk_wanted(void)
{
	return frk_rec_dir || frk_check_on;
}

void frk_init(void *store, uint32_t bytes) { (void)store; (void)bytes; }

void frk_reloc_reset(void)
{
	xa_nprel = 0;
}

void frk_reloc(uint32_t lin)
{
	xa_prel = xa_grow(xa_prel, &xa_capprel, xa_nprel + 1, 4);
	xa_prel[xa_nprel++] = lin;
}

static int xa_ucmp(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
	return x < y ? -1 : x > y;
}

void frk_attach(uint16_t psp, uint16_t paras, int kind, uint32_t ident, const char *name,
		frk_read_fn rd, void *ctx, uint32_t fsize)
{
	if (frk_rec.on)
		frk_write();            /* (the parent's, before its child's) */
	/* the program's relocations, for what xj_translate makes from now on */
	xa_rel = xa_grow(xa_rel, &xa_caprel, xa_nprel + 1, 4);
	memcpy(xa_rel, xa_prel, 4u * xa_nprel);
	xa_nrel = xa_nprel;
	qsort(xa_rel, xa_nrel, 4, xa_ucmp);
	xa_nprel = 0;
	if (!xj_stubs_end)
		xj_init();
	xj_flush();
	frk_set_name(name);
	if (frk_rec_dir) {
		frk_rec.on = true;
		frk_rec.psp = psp;
		frk_rec.paras = paras;
		frk_rec.kind = kind;
		frk_rec.ident = ident;
		memcpy(frk_rec.name, frk_name, sizeof frk_rec.name);
		printf("frk: recording %s (PSP %04x, %u paragraphs, %lu relocations)\n", frk_name, psp, paras,
		       (unsigned long)xa_nrel);
	}
	if (frk_check_on && rd) {
		if (!frk_store) {
			frk_size = 32u << 20;
			frk_store = malloc(frk_size);
		}
		frk_load(psp, kind, ident, rd, ctx, fsize);
	}
}

void frk_exit(uint16_t psp)
{
	if (frk_rec.on && psp == frk_rec.psp)
		frk_write();
	if (frk_n && psp == frk_psp) {
		printf("frk: check %s: %lu blocks the same, %lu different, %lu not in it, %lu with other bytes\n", frk_name,
		       (unsigned long)frk_ck_same, (unsigned long)frk_ck_diff, (unsigned long)frk_ck_miss,
		       (unsigned long)frk_ck_bytes);
		frk_n = 0;
	}
}

void frk_host_finish(void)
{
	if (frk_rec.on)
		frk_write();
	if (frk_n)
		frk_exit(frk_psp);
}
#endif
