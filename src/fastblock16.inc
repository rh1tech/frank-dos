/*
 * frank-dos — the 16-bit block engine (jit=3), included by i386.c after the
 * fast loops (their macros and flag helpers are its own).
 *
 * Real-mode code is decoded once into blocks: runs of pre-decoded ops, up
 * to a branch, a block's length or an instruction it lacks. An op is a
 * handler (its offset from fb_exec's dispatch base: computed goto), the
 * instruction's IP and its operands decoded (an effective address as its
 * registers, displacement and segment; registers; an immediate). A block
 * runs op to op with no fetch, no prefix loop, no ModRM decode; the step
 * count and the IRQ check are once a block. A direct branch's op keeps the
 * block it went to last time (linked, no lookup the next time). Blocks are
 * found by CS:IP in a hash of their linear address; the cache is all
 * dropped when it is full, and when guest code is written: the pages that
 * have blocks are marked as the translator's are (xlat_host.inc), so a
 * store to one takes translate_laddr's slow way and comes here.
 *
 * The flags are cpu_exec1's lazy ones and memory goes through the TLB as
 * in the fast loops, so an op that can't do its instruction (a TLB miss to
 * VGA, a divide error) gives it to cpu_exec1 as it stands, from its IP,
 * before it has changed anything. So does an instruction no handler has.
 * Protected mode, V86 and TF: cpu_exec1 alone (jit=2 is for those).
 */
#if FB16_ENABLE

#if EXEC1_OVERLAY
#define FB_ATTR __attribute__((section(".ovl_fb.fb_exec"), noinline))
#define FB_DATA(name) __attribute__((section(".ovl_fb." #name)))
#else
#define FB_ATTR __attribute__((noinline))
#define FB_DATA(name)
#endif

#define FB_OPS    3072u         /* 12 bytes each */
#define FB_BLKS   1024u
#define FB_HASH   1024u
#ifndef FB_MAXI
#define FB_MAXI   48            /* instructions a block (tools/cpubench: 1, each one checked) */
#endif

struct fbop {
	int32_t h;              /* the handler: its offset from fb_exec's base */
	u32 x;                  /* operands */
	u16 ip;                 /* the instruction's IP */
	u16 l;                  /* a branch: the block it went to (0: none yet) */
};
struct fbblk {
	u32 lin;                /* CS:IP's linear address */
	u16 cs;
	u16 first;              /* its first op */
	u16 ninsn;              /* the instructions its ops do */
	u16 hnext;              /* the hash chain */
};

static struct fbop FB_DATA(ops) fb_ops[FB_OPS];
static struct fbblk FB_DATA(blks) fb_blks[FB_BLKS];   /* (0: none) */
static u16 FB_DATA(hash) fb_hash[FB_HASH];
static unsigned fb_nops, fb_nblks = 1;
static u32 fb_gen;              /* bumped by every flush: links made before it are gone */
static bool fb_on;              /* jit=3 runs (the variant is in SRAM) */
static bool fb_used;            /* blocks exist: guest writes are checked */
uint32_t fb_stat_blocks, fb_stat_flushes, fb_stat_interp, fb_stat_fallbacks, fb_stat_inval;
uint32_t fb_stat_ret[4], fb_stat_ret_ip[4];     /* (~C jit~: fb_exec's returns: lookup, interp's two, !fb_mode) */

/* the pages with blocks; outside the overlay: translate_laddr reads it */
#define FB_PAGES (0x110000u >> 12)
static uint32_t fb_pages[(FB_PAGES + 31) / 32];

static inline bool fb_page_marked(uword page)
{
	return page < FB_PAGES && (fb_pages[page >> 5] >> (page & 31) & 1);
}

static void fb_flush(void)
{
	memset(fb_hash, 0, sizeof fb_hash);
	memset(fb_pages, 0, sizeof fb_pages);
	fb_nops = 0;
	fb_nblks = 1;
	fb_gen++;
	fb_used = false;
	fb_stat_flushes++;
}

/* another variant in SRAM: the cache's memory is its code now, so nothing
 * may flush it (fb_note_write); the page marks go */
static void fb_release(void)
{
	fb_used = false;
	memset(fb_pages, 0, sizeof fb_pages);
}

/* memory written that may hold blocks (a guest store through translate_laddr,
 * DMA, a disk, the kernel): all of them go */
static void __attribute__((noinline, unused)) fb_note_write(uword lin, uword len)
{
	if (!fb_used || !len)
		return;
	for (uword pg = lin >> 12; pg <= (lin + len - 1) >> 12; pg++)
		if (fb_page_marked(pg)) {
			fb_flush();
			fb_stat_inval++;
			return;
		}
}

static inline unsigned fb_hashf(uword lin)
{
	return (lin ^ (lin >> 10)) & (FB_HASH - 1);
}

static inline unsigned fb_find(uword lin, u16 cs)
{
	for (unsigned b = fb_hash[fb_hashf(lin)]; b; b = fb_blks[b].hnext)
		if (fb_blks[b].lin == lin && fb_blks[b].cs == cs)
			return b;
	return 0;
}

/* ---- the handlers, by name: the decoder emits these, fb_exec has their labels */
#define FB_ALU_NAMES(X, OP) X(alu##OP##_mb) X(alu##OP##_mw) X(alu##OP##_bm) X(alu##OP##_wm) \
	X(alu##OP##_rb) X(alu##OP##_rw) X(alu##OP##_ib) X(alu##OP##_iw) X(alu##OP##_mib) X(alu##OP##_miw)
#define FB_HANDLERS(X) \
	FB_ALU_NAMES(X, 0) FB_ALU_NAMES(X, 1) FB_ALU_NAMES(X, 2) FB_ALU_NAMES(X, 3) \
	FB_ALU_NAMES(X, 4) FB_ALU_NAMES(X, 5) FB_ALU_NAMES(X, 6) FB_ALU_NAMES(X, 7) \
	X(mov_mb) X(mov_mw) X(mov_bm) X(mov_wm) X(mov_rb) X(mov_rw) X(mov_ib) X(mov_iw) \
	X(mov_mib) X(mov_miw) X(mov_ms) X(mov_rs) X(mov_sm) X(mov_sr) X(lea) \
	X(test_mb) X(test_mw) X(test_rb) X(test_rw) X(test_ib) X(test_iw) X(test_mib) X(test_miw) \
	X(xchg_rb) X(xchg_rw) X(xchg_mb) X(xchg_mw) \
	X(inc_w) X(dec_w) X(inc_b) X(dec_b) X(inc_mb) X(dec_mb) X(inc_mw) X(dec_mw) \
	X(push_r) X(pop_r) X(push_s) X(pop_s) X(push_i) X(push_m) \
	X(cbw) X(cwd) X(clc) X(stc) X(cmc) X(cld) X(std) X(xlat) \
	X(shift_r) X(shift_m) X(grp3_r) X(grp3_m) X(imul3_r) X(imul3_m) X(imul2_r) X(imul2_m) \
	X(movzx_r) X(movzx_m) X(movsx_r) X(movsx_m) X(les) X(lds) X(enter) X(leave) \
	X(t_jmp) X(t_jcc) X(t_call) X(t_ret) X(t_loop) X(t_jmpr) X(t_jmpm) X(t_callr) X(t_callm) \
	X(t_retf) X(t_callf) X(t_jmpf) X(t_ft) X(t_interp)
#define FB_ENUM(n) FBH_##n,
enum { FBH_data = -1, FB_HANDLERS(FB_ENUM) FBH_N };
#undef FB_ENUM

/* ---- operands: an effective address in x: [15:0] the displacement, [18:16]
 * the base register, [21:19] the index, bit 22/23 they are there, [26:24] the
 * segment (an override's, else DS or SS), [29:27] the ModRM reg field */
#define FB_X_EA(disp, base, idx, hb, hi, seg, reg) \
	((u32)(u16)(disp) | (u32)(base) << 16 | (u32)(idx) << 19 | (u32)(hb) << 22 | (u32)(hi) << 23 | \
	 (u32)(seg) << 24 | (u32)(reg) << 27)
#define FB_EA(x) (((REGi(((x) >> 16) & 7) & -(uword)(((x) >> 22) & 1)) + \
		   (REGi(((x) >> 19) & 7) & -(uword)(((x) >> 23) & 1)) + (x)) & 0xffff)
#define FB_LA(x) (cpu->seg[((x) >> 24) & 7].base + FB_EA(x))
#define FB_REGF(x) (((x) >> 27) & 7)

/* ---- the decoder */
typedef struct {
	struct fbop *op;        /* the next op */
	const int32_t *off;     /* the handlers' offsets */
	unsigned ni;            /* the instruction's index in the block */
	bool term;              /* a branch was emitted: its data slot next */
} fbc_t;

/* an op; l: its instruction's index (a fall back counts the rest by it;
 * the handlers can't be told apart by offset: identical ones are merged) */
static inline struct fbop *fbc_emit(fbc_t *c, int h, u32 x, u16 ip)
{
	struct fbop *o = c->op++;
	o->h = h >= 0 ? c->off[h] : 0;
	o->x = x;
	o->ip = ip;
	/* (a branch and its data slot: l is their links, none yet; the
	 * branches are last in FB_HANDLERS) */
	bool link = h >= FBH_t_jmp || (h < 0 && c->term);
	c->term = h >= FBH_t_jmp;
	o->l = link ? 0 : c->ni;
	return o;
}

/* ModRM at q (16-bit addressing): an effective address (mod != 3), or the
 * register in rm; the bytes it takes */
static int fbc_modrm(const u8 *q, int ovr, u32 *x, bool *reg3)
{
	static const u8 base[8] = { 3, 3, 5, 5, 6, 7, 5, 3 };
	static const u8 idx[8] = { 6, 7, 6, 7, 0, 0, 0, 0 };
	u8 m = q[0];
	int mod = m >> 6, rm = m & 7, reg = (m >> 3) & 7;
	*reg3 = mod == 3;
	if (mod == 3) {
		*x = rm | reg << 3 | (u32)reg << 27;
		return 1;
	}
	int n = 1;
	u16 disp = 0;
	bool hb = true, hi = rm < 4;
	int seg = (rm == 2 || rm == 3 || rm == 6) ? SEG_SS : SEG_DS;
	if (mod == 0 && rm == 6) {
		disp = q[1] | q[2] << 8;
		n += 2;
		hb = false;
		seg = SEG_DS;
	} else if (mod == 1) {
		disp = (s8)q[1];
		n += 1;
	} else if (mod == 2) {
		disp = q[1] | q[2] << 8;
		n += 2;
	}
	if (ovr >= 0)
		seg = ovr;
	*x = FB_X_EA(disp, base[rm], idx[rm], hb, hi, seg, reg);
	return n;
}

/* a block from CS:ip (lin): its index, 0 if there is no room */
static unsigned __attribute__((noinline)) fb_compile(CPUI386 *cpu, uword lin, u16 ip, const int32_t *off)
{
	if (fb_nblks >= FB_BLKS || fb_nops + 2u * FB_MAXI + 4u > FB_OPS)
		fb_flush();
	/* (plain memory below 1 MB: conventional, upper memory blocks, the ROM;
	 * not the VGA window, which plain_page refuses) */
	if (lin + 16 > 0x100000u || lin + 16 > (uword)cpu->phys_mem_size || !plain_page(cpu, lin & ~0xfffu))
		return 0;
	const u8 *mem = cpu->phys_mem;
	const uword csb = cpu->seg[SEG_CS].base;
	unsigned bi = fb_nblks++;
	struct fbblk *bk = &fb_blks[bi];
	fbc_t c = { &fb_ops[fb_nops], off, 0, false };
	bk->lin = lin;
	bk->cs = cpu->seg[SEG_CS].sel;
	bk->first = fb_nops;
	u16 cur = ip;
	unsigned ninsn = 0;
	for (;;) {
		uword il = csb + cur;
		if (ninsn >= FB_MAXI || (il & 0xfff) > 0x1000u - 16 || cur > 0xfff0) {
			if (!ninsn)
				fbc_emit(&c, FBH_t_interp, 0, cur);
			else
				fbc_emit(&c, FBH_t_ft, cur, cur);
			break;
		}
		const u8 *q = mem + il;
		int ovr = -1, np = 0;
		for (;;) {
			u8 pb = q[np];
			if (pb == 0x26 || pb == 0x2e || pb == 0x36 || pb == 0x3e)
				ovr = (pb >> 3) & 3;
			else if (pb == 0x64 || pb == 0x65)
				ovr = pb == 0x64 ? SEG_FS : SEG_GS;
			else if (pb != 0xf0)
				break;
			if (++np > 4)
				break;
		}
		const u8 *p = q + np;
		u8 b = *p++;
		u32 x;
		bool r3;
		int n;
		u16 nip;
#define FBC_LEN(k) (nip = (u16)(cur + (u16)((p - q) + (k))))
#define FBC_STOP() do { fbc_emit(&c, FBH_t_interp, 0, cur); goto done; } while (0)
		if (b < 0x40 && (b & 7) < 6) {                  /* ALU */
			int opn = b >> 3, form = b & 7;
			int h0 = FBH_alu0_mb + opn * (FBH_alu1_mb - FBH_alu0_mb);
			if (form < 4) {
				n = fbc_modrm(p, ovr, &x, &r3);
				FBC_LEN(n);
				if (r3) {
					int rm = x & 7, rg = (x >> 3) & 7;
					/* (00/01: E op= G, the E register the destination; 02/03: G op= E) */
					u32 rx = form < 2 ? (rm | rg << 3) : (rg | rm << 3);
					fbc_emit(&c, h0 + 4 + (form & 1), rx, cur);
				} else
					fbc_emit(&c, h0 + form, x, cur);
			} else if (form == 4) {
				FBC_LEN(1);
				fbc_emit(&c, h0 + 6, (u32)p[0] << 16, cur);          /* (AL,Ib: alu_ib on AL) */
			} else {
				FBC_LEN(2);
				fbc_emit(&c, h0 + 7, (u32)(p[0] | p[1] << 8) << 16, cur);     /* (AX,Iw) */
			}
		} else if (b == 0x06 || b == 0x0e || b == 0x16 || b == 0x1e) {
			FBC_LEN(0);
			fbc_emit(&c, FBH_push_s, b >> 3, cur);
		} else if (b == 0x07 || b == 0x1f) {
			FBC_LEN(0);
			fbc_emit(&c, FBH_pop_s, b >> 3, cur);
		} else if (b >= 0x40 && b < 0x60) {
			FBC_LEN(0);
			static const int8_t h4[4] = { FBH_inc_w, FBH_dec_w, FBH_push_r, FBH_pop_r };
			fbc_emit(&c, h4[(b >> 3) & 3], b & 7, cur);
		} else if (b == 0x68 || b == 0x6a) {
			u16 v = b == 0x68 ? (u16)(p[0] | p[1] << 8) : (u16)(s8)p[0];
			FBC_LEN(b == 0x68 ? 2 : 1);
			fbc_emit(&c, FBH_push_i, v, cur);
		} else if (b == 0x69 || b == 0x6b) {
			n = fbc_modrm(p, ovr, &x, &r3);
			u16 v = b == 0x69 ? (u16)(p[n] | p[n + 1] << 8) : (u16)(s8)p[n];
			FBC_LEN(n + (b == 0x69 ? 2 : 1));
			fbc_emit(&c, r3 ? FBH_imul3_r : FBH_imul3_m, x, cur);
			fbc_emit(&c, FBH_data, v, cur);
		} else if (b >= 0x70 && b < 0x80) {
			FBC_LEN(1);
			fbc_emit(&c, FBH_t_jcc, (u16)(nip + (s8)p[0]) | (u32)nip << 16, cur);
			fbc_emit(&c, FBH_data, b & 15, cur);
			ninsn++;
			break;
		} else if (b >= 0x80 && b <= 0x83) {
			n = fbc_modrm(p, ovr, &x, &r3);
			int opn = FB_REGF(x), h0 = FBH_alu0_mb + opn * (FBH_alu1_mb - FBH_alu0_mb);
			u16 v;
			if (b == 0x81) {
				v = p[n] | p[n + 1] << 8;
				FBC_LEN(n + 2);
			} else {
				v = b == 0x83 ? (u16)(s8)p[n] : p[n];
				FBC_LEN(n + 1);
			}
			bool w = b & 1;
			if (r3)
				fbc_emit(&c, h0 + (w ? 7 : 6), (x & 7) | (u32)v << 16, cur);
			else {
				fbc_emit(&c, h0 + (w ? 9 : 8), x, cur);
				fbc_emit(&c, FBH_data, v, cur);
			}
		} else if (b == 0x84 || b == 0x85) {
			n = fbc_modrm(p, ovr, &x, &r3);
			FBC_LEN(n);
			fbc_emit(&c, r3 ? (b & 1 ? FBH_test_rw : FBH_test_rb) : (b & 1 ? FBH_test_mw : FBH_test_mb), x, cur);
		} else if (b == 0x86 || b == 0x87) {
			n = fbc_modrm(p, ovr, &x, &r3);
			FBC_LEN(n);
			fbc_emit(&c, r3 ? (b & 1 ? FBH_xchg_rw : FBH_xchg_rb) : (b & 1 ? FBH_xchg_mw : FBH_xchg_mb), x, cur);
		} else if (b >= 0x88 && b <= 0x8b) {
			n = fbc_modrm(p, ovr, &x, &r3);
			FBC_LEN(n);
			if (r3) {
				int rm = x & 7, rg = (x >> 3) & 7;
				u32 rx = b < 0x8a ? (rm | rg << 3) : (rg | rm << 3);
				fbc_emit(&c, b & 1 ? FBH_mov_rw : FBH_mov_rb, rx, cur);
			} else {
				static const int8_t hm[4] = { FBH_mov_mb, FBH_mov_mw, FBH_mov_bm, FBH_mov_wm };
				fbc_emit(&c, hm[b - 0x88], x, cur);
			}
		} else if (b == 0x8c) {
			n = fbc_modrm(p, ovr, &x, &r3);
			if (FB_REGF(x) > 5)
				FBC_STOP();
			FBC_LEN(n);
			fbc_emit(&c, r3 ? FBH_mov_rs : FBH_mov_ms, x, cur);
		} else if (b == 0x8d) {
			n = fbc_modrm(p, ovr, &x, &r3);
			if (r3)
				FBC_STOP();
			FBC_LEN(n);
			fbc_emit(&c, FBH_lea, x, cur);
		} else if (b == 0x8e) {
			n = fbc_modrm(p, ovr, &x, &r3);
			int s = FB_REGF(x);
			if (s == SEG_CS || s == SEG_SS || s > 5)
				FBC_STOP();     /* (MOV SS: its shadow, cpu_exec1's) */
			FBC_LEN(n);
			fbc_emit(&c, r3 ? FBH_mov_sr : FBH_mov_sm, x, cur);
		} else if (b == 0x90) {
			FBC_LEN(0);
		} else if (b > 0x90 && b <= 0x97) {
			FBC_LEN(0);
			fbc_emit(&c, FBH_xchg_rw, 0 | (b & 7) << 3, cur);
		} else if (b == 0x98 || b == 0x99) {
			FBC_LEN(0);
			fbc_emit(&c, b == 0x98 ? FBH_cbw : FBH_cwd, 0, cur);
		} else if (b == 0x9a || b == 0xea) {
			FBC_LEN(4);
			fbc_emit(&c, b == 0x9a ? FBH_t_callf : FBH_t_jmpf,
				 (u32)(p[0] | p[1] << 8) | (u32)(p[2] | p[3] << 8) << 16, cur);
			fbc_emit(&c, FBH_data, nip, cur);
			ninsn++;
			break;
		} else if (b >= 0xa0 && b <= 0xa3) {
			FBC_LEN(2);
			x = FB_X_EA(p[0] | p[1] << 8, 0, 0, 0, 0, ovr >= 0 ? ovr : SEG_DS, 0);
			static const int8_t hm[4] = { FBH_mov_bm, FBH_mov_wm, FBH_mov_mb, FBH_mov_mw };
			fbc_emit(&c, hm[b - 0xa0], x, cur);
		} else if (b == 0xa8 || b == 0xa9) {
			FBC_LEN(b == 0xa9 ? 2 : 1);
			fbc_emit(&c, b == 0xa9 ? FBH_test_iw : FBH_test_ib,
				 0 | (u32)(b == 0xa9 ? (p[0] | p[1] << 8) : p[0]) << 16, cur);
		} else if (b >= 0xb0 && b <= 0xbf) {
			if (b < 0xb8) {
				FBC_LEN(1);
				fbc_emit(&c, FBH_mov_ib, (b & 7) | (u32)p[0] << 16, cur);
			} else {
				FBC_LEN(2);
				fbc_emit(&c, FBH_mov_iw, (b & 7) | (u32)(p[0] | p[1] << 8) << 16, cur);
			}
		} else if (b == 0xc0 || b == 0xc1 || (b >= 0xd0 && b <= 0xd3)) {
			n = fbc_modrm(p, ovr, &x, &r3);
			int sop = FB_REGF(x);
			if (sop == 6)
				FBC_STOP();
			int ck = b <= 0xc1 ? 0 : b <= 0xd1 ? 1 : 2;
			u32 cnt = ck == 0 ? p[n] : 0;
			FBC_LEN(n + (ck == 0));
			u32 sx = sop | (b & 1) << 3 | ck << 4 | cnt << 16;
			if (r3)
				fbc_emit(&c, FBH_shift_r, sx | (x & 7) << 8, cur);
			else {
				fbc_emit(&c, FBH_shift_m, x, cur);
				fbc_emit(&c, FBH_data, sx, cur);
			}
		} else if (b == 0xc2 || b == 0xc3) {
			FBC_LEN(b == 0xc2 ? 2 : 0);
			fbc_emit(&c, FBH_t_ret, b == 0xc2 ? (u16)(p[0] | p[1] << 8) : 0, cur);
			ninsn++;
			break;
		} else if (b == 0xc4 || b == 0xc5) {
			n = fbc_modrm(p, ovr, &x, &r3);
			if (r3)
				FBC_STOP();
			FBC_LEN(n);
			fbc_emit(&c, b == 0xc4 ? FBH_les : FBH_lds, x, cur);
		} else if (b == 0xc6 || b == 0xc7) {
			n = fbc_modrm(p, ovr, &x, &r3);
			if (FB_REGF(x))
				FBC_STOP();
			u16 v = b == 0xc7 ? (u16)(p[n] | p[n + 1] << 8) : p[n];
			FBC_LEN(n + (b == 0xc7 ? 2 : 1));
			if (r3)
				fbc_emit(&c, b == 0xc7 ? FBH_mov_iw : FBH_mov_ib, (x & 7) | (u32)v << 16, cur);
			else {
				fbc_emit(&c, b == 0xc7 ? FBH_mov_miw : FBH_mov_mib, x, cur);
				fbc_emit(&c, FBH_data, v, cur);
			}
		} else if (b == 0xc8) {
			if (p[2])
				FBC_STOP();
			FBC_LEN(3);
			fbc_emit(&c, FBH_enter, p[0] | p[1] << 8, cur);
		} else if (b == 0xc9) {
			FBC_LEN(0);
			fbc_emit(&c, FBH_leave, 0, cur);
		} else if (b == 0xca || b == 0xcb) {
			FBC_LEN(b == 0xca ? 2 : 0);
			fbc_emit(&c, FBH_t_retf, b == 0xca ? (u16)(p[0] | p[1] << 8) : 0, cur);
			ninsn++;
			break;
		} else if (b == 0xd7) {
			FBC_LEN(0);
			fbc_emit(&c, FBH_xlat, ovr >= 0 ? ovr : SEG_DS, cur);
		} else if (b >= 0xe0 && b <= 0xe3) {
			FBC_LEN(1);
			fbc_emit(&c, FBH_t_loop, (u16)(nip + (s8)p[0]) | (u32)nip << 16, cur);
			fbc_emit(&c, FBH_data, b & 3, cur);
			ninsn++;
			break;
		} else if (b == 0xe8 || b == 0xe9 || b == 0xeb) {
			u16 d = b == 0xeb ? (u16)(s8)p[0] : (u16)(p[0] | p[1] << 8);
			FBC_LEN(b == 0xeb ? 1 : 2);
			fbc_emit(&c, b == 0xe8 ? FBH_t_call : FBH_t_jmp, (u16)(nip + d) | (u32)nip << 16, cur);
			ninsn++;
			break;
		} else if (b == 0xf5 || b == 0xf8 || b == 0xf9 || b == 0xfc || b == 0xfd) {
			FBC_LEN(0);
			fbc_emit(&c, b == 0xf5 ? FBH_cmc : b == 0xf8 ? FBH_clc : b == 0xf9 ? FBH_stc :
				 b == 0xfc ? FBH_cld : FBH_std, 0, cur);
		} else if (b == 0xf6 || b == 0xf7) {
			n = fbc_modrm(p, ovr, &x, &r3);
			int gop = FB_REGF(x);
			if (gop == 1)
				FBC_STOP();
			u16 v = 0;
			int ni = 0;
			if (gop == 0) {
				ni = b & 1 ? 2 : 1;
				v = b & 1 ? (u16)(p[n] | p[n + 1] << 8) : p[n];
			}
			FBC_LEN(n + ni);
			if (gop == 0) {
				if (r3)
					fbc_emit(&c, b & 1 ? FBH_test_iw : FBH_test_ib, (x & 7) | (u32)v << 16, cur);
				else {
					fbc_emit(&c, b & 1 ? FBH_test_miw : FBH_test_mib, x, cur);
					fbc_emit(&c, FBH_data, v, cur);
				}
			} else if (r3)
				fbc_emit(&c, FBH_grp3_r, (x & 7) | gop << 3 | (b & 1) << 6, cur);
			else {
				fbc_emit(&c, FBH_grp3_m, x, cur);
				fbc_emit(&c, FBH_data, gop | (b & 1) << 3, cur);
			}
		} else if (b == 0xfe || b == 0xff) {
			n = fbc_modrm(p, ovr, &x, &r3);
			int gop = FB_REGF(x);
			FBC_LEN(n);
			if (gop < 2) {
				static const int8_t hr[2][2] = { { FBH_inc_b, FBH_dec_b }, { FBH_inc_w, FBH_dec_w } };
				static const int8_t hm[2][2] = { { FBH_inc_mb, FBH_dec_mb }, { FBH_inc_mw, FBH_dec_mw } };
				fbc_emit(&c, r3 ? hr[b & 1][gop] : hm[b & 1][gop], r3 ? (x & 7) : x, cur);
			} else if (b == 0xfe || gop == 3 || gop == 5 || gop == 7)
				FBC_STOP();     /* (far CALL/JMP through memory: cpu_exec1) */
			else if (gop == 6) {
				if (r3)
					fbc_emit(&c, FBH_push_r, x & 7, cur);
				else
					fbc_emit(&c, FBH_push_m, x, cur);
			} else {        /* CALL / JMP near, indirect */
				if (gop == 2) {
					fbc_emit(&c, r3 ? FBH_t_callr : FBH_t_callm, r3 ? (x & 7) : x, cur);
					fbc_emit(&c, FBH_data, nip, cur);
				} else
					fbc_emit(&c, r3 ? FBH_t_jmpr : FBH_t_jmpm, r3 ? (x & 7) : x, cur);
				ninsn++;
				break;
			}
		} else if (b == 0x0f) {
			u8 b2 = *p++;
			if (b2 >= 0x80 && b2 <= 0x8f) {
				FBC_LEN(2);
				fbc_emit(&c, FBH_t_jcc, (u16)(nip + (u16)(p[0] | p[1] << 8)) | (u32)nip << 16, cur);
				fbc_emit(&c, FBH_data, b2 & 15, cur);
				ninsn++;
				break;
			}
			if (b2 != 0xaf && b2 != 0xb6 && b2 != 0xb7 && b2 != 0xbe && b2 != 0xbf)
				FBC_STOP();
			n = fbc_modrm(p, ovr, &x, &r3);
			FBC_LEN(n);
			if (b2 == 0xaf)
				fbc_emit(&c, r3 ? FBH_imul2_r : FBH_imul2_m, x, cur);
			else if (b2 == 0xb7 || b2 == 0xbf) {    /* (16-bit operand: a MOV) */
				if (r3)
					fbc_emit(&c, FBH_mov_rw, FB_REGF(x) | (x & 7) << 3, cur);
				else
					fbc_emit(&c, FBH_mov_wm, x, cur);
			} else if (b2 == 0xb6)
				fbc_emit(&c, r3 ? FBH_movzx_r : FBH_movzx_m, x, cur);
			else
				fbc_emit(&c, r3 ? FBH_movsx_r : FBH_movsx_m, x, cur);
		} else
			FBC_STOP();
		ninsn++;
		c.ni = ninsn;
		cur = nip;
#undef FBC_LEN
#undef FBC_STOP
	}
done:
	bk->ninsn = ninsn;
	fb_nops = c.op - fb_ops;
	unsigned h = fb_hashf(lin);
	bk->hnext = fb_hash[h];
	fb_hash[h] = bi;
	fb_stat_blocks++;
	/* its pages trap stores now: TLB entries tagged writable before go */
	uword last = csb + cur + 16;
	for (uword pg = lin >> 12; pg <= last >> 12 && pg < FB_PAGES; pg++)
		if (!fb_page_marked(pg)) {
			fb_pages[pg >> 5] |= 1u << (pg & 31);
			tlb_clear(cpu);
		}
	fb_used = true;
	return bi;
}

/* the 16-bit loop's mode, real mode only */
static inline bool fb_mode(CPUI386 *cpu)
{
	return !(cpu->cr0 & 1) && cpu->code16 && !(cpu->flags & (TF | VM));
}

#define FB_NEXT do { op++; goto *(void *)(fbase + op->h); } while (0)

#if !JIT16
/* (tools/cpubench: no TLB store trap there, so the engine's own memory
 * accesses check what the board's TLB would: a store into a page with
 * blocks drops them, and cpu_exec1 does it) */
#pragma push_macro("FX_MEM")
#undef FX_MEM
#define FX_MEM(ptr, la, SIZE, W) do { \
	uword _la = (la); \
	if ((W) && (fb_page_marked(_la >> 12) || fb_page_marked((_la + (SIZE) - 1) >> 12))) { \
		fb_flush(); \
		goto fallback; \
	} \
	struct tlb_entry *_e = &cpu->tlb.tab[(_la >> 12) % tlb_size]; \
	if (unlikely(((W) ? _e->wtag : _e->rtag) != (uword)(_la + (SIZE) - 1) >> 12) && \
	    !fx_fill(cpu, _la, SIZE, W)) \
		goto fallback; \
	ptr = (u8 *)(_e->hbase + _la); \
} while (0)
#endif

static bool FB_ATTR fb_exec(CPUI386 *cpu, int stepcount)
{
#define FB_OFF(n) [FBH_##n] = &&fb_##n - &&fb_base,
	static const int32_t FB_DATA(htab) off[FBH_N] = { FB_HANDLERS(FB_OFF) };
#undef FB_OFF
	const uintptr_t fbase = (uintptr_t)&&fb_base;
	const struct fbop *op;
	uword spm;
	unsigned bi;
	u16 *link = NULL;       /* where the block found next is kept (a branch's op) */
	u32 gen0 = 0;           /* fb_gen when link was taken */
	unsigned cur_n = 0;     /* the running block's instructions */

#if !JIT16
	/* (tools/cpubench: no store trap, so no block outlives the slice) */
	fb_flush();
#endif
	/* (a native->guest call's return ends a slice, not the next ones: as fast_exec) */
	cpu->stop = false;
fb_base:
again:
	if (!fb_mode(cpu)) {
		fb_stat_ret[3]++;
		return EXEC1_CALL(cpu, stepcount);
	}
	spm = cpu->sp_mask;
lookup:
	if (stepcount <= 0 || cpu->halt || cpu->stop || (cpu->intr && (cpu->flags & IF))) {
		cpu->ip = cpu->next_ip;
		fb_stat_ret[0]++;
		fb_stat_ret_ip[0] = cpu->seg[SEG_CS].base + cpu->next_ip;
		return true;
	}
	{
		u16 ip = cpu->next_ip;
		uword lin = cpu->seg[SEG_CS].base + ip;
		u16 cs = cpu->seg[SEG_CS].sel;
		bi = fb_find(lin, cs);
		if (!bi) {
			bi = fb_compile(cpu, lin, ip, off);
			if (!bi)
				goto interp;
		}
		if (link && gen0 == fb_gen)
			*link = bi;
		link = NULL;
	}
enter: {
	const struct fbblk *bk = &fb_blks[bi];
	/* (the slice's end inside the block: the rest one by one, as the
	 * other loops stop on the exact count) */
	if (unlikely((int)bk->ninsn > stepcount))
		goto interp;
#if !EXEC1_OVERLAY && defined(FB_TRACE)
	/* (tools/cpubench: each block's entry, the state then) */
	printf("fb %ld %04x:%04x n%u ax%08x cx%08x dx%08x bx%08x sp%08x bp%08x si%08x di%08x fl%08x\n",
	       cpu->cycle, cpu->seg[SEG_CS].sel, (unsigned)cpu->next_ip, bk->ninsn, REGi(0), REGi(1), REGi(2),
	       REGi(3), REGi(4), REGi(5), REGi(6), REGi(7), cpu->flags);	/* (raw: no fold) */
#endif
	stepcount -= bk->ninsn;
	cpu->cycle += bk->ninsn;
	cur_n = bk->ninsn;
	gen0 = fb_gen;
	op = &fb_ops[bk->first];
	goto *(void *)(fbase + op->h);
}
	/* a branch's next block: linked, or looked up (and linked) */
chain:
	if (*link && stepcount > 0 && !(cpu->intr && (cpu->flags & IF))) {
		bi = *link;
		link = NULL;
		goto enter;
	}
	goto lookup;

	/* an op that can't do its instruction: cpu_exec1 does it, from its IP,
	 * with the instructions after it in the block uncounted */
fallback: {
	fb_stat_fallbacks++;
	unsigned left = cur_n - op->l;
	goto fallback_left;
fallback_t:
	/* (a branch's: the block's last instruction) */
	fb_stat_fallbacks++;
	left = 1;
fallback_left:
	stepcount += left;
	cpu->cycle -= left;
	cpu->next_ip = op->ip;
	link = NULL;
#if !EXEC1_OVERLAY && defined(FB_TRACE)
	printf("fbfall %ld ip %04x left %u\n", cpu->cycle, (unsigned)op->ip, left);
#endif
	goto interp;
}
fb_t_interp:
	cpu->next_ip = op->ip;
	fb_stat_interp++;
interp: {
	cpu->ip = cpu->next_ip;
	if (stepcount <= 0) {
		fb_stat_ret[1]++;
		fb_stat_ret_ip[1] = cpu->seg[SEG_CS].base + cpu->next_ip;
		return true;    /* (a block's last op hands over: not past the slice's end) */
	}
	long c1 = cpu->cycle;
	if (!EXEC1_CALL(cpu, 1))
		return false;
#if !EXEC1_OVERLAY && defined(FB_TRACE)
	printf("fbinterp %ld..%ld ip %04x -> %04x\n", c1, cpu->cycle, (unsigned)cpu->ip, (unsigned)cpu->next_ip);
#endif
	stepcount -= (int)(cpu->cycle - c1);
	if (cpu->halt || cpu->stop || (cpu->intr && (cpu->flags & IF))) {
		cpu->ip = cpu->next_ip;
		fb_stat_ret[2]++;
		fb_stat_ret_ip[2] = cpu->seg[SEG_CS].base + cpu->next_ip;
		return true;
	}
	goto again;
}

	/* ---- ALU */
#define FB_ALU_OPS(OP) \
fb_alu##OP##_mb: { \
	u32 x = op->x; u8 *ep; uword r; \
	FX_MEM(ep, FB_LA(x), 1, OP != 7); \
	FX_ALU(8, OP, *ep, *fx_r8(cpu, FB_REGF(x)), r); \
	if (OP != 7) *ep = r; \
	FB_NEXT; } \
fb_alu##OP##_mw: { \
	u32 x = op->x; u8 *ep; \
	FX_MEM(ep, FB_LA(x), 2, OP != 7); \
	F16_ALU(OP, ep, *R16P(FB_REGF(x))); \
	FB_NEXT; } \
fb_alu##OP##_bm: { \
	u32 x = op->x; u8 *ep; uword r; \
	u8 *rp = fx_r8(cpu, FB_REGF(x)); \
	FX_MEM(ep, FB_LA(x), 1, 0); \
	FX_ALU(8, OP, *rp, *ep, r); \
	if (OP != 7) *rp = r; \
	FB_NEXT; } \
fb_alu##OP##_wm: { \
	u32 x = op->x; u8 *ep; \
	u16 *rp = R16P(FB_REGF(x)); \
	FX_MEM(ep, FB_LA(x), 2, 0); \
	F16_ALU(OP, rp, *(u16u *)ep); \
	FB_NEXT; } \
fb_alu##OP##_rb: { \
	u32 x = op->x; uword r; \
	u8 *dp = fx_r8(cpu, x & 7); \
	FX_ALU(8, OP, *dp, *fx_r8(cpu, (x >> 3) & 7), r); \
	if (OP != 7) *dp = r; \
	FB_NEXT; } \
fb_alu##OP##_rw: { \
	u32 x = op->x; \
	F16_ALU(OP, R16P(x & 7), *R16P((x >> 3) & 7)); \
	FB_NEXT; } \
fb_alu##OP##_ib: { \
	u32 x = op->x; uword r; \
	u8 *dp = fx_r8(cpu, x & 7); \
	FX_ALU(8, OP, *dp, (u8)(x >> 16), r); \
	if (OP != 7) *dp = r; \
	FB_NEXT; } \
fb_alu##OP##_iw: { \
	u32 x = op->x; \
	F16_ALU(OP, R16P(x & 7), (u16)(x >> 16)); \
	FB_NEXT; } \
fb_alu##OP##_mib: { \
	u32 x = op->x; u8 *ep; uword r; \
	FX_MEM(ep, FB_LA(x), 1, OP != 7); \
	FX_ALU(8, OP, *ep, (u8)op[1].x, r); \
	if (OP != 7) *ep = r; \
	op++; \
	FB_NEXT; } \
fb_alu##OP##_miw: { \
	u32 x = op->x; u8 *ep; \
	FX_MEM(ep, FB_LA(x), 2, OP != 7); \
	F16_ALU(OP, ep, (u16)op[1].x); \
	op++; \
	FB_NEXT; }
	FB_ALU_OPS(0)
	FB_ALU_OPS(1)
	FB_ALU_OPS(2)
	FB_ALU_OPS(3)
	FB_ALU_OPS(4)
	FB_ALU_OPS(5)
	FB_ALU_OPS(6)
	FB_ALU_OPS(7)
#undef FB_ALU_OPS

	/* ---- MOV, LEA */
fb_mov_mb: {
	u32 x = op->x; u8 *ep;
	FX_MEM(ep, FB_LA(x), 1, 1);
	*ep = *fx_r8(cpu, FB_REGF(x));
	FB_NEXT;
}
fb_mov_mw: {
	u32 x = op->x; u8 *ep;
	FX_MEM(ep, FB_LA(x), 2, 1);
	*(u16u *)ep = *R16P(FB_REGF(x));
	FB_NEXT;
}
fb_mov_bm: {
	u32 x = op->x; u8 *ep;
	FX_MEM(ep, FB_LA(x), 1, 0);
	*fx_r8(cpu, FB_REGF(x)) = *ep;
	FB_NEXT;
}
fb_mov_wm: {
	u32 x = op->x; u8 *ep;
	FX_MEM(ep, FB_LA(x), 2, 0);
	*R16P(FB_REGF(x)) = *(u16u *)ep;
	FB_NEXT;
}
fb_mov_rb: {
	u32 x = op->x;
	*fx_r8(cpu, x & 7) = *fx_r8(cpu, (x >> 3) & 7);
	FB_NEXT;
}
fb_mov_rw: {
	u32 x = op->x;
	*R16P(x & 7) = *R16P((x >> 3) & 7);
	FB_NEXT;
}
fb_mov_ib: {
	u32 x = op->x;
	*fx_r8(cpu, x & 7) = (u8)(x >> 16);
	FB_NEXT;
}
fb_mov_iw: {
	u32 x = op->x;
	*R16P(x & 7) = (u16)(x >> 16);
	FB_NEXT;
}
fb_mov_mib: {
	u32 x = op->x; u8 *ep;
	FX_MEM(ep, FB_LA(x), 1, 1);
	*ep = (u8)op[1].x;
	op++;
	FB_NEXT;
}
fb_mov_miw: {
	u32 x = op->x; u8 *ep;
	FX_MEM(ep, FB_LA(x), 2, 1);
	*(u16u *)ep = (u16)op[1].x;
	op++;
	FB_NEXT;
}
fb_mov_ms: {            /* MOV Ew,Sw */
	u32 x = op->x; u8 *ep;
	FX_MEM(ep, FB_LA(x), 2, 1);
	*(u16u *)ep = cpu->seg[FB_REGF(x)].sel;
	FB_NEXT;
}
fb_mov_rs: {
	u32 x = op->x;
	*R16P(x & 7) = cpu->seg[FB_REGF(x)].sel;
	FB_NEXT;
}
fb_mov_sm: {            /* MOV Sw,Ew: ES DS FS GS */
	u32 x = op->x; u8 *ep;
	FX_MEM(ep, FB_LA(x), 2, 0);
	F16_LOADSEG(FB_REGF(x), *(u16u *)ep);
	FB_NEXT;
}
fb_mov_sr: {
	u32 x = op->x;
	F16_LOADSEG(FB_REGF(x), *R16P(x & 7));
	FB_NEXT;
}
fb_lea: {
	u32 x = op->x;
	*R16P(FB_REGF(x)) = FB_EA(x);
	FB_NEXT;
}

	/* ---- TEST, XCHG */
fb_test_mb: {
	u32 x = op->x; u8 *ep;
	FX_MEM(ep, FB_LA(x), 1, 0);
	cpu->cc.dst = sext8(*ep & *fx_r8(cpu, FB_REGF(x)));
	cpu->cc.op = CC_AND;
	cpu->cc.mask = CF | PF | AF | ZF | SF | OF;
	FB_NEXT;
}
fb_test_mw: {
	u32 x = op->x; u8 *ep;
	FX_MEM(ep, FB_LA(x), 2, 0);
	cpu->cc.dst = sext16(*(u16u *)ep & *R16P(FB_REGF(x)));
	cpu->cc.op = CC_AND;
	cpu->cc.mask = CF | PF | AF | ZF | SF | OF;
	FB_NEXT;
}
fb_test_rb: {
	u32 x = op->x;
	cpu->cc.dst = sext8(*fx_r8(cpu, x & 7) & *fx_r8(cpu, (x >> 3) & 7));
	cpu->cc.op = CC_AND;
	cpu->cc.mask = CF | PF | AF | ZF | SF | OF;
	FB_NEXT;
}
fb_test_rw: {
	u32 x = op->x;
	cpu->cc.dst = sext16(*R16P(x & 7) & *R16P((x >> 3) & 7));
	cpu->cc.op = CC_AND;
	cpu->cc.mask = CF | PF | AF | ZF | SF | OF;
	FB_NEXT;
}
fb_test_ib: {
	u32 x = op->x;
	cpu->cc.dst = sext8(*fx_r8(cpu, x & 7) & (u8)(x >> 16));
	cpu->cc.op = CC_AND;
	cpu->cc.mask = CF | PF | AF | ZF | SF | OF;
	FB_NEXT;
}
fb_test_iw: {
	u32 x = op->x;
	cpu->cc.dst = sext16(*R16P(x & 7) & (u16)(x >> 16));
	cpu->cc.op = CC_AND;
	cpu->cc.mask = CF | PF | AF | ZF | SF | OF;
	FB_NEXT;
}
fb_test_mib: {
	u32 x = op->x; u8 *ep;
	FX_MEM(ep, FB_LA(x), 1, 0);
	cpu->cc.dst = sext8(*ep & (u8)op[1].x);
	cpu->cc.op = CC_AND;
	cpu->cc.mask = CF | PF | AF | ZF | SF | OF;
	op++;
	FB_NEXT;
}
fb_test_miw: {
	u32 x = op->x; u8 *ep;
	FX_MEM(ep, FB_LA(x), 2, 0);
	cpu->cc.dst = sext16(*(u16u *)ep & (u16)op[1].x);
	cpu->cc.op = CC_AND;
	cpu->cc.mask = CF | PF | AF | ZF | SF | OF;
	op++;
	FB_NEXT;
}
fb_xchg_rb: {
	u32 x = op->x;
	u8 *a = fx_r8(cpu, x & 7), *c = fx_r8(cpu, (x >> 3) & 7), t = *a;
	*a = *c;
	*c = t;
	FB_NEXT;
}
fb_xchg_rw: {
	u32 x = op->x;
	u16 *a = R16P(x & 7), *c = R16P((x >> 3) & 7), t = *a;
	*a = *c;
	*c = t;
	FB_NEXT;
}
fb_xchg_mb: {
	u32 x = op->x; u8 *ep;
	FX_MEM(ep, FB_LA(x), 1, 1);
	u8 *rp = fx_r8(cpu, FB_REGF(x)), t = *rp;
	*rp = *ep;
	*ep = t;
	FB_NEXT;
}
fb_xchg_mw: {
	u32 x = op->x; u8 *ep;
	FX_MEM(ep, FB_LA(x), 2, 1);
	u16 *rp = R16P(FB_REGF(x)), t = *rp;
	*rp = *(u16u *)ep;
	*(u16u *)ep = t;
	FB_NEXT;
}

	/* ---- INC DEC */
#define FB_INCDEC(BIT, PTR, DEC) do { \
	int _cf = fx_CF(cpu); \
	cpu->cc.dst = sext ## BIT(sext ## BIT(*(PTR)) + ((DEC) ? -1 : 1)); \
	cpu->cc.op = (DEC) ? CC_DEC ## BIT : CC_INC ## BIT; \
	SET_BIT(cpu->flags, _cf, CF); \
	cpu->cc.mask = PF | AF | ZF | SF | OF; \
	*(PTR) = cpu->cc.dst; \
} while (0)
fb_inc_w:
	FB_INCDEC(16, R16P(op->x & 7), 0);
	FB_NEXT;
fb_dec_w:
	FB_INCDEC(16, R16P(op->x & 7), 1);
	FB_NEXT;
fb_inc_b:
	FB_INCDEC(8, fx_r8(cpu, op->x & 7), 0);
	FB_NEXT;
fb_dec_b:
	FB_INCDEC(8, fx_r8(cpu, op->x & 7), 1);
	FB_NEXT;
fb_inc_mb: {
	u8 *ep;
	FX_MEM(ep, FB_LA(op->x), 1, 1);
	FB_INCDEC(8, ep, 0);
	FB_NEXT;
}
fb_dec_mb: {
	u8 *ep;
	FX_MEM(ep, FB_LA(op->x), 1, 1);
	FB_INCDEC(8, ep, 1);
	FB_NEXT;
}
fb_inc_mw: {
	u8 *ep;
	FX_MEM(ep, FB_LA(op->x), 2, 1);
	FB_INCDEC(16, (u16u *)ep, 0);
	FB_NEXT;
}
fb_dec_mw: {
	u8 *ep;
	FX_MEM(ep, FB_LA(op->x), 2, 1);
	FB_INCDEC(16, (u16u *)ep, 1);
	FB_NEXT;
}
#undef FB_INCDEC

	/* ---- the stack */
fb_push_r:
	F16_PUSH(*R16P(op->x & 7));
	FB_NEXT;
fb_pop_r: {
	u16 v;
	F16_POP(v);
	*R16P(op->x & 7) = v;
	FB_NEXT;
}
fb_push_s:
	F16_PUSH(cpu->seg[op->x].sel);
	FB_NEXT;
fb_pop_s: {
	u16 v;
	F16_POP(v);
	F16_LOADSEG(op->x, v);
	FB_NEXT;
}
fb_push_i:
	F16_PUSH((u16)op->x);
	FB_NEXT;
fb_push_m: {
	u8 *ep;
	FX_MEM(ep, FB_LA(op->x), 2, 0);
	F16_PUSH(*(u16u *)ep);
	FB_NEXT;
}

	/* ---- the rest of the one-byte ones */
fb_cbw:
	*R16P(0) = (s8)cpu->gprx[0].r8[0];
	FB_NEXT;
fb_cwd:
	*R16P(2) = (s16)*R16P(0) >> 15;
	FB_NEXT;
fb_clc:
	cpu->cc.mask &= ~CF;
	cpu->flags &= ~CF;
	FB_NEXT;
fb_stc:
	cpu->cc.mask &= ~CF;
	cpu->flags |= CF;
	FB_NEXT;
fb_cmc: {
	int cf = get_CF(cpu);
	cpu->cc.mask &= ~CF;
	SET_BIT(cpu->flags, !cf, CF);
	FB_NEXT;
}
fb_cld:
	cpu->flags &= ~DF;
	FB_NEXT;
fb_std:
	cpu->flags |= DF;
	FB_NEXT;
fb_xlat: {
	u8 *m;
	FX_MEM(m, cpu->seg[op->x].base + ((REGi(3) + cpu->gprx[0].r8[0]) & 0xffff), 1, 0);
	cpu->gprx[0].r8[0] = *m;
	FB_NEXT;
}

	/* ---- shifts (fastloop16.inc's): x/data [2:0] the operation, bit 3
	 * word, [5:4] the count (0 imm, 1 one, 2 CL), [23:16] the imm count */
	{
	u8 *ep;
	u32 sx;
	const struct fbop *op0;
fb_shift_r: {
	op0 = op;
	sx = op->x;
	int r = (sx >> 8) & 7;
	ep = sx & 8 ? (u8 *)R16P(r) : fx_r8(cpu, r);
	goto fb_shift;
}
fb_shift_m:
	op0 = op;
	sx = op[1].x;
	if (sx & 8)
		FX_MEM(ep, FB_LA(op->x), 2, 1);
	else
		FX_MEM(ep, FB_LA(op->x), 1, 1);
	op++;
fb_shift: {
	int sop = sx & 7;
	bool word = sx & 8;
	int ck = (sx >> 4) & 3;
	uword y0 = ck == 0 ? (sx >> 16) & 0xff : ck == 1 ? 1 : cpu->gprx[1].r8[0];
	uword y = y0 & 0x1f;
	int bits = word ? 16 : 8;
	if (sop < 4) {
		uword xv = word ? *(u16u *)ep : *ep;
		uword res = xv;
		int cf1, of1;
		if (sop < 2) {
			if (!y0)
				FB_NEXT;
			uword r = y0 & (bits - 1);
			if (sop == 0) {
				if (r)
					res = word ? sext16((xv << r) | (xv >> (16 - r))) : sext8((xv << r) | (xv >> (8 - r)));
				cf1 = res & 1;
				of1 = (res >> (sizeof(uword) * 8 - 1)) ^ cf1;
			} else {
				if (r)
					res = word ? sext16((xv >> r) | (xv << (16 - r))) : sext8((xv >> r) | (xv << (8 - r)));
				cf1 = (res >> (bits - 1)) & 1;
				of1 = ((res ^ (res << 1)) >> (bits - 1)) & 1;
			}
		} else {
			uword r = y % (bits + 1);
			if (!r)
				FB_NEXT;
			uword cf = get_CF(cpu);
			if (sop == 2) {
				res = (xv << r) | (cf << (r - 1)) | (r != 1 ? (xv >> (bits + 1 - r)) : 0);
				res = word ? sext16(res) : sext8(res);
				cf1 = (xv >> (bits - r)) & 1;
				of1 = (res >> (sizeof(uword) * 8 - 1)) ^ cf1;
			} else {
				res = (xv >> r) | (cf << (bits - r)) | (r != 1 ? (xv << (bits + 1 - r)) : 0);
				res = word ? sext16(res) : sext8(res);
				cf1 = ((word ? sext16(xv << (16 - r)) : sext8(xv << (8 - r))) >> (bits - 1)) & 1;
				of1 = ((res ^ (res << 1)) >> (bits - 1)) & 1;
			}
		}
		SET_BIT(cpu->flags, cf1, CF);
		SET_BIT(cpu->flags, of1, OF);
		cpu->cc.mask &= ~(CF | OF);
		if (word)
			*(u16u *)ep = res;
		else
			*ep = res;
		FB_NEXT;
	}
	if (y) {
		if (y > (uword)bits && sop == 4)
			goto fb_shift_fallback;
		uword xv = word ? *(u16u *)ep : *ep;
		if (sop == 4) {
			cpu->cc.dst = word ? sext16(xv << y) : sext8(xv << y);
			cpu->cc.dst2 = (xv >> (bits - y)) & 1;
			cpu->cc.op = CC_SHL;
		} else if (sop == 5) {
			cpu->cc.src1 = word ? sext16(xv) : sext8(xv);
			cpu->cc.dst = word ? sext16(xv >> y) : sext8(xv >> y);
			cpu->cc.dst2 = (xv >> (y - 1)) & 1;
			cpu->cc.op = CC_SHR;
		} else {
			sword sxv = word ? sext16(xv) : sext8(xv);
			cpu->cc.dst = sxv >> y;
			cpu->cc.dst2 = (sxv >> (y - 1)) & 1;
			cpu->cc.op = CC_SAR;
		}
		cpu->cc.mask = CF | PF | AF | ZF | SF | OF;
		if (word)
			*(u16u *)ep = cpu->cc.dst;
		else
			*ep = cpu->cc.dst;
	}
	FB_NEXT;
}
fb_shift_fallback:
	/* (SHL's carry out of range: cpu_exec1's arithmetic; nothing changed) */
	op = op0;
	goto fallback;
	}

	/* ---- group 3: NOT NEG MUL IMUL DIV IDIV (x/data [2:0] reg or -, [5:3]
	 * the operation, bit 6 / bit 3 word) */
	{
	u8 *ep;
	int gop;
	bool word;
	const struct fbop *op0;
fb_grp3_r: {
	op0 = op;
	u32 x = op->x;
	gop = (x >> 3) & 7;
	word = x & 0x40;
	ep = word ? (u8 *)R16P(x & 7) : fx_r8(cpu, x & 7);
	goto fb_grp3;
}
fb_grp3_m: {
	op0 = op;
	u32 d = op[1].x;
	gop = d & 7;
	word = d & 8;
	if (word)
		FX_MEM(ep, FB_LA(op->x), 2, gop == 2 || gop == 3);
	else
		FX_MEM(ep, FB_LA(op->x), 1, gop == 2 || gop == 3);
	op++;
}
fb_grp3: {
	uword v = word ? *(u16u *)ep : *ep;
	switch (gop) {
	case 2:
		if (word)
			*(u16u *)ep = ~v;
		else
			*ep = ~v;
		break;
	case 3:
		cpu->cc.src1 = word ? sext16(v) : sext8(v);
		cpu->cc.dst = word ? sext16(-cpu->cc.src1) : sext8(-cpu->cc.src1);
		cpu->cc.op = word ? CC_NEG16 : CC_NEG8;
		cpu->cc.mask = CF | PF | AF | ZF | SF | OF;
		if (word)
			*(u16u *)ep = cpu->cc.dst;
		else
			*ep = cpu->cc.dst;
		break;
	case 4:
		if (word) {
			cpu->cc.src1 = *R16P(0);
			cpu->cc.src2 = v;
			cpu->cc.dst = cpu->cc.src1 * cpu->cc.src2;
			cpu->cc.op = CC_MUL16;
			cpu->cc.mask = CF | PF | AF | ZF | SF | OF;
			*R16P(0) = cpu->cc.dst;
			*R16P(2) = cpu->cc.dst >> 16;
		} else {
			cpu->cc.src1 = cpu->gprx[0].r8[0];
			cpu->cc.src2 = v;
			cpu->cc.dst = sext16(cpu->cc.src1 * cpu->cc.src2);
			cpu->cc.op = CC_MUL8;
			cpu->cc.mask = CF | PF | AF | ZF | SF | OF;
			*R16P(0) = cpu->cc.dst;
		}
		break;
	case 5:
		if (word) {
			cpu->cc.src1 = sext16(*R16P(0));
			cpu->cc.src2 = sext16(v);
			cpu->cc.dst = cpu->cc.src1 * cpu->cc.src2;
			cpu->cc.op = CC_IMUL16;
			cpu->cc.mask = CF | PF | AF | ZF | SF | OF;
			*R16P(0) = cpu->cc.dst;
			*R16P(2) = cpu->cc.dst >> 16;
		} else {
			cpu->cc.src1 = sext8(cpu->gprx[0].r8[0]);
			cpu->cc.src2 = sext8(v);
			cpu->cc.dst = cpu->cc.src1 * cpu->cc.src2;
			cpu->cc.op = CC_IMUL8;
			cpu->cc.mask = CF | PF | AF | ZF | SF | OF;
			*R16P(0) = cpu->cc.dst;
		}
		break;
	case 6:
		if (word) {
			uword src1 = *R16P(0) | (uword)*R16P(2) << 16;
			if (!v || src1 / v > 0xffff || (src1 == 0x5555 && v == 2))
				goto fb_grp3_fallback;
			*R16P(0) = src1 / v;
			*R16P(2) = src1 % v;
		} else {
			uword src1 = *R16P(0);
			if (!v || src1 / v > 0xff || (src1 == 5 && v == 2))
				goto fb_grp3_fallback;
			cpu->gprx[0].r8[0] = src1 / v;
			cpu->gprx[0].r8[1] = src1 % v;
		}
		break;
	default:
		if (word) {
			sword src1 = (s32)(*R16P(0) | (uword)*R16P(2) << 16), src2 = sext16(v);
			if (!src2 || (src1 == INT32_MIN && src2 == -1))
				goto fb_grp3_fallback;
			sword res = src1 / src2;
			if (res > 32767 || res < -32768)
				goto fb_grp3_fallback;
			*R16P(0) = res;
			*R16P(2) = src1 % src2;
		} else {
			sword src1 = sext16(*R16P(0)), src2 = sext8(v);
			if (!src2)
				goto fb_grp3_fallback;
			sword res = src1 / src2;
			if (res > 127 || res < -128)
				goto fb_grp3_fallback;
			cpu->gprx[0].r8[0] = res;
			cpu->gprx[0].r8[1] = src1 % src2;
		}
		break;
	}
	FB_NEXT;
}
fb_grp3_fallback:
	op = op0;
	goto fallback;
	}

	/* ---- IMUL, MOVZX, MOVSX, LES/LDS, ENTER, LEAVE */
	/* (an entry each: two labels on one place have one offset) */
	{
	u8 *ep;
fb_imul3_r:
	ep = (u8 *)R16P(op->x & 7);
	goto fb_imul3;
fb_imul3_m:
	FX_MEM(ep, FB_LA(op->x), 2, 0);
fb_imul3: {
	u32 x = op->x;
	cpu->cc.src1 = sext16(*(u16u *)ep);
	cpu->cc.src2 = sext16((u16)op[1].x);
	cpu->cc.dst = cpu->cc.src1 * cpu->cc.src2;
	cpu->cc.op = CC_IMUL16;
	cpu->cc.mask = CF | PF | AF | ZF | SF | OF;
	*R16P(FB_REGF(x)) = cpu->cc.dst;
	op++;
	FB_NEXT;
}
fb_imul2_r:
	ep = (u8 *)R16P(op->x & 7);
	goto fb_imul2;
fb_imul2_m:
	FX_MEM(ep, FB_LA(op->x), 2, 0);
fb_imul2: {
	u32 x = op->x;
	u16 *rp = R16P(FB_REGF(x));
	cpu->cc.src1 = sext16(*rp);
	cpu->cc.src2 = sext16(*(u16u *)ep);
	cpu->cc.dst = cpu->cc.src1 * cpu->cc.src2;
	cpu->cc.op = CC_IMUL16;
	cpu->cc.mask = CF | PF | AF | ZF | SF | OF;
	*rp = cpu->cc.dst;
	FB_NEXT;
}
	}
fb_movzx_r: {
	u32 x = op->x;
	*R16P(FB_REGF(x)) = *fx_r8(cpu, x & 7);
	FB_NEXT;
}
fb_movzx_m: {
	u32 x = op->x; u8 *ep;
	FX_MEM(ep, FB_LA(x), 1, 0);
	*R16P(FB_REGF(x)) = *ep;
	FB_NEXT;
}
fb_movsx_r: {
	u32 x = op->x;
	*R16P(FB_REGF(x)) = (s8)*fx_r8(cpu, x & 7);
	FB_NEXT;
}
fb_movsx_m: {
	u32 x = op->x; u8 *ep;
	FX_MEM(ep, FB_LA(x), 1, 0);
	*R16P(FB_REGF(x)) = (s8)*ep;
	FB_NEXT;
}
	{
	int lseg;
fb_les:
	lseg = SEG_ES;
	goto fb_lseg;
fb_lds:
	lseg = SEG_DS;
fb_lseg: {
	u32 x = op->x; u8 *m;
	FX_MEM(m, FB_LA(x), 4, 0);
	*R16P(FB_REGF(x)) = *(u16u *)m;
	F16_LOADSEG(lseg, *(u16u *)(m + 2));
	FB_NEXT;
}
	}
fb_enter: {
	F16_PUSH(*R16P(5));
	uword fr = REGi(4) & spm;
	*R16P(5) = (u16)fr;
	REGi(4) = (REGi(4) & ~spm) | ((fr - (u16)op->x) & spm);
	FB_NEXT;
}
fb_leave: {
	u8 *m;
	uword sp = REGi(5);
	FX_MEM(m, cpu->seg[SEG_SS].base + (sp & spm), 2, 0);
	REGi(4) = (REGi(4) & ~spm) | ((sp + 2) & spm);
	*R16P(5) = *(u16u *)m;
	FB_NEXT;
}

	/* ---- the block's end: branches and the rest (their FX_MEM, F16_PUSH,
	 * F16_POP: to fallback_t) */
#define fallback fallback_t
fb_t_jmp:
	cpu->next_ip = (u16)op->x;
	link = (u16 *)&op->l;
	goto chain;
fb_t_jcc: {
	u32 x = op->x;
	if (fx_cond(cpu, op[1].x & 15)) {
		cpu->next_ip = (u16)x;
		link = (u16 *)&op->l;
	} else {
		cpu->next_ip = x >> 16;
		link = (u16 *)&op[1].l;
	}
	goto chain;
}
fb_t_call:
	F16_PUSH((u16)(op->x >> 16));
	cpu->next_ip = (u16)op->x;
	link = (u16 *)&op->l;
	goto chain;
fb_t_ret: {
	u16 ip;
	F16_POP(ip);
	REGi(4) = (REGi(4) & ~spm) | ((REGi(4) + (u16)op->x) & spm);
	cpu->next_ip = ip;
	goto lookup;
}
fb_t_loop: {
	u32 x = op->x;
	int kind = op[1].x;
	u16 cx = REGi(1);
	int take;
	if (kind == 3)
		take = !cx;
	else {
		*R16P(1) = --cx;
		take = cx && (kind == 2 || fx_cond(cpu, kind == 1 ? 4 : 5));
	}
	if (take) {
		cpu->next_ip = (u16)x;
		link = (u16 *)&op->l;
	} else {
		cpu->next_ip = x >> 16;
		link = (u16 *)&op[1].l;
	}
	goto chain;
}
fb_t_jmpr:
	cpu->next_ip = *R16P(op->x & 7);
	goto lookup;
fb_t_jmpm: {
	u8 *ep;
	FX_MEM(ep, FB_LA(op->x), 2, 0);
	cpu->next_ip = *(u16u *)ep;
	goto lookup;
}
fb_t_callr: {
	u16 t = *R16P(op->x & 7);
	F16_PUSH((u16)op[1].x);
	cpu->next_ip = t;
	goto lookup;
}
fb_t_callm: {
	u8 *ep;
	FX_MEM(ep, FB_LA(op->x), 2, 0);
	u16 t = *(u16u *)ep;
	F16_PUSH((u16)op[1].x);
	cpu->next_ip = t;
	goto lookup;
}
fb_t_retf: {
	u8 *m;
	uword sp = REGi(4) & spm;
	FX_MEM(m, cpu->seg[SEG_SS].base + sp, 2, 0);
	u16 ip = *(u16u *)m;
	FX_MEM(m, cpu->seg[SEG_SS].base + ((sp + 2) & spm), 2, 0);
	u16 cs = *(u16u *)m;
	REGi(4) = (REGi(4) & ~spm) | ((sp + 4 + (u16)op->x) & spm);
	F16_LOADSEG(SEG_CS, cs);
	cpu->next_ip = ip;
	goto lookup;
}
fb_t_callf: {
	u8 *m1, *m2;
	uword sp = REGi(4) & spm;
	FX_MEM(m1, cpu->seg[SEG_SS].base + ((sp - 2) & spm), 2, 1);
	FX_MEM(m2, cpu->seg[SEG_SS].base + ((sp - 4) & spm), 2, 1);
	*(u16u *)m1 = cpu->seg[SEG_CS].sel;
	*(u16u *)m2 = (u16)op[1].x;
	REGi(4) = (REGi(4) & ~spm) | ((sp - 4) & spm);
	F16_LOADSEG(SEG_CS, op->x >> 16);
	cpu->next_ip = (u16)op->x;
	goto lookup;
}
fb_t_jmpf:
	F16_LOADSEG(SEG_CS, op->x >> 16);
	cpu->next_ip = (u16)op->x;
	goto lookup;
fb_t_ft:
	cpu->next_ip = (u16)op->x;
	link = (u16 *)&op->l;
	goto chain;
#undef fallback
}

#if !JIT16
#pragma pop_macro("FX_MEM")
#endif
#endif /* FB16_ENABLE */
