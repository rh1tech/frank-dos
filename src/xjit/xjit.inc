/*
 * frank-dos — xjit: the x86 -> Thumb-2 translator (jit=4). Included by
 * i386.c after the fast loops, so it has the CPU's internals: the TLB, the
 * lazy flags, cpu_exec1 (EXEC1_CALL) for what it doesn't translate.
 *
 * The guest's eight registers live in r4..r11 (EAX..EDI, in order: one
 * STM/LDM moves them to and from cpu->gprx) for as long as translated code
 * runs; r12 is the CPU; r0..r3 and lr are scratch. ZF SF OF are the APSR's
 * Z N V and CF is NOT C at a block's edges (C as a subtraction leaves it;
 * xj_gen.inc tracks which way it is inside a block). PF and AF are lazy:
 * the parity of cpu->xj_pf's low byte (the result), bit 4 of cpu->xj_af ^
 * cpu->xj_pf (the operands' XOR). Flags no later
 * instruction reads aren't computed (xj_live: a backward pass over the
 * block, and a look at the instructions its exits go to).
 *
 * Blocks end at a transfer, are found by CS:EIP's linear address, CS's
 * base and the mode, and their direct exits are linked (patched to branch
 * straight to the next block). Each block's entry takes its instructions
 * from cpu->xj_budget and leaves when that would go below zero, so a slice
 * ends where cpu_exec1's would.
 *
 * Memory goes through stubs (one per segment, size, load or store) that
 * find the host address in the TLB's tags, as translate_fast does, and
 * keep the flags; anything else is translate_laddr's, from xj_slow_*. A
 * translated instruction makes its accesses before it changes a register
 * or the flags, so one that faults, or stores into translated code, leaves
 * the block at its start (the code address maps back to the instruction:
 * each block's per-instruction bytes after its code) and cpu_exec1 runs it.
 * A store into translated code drops the whole cache first.
 *
 * An instruction without a translation of its own is run by cpu_exec1
 * from inside the block (xj_interp_c): the registers and flags go to the
 * CPU and come back. One that transfers control, faults, changes the mode
 * or lets an interrupt in ends the block there.
 *
 * Real mode and protected mode without paging (V86, TF and paging: cpu_exec1).
 */
#if XJIT_ENABLE

/* XJ_AOT: the host runner's translator, for .FRK sidecars (xj_frk.inc):
 * nothing translated runs (the host isn't an M33), blocks are made as the
 * board would make them, with the board's CPU offsets, and kept */
#ifndef XJ_AOT
#define XJ_AOT 0
#endif
#if XJ_AOT
static void xj_aot_branch(uint16_t *at, const void *target, bool link);
static void xj_aot_movw(uint16_t *at, uint16_t boff);
#define XE_STUB_HOOK(at, target, link) xj_aot_branch(at, target, link)
/* (room for a whole program: nothing is flushed while it runs) */
#define XJ_CODE_BYTES (8u << 20)
#define XJ_BLKS 32768u
#define XJ_HASH 16384u
#define XJ_MPOOL 262144u
#define XJ_CPAGES 1024u
#define XJ_FAR_BLKS 0u
typedef uint32_t xj_midx;
#else
typedef uint16_t xj_midx;
/* (the store past the code cache, xj_l2.inc: the block's branches to stubs) */
static void xj_l2_branch(const uint16_t *at, const void *target);
#define XE_STUB_HOOK(at, target, link) xj_l2_branch(at, target)
#endif
/* (the M33's barrier after code is patched; nothing on the host) */
#if defined(__arm__)
#define XJ_SYNC() __asm volatile ("dsb\n\tisb" ::: "memory")
#else
#define XJ_SYNC() __asm volatile ("" ::: "memory")
#endif

#ifndef XJ_L2_TEST_AT
#define XJ_L2_TEST_AT
#endif
#include "gfx_mem.h"
#include "xjit/xj_emit.h"
#include "xjit/xj_decode.h"

/* what runs the code that isn't translated (cold blocks, an instruction
 * a block hands back): src/fcore's core when it's built, else cpu_exec1 */
#if FCORE_ENABLE
#define XJ_BASE(cpu, n) fc_exec(cpu, n)
#else
#define XJ_BASE(cpu, n) EXEC1_CALL(cpu, n)
#endif

/* What runs (the dispatcher, the slow ways) and the code cache are the
 * overlay's jit=4 variant in SRAM; the translator runs from flash; the
 * block table and its hash, read only when a block is looked up, are in
 * PSRAM. */
#if EXEC1_OVERLAY
#define XJ_FUNC(name) __attribute__((section(".ovl_xj." #name), noinline)) name
#define XJ_DATA(name) __attribute__((section(".ovl_xj." #name)))
#define XJ_PSRAM __attribute__((section(".psram_bss")))
#else
#define XJ_FUNC(name) __attribute__((noinline)) name
#define XJ_DATA(name)
#define XJ_PSRAM
#endif

#ifndef XJ_CODE_BYTES
#define XJ_CODE_BYTES (60u * 1024u)
#endif
#ifndef XJ_BLKS
#if EXEC1_OVERLAY
#define XJ_BLKS   2048u          /* (Doom 286: 1024 filled the table before the code cache's 110 KB) */
#else
#define XJ_BLKS   4096u
#endif
#endif
/* (past them, the blocks run from PSRAM: xj_far.inc) */
#ifndef XJ_FAR_BLKS
#define XJ_FAR_BLKS 8192u
#endif
#ifndef XJ_HASH
#define XJ_HASH   8192u
#endif
/* forward links past the budget test (xj_go): the instruction count is
 * then a lower bound (the board; tools/cpubench compares exact counts) */
#ifndef XJ_LINK_FREE
#define XJ_LINK_FREE EXEC1_OVERLAY
#endif
#ifndef XJ_CUT
#define XJ_CUT    8             /* (straight code is cut at a 64-byte line after so many: xj_translate_blk) */
#endif
#ifndef XJ_MAXI
#define XJ_MAXI   32            /* instructions a block */
#endif

struct xj_blk {
	uint32_t lin;           /* CS:EIP's linear address */
	uint32_t csbase;
	uint16_t code;          /* the entry: halfwords into xj_code (blocks are there in the order of their index) */
	uint16_t hnext;         /* the hash chain */
	uint8_t mode;           /* xj_mode() */
	uint8_t ninsn;          /* 0: none translated (cpu_exec1 runs it) */
	uint8_t ehw;            /* the entry's halfwords (the budget's test), before the first instruction */
	uint8_t code_hi;        /* (code's bits 16..23: caches over 128 KB) */
};
/* Before a block's entry, a halfword per instruction: its code's
 * halfwords, then the byte below (xj_meta) */
#define XM_LEN   0x0f
#define XM_CNORM 0x10           /* C is CF at its start (else NOT CF) */
#define XM_APSR  0x20           /* the APSR before it is in cpu->xj_apsr */

/* Code is translated once it has run XJ_HOT times (cpu_exec1 runs it till
 * then, a block at a time): what runs once or twice doesn't push what runs
 * all the time out of the cache. The counts, by the block's address's
 * hash (a tag to tell most of them apart), with the block's length. */
#ifndef XJ_HOT
#define XJ_HOT 16
#endif
#define XJ_HEAT 1024u
struct xj_heat { uint16_t tag; uint8_t runs, n; };
/* Each translated instruction's halfword (its code's halfwords, then
 * XM_* | its length), read only on the ways out of a block's middle: in
 * PSRAM, xj_mpool from xj_mstart[the block's index], not in the cache. */
#ifndef XJ_MPOOL
#define XJ_MPOOL 16384u
#endif
/* where a byte the program writes a RET over is in the translated code
 * (xj_trap_sites): a cache, by the address's hash */
#define XJ_SITES 512u
#define XJ_TRAPPED 6
struct xj_site {
	uint32_t lin;
	uint32_t seen;                  /* (xj_change when last found right) */
	uint16_t h[2], epoch, kill;     /* (its pages' newest blocks, the flushes, the blocks killed: as it was found) */
	uint8_t n, bad;                 /* blocks; not to be trapped in one of them */
	uint16_t blk[XJ_TRAPPED], hw[XJ_TRAPPED];       /* (hw: the code's halfwords from the entry, the instruction's index << 11) */
};
#if EXEC1_OVERLAY
/* (the board: in PSRAM under the kernel's data, taken off the guest's
 * memory at boot: xj_psram_init, xj_l2.inc) */
static struct xj_heat *xj_heat;
static struct xj_blk *xj_blks;
static uint16_t *xj_hash, *xj_mstart, *xj_mpool, *xj_pnext, *xj_blen;
static struct xj_undo *xj_undo;
static struct xj_site *xj_site;
static unsigned xj_far_max;             /* (the tables' room for blocks run from PSRAM) */
#else
static const unsigned xj_far_max = XJ_FAR_BLKS;
static struct xj_site xj_site[XJ_SITES];
static struct xj_heat xj_heat[XJ_HEAT];
static struct xj_blk xj_blks[XJ_BLKS + XJ_FAR_BLKS];
static uint16_t xj_hash[XJ_HASH], xj_mpool[XJ_MPOOL], xj_pnext[XJ_BLKS + XJ_FAR_BLKS], xj_blen[XJ_BLKS + XJ_FAR_BLKS];
static xj_midx xj_mstart[XJ_BLKS + XJ_FAR_BLKS];
#endif
static unsigned xj_mfree;               /* xj_mpool's next */
static uint16_t XJ_DATA(code) xj_code[XJ_CODE_BYTES / 2] __attribute__((aligned(4)));

static uint8_t *xj_far;
static inline uint16_t *xj_entry(const struct xj_blk *bk)
{
	const uint32_t off = bk->code | (uint32_t)bk->code_hi << 16;
#if !XJ_AOT
	if (bk - xj_blks >= (ptrdiff_t)XJ_BLKS)
		return (uint16_t *)xj_far + off;
#endif
	return xj_code + off;
}

/* instruction i's halfword (its code's halfwords, then XM_* | its length) */
static inline const uint8_t *xj_meta(const struct xj_blk *bk, int i)
{
#if !XJ_AOT
	if (bk - xj_blks >= (ptrdiff_t)XJ_BLKS)         /* (behind its code) */
		return (const uint8_t *)(xj_entry(bk) + xj_mstart[bk - xj_blks] + i);
#endif
	return (const uint8_t *)&xj_mpool[xj_mstart[bk - xj_blks] + i];
}
static unsigned xj_nblks = 1;
static uint16_t *xj_free;               /* the code cache past the stubs and the blocks */
static uint16_t *xj_stubs_end;
static uint32_t xj_gen;                 /* flushes so far */
static bool xj_on;                      /* the variant is in SRAM (or no overlay) */
static void xj_release(void);
static bool xj_used;                    /* blocks exist: guest writes are checked */
bool xj_bypass = XJ_AOT;                /* (tools/cpubench's replay: cpu_exec1 alone, to compare; the host runner: never) */
/* where a block's code is: its instructions' bytes, decoded (false: not
 * plain memory, cpu_exec1's) */
static inline const uint8_t *xj_code_at(CPUI386 *cpu, uint32_t lin)
{
	if (lin + 16 > (uint32_t)cpu->phys_mem_size || in_iomem(lin) || in_iomem(lin + 15))
		return NULL;
	return cpu->phys_mem + lin;
}

#ifdef XJ_IOPS
uint32_t xj_stat_iop[0x200] XJ_PSRAM;            /* (what cpu_exec1 ran for it, by opcode: 0F xx at 0x100 + xx) */
static void xj_count_iop(CPUI386 *cpu)
{
	const uint8_t *p = xj_code_at(cpu, cpu->seg[SEG_CS].base + cpu->next_ip);
	if (!p)
		return;
	xj_insn d;
	xj_decode(&d, p, !cpu->code16);
	xj_stat_iop[d.op & 0x1ff]++;
}
#endif
/* (the code's halfwords: blocks' entries, instructions, exits; instructions) */
uint32_t xj_stat_hw_entry, xj_stat_hw_insn, xj_stat_hw_exit, xj_stat_insns;
uint32_t xj_stat_cold;                  /* (blocks run by cpu_exec1 before they were hot) */
uint32_t xj_stat_halves;                /* (unused: the cache is emptied whole) */
static uint32_t xj_change;              /* (another number after a block came or went) */
uint32_t xj_stat_blocks, xj_stat_flushes, xj_stat_interp, xj_stat_inval, xj_stat_enter, xj_stat_link,
	xj_stat_smc, xj_stat_slow, xj_stat_ind;

/* the pages with translated code (physical: no paging), and in each the
 * 64-byte pieces that hold it: a store elsewhere on such a page (data next
 * to code: dhry's globals, Wolf3D's) takes the slow way but drops nothing.
 * Open addressing on the page number; full: the cache goes. */
#ifndef XJ_CPAGES
#define XJ_CPAGES 256u
#endif
/* (page + 1, 0: free; the 64-byte pieces with code, by bit; the blocks that
 * begin in the page, chained by xj_pnext) */
struct xj_cpage { uint32_t page; uint32_t lo, hi; uint16_t head, pad; };
static struct xj_cpage XJ_DATA(cpages) xj_cpages_mem[XJ_CPAGES];
/* (reached through a pointer outside the overlay: the store trap's
 * jit_page_marked is in every variant, and the linker refuses a direct
 * reference from another variant into this one; xj_ncpages is 0 there) */
static struct xj_cpage *xj_cpages;     /* (= xj_cpages_mem, set where it is cleared) */
static unsigned xj_ncpages;

#if !XJ_AOT
/* the block being made, for xj_l2.inc: its branches to stubs (halfwords
 * into xj_code: the branch's, the stub's), the code xj_live_at looked at
 * for the flags live at its end */
static uint16_t xj_l2_fix[160][2] XJ_PSRAM;
static unsigned xj_l2_nfix;
static struct { uint32_t lin, n; } xj_la[2];
static unsigned xj_la_n;                /* (over 2: not known, the block isn't kept) */
static void xj_l2_branch(const uint16_t *at, const void *target)
{
	if (xj_l2_nfix < 160) {
		xj_l2_fix[xj_l2_nfix][0] = (uint16_t)(at - xj_code);
		xj_l2_fix[xj_l2_nfix][1] = (uint16_t)((const uint16_t *)target - xj_code);
	}
	xj_l2_nfix++;
}
#endif

/* the stubs, made by xj_init */
static uintptr_t (*xj_enter)(CPUI386 *cpu, const void *code, uint32_t nzcv);
static uint16_t *xj_leave, *xj_interp, *xj_budget, *xj_trapped;
/* an indirect transfer (RET, JMP Ev, the far ones) to cpu->next_ip: its
 * block from this table if it's there, else xj_exec's (which puts it
 * there); a stub per mode */
#ifndef XJ_IND
#define XJ_IND 128u
#endif
struct xj_ind { uint32_t lin, csbase; uintptr_t code; uint32_t mode; };   /* (mode + 1: 0 is none) */
static struct xj_ind XJ_DATA(ind) xj_indt[XJ_IND];
static uint16_t *xj_ind[16];
/* memory: [protected mode][segment][size 8 16 32] */
static uint16_t *xj_ld[2][6][3], *xj_st[2][6][3];
/* PUSH, POP: [protected mode][32-bit stack][16, 32 bits] (xj_mem_stub's XJ_STK_*) */
static uint16_t *xj_push[2][2][2], *xj_pop[2][2][2];
/* real mode's with 16-bit addressing: the offset masked first (xg_eam) */
static uint16_t *xj_ldm[6][3], *xj_stm[6][3];
/* flat protected mode (XJ_FLAT): a byte's and a word's store the inline way
 * can't do (the planar VGA's here), PUSH and POP of 32 bits */
static uint16_t *xj_fst[2], *xj_fpush, *xj_fpop;
/* a real-mode segment register = r0's low 16 bits (xg_rmseg) */
static uint16_t *xj_rmseg_stub[6];

/* an exit's data, after its BL to xj_leave */
enum { XE_LINK = 1, XE_IND };
/* ka: the kind << 14 | the halfwords back from the data to the branch
 * that goes there (linking patches it: the BL itself, or a B<cond>.W) */
struct xj_exit { uint16_t ka; uint16_t eip_lo, eip_hi; };
/* an interpreted instruction's, after its BL to xj_interp */
struct xj_idata {
	uint16_t eip_lo, eip_hi;
	uint8_t rest;           /* the block's instructions after it */
	uint8_t how;            /* for xj_light: XL_*, a MOVS or LODS's segment << 4 */
	uint8_t len, op;        /* (op 0: a 0F one) */
};
enum { XL_O32 = 1, XL_A32 = 2, XL_REP = 4 };
/* cpu->xj_flag: why a block left from the middle. XF_EXIT, XF_FAULT: an
 * interpreted instruction's (xj_leave's data is its struct xj_idata);
 * XF_MFAULT, XF_SMC: a memory stub's (the data is the return address) */
enum { XF_EXIT = 1, XF_FAULT, XF_MFAULT, XF_SMC, XF_BUDGET, XF_TRAP };   /* (XF_TRAP: xj_trapped's, as XF_SMC) */

/* flags, as liveness has them */
enum { F_CF = 1, F_PF = 2, F_AF = 4, F_ZF = 8, F_SF = 16, F_OF = 32, F_ALL = 63,
       F_NZCV = F_CF | F_ZF | F_SF | F_OF };

#include "xjit/xj_abi.h"
#if XJ_AOT
/* (the board's offsets: the host's CPUI386 has 64-bit pointers) */
static int xj_board_off(size_t h)
{
	if (h < offsetof(CPUI386, fpu))
		return (int)h;
	if (h >= offsetof(CPUI386, seg) && h < offsetof(CPUI386, seg) + sizeof(((CPUI386 *)0)->seg))
		return (int)(h - offsetof(CPUI386, seg)) + XJB_SEG;
	if (h >= offsetof(CPUI386, xj_budget))
		return (int)(h - offsetof(CPUI386, xj_budget)) + XJB_XJ;
	return (int)h;          /* (the stubs': not kept) */
}
#define XJ_OFF(field) xj_board_off(offsetof(CPUI386, field))
#else
#define XJ_OFF(field) ((int)offsetof(CPUI386, field))
#endif

/* a mode's bit: 32-bit protected mode with DS, ES and SS at 0 and not null
 * (DOS extenders' programs): an offset is the linear address, and the loads
 * and stores are in the block (xg_ld, xg_st) */
#define XJ_FLAT 8u
static inline uint16_t xj_mode(CPUI386 *cpu)
{
	uint16_t m = (cpu->code16 ? 0 : 1) | (cpu->sp_mask == 0xffffffffu ? 2 : 0) | (cpu->cr0 & 1 ? 4 : 0);
	if (m == 7 && !(cpu->seg[SEG_DS].base | cpu->seg[SEG_ES].base | cpu->seg[SEG_SS].base) &&
	    cpu->seg[SEG_DS].limit && cpu->seg[SEG_ES].limit && cpu->seg[SEG_SS].limit)
		m |= XJ_FLAT;
	return m;
}

static inline bool xj_mode_ok(CPUI386 *cpu)
{
	return !(cpu->flags & (TF | VM)) && !(cpu->cr0 & CR0_PG);
}

/* ---- the APSR and cpu->flags ---- */

/* the flags complete in cpu->flags; the returned APSR's NZCV (C is NOT
 * CF), PF and AF into their words */
static inline uint32_t xj_flags_in(CPUI386 *cpu)
{
	refresh_flags(cpu);
	cpu->cc.mask = 0;
	uword f = cpu->flags;
	cpu->xj_pf = f & PF ? 0 : 1;
	cpu->xj_af = cpu->xj_pf ^ (f & AF ? 0x10 : 0);
	return (f & SF ? 1u << 31 : 0) | (f & ZF ? 1u << 30 : 0) | (f & CF ? 0 : 1u << 29) | (f & OF ? 1u << 28 : 0);
}

static inline void xj_flags_out(CPUI386 *cpu)
{
	uint32_t n = cpu->xj_nzcv;
	cpu->flags = (cpu->flags & ~(CF | PF | AF | ZF | SF | OF)) | (n >> 31 ? SF : 0) | (n >> 30 & 1 ? ZF : 0) |
		(n >> 29 & 1 ? 0 : CF) | (n >> 28 & 1 ? OF : 0) |
		(parity_tab[cpu->xj_pf & 0xff] ? PF : 0) | ((cpu->xj_af ^ cpu->xj_pf) & 0x10 ? AF : 0);
	cpu->cc.mask = 0;
}

/* ---- the cache ---- */

#if XJ_AOT
static void xj_aot_reset(void);
#endif
/* (a sidecar's pinned blocks go back in before the next block is made:
 * xj_frk.inc's frk_prefill) */
static bool frk_refill;
/* The pinned blocks stay through a flush: blocks [1, xj_keep_n), their
 * code up to xj_keep_free, and the blocks in PSRAM (xj_far.inc). Their
 * links into what goes are undone first (xj_link, xj_link_undo). */
static unsigned xj_keep_n, xj_keep_mfree;
static uint16_t *xj_keep_free;
/* the pinned blocks [xj_x0, xj_x1) are in the VGA's unused SRAM, past the
 * cache (frk_pin_vga; 0: none) */
static unsigned xj_x0, xj_x1;
#if EXEC1_OVERLAY && GFX_SPLIT && !XJ_AOT
#define FRK_LEND 1
static void xj_lent_back(void);
#else
#define FRK_LEND 0
static inline void xj_lent_back(void) { }
#endif
static unsigned xj_far_n;
static CPUI386 *xj_cpu;                 /* (xj_translate's, for the kept blocks' code pages) */

/* no page has code: conventional memory's stores go straight (page 0 never: xj_mem_stub) */
static void xj_wok_all(void)
{
	if (xj_cpu) {
		memset(xj_cpu->xj_wok, 0, sizeof xj_cpu->xj_wok);
		memset(xj_cpu->xj_wok + 1, 1, 0x9f - 1);        /* (9Fh not: an access may go on in A0000h) */
		/* (past 1 MB, but not the last page: past its end is no RAM) */
		uint32_t top = ((uint32_t)xj_cpu->phys_mem_size >> 12) - 1;
		if (top > sizeof xj_cpu->xj_wok - 1)
			top = sizeof xj_cpu->xj_wok - 1;
		if (top > 0x100)
			memset(xj_cpu->xj_wok + 0x100, 1, top - 0x100);
	}
}

uint32_t xj_stat_kflush;
uint32_t xj_stat_hot[3];                /* (xj_hot_code: found, found empty, not found) */
static void xj_flush_keep(void);
static void xj_trap_flushed(bool kept);
#if !XJ_AOT
static bool frk_thrash(void);
#endif

/* (out of line, in flash: the jit=1 variant's jit_flush calls it, and one
 * overlay variant mustn't reach into another) */
static void __attribute__((noinline)) xj_flush(void)
{
	if ((xj_keep_n > 1 || xj_far_n) && xj_cpu
#if !XJ_AOT
	    && !frk_thrash()
#endif
	    ) {
		xj_flush_keep();
		return;
	}
	xj_keep_n = 0;
	xj_lent_back();
	if (xj_hash)
		memset(xj_hash, 0, XJ_HASH * sizeof *xj_hash);
	memset(xj_indt, 0, sizeof xj_indt);
#if FCORE_ENABLE
	memset(fc_hott, 0, sizeof fc_hott);     /* (their code went with the cache) */
#endif
	xj_cpages = xj_cpages_mem;
	memset(xj_cpages_mem, 0, sizeof xj_cpages_mem);
	xj_ncpages = 0;
	xj_wok_all();
	xj_nblks = 1;
	xj_mfree = 0;
	xj_free = xj_stubs_end;
	xj_gen++;
	xj_used = false;
#if FCORE_ENABLE
	fc_wslow = false;
#endif
#if XJ_AOT
	xj_aot_reset();
#endif
	frk_refill = true;
	xj_stat_flushes++;
	xj_change++;
	xj_trap_flushed(false);
}

static inline unsigned xj_hashof(uint32_t lin)
{
	return (lin * 2654435761u) >> (32 - __builtin_ctz(XJ_HASH)) & (XJ_HASH - 1);
}

static struct xj_cpage *xj_cpage_find(uword page)
{
	for (unsigned i = page & (XJ_CPAGES - 1), k = 0; k < XJ_CPAGES; k++, i = (i + 1) & (XJ_CPAGES - 1)) {
		if (xj_cpages[i].page == page + 1)
			return &xj_cpages[i];
		if (!xj_cpages[i].page)
			return NULL;
	}
	return NULL;
}

static inline bool xj_page_marked(uword page)
{
	if (!xj_ncpages)
		return false;
	struct xj_cpage *c = xj_cpage_find(page);
	return c && (c->lo | c->hi);    /* (no code left there: stores the fast way again) */
}

/* [lin, lin + len) has translated code in it */
static bool xj_code_hit(uword lin, uword len)
{
	if (!xj_ncpages || !len)
		return false;
	for (uword a = lin & ~63u; a < lin + len; a += 64) {
		struct xj_cpage *c = xj_cpage_find(a >> 12);
		unsigned k = a >> 6 & 63;
		if (c && ((k < 32 ? c->lo : c->hi) >> (k & 31) & 1))
			return true;
	}
	return false;
}

/* [lin, lin + len) has code now (false: no room to say so) */
static bool xj_code_mark(CPUI386 *cpu, uword lin, uword len)
{
	if (!xj_ncpages && cpu == xj_cpu)
		xj_wok_all();           /* (a CPU reset cleared it) */
	cpu->xj_mem = (uint32_t)(uintptr_t)cpu->phys_mem;
	for (uword a = lin & ~63u; a < lin + len; a += 64) {
		uword page = a >> 12;
		struct xj_cpage *c = xj_cpage_find(page);
		if (!c) {
			if (xj_ncpages >= XJ_CPAGES * 3 / 4)
				return false;
			unsigned i = page & (XJ_CPAGES - 1);
			while (xj_cpages[i].page)
				i = (i + 1) & (XJ_CPAGES - 1);
			c = &xj_cpages[i];
			*c = (struct xj_cpage){ page + 1, 0, 0, 0, 0 };
			xj_ncpages++;
		}
		/* Stores there take the slow way from now on: on every page
		 * this code is on, not only a page new to the table. A page
		 * whose blocks writes have all killed counts as having none
		 * (xj_page_marked), so its TLB entry may have been refilled
		 * with a write tag since; code translated there again must
		 * take it back, or stores reach that code unseen and its
		 * stale translation runs (Wolf3D: patching its scalers and
		 * its jump opcodes, stripes, then a far call into data) */
#if FCORE_ENABLE
		fc_wslow = true;        /* (fcore's stores: through the TLB) */
#endif
		struct tlb_entry *e = &cpu->tlb.tab[page % tlb_size];
		if (e->lpgno == page)
			e->wtag = -1;
		/* (and the one before: a store from its end into this one) */
		if (page < sizeof cpu->xj_wok)
			cpu->xj_wok[page] = 0;
		if (page - 1 < sizeof cpu->xj_wok)
			cpu->xj_wok[page - 1] = 0;
		unsigned k = a >> 6 & 63;
		if (k < 32)
			c->lo |= 1u << k;
		else
			c->hi |= 1u << (k - 32);
	}
	return true;
}

#define XJ_DEAD 0xffu           /* (a block's mode: killed, never found again) */
/* (killed as well, by a write the next translation is ready for: a patched
 * constant's, a RET's. Not counted as code written over again and again.
 * Odd, as XJ_DEAD: a block that kills itself still gives its EIP's width) */
#define XJ_DEADV 0xfdu
#define xj_isdead(bk) ((bk)->mode >= XJ_DEADV)
static uint8_t xj_kill_as = XJ_DEAD;
#if !XJ_AOT
#include "xjit/xj_far.inc"
#endif

/* ---- a write into translated code: the blocks it hits go, not all ---- */

#define XJ_WEAK_MAX 48          /* (the same for XJ_DEADV) */
#define XJ_SMC_MAX 2            /* (killed so often: not translated again, xj_translate) */
uint32_t xj_stat_kill, xj_stat_nosmc;

static void xj_emit_exit_data(xj_buf *b, int kind, int aux, uint32_t eip);
#if !XJ_AOT
static void xj_undo_forget(const uint16_t *from, const uint16_t *to);
#endif

/* bk is found no more; its code leaves for its start: its first
 * instruction is an exit (linked to bk's next translation, once there is
 * one), so the links into it still go somewhere right */
static void xj_kill(struct xj_blk *bk)
{
	bk->mode = xj_kill_as;
	if (!bk->ninsn)
		return;
	uint16_t *e = xj_entry(bk), *p = e + bk->ehw;
	xj_buf b = { p, p + 5, false };
#if XJ_AOT
	xe_bl(&b, xj_leave);
#else
	xe_bl(&b, xj_isfar(p) ? xj_veneer(XJ_LEAVE_ID) : xj_leave);
#endif
	xj_emit_exit_data(&b, XE_LINK, 2, bk->lin - bk->csbase);
#if !XJ_AOT
	xj_undo_forget(p, p + 5);
#endif
	XJ_SYNC();
	for (unsigned i = 0; i < XJ_IND; i++)
		if (xj_indt[i].code == ((uintptr_t)e | 1))
			xj_indt[i].mode = 0;
#if FCORE_ENABLE
	for (unsigned i = 0; i < FC_HOT; i++)
		if (fc_hott[i].code == e)
			fc_hott[i].code = NULL;
#endif
	xj_stat_kill++;
	xj_change++;
}

/* a live block of page's list or the one before (blocks reach into the
 * next page) overlapping [lin, lin + len): kill them (kill) or say if any */
static bool xj_blocks_at(uword lin, uword len, bool kill)
{
	bool any = false;
	uword p0 = lin >> 12, p1 = (lin + len - 1) >> 12;
	for (uword p = p0 ? p0 - 1 : 0; p <= p1; p++) {
		struct xj_cpage *c = xj_cpage_find(p);
		if (!c)
			continue;
		/* (the dead ones leave the list: code patched all the time made
		 * it thousands long until the next flush) */
		for (uint16_t *at = &c->head; *at;) {
			const unsigned i = *at;
			struct xj_blk *bk = &xj_blks[i];
			if (!xj_isdead(bk) && bk->lin < lin + len && lin < bk->lin + xj_blen[i]) {
				if (!kill)
					return true;
				xj_kill(bk);
				any = true;
			}
			if (xj_isdead(bk))
				*at = xj_pnext[i];
			else
				at = &xj_pnext[i];
		}
	}
	return any;
}

/* ---- constants the program patches ---- */

/* DOS Doom writes the step into the ADD of its column and span loops before
 * each column and span; Duke Nukem 3D's drawers have their tables'
 * addresses, their steps and their shifts' counts written in, two hundred
 * places in all. A constant, a 32-bit displacement or a shift's count
 * written over exactly is noted here: blocks made from then on read it from
 * the code each time (xj_insn's vol, vdisp), and a write to it kills
 * nothing. So no live block may have one of these as a constant: noting one
 * kills the blocks there first, and translating other code over one forgets
 * it (xj_vol_of). Open addressing, by the address: every slow store looks. */
#define XJ_VOLH 256u
#define XJ_VOL  192u
#define XV_LIN(e) ((e) & 0x0fffffffu)
#define XV_N(e)   ((e) >> 28)
static uint32_t xj_vol[XJ_VOLH];        /* (bytes << 28 | linear address; 0: free) */
static unsigned xj_nvol;
static uint32_t xj_vol_lo, xj_vol_hi;   /* (all of them are in [lo, hi)) */
uint32_t xj_stat_vol, xj_stat_volfull;

static inline unsigned xj_vol_home(uint32_t lin)
{
	return (lin * 2654435761u) >> 24 & (XJ_VOLH - 1);
}

/* exactly [lin, lin + n) is one */
static inline __attribute__((always_inline)) bool xj_vol_has(uword lin, uword n)
{
	if (lin - xj_vol_lo >= xj_vol_hi - xj_vol_lo)
		return false;
	const uint32_t e = lin | (uint32_t)n << 28;
	for (unsigned i = xj_vol_home(lin); xj_vol[i]; i = (i + 1) & (XJ_VOLH - 1))
		if (xj_vol[i] == e)
			return true;
	return false;
}

/* the first one from the table's entry `from` on overlapping [lin, lin + len) (-1: none) */
static int xj_vol_over(uword lin, uword len, unsigned from)
{
	if (!xj_nvol || lin >= xj_vol_hi || lin + len <= xj_vol_lo)
		return -1;
	for (unsigned i = from; i < XJ_VOLH; i++)
		if (xj_vol[i] && XV_LIN(xj_vol[i]) < lin + len && lin < XV_LIN(xj_vol[i]) + XV_N(xj_vol[i]))
			return (int)i;
	return -1;
}

static bool xj_vol_in(uword lin, uword len)
{
	if (xj_vol_has(lin, len))
		return true;
	for (int i = -1; (i = xj_vol_over(lin, len, i + 1)) >= 0;)
		if (lin >= XV_LIN(xj_vol[i]) && lin + len <= XV_LIN(xj_vol[i]) + XV_N(xj_vol[i]))
			return true;
	return false;
}

static void xj_vol_kill(uword lin, uword n)
{
	const uint8_t as = xj_kill_as;
	xj_kill_as = XJ_DEADV;
	xj_blocks_at(lin, n, true);
	xj_kill_as = as;
}

static void xj_vol_drop(unsigned i)
{
	xj_vol_kill(XV_LIN(xj_vol[i]), XV_N(xj_vol[i]));
	for (unsigned j = i;;) {        /* (those after it that its place would have been for move up) */
		j = (j + 1) & (XJ_VOLH - 1);
		if (!xj_vol[j])
			break;
		const unsigned h = xj_vol_home(XV_LIN(xj_vol[j]));
		if (j > i ? h <= i || h > j : h <= i && h > j) {
			xj_vol[i] = xj_vol[j];
			i = j;
		}
	}
	xj_vol[i] = 0;
	if (!--xj_nvol)
		xj_vol_lo = xj_vol_hi = 0;
}

/* (false: no room) */
static bool xj_vol_add(uword lin, uword n)
{
	int i;
	if (xj_vol_has(lin, n))
		return true;
	while ((i = xj_vol_over(lin, n, 0)) >= 0)
		xj_vol_drop(i);
	if (xj_nvol >= XJ_VOL) {
		xj_stat_volfull++;
		return false;
	}
	xj_vol_kill(lin, n);
	unsigned h = xj_vol_home(lin);
	while (xj_vol[h])
		h = (h + 1) & (XJ_VOLH - 1);
	xj_vol[h] = lin | (uint32_t)n << 28;
	if (!xj_nvol++)
		xj_vol_lo = lin, xj_vol_hi = lin + n;
	if (lin < xj_vol_lo)
		xj_vol_lo = lin;
	if (lin + n > xj_vol_hi)
		xj_vol_hi = lin + n;
	xj_stat_vol++;
	return true;
}

/* the table is full of an earlier program's, or of code that is gone: they
 * all go */
static void xj_vol_clear(void)
{
	for (unsigned i = 0; i < XJ_VOLH; i++)
		if (xj_vol[i])
			xj_vol_kill(XV_LIN(xj_vol[i]), XV_N(xj_vol[i]));
	memset(xj_vol, 0, sizeof xj_vol);
	xj_nvol = 0;
	xj_vol_lo = xj_vol_hi = 0;
}

/* d's immediate can be read at run time: the ALU's (81, 83, 80 and the
 * accumulator's), MOV r, imm, a shift's count */
static bool xj_vol_form(const xj_insn *d)
{
	switch (d->op) {
	case 0x81: case 0xb8 ... 0xbf:
		return d->immsz == d->osz;
	case 0x80: case 0x83: case 0xb0 ... 0xb7:
		return true;
	case 0xc0: case 0xc1:
		return d->reg != 2 && d->reg != 3;
	case 0x1a4: case 0x1ac:
		return d->osz == 4;
	}
	return d->op < 0x40 && ((d->op & 7) == 4 || ((d->op & 7) == 5 && d->immsz == d->osz));
}

/* and its displacement (not a far pointer's) */
static bool xj_vol_dform(const xj_insn *d)
{
	return d->mem && d->dispoff && d->asz == 4 && d->op != 0xc4 && d->op != 0xc5 &&
		!(d->op == 0xff && (d->reg == 3 || d->reg == 5));
}

static bool xj_native_ok(const xj_insn *d, uint16_t mode);

/* d, about to be translated at lin: its immediate, its displacement are
 * ones of these (d->vol, d->vdisp), or those it overlaps are forgotten */
static void xj_vol_of(xj_insn *d, uint32_t lin, uint16_t mode)
{
	if (xj_vol_over(lin, d->len, 0) < 0)
		return;
	const uint32_t im = lin + d->len - d->immsz, di = lin + d->dispoff;
	if (xj_vol_form(d) && xj_vol_has(im, d->immsz))
		d->vol = im;
	if (xj_vol_dform(d) && xj_vol_has(di, 4))
		d->vdisp = di;
	if (!xj_native_ok(d, mode))
		d->vol = d->vdisp = 0;
	for (int i = -1; (i = xj_vol_over(lin, d->len, i + 1)) >= 0;)
		if (!(d->vol && xj_vol[i] == (im | (uint32_t)d->immsz << 28)) &&
		    !(d->vdisp && xj_vol[i] == (di | 4u << 28))) {
			xj_vol_drop(i);
			i = -1;         /* (others may have moved) */
		}
}

/* the instruction of a live block at lin, or the one lin is inside: d, its
 * start (false: none) */
static bool xj_insn_over(uword lin, xj_insn *d, uint32_t *start, uint16_t *mode)
{
	for (uword p = lin >> 12 ? (lin >> 12) - 1 : 0; p <= lin >> 12; p++) {
		struct xj_cpage *c = xj_cpage_find(p);
		for (unsigned i = c ? c->head : 0; i; i = xj_pnext[i]) {
			struct xj_blk *bk = &xj_blks[i];
			if (xj_isdead(bk) || !bk->ninsn || lin < bk->lin || lin >= bk->lin + xj_blen[i])
				continue;
			uint32_t at = bk->lin;
			for (int k = 0; k < bk->ninsn && at <= lin; k++) {
				const unsigned n = xj_meta(bk, k)[1] & XM_LEN;
				if (lin < at + n) {
					const uint8_t *q = xj_code_at(xj_cpu, at);
					if (!q)
						break;
					xj_decode(d, q, bk->mode & 1);
					if (d->len != n)
						break;
					*start = at;
					*mode = bk->mode;
					return true;
				}
				at += n;
			}
		}
	}
	return false;
}

/* [lin, lin + len) is exactly such a constant in a live block */
static bool xj_vol_hit(uword lin, uword len)
{
	xj_insn d;
	uint32_t at;
	uint16_t mode;
	if ((len != 1 && len != 2 && len != 4) || !xj_insn_over(lin, &d, &at, &mode))
		return false;
	if (xj_vol_form(&d) && d.immsz == len && lin == at + d.len - len)
		d.vol = lin;
	else if (len == 4 && xj_vol_dform(&d) && lin == at + d.dispoff)
		d.vdisp = lin;
	else
		return false;
	return xj_native_ok(&d, mode);
}

/* ---- a RET written over an instruction ---- */

/* Heretic's column and span drawers are one unrolled loop each: for a
 * column of N they write a RET over the first byte of the Nth step, call
 * the loop, and write the byte back. (Wolfenstein 3D's scalers, with a
 * RETF.) The translated loop stays: over the code of the instruction there
 * goes a BL to xj_trapped, which hands the interpreter that instruction (it
 * finds the RET), and with the byte written back the code is as it was.
 * What is translated meanwhile is made from the byte there was.
 *
 * (The flags at such a RET: those the code after it would have written over
 * unread may be missing, the one place where they aren't cpu_exec1's.) */
#define XJ_TRAPS 4u
#define xj_isret(v) ((v) == 0xc3 || (v) == 0xcb)
struct xj_trap {
	uint32_t lin;
	uint8_t old, n;
	struct { uint16_t *at, blk, was[2]; uint8_t idx; } p[XJ_TRAPPED];
};
static struct xj_trap xj_traps[XJ_TRAPS];
static unsigned xj_ntrap;
uint32_t xj_stat_trap, xj_stat_trapno, xj_stat_site, xj_stat_tret;      /* (.., searches, RETs done by xj_go) */
extern uint32_t xj_stat_kill;

static bool xj_ret_at(uword lin)
{
	const uint8_t *p = xj_code_at(xj_cpu, lin);
	return p && xj_isret(*p);
}

/* a live block's instruction at lin: its code may be left at its start,
 * with the flags in the APSR (no: it's inside one, or not of these) */
static void __attribute__((noinline)) xj_trap_find(uword lin, struct xj_site *s, bool more)
{
	/* (more: only the blocks newer than the last search's newest: they
	 * are put at a page's front) */
	const uint8_t *q = xj_code_at(xj_cpu, lin);
	s->bad = 0;
	if (!more)
		s->n = 0;
	if (!q) {
		s->bad = 1;
		return;
	}
	const bool op = (*q >= 0x88 && *q <= 0x8b) || (*q >= 0xa0 && *q <= 0xa3) || (*q >= 0xb0 && *q <= 0xbf);
	for (uword p = lin >> 12 ? (lin >> 12) - 1 : 0; p <= lin >> 12; p++) {
		struct xj_cpage *c = xj_cpage_find(p);
		const unsigned to = more ? s->h[p != lin >> 12] : 0;
		for (unsigned i = c ? c->head : 0; i && i != to; i = xj_pnext[i]) {
			struct xj_blk *bk = &xj_blks[i];
			if (xj_isdead(bk) || !bk->ninsn || lin < bk->lin || lin >= bk->lin + xj_blen[i])
				continue;
			uint32_t at = bk->lin;
			unsigned hw = bk->ehw;
			int k = 0;
			for (; k < bk->ninsn && at < lin; k++) {
				at += xj_meta(bk, k)[1] & XM_LEN;
				hw += xj_meta(bk, k)[0];
			}
			if (!op || at != lin || k == bk->ninsn || xj_meta(bk, k)[0] < 2 || (xj_meta(bk, k)[1] & XM_APSR) ||
			    s->n == XJ_TRAPPED || hw > 0x7ff || k > 31) {
				s->bad = 1;
				return;
			}
			s->blk[s->n] = (uint16_t)i;
			s->hw[s->n++] = (uint16_t)(hw | k << 11);
		}
	}
}

static const struct xj_site *XJ_FUNC(xj_trap_sites)(uword lin)
{
	/* (two places each, by the address's low bits: Heretic's column loop
	 * has two hundred, a step of so many bytes apart, and spread by a
	 * hash many of them met. A search costs 60,000 cycles) */
	struct xj_site *s = &xj_site[lin & (XJ_SITES - 2)];
	const uint32_t seen = xj_change;
	if ((s->lin == lin && s->seen == seen) || ((++s)->lin == lin && s->seen == seen))
		return s;
	s--;
	static uint8_t turn;
	const struct xj_cpage *a = xj_cpage_find(lin >> 12), *b = lin >> 12 ? xj_cpage_find((lin >> 12) - 1) : NULL;
	const uint16_t ha = a ? a->head : 0, hb = b ? b->head : 0, ep = (uint16_t)xj_stat_flushes;
	if (s->lin != lin && (s[1].lin == lin || ++turn & 1))
		s++;
	/* (a block killed: one of these, or what was in the way) */
	bool ok = s->lin == lin && s->epoch == ep && s->kill == (uint16_t)xj_stat_kill;
	if (ok && s->h[0] == ha && s->h[1] == hb) {
		s->seen = seen;
		return s;
	}
	ok &= !s->bad;
	xj_stat_site += !ok;
	xj_trap_find(lin, s, ok);
	s->lin = lin;
	s->h[0] = ha;
	s->h[1] = hb;
	s->epoch = ep;
	s->kill = (uint16_t)xj_stat_kill;
	s->seen = seen;
	return s;
}

/* the blocks of s's that t isn't in yet: the BL over the instruction */
static bool XJ_FUNC(xj_trap_put)(struct xj_trap *t, const struct xj_site *s)
{
	if (s->bad)
		return false;
	for (unsigned i = 0; i < s->n; i++) {
		unsigned k = 0;
		while (k < t->n && t->p[k].blk != s->blk[i])
			k++;
		if (k < t->n)
			continue;
		if (t->n == XJ_TRAPPED)
			return false;
		uint16_t *at = xj_entry(&xj_blks[s->blk[i]]) + (s->hw[i] & 0x7ff);
		t->p[k].at = at;
		t->p[k].blk = s->blk[i];
		t->p[k].idx = (uint8_t)(s->hw[i] >> 11);
#if !XJ_AOT
		t->p[k].was[0] = at[0];
		t->p[k].was[1] = at[1];
		xe_bw_at(at, xj_isfar(at) ? xj_veneer(XJ_TRAPPED_ID) : xj_trapped, true);
#endif
		t->n++;
	}
	return true;
}

/* t's instructions are as they were again, and t gone */
static void XJ_FUNC(xj_trap_undo)(unsigned i)
{
	struct xj_trap *t = &xj_traps[i];
#if !XJ_AOT
	for (unsigned k = 0; k < t->n; k++)
		if (!xj_isdead(&xj_blks[t->p[k].blk])) {
			t->p[k].at[0] = t->p[k].was[0];
			t->p[k].at[1] = t->p[k].was[1];
		}
#endif
	XJ_SYNC();
	xj_traps[i] = xj_traps[--xj_ntrap];
}

/* and the blocks there gone too: the byte isn't what they were made from */
static void xj_trap_kill(unsigned i)
{
	const uint32_t lin = xj_traps[i].lin;
	xj_trap_undo(i);
	xj_vol_kill(lin, 1);
	xj_gen++;
}

/* a write (not one byte, or not known which) over some of them */
static void xj_trap_drop(uword lin, uword len)
{
	for (unsigned i = 0; i < xj_ntrap;)
		if (xj_traps[i].lin - lin < len)
			xj_trap_undo(i);
		else
			i++;
}

/* a flush: what it took has nothing to undo */
static void xj_trap_flushed(bool kept)
{
	for (unsigned i = 0; i < xj_ntrap; i++) {
		struct xj_trap *t = &xj_traps[i];
		unsigned n = 0;
		for (unsigned k = 0; kept && k < t->n; k++)
			if (t->p[k].blk < xj_nblks || (t->p[k].blk >= XJ_BLKS && t->p[k].blk < XJ_BLKS + xj_far_n))
				t->p[n++] = t->p[k];
		t->n = (uint8_t)n;
	}
}

/* the byte v goes to lin, plain memory: done here (true), if it is a RET
 * over an instruction of translated code, or that instruction back */
static bool XJ_FUNC(xj_trap_write)(CPUI386 *cpu, uword lin, uint8_t v)
{
	if (!xj_ntrap && !xj_isret(v))
		return false;
	uint8_t *p = cpu->phys_mem + lin;
	for (unsigned i = 0; i < xj_ntrap; i++)
		if (xj_traps[i].lin == lin) {
			if (v == xj_traps[i].old) {
				*p = v;
				xj_trap_undo(i);
				return true;
			}
			if (xj_isret(v)) {
				*p = v;
				return true;
			}
			return false;   /* (xj_kill_range: other code) */
		}
	if (!xj_isret(v) || !xj_code_at(cpu, lin) || xj_isret(*p) || !xj_code_hit(lin, 1))
		return false;
	const struct xj_site *s = xj_trap_sites(lin);
	if (s->bad) {
		xj_stat_trapno++;
		return false;
	}
	/* (no block has it: noted all the same. The code around it is about to
	 * be translated, and with the RET in it that would go when the byte
	 * comes back) */
	if (xj_ntrap == XJ_TRAPS) {
		unsigned i = 0;
		while (i < xj_ntrap && xj_traps[i].n)
			i++;
		if (i == xj_ntrap)
			return false;   /* (left over: xj_translate clears them, no block runs then) */
		xj_trap_undo(i);
	}
	struct xj_trap *t = &xj_traps[xj_ntrap++];
	t->lin = lin;
	t->old = *p;
	t->n = 0;
	xj_trap_put(t, s);
	XJ_SYNC();
	*p = v;
	xj_stat_trap++;
	return true;
}

/* xj_translate's: the bytes there were, and back */
static void xj_trap_hide(CPUI386 *cpu, uint8_t *was)
{
	for (unsigned i = 0; i < xj_ntrap; i++) {
		uint8_t *p = cpu->phys_mem + xj_traps[i].lin;
		was[i] = *p;
		*p = xj_traps[i].old;
	}
}

static void xj_trap_show(CPUI386 *cpu, const uint8_t *was)
{
	for (unsigned i = 0; i < xj_ntrap; i++)
		cpu->phys_mem[xj_traps[i].lin] = was[i];
}

/* the blocks made since have them too (false: they can't) */
static bool xj_trap_cover(CPUI386 *cpu)
{
	(void)cpu;
	bool ok = true;
	for (unsigned i = 0; i < xj_ntrap; i++)
		ok &= xj_trap_put(&xj_traps[i], xj_trap_sites(xj_traps[i].lin));
	XJ_SYNC();
	return ok;
}

static void xj_trap_none(CPUI386 *cpu)
{
	(void)cpu;
	while (xj_ntrap)
		xj_trap_kill(0);
}

/* [lin, lin + len) written: the blocks there go; its 64-byte pieces stay
 * marked only where other code is (true: something went) */
static bool xj_kill_range(uword lin, uword len)
{
	if (xj_nvol && xj_vol_in(lin, len))
		return false;
	if (xj_ntrap)
		xj_trap_drop(lin, len);
	const bool vol = xj_vol_hit(lin, len);
	xj_kill_as = vol || (len == 1 && xj_ret_at(lin)) ? XJ_DEADV : XJ_DEAD;
	const bool any = xj_blocks_at(lin, len, true);
	xj_kill_as = XJ_DEAD;
	if (!any)
		return false;
	if (vol && !xj_vol_add(lin, len))
		xj_vol_clear();
	for (uword a = lin & ~63u; a < lin + len; a += 64) {
		struct xj_cpage *c = xj_cpage_find(a >> 12);
		if (!c || xj_blocks_at(a, 64, false))
			continue;
		unsigned k = a >> 6 & 63;
		if (k < 32)
			c->lo &= ~(1u << k);
		else
			c->hi &= ~(1u << (k - 32));
	}
	xj_gen++;       /* (a block running now may be one: xj_interp_c leaves it) */
	return true;
}

/* a write hit translated code: the blocks there go (true; false: only a
 * piece with code in it, next to the code) */
static bool xj_note_write(uword lin, uword len)
{
	if (!xj_used || !xj_code_hit(lin, len) || !xj_kill_range(lin, len))
		return false;
	xj_stat_inval++;
	return true;
}

/* ---- memory's slow way ---- */

/* gs: the segment, the size in bytes << 4 */
static uint32_t XJ_FUNC(xj_slow_ld)(CPUI386 *cpu, uint32_t lin, uint32_t gs)
{
	int seg = gs & 15, size = gs >> 4;
	OptAddr o;
	uint32_t v;
	if (segcheck(cpu, 1, seg, 0, size) && vga_pl_load(lin, &v, size))       /* (no paging here: xj_mode_ok) */
		return v;
	xj_stat_slow++;
	if (!segcheck(cpu, 1, seg, 0, size) || !translate_laddr(cpu, &o, 1, lin, size, cpu->cpl)) {
		cpu->xj_flag = XF_MFAULT;
		return 0;
	}
	return size == 1 ? load8(cpu, &o) : size == 2 ? load16(cpu, &o) : load32(cpu, &o);
}

typedef uint32_t __attribute__((aligned(1), may_alias)) xj_u32u;
typedef uint16_t __attribute__((aligned(1), may_alias)) xj_u16u;

static void XJ_FUNC(xj_slow_st)(CPUI386 *cpu, uint32_t lin, uint32_t gs, uint32_t val)
{
	int seg = gs & 15, size = gs >> 4;
	OptAddr o;
	if (segcheck(cpu, 2, seg, 0, size) && vga_pl_store(lin, val, size))
		return;
	/* (a constant the program patches, before every column in Doom: xj_vol;
	 * it is RAM, and no block has it) */
	if (xj_vol_has(lin, size) && segcheck(cpu, 2, seg, 0, size)) {
		uint8_t *p = cpu->phys_mem + lin;
		if (size == 4)
			*(xj_u32u *)p = val;
		else if (size == 2)
			*(xj_u16u *)p = (uint16_t)val;
		else
			*p = (uint8_t)val;
		return;
	}
	if (size == 1 && xj_used && segcheck(cpu, 2, seg, 0, 1) && xj_trap_write(cpu, lin, (uint8_t)val))
		return;
	xj_stat_slow++;
	if (!segcheck(cpu, 2, seg, 0, size)) {
		cpu->xj_flag = XF_MFAULT;
		return;
	}
	if (store_same(cpu, lin, size, val))
		return;
	/* into translated code: the instruction is cpu_exec1's, from its
	 * start (nothing stored yet), and the cache goes (xj_exec, once it has
	 * found the instruction) */
	if (xj_used && xj_code_hit(lin, size) && xj_kill_range(lin, size)) {
		xj_stat_smc++;
		cpu->xj_flag = XF_SMC;
		return;
	}
	if (!translate_laddr(cpu, &o, 2, lin, size, cpu->cpl)) {
		cpu->xj_flag = XF_MFAULT;
		return;
	}
	if (size == 1)
		store8(cpu, &o, val);
	else if (size == 2)
		store16(cpu, &o, val);
	else
		store32(cpu, &o, val);
}

/* ---- the stubs ---- */

static uint32_t xj_interp_c(CPUI386 *cpu, const struct xj_idata *d);
#define xj_nolight 0

static void xj_align(xj_buf *b)
{
	while ((uintptr_t)b->p & 3)
		xe_nop(b);
}

/* r0 = [seg:r0] (size bytes), r1 kept; or r1 = offset, r0 = value: [seg:r1] = r0.
 * The APSR is kept. */
/* XJ_STK_PUSH: the address is (E)SP - size first, and (E)SP that once the
 * store is done; XJ_STK_POP: the address is (E)SP, and (E)SP += size once
 * the load is done (ss32: a 32-bit stack). A way out (a fault, SMC) leaves
 * (E)SP as it was: the instruction starts again. */
enum { XJ_STK_NONE, XJ_STK_PUSH, XJ_STK_POP, XJ_STK_MASK /* (not the stack: the offset masked to 16 bits) */ };
static void xj_stk_post(xj_buf *b, int stkop, bool ss32, int size)
{
	const int SP = R4 + XR_SP;
	if (stkop != XJ_STK_PUSH && stkop != XJ_STK_POP)
		return;
	const int op = stkop == XJ_STK_PUSH ? DP_SUB : DP_ADD, tmp = stkop == XJ_STK_PUSH ? R2 : R1;
	if (ss32)
		xe_dpi(b, op, false, SP, SP, size);
	else {
		xe_dpi(b, op, false, tmp, SP, size);
		xe_bfi(b, SP, tmp, 0, 16);
	}
}

static uint16_t *xj_mem_stub(xj_buf *b, bool st, bool pm, int seg, int size, uint16_t *leave, int stkop, bool ss32)
{
	uint16_t *at = b->p;
	if (stkop == XJ_STK_MASK)
		xe_uxth(b, st ? R1 : R0, st ? R1 : R0);
	if (stkop == XJ_STK_PUSH) {
		xe_dpi(b, DP_SUB, false, R1, R4 + XR_SP, size);
		if (!ss32)
			xe_uxth(b, R1, R1);
	} else if (stkop == XJ_STK_POP) {
		if (ss32)
			xe_mov(b, R0, R4 + XR_SP);
		else
			xe_uxth(b, R0, R4 + XR_SP);
	}
	const int A = st ? R1 : R0;             /* the address */
	if (size == 4 && !ss32 && (stkop == XJ_STK_PUSH || stkop == XJ_STK_POP)) {
		/* (across the 64 KB edge, where two of 16 bits (xg_stk_pair)
		 * wrap: cpu_exec1's, from the instruction's start) */
		xe_dpi(b, DP_ADD, false, R3, A, 3);
		xe_shi(b, false, R3, R3, SH_LSR, 16);
		xj_fwd in = xe_fwd(b, FWD_CBZ, R3);
		xe_movi(b, R2, XF_SMC);
		xe_ldst(b, LS_STR, R2, R12, XJ_OFF(xj_flag));
		xe_bw(b, leave);
		xe_fix(b, in);
	}
	const int T = st ? R2 : R3;             /* a scratch for the page-crossing test */
	xe_ldst(b, LS_LDR, R2, R12, XJ_OFF(seg[seg].base));
	xe_dpr(b, DP_ADD, false, A, A, R2, SH_LSL, 0);
	xj_fwd nul = { 0 }, cross = { 0 }, miss;
	if (pm) {               /* (a null segment: segcheck's #GP) */
		xe_ldst(b, LS_LDR, R3, R12, XJ_OFF(seg[seg].limit));
		nul = xe_fwd(b, FWD_CBZ, R3);
	}
#ifndef XJ_DIRECT
#define XJ_DIRECT 1
#endif
	if (XJ_DIRECT && !pm && !st) {
		/* (real mode, conventional memory: phys_mem's, directly. A
		 * is below A0000h - size + 1 when the sign of (A - that) & ~A
		 * is set, whatever A is (32-bit offsets, unreal mode's bases);
		 * no flags: they're the guest's) */
		xe_opi(b, DP_SUB, false, R3, A, 0xa0000 - (size - 1), R3);
		xe_dpr(b, DP_BIC, false, R3, R3, A, SH_LSL, 0);
		xe_shi(b, false, R3, R3, SH_LSR, 31);
		xj_fwd far = xe_fwd(b, FWD_CBZ, R3);
		xe_ldst(b, LS_LDR, R2, R12, XJ_OFF(phys_mem));
		static const int ldd[] = { 0, LS_LDRB, LS_LDRH, 0, LS_LDR };
		xe_ldstr(b, ldd[size], R0, R2, R0, 0);
		xj_stk_post(b, stkop, ss32, size);
		xe_bx(b, LR);
		xe_fix(b, far);
	}
	if (XJ_DIRECT && !pm && st) {
		/* (real mode's stores: xj_wok says a page is RAM without
		 * code. USAT: a page past 1 MB is 255, one of a negative
		 * address 0, neither ever set; the flags stay) */
		xe16(b, 0xF3A0 | A);            /* USAT r3, #8, A, ASR #12 */
		xe16(b, 0x3000 | R3 << 8 | 8);
		xe16(b, 0x4463);                /* ADD r3, r12 */
		xe_ldst(b, LS_LDRB, R3, R3, XJ_OFF(xj_wok));
		xj_fwd look = xe_fwd(b, FWD_CBZ, R3);
		xe_ldst(b, LS_LDR, R2, R12, XJ_OFF(phys_mem));
		static const int std[] = { 0, LS_STRB, LS_STRH, 0, LS_STR };
		xe_ldstr(b, std[size], R0, R2, R1, 0);
		xj_stk_post(b, stkop, ss32, size);
		xe_bx(b, LR);
		xe_fix(b, look);
	}
	if (size > 1) {
		xe_opi(b, DP_ADD, false, T, A, size - 1, T);
		xe_dpr(b, DP_EOR, false, T, T, A, SH_LSL, 0);
		xe_shi(b, false, T, T, SH_LSR, 12);
		cross = xe_fwd(b, FWD_CBNZ, T);
	}
	xe_ldst(b, LS_LDR, R2, R12, XJ_OFF(tlb.tab));
	xe_ubfx(b, R3, A, 12, 9);
#if !XJ_AOT
	_Static_assert(tlb_size == 512 && (sizeof(struct tlb_entry) == 32 || sizeof(struct tlb_entry) == 28),
		       "xjit: the TLB's shape");
#endif
	xe_dpr(b, DP_ADD, false, R2, R2, R3, SH_LSL, 5);
	if (sizeof(struct tlb_entry) == 28)     /* (32 - 4 a page: the board's, without fastloop_m33.S's padding) */
		xe_dpr(b, DP_SUB, false, R2, R2, R3, SH_LSL, 2);
	xe_ldst(b, LS_LDR, R3, R2, st ? offsetof(struct tlb_entry, wtag) : offsetof(struct tlb_entry, rtag));
	xe_dpr(b, DP_EOR, false, R3, R3, A, SH_LSR, 12);
	miss = xe_fwd(b, FWD_CBNZ, R3);
	xe_ldst(b, LS_LDR, R2, R2, offsetof(struct tlb_entry, hbase));
	static const int ldk[] = { 0, LS_LDRB, LS_LDRH, 0, LS_LDR }, stk[] = { 0, LS_STRB, LS_STRH, 0, LS_STR };
	if (st)
		xe_ldstr(b, stk[size], R0, R2, R1, 0);
	else
		xe_ldstr(b, ldk[size], R0, R2, R0, 0);
	xj_stk_post(b, stkop, ss32, size);
		xe_bx(b, LR);
	/* the slow way */
	if (pm)
		xe_fix(b, nul);
	if (size > 1)
		xe_fix(b, cross);
	xe_fix(b, miss);
	if (st) {
		xe_mrs_apsr(b, R3);
		xe_push(b, 0x500f);             /* r0-r3 r12 lr (six: SP stays 8-aligned) */
		xe_mov(b, R3, R0);
		xe_mov(b, R0, R12);
		xe_movi(b, R2, seg | size << 4);
		xe_movi(b, LR, (uint32_t)(uintptr_t)xj_slow_st);
		xe_blx(b, LR);
		xe_pop(b, 0x500f);
	} else {
		xe_mrs_apsr(b, R3);
		xe_push(b, 0x500a);             /* r1 r3 r12 lr */
		xe_mov(b, R1, R0);
		xe_mov(b, R0, R12);
		xe_movi(b, R2, seg | size << 4);
		xe_movi(b, R3, (uint32_t)(uintptr_t)xj_slow_ld);
		xe_blx(b, R3);
		xe_pop(b, 0x500a);
	}
	xe_msr_apsr(b, R3);
	xe_ldst(b, LS_LDR, R2, R12, XJ_OFF(xj_flag));
	xj_fwd out = xe_fwd(b, FWD_CBNZ, R2);
	xj_stk_post(b, stkop, ss32, size);
		xe_bx(b, LR);
	xe_fix(b, out);
	xe_bw(b, leave);                        /* (lr: the block, where it called) */
	xj_align(b);
	return at;
}

/* r3 = 0 if an access at A needs a look-up (xj_wok), r2 = phys_mem (on
 * the stack: xj_enter. A third of the instructions have one of these) */
static void xj_flat_look(xj_buf *b, int A)
{
	xe16(b, 0xF3A0 | A);                    /* USAT r3, #11, A, ASR #12 */
	xe16(b, 0x3000 | R3 << 8 | 11);
	xe16(b, 0x4463);                        /* ADD r3, r12 */
	xe_ldst(b, LS_LDRB, R3, R3, XJ_OFF(xj_wok));
	xe16(b, 0x9800 | R2 << 8);              /* LDR r2, [sp] */
}

static void xj_flat_stubs(xj_buf *b)
{
	const int SP = R4 + XR_SP;
	/* [r1] = r0: one plane of the planar VGA, or xj_st's */
	for (int z = 0; z < 2; z++) {
		xj_fst[z] = b->p;
		xe_dpi(b, DP_SUB, false, R2, R1, xe_modimm(0xa0000));
		/* (below C000h, and not below A0000h: the sign of (off - C000h) & ~off) */
		if (z)
			xe_dpi(b, DP_ADD, false, R3, R2, 1);
		xe_dpi(b, DP_SUB, false, R3, z ? R3 : R2, xe_modimm(0xc000));
		xe_dpr(b, DP_BIC, false, R3, R3, R2, SH_LSL, 0);
		xe_shi(b, false, R3, R3, SH_LSR, 31);
		xj_fwd other = xe_fwd(b, FWD_CBZ, R3);
		xe_movi(b, R3, (uint32_t)(uintptr_t)&cpui386_planar.one);
		xe_ldst(b, LS_LDR, R3, R3, 0);
		xj_fwd more = xe_fwd(b, FWD_CBZ, R3);
		xe_dpr(b, DP_ADD, false, R3, R3, R2, SH_LSL, 2);
		xe_ldst(b, LS_STRB, R0, R3, 0);
		if (z) {
			xe_shi(b, false, R2, R0, SH_LSR, 8);
			xe_ldst(b, LS_STRB, R2, R3, 4);
		}
		xe_bx(b, LR);
		xe_fix(b, other);
		xe_fix(b, more);
		xe_bw(b, xj_st[1][XS_DS][z]);
		xj_align(b);
	}
	xj_fpush = b->p;
	xe_dpi(b, DP_SUB, false, R1, SP, 4);
	xj_flat_look(b, R1);
	xj_fwd slow = xe_fwd(b, FWD_CBZ, R3);
	xe_ldstr(b, LS_STR, R0, R2, R1, 0);
	xe_mov(b, SP, R1);
	xe_bx(b, LR);
	xe_fix(b, slow);
	xe_bw(b, xj_push[1][1][1]);
	xj_align(b);
	xj_fpop = b->p;
	xj_flat_look(b, SP);
	slow = xe_fwd(b, FWD_CBZ, R3);
	xe_ldstr(b, LS_LDR, R0, R2, SP, 0);
	xe_dpi(b, DP_ADD, false, SP, SP, 4);
	xe_bx(b, LR);
	xe_fix(b, slow);
	xe_bw(b, xj_pop[1][1][1]);
	xj_align(b);
}

static void xj_init(void)
{
	xj_buf b = { xj_code, xj_code + XJ_CODE_BYTES / 2, false };
	const int NZCV = XJ_OFF(xj_nzcv);

	/* xj_enter(cpu, code | 1, nzcv): the guest's registers and flags in,
	 * into the block; back from xj_leave with its data */
	xj_enter = (void *)((uintptr_t)b.p | 1);
	xe_ldst(&b, LS_LDR, R3, R0, XJ_OFF(xj_mem));    /* (at SP while blocks run: xj_flat_look) */
	xe_push(&b, 0x4ff8);                    /* r3-r11, lr (ten: SP stays 8-aligned) */
	xe_mov(&b, R12, R0);
	xe_msr_apsr(&b, R2);
	xe_ldm(&b, R12, 0x0ff0);
	xe_bx(&b, R1);
	xj_align(&b);

	/* xj_leave (BL from an exit, its data after the BL; or B from a stub,
	 * lr the block where it called it): the registers and flags out, back
	 * to xj_enter's caller with lr's address */
	xj_leave = b.p;
	xe_stm(&b, R12, 0x0ff0);
	xe_mrs_apsr(&b, R1);
	xe_ldst(&b, LS_STR, R1, R12, NZCV);
	xe_opi(&b, DP_SUB, false, R0, LR, 1, R1);
	xe_pop(&b, 0x8ff8);                     /* r3-r11, pc */
	xj_align(&b);

	/* xj_interp (BL from a block, struct xj_idata after the BL):
	 * cpu_exec1 runs the instruction; back after the data, or out of the
	 * block if xj_interp_c says so (cpu->xj_flag) */
	xj_interp = b.p;
	xe_push(&b, 0x5003);                    /* r0 r1 (alignment) r12 lr */
	xe_stm(&b, R12, 0x0ff0);
	xe_mrs_apsr(&b, R1);
	xe_ldst(&b, LS_STR, R1, R12, NZCV);
	xe_mov(&b, R0, R12);
	xe_opi(&b, DP_SUB, false, R1, LR, 1, R2);
	xe_movi(&b, R3, (uint32_t)(uintptr_t)xj_interp_c);
	xe_blx(&b, R3);
	xe_pop(&b, 0x5006);                     /* r1 r2 r12 lr */
	xe_ldm(&b, R12, 0x0ff0);
	xe_ldst(&b, LS_LDR, R1, R12, NZCV);
	xe_msr_apsr(&b, R1);
	xj_fwd out = xe_fwd(&b, FWD_CBNZ, R0);
	xe_opi(&b, DP_ADD, false, LR, LR, sizeof(struct xj_idata), R1);
	xe_bx(&b, LR);
	xe_fix(&b, out);
	/* (registers and flags are in the CPU already) */
	xe_opi(&b, DP_SUB, false, R0, LR, 1, R1);
	xe_pop(&b, 0x8ff8);
	xj_align(&b);

	static const int sz[3] = { 1, 2, 4 };
	for (int pm = 0; pm < 2; pm++)
		for (int s = 0; s < 6; s++)
			for (int z = 0; z < 3; z++) {
				xj_ld[pm][s][z] = xj_mem_stub(&b, false, pm, s, sz[z], xj_leave, XJ_STK_NONE, false);
				xj_st[pm][s][z] = xj_mem_stub(&b, true, pm, s, sz[z], xj_leave, XJ_STK_NONE, false);
			}
	for (int s = 0; s < 6; s++)
		for (int z = 0; z < 3; z++) {
			xj_ldm[s][z] = xj_mem_stub(&b, false, false, s, sz[z], xj_leave, XJ_STK_MASK, false);
			xj_stm[s][z] = xj_mem_stub(&b, true, false, s, sz[z], xj_leave, XJ_STK_MASK, false);
		}
	for (int pm = 0; pm < 2; pm++)
		for (int s32 = 0; s32 < 2; s32++)
			for (int z = 0; z < 2; z++) {
				xj_push[pm][s32][z] = xj_mem_stub(&b, true, pm, 2 /* SS */, 2 << z, xj_leave, XJ_STK_PUSH, s32);
				xj_pop[pm][s32][z] = xj_mem_stub(&b, false, pm, 2 /* SS */, 2 << z, xj_leave, XJ_STK_POP, s32);
			}
	for (int s = 0; s < 6; s++) {
		/* (sel, base = sel << 4, limit FFFFh, flags 0: set_seg's real-mode half; r0 r1) */
		xj_rmseg_stub[s] = b.p;
		xe_uxth(&b, R0, R0);
		xe_ldst(&b, LS_STR, R0, R12, XJ_OFF(seg[s].sel));
		xe_shi(&b, false, R1, R0, SH_LSL, 4);
		xe_ldst(&b, LS_STR, R1, R12, XJ_OFF(seg[s].base));
		xe_movi(&b, R1, 0xffff);
		xe_ldst(&b, LS_STR, R1, R12, XJ_OFF(seg[s].limit));
		xe_movi(&b, R1, 0);
		xe_ldst(&b, LS_STR, R1, R12, XJ_OFF(seg[s].flags));
		xe_bx(&b, LR);
		xj_align(&b);
	}

	xj_flat_stubs(&b);
	for (int m = 0; m < 16; m++) {
		if (m > 7 && m != (7 | XJ_FLAT)) {
			xj_ind[m] = xj_ind[0];  /* (no such mode; xj_far_veneers wants every stub) */
			continue;
		}
		xj_ind[m] = b.p;
		xe_ldst(&b, LS_LDR, R0, R12, XJ_OFF(next_ip));
		xe_ldst(&b, LS_LDR, R1, R12, XJ_OFF(seg[SEG_CS].base));
		xe_dpr(&b, DP_ADD, false, R2, R1, R0, SH_LSL, 0);
		xe_dpr(&b, DP_EOR, false, R3, R2, R2, SH_LSR, 8);
		_Static_assert((XJ_IND & (XJ_IND - 1)) == 0, "xjit: the indirect table's size");
		xe_ubfx(&b, R3, R3, 0, __builtin_ctz(XJ_IND));
		xe_movi(&b, LR, (uint32_t)(uintptr_t)xj_indt);
#if !XJ_AOT
		_Static_assert(sizeof(struct xj_ind) == 16, "xjit: the indirect table's entries");
#endif
		xe_dpr(&b, DP_ADD, false, LR, LR, R3, SH_LSL, 4);
		xe_ldst(&b, LS_LDR, R3, LR, offsetof(struct xj_ind, lin));
		xe_dpr(&b, DP_EOR, false, R3, R3, R2, SH_LSL, 0);
		xj_fwd m1 = xe_fwd(&b, FWD_CBNZ, R3);
		xe_ldst(&b, LS_LDR, R3, LR, offsetof(struct xj_ind, csbase));
		xe_dpr(&b, DP_EOR, false, R3, R3, R1, SH_LSL, 0);
		xj_fwd m2 = xe_fwd(&b, FWD_CBNZ, R3);
		xe_ldst(&b, LS_LDR, R3, LR, offsetof(struct xj_ind, mode));
		xe_dpi(&b, DP_EOR, false, R3, R3, m + 1);
		xj_fwd m3 = xe_fwd(&b, FWD_CBNZ, R3);
		xe_ldst(&b, LS_LDR, R3, LR, offsetof(struct xj_ind, code));
		xe_bx(&b, R3);
		xe_fix(&b, m1);
		xe_fix(&b, m2);
		xe_fix(&b, m3);
		xe_bl(&b, xj_leave);
		xe16(&b, XE_IND << 14);
		xe16(&b, 0);
		xe16(&b, 0);
		xj_align(&b);
	}

	/* xj_budget (BL at a block's entry, its instructions after the BL):
	 * they come off cpu->xj_budget; none left: out before the block
	 * (XF_BUDGET, xj_leave's address the block's) */
	xj_budget = b.p;
	xe_ldst(&b, LS_LDRH, R1, LR, -1);
	xe_ldst(&b, LS_LDR, R0, R12, XJ_OFF(xj_budget));
	xe_dpr(&b, DP_SUB, false, R0, R0, R1, SH_LSL, 0);
	xe_ldst(&b, LS_STR, R0, R12, XJ_OFF(xj_budget));
	xe_shi(&b, false, R0, R0, SH_LSR, 31);
	xj_fwd none = xe_fwd(&b, FWD_CBNZ, R0);
	xe_dpi(&b, DP_ADD, false, LR, LR, 2);
	xe_bx(&b, LR);
	xe_fix(&b, none);
	xe_movi(&b, R0, XF_BUDGET);
	xe_ldst(&b, LS_STR, R0, R12, XJ_OFF(xj_flag));
	xe_bw(&b, xj_leave);
	xj_align(&b);

	/* xj_trapped (BL written over an instruction's start, xj_trap): the
	 * interpreter goes on from there */
	xj_trapped = b.p;
	xe_movi(&b, R2, XF_TRAP);
	xe_ldst(&b, LS_STR, R2, R12, XJ_OFF(xj_flag));
	xe_bw(&b, xj_leave);
	xj_align(&b);

	xj_stubs_end = b.p;
#if XJ_AOT
	if (getenv("FRK_DEBUG")) {
		printf("xj: stubs %u bytes; ld/st %u..%u, push %u, pop %u, rmseg %u, ind %u, budget %u\n",
		       (unsigned)(2 * (xj_stubs_end - xj_code)), (unsigned)(2 * (xj_ld[0][0][0] - xj_code)),
		       (unsigned)(2 * (xj_stm[5][2] - xj_code)), (unsigned)(2 * (xj_push[0][0][0] - xj_code)),
		       (unsigned)(2 * (xj_pop[0][0][0] - xj_code)), (unsigned)(2 * (xj_rmseg_stub[0] - xj_code)),
		       (unsigned)(2 * (xj_ind[0] - xj_code)), (unsigned)(2 * (xj_budget - xj_code)));
		/* (FRK_STUBS=FILE: the stubs' code, for objdump -b binary -Mforce-thumb) */
		FILE *f = getenv("FRK_STUBS") ? fopen(getenv("FRK_STUBS"), "wb") : NULL;
		if (f) {
			fwrite(xj_code, 2, xj_stubs_end - xj_code, f);
			fclose(f);
		}
	}
#else
	xj_far_veneers();
#endif
	xj_flush();
}

/* ---- running one instruction in cpu_exec1, from a block ---- */

/* len bytes at lin, in one page the TLB tags as plain memory: where they are */
static inline __attribute__((always_inline)) uint8_t *xj_plain(CPUI386 *cpu, uword lin, uword len, bool w)
{
	struct tlb_entry *e = &cpu->tlb.tab[(lin >> 12) % tlb_size];
	if ((w ? e->wtag : e->rtag) != lin >> 12 || (lin & 4095) + len > 4096)
		return NULL;
	return (uint8_t *)(e->hbase + lin);
}

/* hi:lo / d, hi < d: the quotient, the rest in *r (two digits of 16 bits:
 * Knuth's algorithm D, by the M33's UDIV) */
static inline __attribute__((always_inline)) uint32_t xj_udiv64(uint32_t hi, uint32_t lo, uint32_t d, uint32_t *r)
{
	const unsigned s = __builtin_clz(d);
	if (s) {
		d <<= s;
		hi = hi << s | lo >> (32 - s);
		lo <<= s;
	}
	const uint32_t dh = d >> 16, dl = d & 0xffff;
	uint32_t q = 0;
	for (int k = 0; k < 2; k++) {
		const uint32_t dig = lo >> 16;
		uint32_t t = hi / dh, m = hi - t * dh;
		while (t > 0xffff || t * dl > (m << 16 | dig)) {
			t--;
			m += dh;
			if (m > 0xffff)
				break;
		}
		hi = (hi << 16 | dig) - t * d;
		lo <<= 16;
		q = q << 16 | t;
	}
	*r = hi >> s;
	return q;
}

/* DIV, IDIV of EDX:EAX by a register or [EBP + disp8], where the quotient
 * fits (Heretic's and Doom's FixedDiv: the block's own code has only the
 * 32-bit ones). p: the instruction */
static inline bool xj_light_div(CPUI386 *cpu, const uint8_t *p)
{
	const uint8_t rm = p[1];
	uint32_t v;
	if (p[0] != 0xf7 || (rm & 0x30) != 0x30)
		return false;
	if (rm >= 0xc0)
		v = lreg32(rm & 7);
	else if ((rm & 0xc7) == 0x45) {
		const uword at = lreg32(5) + (int8_t)p[2];
		const uint8_t *h = cpu->sp_mask == 0xffffffffu && at < 0xfffffffcu && cpu->seg[SEG_SS].limit ?
			xj_plain(cpu, cpu->seg[SEG_SS].base + at, 4, false) : NULL;
		if (!h)
			return false;
		v = *(const xj_u32u *)h;
	} else
		return false;
	uint32_t hi = lreg32(2), lo = lreg32(0), q, r;
	const bool sgn = rm & 8, nn = sgn && (int32_t)hi < 0, nv = sgn && (int32_t)v < 0;
	if (nn) {
		lo = -lo;
		hi = ~hi + !lo;
	}
	if (nv)
		v = -v;
	if (hi >= v)
		return false;           /* (a fault, by 0 too: cpu_exec1's) */
	q = xj_udiv64(hi, lo, v, &r);
	if (sgn && q > (nn != nv ? 0x80000000u : 0x7fffffffu))
		return false;
	sreg32(0, nn != nv ? -q : q);
	sreg32(2, nn ? -r : r);
	return true;
}

/* ES, DS, FS, GS = sel, protected mode, as set_seg: a data segment that is
 * there (extenders load the flat one all the time). Else false */
static bool xj_light_seg(CPUI386 *cpu, int seg, unsigned sel)
{
	if (!(cpu->cr0 & 1) || (cpu->flags & VM) || seg == SEG_CS || seg == SEG_SS || seg > SEG_GS || !(sel & 0xfffc))
		return false;
	const uword off = sel & 0xfff8;
	if (off + 7 > (sel & 4 ? cpu->seg[SEG_LDT].limit : cpu->gdt.limit))
		return false;
	const uint32_t *w = (const uint32_t *)xj_plain(cpu, (sel & 4 ? cpu->seg[SEG_LDT].base : cpu->gdt.base) + off, 8, false);
	if (!w || ((uintptr_t)w & 3) || (w[1] & 0x9000) != 0x9000)
		return false;
	const uint32_t w1 = w[0], w2 = w[1];
	uint32_t lim = (w2 & 0xf0000) | (w1 & 0xffff);
	if (w2 & 0x00800000)
		lim = lim << 12 | 0xfff;
	cpu->seg[seg].sel = sel & 0xffff;
	cpu->seg[seg].base = w1 >> 16 | (w2 & 0xff) << 16 | (w2 & 0xff000000);
	cpu->seg[seg].limit = lim;
	cpu->seg[seg].flags = w2 >> 8 & 0xffff;
	return true;
}

/* The instructions a translated block runs most that aren't translated and
 * leave the flags alone: ports, MOVS STOS LODS (REP too), PUSHA, POPA,
 * the 64-bit divisions, protected mode's segment loads. In
 * SRAM, without cpu_exec1's flags. Memory only where the TLB's tags say it
 * is plain, so nothing here faults; else false, with the registers as after
 * the elements done (cpu_exec1 does the rest of a REP). */
static inline bool xj_light(CPUI386 *cpu, const struct xj_idata *d)
{
	const uint8_t op = d->op, how = d->how;
	const bool o32 = how & XL_O32;
	switch (op) {
	case 0xec: case 0xed: case 0xee: case 0xef: {
		if ((cpu->cr0 & 1) && ((cpu->flags & VM) || cpu->cpl > get_IOPL(cpu)))
			return false;
		int port = lreg16(2);
		if (op == 0xee) cpu->cb.io_write8(cpu->cb.io, port, lreg8(0));
		else if (op == 0xec) sreg8(0, cpu->cb.io_read8(cpu->cb.io, port));
		else if (op == 0xef) {
			if (o32) cpu->cb.io_write32(cpu->cb.io, port, lreg32(0));
			else cpu->cb.io_write16(cpu->cb.io, port, lreg16(0));
		} else if (o32) sreg32(0, cpu->cb.io_read32(cpu->cb.io, port));
		else sreg16(0, cpu->cb.io_read16(cpu->cb.io, port));
		return true;
	}
	case 0x8e: {            /* (MOV Sw, reg) */
		const uint8_t rm = (cpu->phys_mem + cpu->seg[SEG_CS].base + (d->eip_lo | (uint32_t)d->eip_hi << 16))[d->len - 1];
		return d->len <= 3 && rm >= 0xc0 && !cpu->code16 && xj_light_seg(cpu, rm >> 3 & 7, lreg16(rm & 7));
	}
	case 0x07: case 0x1f: { /* (POP ES, DS) */
		const uword n = o32 ? 4 : 2, m = cpu->sp_mask, sp = lreg32(4), at = sp & m;
		const uint8_t *h = at > m - (n - 1) ? NULL : xj_plain(cpu, cpu->seg[SEG_SS].base + at, n, false);
		if (!h || !xj_light_seg(cpu, op == 0x07 ? SEG_ES : SEG_DS, *(const xj_u16u *)h))
			return false;
		set_sp(sp + n, m);
		return true;
	}
	case 0xf7:
		return o32 && !cpu->code16 && xj_light_div(cpu, cpu->phys_mem + cpu->seg[SEG_CS].base +
			(d->eip_lo | (uint32_t)d->eip_hi << 16));
	case 0x60: case 0x61: {
		const uword n = o32 ? 32 : 16, m = cpu->sp_mask, sp = lreg32(4);
		const uword at = (op == 0x60 ? sp - n : sp) & m;
		if (at > m - (n - 1))
			return false;
		uint8_t *h = xj_plain(cpu, cpu->seg[SEG_SS].base + at, n, op == 0x60);
		if (!h)
			return false;
		for (int i = 0; i < 8; i++) {
			if (op == 0x60) {
				if (o32) ((xj_u32u *)h)[i] = lreg32(7 - i);
				else ((xj_u16u *)h)[i] = lreg16(7 - i);
			} else if (i != 3) {
				if (o32) sreg32(7 - i, ((xj_u32u *)h)[i]);
				else sreg16(7 - i, ((xj_u16u *)h)[i]);
			}
		}
		set_sp(op == 0x60 ? sp - n : sp + n, m);
		return true;
	}
	case 0xa4: case 0xa5: case 0xaa: case 0xab: case 0xac: case 0xad: {
		const uword am = how & XL_A32 ? 0xffffffffu : 0xffff;
		const uword n = op & 1 ? o32 ? 4 : 2 : 1;
		const bool rep = how & XL_REP, ld = op != 0xaa && op != 0xab, st = op <= 0xab;
		const bool down = cpu->flags & DF;
		uword cnt = rep ? lreg32(1) & am : 1;
		if (rep && (down || !st) && cnt > 1)
			return false;
		if ((cpu->cr0 & 1) && ((ld && !cpu->seg[how >> 4].limit) || (st && !cpu->seg[SEG_ES].limit)))
			return false;   /* (a null segment: segcheck's #GP) */
		while (cnt) {
			const uword si = lreg32(6) & am, di = lreg32(7) & am;
			const uword ls = cpu->seg[how >> 4].base + si, lt = cpu->seg[SEG_ES].base + di;
			uword k = cnt;          /* the elements up to a page's or the segment's end */
			if (k > 1) {
				uword r = 4096;
				if (ld && 4096 - (ls & 4095) < r) r = 4096 - (ls & 4095);
				if (4096 - (lt & 4095) < r) r = 4096 - (lt & 4095);
				if (ld && am - si < r - 1) r = am - si + 1;
				if (am - di < r - 1) r = am - di + 1;
				if (r / n < k) k = r / n;
				if (!k)
					return false;   /* (an element across it) */
			} else if ((ld && si > am - (n - 1)) || (st && di > am - (n - 1)))
				return false;
			const uword len = k * n;
			const uint8_t *hs = ld ? xj_plain(cpu, ls, len, false) : NULL;
			uint8_t *hd = st ? xj_plain(cpu, lt, len, true) : NULL;
			if ((ld && !hs) || (st && !hd))
				return false;
			if (!st) {
				if (n == 1) sreg8(0, *hs);
				else if (n == 2) sreg16(0, *(const xj_u16u *)hs);
				else sreg32(0, *(const xj_u32u *)hs);
			} else if (!ld) {
				if (n == 1) memset(hd, lreg8(0), len);
				else if (n == 2) for (uword i = 0; i < len; i += 2) *(xj_u16u *)(hd + i) = lreg16(0);
				else for (uword i = 0; i < len; i += 4) *(xj_u32u *)(hd + i) = lreg32(0);
			} else if (n == 4 && (k < 8 || (hd > hs && hd < hs + len)))
				for (uword i = 0; i < len; i += 4) *(xj_u32u *)(hd + i) = *(const xj_u32u *)(hs + i);
			else if (n == 2 && (k < 8 || (hd > hs && hd < hs + len)))
				for (uword i = 0; i < len; i += 2) *(xj_u16u *)(hd + i) = *(const xj_u16u *)(hs + i);
			else if (hd > hs && hd < hs + len)
				for (uword i = 0; i < len; i++) *(volatile uint8_t *)(hd + i) = hs[i];
			else
				memmove(hd, hs, len);
			const uword by = down ? -len : len;
			if (ld) sreg32(6, (lreg32(6) & ~am) | ((si + by) & am));
			if (st) sreg32(7, (lreg32(7) & ~am) | ((di + by) & am));
			cnt -= k;
			if (rep) sreg32(1, (lreg32(1) & ~am) | cnt);
		}
		return true;
	}
	}
	return false;
}

static struct xj_idata xj_left;         /* the instruction a block was left at (XF_EXIT, XF_FAULT) */
static uint32_t XJ_FUNC(xj_interp_c)(CPUI386 *cpu, const struct xj_idata *d)
{
	uint32_t eip = d->eip_lo | (uint32_t)d->eip_hi << 16;
	uint32_t gen = xj_gen;
	const struct xj_idata left = *d;        /* (a program's load may take d's block with it: xj_left) */
	uword cs = cpu->seg[SEG_CS].sel;
	uint16_t mode = xj_mode(cpu);
	if (d->op && !xj_nolight && xj_light(cpu, d)) {
		if ((d->op < 0xec && d->op != 0x8e && d->op != 0x07 && d->op != 0x1f) || d->op == 0xf7)
			return 0;
		/* (a segment: another mode, flat or not. A port: an interrupt, the A20 gate, a reset, the VGA's window) */
		if (xj_mode(cpu) == mode && xj_mode_ok(cpu) && gen == xj_gen && !cpu->halt && !cpu->stop &&
		    !(cpu->intr && (cpu->flags & IF)))
			return 0;
		cpu->next_ip = (eip + d->len) & (cpu->code16 ? 0xffff : 0xffffffffu);
		cpu->xj_flag = XF_EXIT;
		xj_left = left;
		return 1;
	}
	xj_stat_interp++;
	xj_flags_out(cpu);
	cpu->next_ip = eip;
#ifdef XJ_IOPS
	xj_count_iop(cpu);
#endif
	long c0 = cpu->cycle;
#if FCORE_ENABLE
	bool ok = cpu_exec1_cold(cpu, 1);       /* (not a second fc_run on the stack) */
#else
	bool ok = XJ_BASE(cpu, 1);
#endif
	long n = cpu->cycle - c0;
	cpu->cycle = c0;
	cpu->xj_nzcv = xj_flags_in(cpu);
	if (!ok) {
		cpu->xj_flag = XF_FAULT;
		xj_left = left;
		return 1;
	}
	if (n != 1 || cpu->next_ip != ((eip + left.len) & (cpu->code16 ? 0xffff : 0xffffffffu)) ||
	    cpu->seg[SEG_CS].sel != cs || xj_mode(cpu) != mode || !xj_mode_ok(cpu) || gen != xj_gen ||
	    cpu->halt || cpu->stop || (cpu->intr && (cpu->flags & IF))) {
		/* (cpu_exec1 took more than one: MOV SS and the next) */
		cpu->xj_budget -= n - 1;
		cpu->xj_flag = XF_EXIT;
		xj_left = left;
		return 1;
	}
	return 0;
}

/* ---- the translator ---- */

typedef struct {
	xj_buf b;
	CPUI386 *cpu;
	uint32_t eip;           /* the instruction's */
	uint32_t ipmask;
	uint16_t mode;
	int idx, n;             /* the instruction's index, the block's instructions */
	bool cinv;              /* C is NOT CF (as at a block's edges) */
	uint8_t live;           /* the flags read after the instruction (F_*) */
	uint8_t meta;           /* the instruction's XM_* */
	uint32_t cvol;          /* a shift's count is read from here (0: CL) */
	bool eam;               /* its memory operand's offset isn't masked to 16 bits: the stubs do it (xg_eam) */
#ifdef XJ_DEBUG_IND
	uint32_t dbg_lin;       /* (the instruction's linear address) */
#endif
#if XJ_AOT
	int8_t rwhich;          /* its relocated word (a segment) is its imm (1) or imm2 (2): xg_movimm's MOVW */
	uint16_t roff;          /* (that word's byte in the block's x86 bytes) */
#endif
} xj_tr;

static void xj_emit_exit_data(xj_buf *b, int kind, int aux, uint32_t eip)
{
	xe16(b, kind << 14 | aux);
	xe16(b, eip & 0xffff);
	xe16(b, eip >> 16);
}

/* C to NOT CF (an exit, cpu_exec1, a condition that wants it so) */
static void xj_canon(xj_tr *t)
{
	if (t->cinv)
		return;
	xe_mrs_apsr(&t->b, R2);
	xe_dpi(&t->b, DP_EOR, false, R2, R2, xe_modimm(1u << 29));
	xe_msr_apsr(&t->b, R2);
	t->cinv = true;
}

/* an exit to eip here: BL xj_leave, then the data; linking makes the
 * branch at `at` go to the block: this BL (at here), or a B<cond>.W
 * already emitted that comes here */
static void xj_emit_link_stub(xj_tr *t, uint16_t *at, uint32_t eip)
{
	if (at != t->b.p && !t->b.over)
		xe_bcondw_at(at, at[0] >> 6 & 15, t->b.p);
	xe_bl(&t->b, xj_leave);
	xj_emit_exit_data(&t->b, XE_LINK, t->b.p - at, eip & t->ipmask);
}

/* an exit to eip, linked when the block there exists */
static void xj_emit_link(xj_tr *t, uint32_t eip)
{
	xj_canon(t);
	xj_emit_link_stub(t, t->b.p, eip);
}

/* an exit to cpu->next_ip, stored there (RET, JMP Ev) */
static void xj_emit_ind(xj_tr *t)
{
	xj_canon(t);
#ifdef XJ_DEBUG_IND
	/* (the instruction's own linear address, for xj_go's ring) */
	xe_movi(&t->b, R2, t->dbg_lin);
	xe_ldst(&t->b, LS_STR, R2, R12, XJ_OFF(xj_tmp));
#endif
	xe_bw(&t->b, xj_ind[t->mode & 15]);
}

static void xj_emit_interp(xj_tr *t, const xj_insn *d)
{
	xj_canon(t);
	xe_bl(&t->b, xj_interp);
	xe16(&t->b, t->eip & 0xffff);
	xe16(&t->b, t->eip >> 16);
	int how = (d->osz == 4 ? XL_O32 : 0) | (d->asz == 4 ? XL_A32 : 0) | (d->rep ? XL_REP : 0) |
		(d->ovr != XS_NONE ? d->ovr : XS_DS) << 4;
	xe16(&t->b, (t->n - t->idx - 1) | how << 8);
	xe16(&t->b, d->len | (d->op < 0x100 && !d->lock ? d->op << 8 : 0));
}

#include "xjit/xj_gen.inc"

/* the sidecars (.FRK): their board side (frk_pull) and host side */
static bool xj_ends(const xj_insn *d);
static int xj_block_len(CPUI386 *cpu, uint32_t lin, uint32_t csbase, uint16_t mode);
static struct xj_blk *xj_translate(CPUI386 *cpu, uint32_t lin, uint32_t csbase, uint16_t mode);
static struct xj_blk *xj_find(uint32_t lin, uint32_t csbase, uint16_t mode);
#include "frk.h"
#include "xjit/xj_frk.inc"
#if !XJ_AOT
#include "xjit/xj_l2.inc"
#endif

/* the flush that keeps the pinned blocks (xj_flush's): their links out
 * undone, the tables rebuilt for them */
static void __attribute__((noinline)) xj_flush_keep(void)
{
#if !XJ_AOT
	xj_link_undo();
#endif
	memset(xj_hash, 0, XJ_HASH * sizeof *xj_hash);
	memset(xj_indt, 0, sizeof xj_indt);
#if FCORE_ENABLE
	memset(fc_hott, 0, sizeof fc_hott);
#endif
	xj_cpages = xj_cpages_mem;
	memset(xj_cpages_mem, 0, sizeof xj_cpages_mem);
	xj_ncpages = 0;
	xj_wok_all();
	for (unsigned i = 1; i < XJ_BLKS + xj_far_n; i++) {
		if (i >= xj_keep_n && i < XJ_BLKS) {
			if (!xj_far_n)
				break;
			i = XJ_BLKS;
		}
		struct xj_blk *bk = &xj_blks[i];
		if (xj_isdead(bk) || !bk->ninsn)
			continue;
		unsigned h = xj_hashof(bk->lin);
		bk->hnext = xj_hash[h];
		xj_hash[h] = i;
		if (!xj_code_mark(xj_cpu, bk->lin, xj_blen[i]))
			continue;       /* (can't be: they fitted before) */
		struct xj_cpage *c = xj_cpage_find(bk->lin >> 12);
		xj_pnext[i] = c->head;
		c->head = i;
	}
	const bool pins = xj_keep_n > 1;
	if (!pins)
		xj_lent_back();
	xj_nblks = pins ? xj_keep_n : 1;
	xj_mfree = pins ? xj_keep_mfree : 0;
	xj_free = pins ? xj_keep_free : xj_stubs_end;
	if (!pins)
		frk_refill = true;      /* (none in: a prefill, now or once they are there) */
	xj_gen++;
	xj_used = true;
	xj_stat_flushes++;
	xj_change++;
	xj_stat_kflush++;
	xj_trap_flushed(true);
}

/* the instruction ends the block (after it: a transfer of control) */
static bool xj_ends(const xj_insn *d)
{
	switch (d->op) {
	case 0x70 ... 0x7f: case 0x180 ... 0x18f:       /* Jcc */
	case 0xe0 ... 0xe3:                             /* LOOPcc, JCXZ */
	case 0xe8: case 0xe9: case 0xea: case 0xeb:     /* CALL, JMP */
	case 0x9a: case 0xc2: case 0xc3: case 0xca: case 0xcb:
	case 0xcc: case 0xcd: case 0xce: case 0xcf:     /* INT, IRET */
	case 0xf4:                                      /* HLT */
		return true;
	case 0xff:
		return d->reg >= 2 && d->reg <= 5;      /* CALL, JMP Ev and far */
	}
	return false;
}

/* the flags the code at eip reads before it writes them (a look at a few
 * instructions, for the flags live at a block's exit) */
static uint8_t xj_live_at(CPUI386 *cpu, uint32_t csbase, uint32_t eip, uint16_t mode, uint32_t ipmask)
{
	uint8_t live = 0, written = 0;
	uint32_t from = eip, seen = 0;
	bool odd = false;               /* (off the end of memory or of the segment) */
	for (int k = 0; k < 6 && written != F_ALL; k++) {
		const uint8_t *p = xj_code_at(cpu, csbase + eip);
		if (!p) {
			odd = true;
			break;
		}
		xj_insn d;
		xj_decode(&d, p, mode & 1);
		if (xj_nvol && xj_vol_form(&d) && xj_vol_has(csbase + eip + d.len - d.immsz, d.immsz))
			d.vol = csbase + eip + d.len - d.immsz; /* (a shift by a patched count may leave them) */
		uint8_t use, def;
		xj_flags_ud(&d, mode, &use, &def);
		live |= use & ~written;
		written |= def;
		seen += d.len;
		if (d.unknown || xj_ends(&d))
			break;
		eip = (eip + d.len) & ipmask;
		odd |= eip < from;
	}
#if !XJ_AOT
	if (odd || xj_la_n >= 2)
		xj_la_n = 3;
	else {
		xj_la[xj_la_n].lin = csbase + from;
		xj_la[xj_la_n++].n = seen;
	}
#else
	(void)odd; (void)seen; (void)from;
#endif
	return live | (F_ALL & ~written);
}

/* the instructions a block at lin would have (0: none) */
static int xj_block_len(CPUI386 *cpu, uint32_t lin, uint32_t csbase, uint16_t mode)
{
	const bool code32 = mode & 1;
	uint32_t eip = lin - csbase;
	int n = 0;
	while (n < XJ_MAXI) {
		const uint8_t *p = xj_code_at(cpu, csbase + eip);
		if (!p)
			break;
		xj_insn d;
		xj_decode(&d, p, code32);
		if (d.unknown || d.lock || (!code32 && eip + d.len > 0x10000))
			break;
		n++;
		eip = (eip + d.len) & (code32 ? 0xffffffffu : 0xffff);
		if (xj_ends(&d))
			break;
	}
	return n;
}

static struct xj_blk *xj_translate_blk(CPUI386 *cpu, uint32_t lin, uint32_t csbase, uint16_t mode);

/* the block at lin, made now (NULL: the cache went, or there's none to make) */
static struct xj_blk *xj_translate1(CPUI386 *cpu, uint32_t lin, uint32_t csbase, uint16_t mode);
static struct xj_blk *xj_translate(CPUI386 *cpu, uint32_t lin, uint32_t csbase, uint16_t mode)
{
	if (!xj_ntrap)
		return xj_translate1(cpu, lin, csbase, mode);
	if (xj_ntrap == XJ_TRAPS) {
		xj_trap_none(cpu);
		return NULL;
	}
	/* (with the RETs written over instructions taken out: xj_trap) */
	uint8_t was[XJ_TRAPS];
	xj_trap_hide(cpu, was);
	struct xj_blk *bk = xj_translate1(cpu, lin, csbase, mode);
	const bool ok = xj_trap_cover(cpu);
	xj_trap_show(cpu, was);
	if (!ok) {
		xj_trap_none(cpu);
		return NULL;
	}
	return bk;
}

static struct xj_blk *xj_translate1(CPUI386 *cpu, uint32_t lin, uint32_t csbase, uint16_t mode)
{
	if (xj_nblks >= XJ_BLKS || xj_free + 2048 > xj_code + XJ_CODE_BYTES / 2)
		xj_flush();
	if (xj_cpu != cpu) {
		xj_cpu = cpu;
		if (xj_ncpages)
			memset(cpu->xj_wok, 0, sizeof cpu->xj_wok);     /* (another CPU's blocks: the TLB's way) */
		else
			xj_wok_all();
	}
#if !XJ_AOT
	/* (the cache went: the sidecar's hottest come back first. Here, not in
	 * xj_translate_blk: its frame and core 0's 2 KB stack) */
	if (frk_refill)
		frk_prefill(cpu);
#endif
	return xj_translate_blk(cpu, lin, csbase, mode);
}

static struct xj_blk *__attribute__((noinline)) xj_translate_blk(CPUI386 *cpu, uint32_t lin, uint32_t csbase,
								  uint16_t mode)
{
	if (xj_nblks >= XJ_BLKS || xj_free + 2048 > xj_code + XJ_CODE_BYTES / 2)
		xj_flush();
	struct xj_blk *bk = &xj_blks[xj_nblks];
	*bk = (struct xj_blk){ lin, csbase, (uint16_t)(xj_free - xj_code), 0, mode, 0, 0,
			       (uint8_t)((xj_free - xj_code) >> 16) };
	uint32_t bytes = 0;
	/* code written over again and again (DOS Doom's drawers patch their
	 * own instructions): an empty block, the interpreter's from now on */
	{
		unsigned dead = 0, weak = 0;
		for (unsigned i = xj_hash[xj_hashof(lin)]; i; i = xj_blks[i].hnext)
			if (xj_blks[i].lin == lin && xj_blks[i].csbase == csbase) {
				dead += xj_blks[i].mode == XJ_DEAD;
				weak += xj_blks[i].mode == XJ_DEADV;
			}
		/* (with a patched constant found there it's worth more tries) */
		if (weak >= XJ_WEAK_MAX ||
		    (dead >= XJ_SMC_MAX && (dead >= 4 * XJ_SMC_MAX || xj_vol_over(lin, 128, 0) < 0))) {
			xj_stat_nosmc++;
			goto done;
		}
	}
#if !XJ_AOT
	/* the program's sidecar has it: copied, not translated */
	if (frk_n) {
		/* (a protected-mode program's code comes after DOS has loaded
		 * its loader: the pinned blocks go in once it runs) */
		if ((mode & 5) == 5 && !frk_pm_on && frk_pinned(cpu, lin, csbase, mode)) {
			frk_pm_on = true;
#if FRK_LEND
			gfx_offer = frk_lend_on ? frk_offer : NULL;     /* (this flush takes what was lent) */
#endif
			xj_flush();
			frk_refill = true;
			return NULL;
		}
		/* (the pinned ones there already stay, the others go in after
		 * them: blocks in PSRAM jump to pinned ones, unnoted) */
		if (frk_late_due(cpu, lin, csbase, mode)) {
			xj_flush();
			frk_refill = true;
			return NULL;
		}
#if FRK_FLASH
		/* (the store's copies fill it: they go) */
		if (fls_dead) {
			const struct frk_blk *f = frk_find(lin, csbase, mode);
			if (f && !frk_ispin(f) && !fls_room(f) && xj_far_n) {
				frk_stat_refill++;
				xj_link_undo();
				xj_lent_unlink(true);
				xj_far_n = 0;
				fls_free = fls_first;
				xj_flush();     /* (the pinned blocks stay) */
				return NULL;
			}
		}
#endif
		struct xj_blk *far = frk_far(cpu, lin, csbase, mode);
		if (far)
			return far;
		int r = frk_pull(cpu, bk, lin, csbase, mode, &bytes);
		if (r < 0)
			return NULL;    /* (the cache went: as below) */
		if (r > 0)
			goto commit;
		frk_stat_fresh++;
		if (frk_miss) {
			frk_miss[2 * (frk_nmiss % FRK_MISS)] = lin;
			frk_miss[2 * (frk_nmiss++ % FRK_MISS) + 1] = csbase;
		}
	}
#endif
#if !XJ_AOT
	if (xj_l2_pull(cpu, bk, lin, csbase, mode, &bytes))
		goto commit;
	xj_l2_nfix = xj_la_n = 0;
#endif
	const bool code32 = mode & 1;
	const uint32_t ipmask = code32 ? 0xffffffffu : 0xffff;
	uint32_t eip0 = lin - csbase;
	int cut = 0;
	uint32_t cut_eip = 0;
	xj_insn ins[XJ_MAXI];
	bool native[XJ_MAXI];
	uint8_t live[XJ_MAXI + 1], use[XJ_MAXI], def[XJ_MAXI];
	int n = 0;
	uint32_t eip = eip0;
	while (n < XJ_MAXI) {
		const uint8_t *p = xj_code_at(cpu, csbase + eip);
		if (!p)
			break;
		xj_insn *d = &ins[n];
		xj_decode(d, p, code32);
		if (d->unknown || d->lock || (!code32 && eip + d->len > 0x10000))
			break;
		if (xj_nvol)
			xj_vol_of(d, csbase + eip, mode);
		native[n] = xj_native_ok(d, mode);
		xj_flags_ud(d, mode, &use[n], &def[n]);
		if (!native[n]) {
			use[n] = F_ALL;
			def[n] = 0;
		}
		if (!cut && n >= XJ_CUT && ((csbase + eip) ^ (csbase + eip - ins[n - 1].len)) >> 6) {
			cut = n;
			cut_eip = eip;
		}
		n++;
		eip = (eip + d->len) & ipmask;
		bytes += d->len;
		if (xj_ends(d))
			break;
	}
	/* Code that runs on without a branch is cut where a 64-byte line starts
	 * (the first after XJ_CUT instructions), not at XJ_MAXI from wherever it
	 * was entered: Heretic's column drawer is a loop unrolled 200 times and
	 * entered anywhere, and each entry had its own blocks of the rest */
	if (n == XJ_MAXI && cut && !xj_ends(&ins[n - 1])) {
		n = cut;
		eip = cut_eip;
		bytes = (eip - eip0) & ipmask;
	}
	if (n == 0)
		goto done;      /* (cpu_exec1's, every time: a block with none) */

	/* the flags live after each instruction: the exits' first (where they
	 * go is known for the fall-through and a direct jump's target) */
	{
		const xj_insn *e = &ins[n - 1];
		uint32_t fall = eip;
		if (!xj_ends(e))
			live[n] = xj_live_at(cpu, csbase, fall, mode, ipmask);
		else
			live[n] = xj_exit_live(cpu, csbase, fall, e, mode, ipmask);
		for (int i = n - 1; i >= 0; i--)
			live[i] = use[i] | (live[i + 1] & ~def[i]);
	}

	/* (the per-instruction halfwords first: filled in below) */
	if (xj_mfree + n > XJ_MPOOL) {
		xj_flush();
		return NULL;
	}
	xj_tr t = { { xj_free, xj_code + XJ_CODE_BYTES / 2, false }, cpu, eip0, ipmask, mode, 0, n, true, 0, 0 };
	uint8_t meta[XJ_MAXI][2];
	bk->code = (uint16_t)(t.b.p - xj_code);
	bk->code_hi = (uint8_t)((t.b.p - xj_code) >> 16);
	/* the budget: leave before the block if it hasn't room for all of it */
#if XJ_AOT
	xj_aot_begin();
	uint32_t boff = 0;
#endif
	if (mode & XJ_FLAT) {
		/* (here, the stub only to leave: its code cache isn't short) */
		xe_ldst(&t.b, LS_LDR, R0, R12, XJ_OFF(xj_budget));
		xe_dpi(&t.b, DP_SUB, false, R0, R0, n);
		xe_shi(&t.b, false, R1, R0, SH_LSR, 31);
		xj_fwd has = xe_fwd(&t.b, FWD_CBZ, R1);
		xe_bl(&t.b, xj_budget);
		xe16(&t.b, n);
		xe_fix(&t.b, has);
		xe_ldst(&t.b, LS_STR, R0, R12, XJ_OFF(xj_budget));
	} else {
		xe_bl(&t.b, xj_budget);
		xe16(&t.b, n);
	}
	bk->ehw = t.b.p - xj_entry(bk);
	bool ended = false;
	for (int i = 0; i < n; i++) {
		uint16_t *start = t.b.p;
		t.idx = i;
		t.eam = false;
		t.cvol = 0;
		t.live = live[i + 1];
		t.meta = ins[i].len | (t.cinv ? 0 : XM_CNORM);
#ifdef XJ_DEBUG_IND
		t.dbg_lin = csbase + t.eip;
#endif
#if XJ_AOT
		xj_aot_insn(&t, &ins[i], csbase + t.eip, boff, native[i]);
		boff += ins[i].len;
		if (ins[i].vdisp)
			xj_aot_log(start, FX_VOL, FXV(boff - ins[i].len + ins[i].dispoff, 4));
		if (ins[i].vol)
			xj_aot_log(start, FX_VOL, FXV(boff - ins[i].immsz, ins[i].immsz));
#endif
		if (native[i] && i + 1 < n && native[i + 1] && xg_stk_pair(&t, &ins[i], &ins[i + 1], &ended)) {
			/* (its code is all the first's: xj_where) */
#if XJ_AOT
			xj_aot_insn_done(&t);
			xj_aot_insn(&t, &ins[i + 1], csbase + t.eip + ins[i].len, boff, true);
			xj_aot_insn_done(&t);
			boff += ins[i + 1].len;
#endif
			int hw = t.b.p - start;
			if (hw > 255) {
				t.b.over = true;
				break;
			}
			meta[i][0] = hw;
			meta[i][1] = t.meta;
			t.eip = (t.eip + ins[i].len) & ipmask;
			i++;
			meta[i][0] = 0;
			meta[i][1] = ins[i].len | (t.meta & ~XM_LEN);
			t.eip = (t.eip + ins[i].len) & ipmask;
			continue;
		}
		if (native[i])
			ended = xj_emit_insn(&t, &ins[i]);
		else {
			xj_emit_interp(&t, &ins[i]);
			ended = false;
		}
#if XJ_AOT
		xj_aot_insn_done(&t);
#endif
		int hw = t.b.p - start;
		if (hw > 255) {         /* (the per-instruction byte: never so long) */
			t.b.over = true;
			break;
		}
		meta[i][0] = hw;
		meta[i][1] = t.meta;
		t.eip = (t.eip + ins[i].len) & ipmask;
	}
	uint16_t *insns_end = t.b.p;
	if (!ended)
		xj_emit_link(&t, t.eip);
	if (t.b.over) {
		xj_flush();
		return NULL;
	}
	for (int i = 0; i < n; i++)
		xj_mpool[xj_mfree + i] = meta[i][0] | meta[i][1] << 8;
	xj_mstart[bk - xj_blks] = xj_mfree;
	xj_mfree += n;
	xj_stat_hw_entry += bk->ehw;
	xj_stat_hw_insn += insns_end - xj_entry(bk) - bk->ehw;
	xj_stat_hw_exit += t.b.p - insns_end;
	xj_stat_insns += n;
	xj_free = t.b.p;
	bk->ninsn = n;
#ifdef XJ_DUMP
	/* (tools/xjtest/xjdump.py disassembles these) */
	printf("XJB %08lx %d %d %08lx ", (unsigned long)lin, n, bk->ehw, (unsigned long)(uintptr_t)xj_entry(bk));
	for (const uint16_t *q = xj_entry(bk); q < t.b.p; q++)
		printf("%04x", *q);
	printf(" ");
	for (int i = 0; i < n; i++)
		printf("%02x%02x", meta[i][0], meta[i][1]);
	printf(" live");
	for (int i = 0; i <= n; i++)
		printf(" %02x", live[i]);
	printf("\n");
#endif
#if XJ_AOT
	xj_aot_end(cpu, bk, bytes);
#else
	xj_l2_put(cpu, bk, bytes);
#ifdef XJ_FAR_TEST
	{
		struct xj_blk *f = xj_far_test(cpu, bk, bytes);
		if (f != bk)
			return f;
	}
#endif
#ifdef XJ_L2_TEST       /* (tools/cpubench: every block runs from the store's copy, elsewhere) */
	if (xj_l2_find(lin, csbase, mode) && xj_vol_over(lin, bytes, 0) < 0) {
		uint16_t *e = xj_entry(bk);
		memset(e, 0xde, 2 * (xj_free - e));
		xj_free = e + 6;
		xj_mfree -= n;
		bk->code = (uint16_t)(xj_free - xj_code);
		bk->code_hi = (uint8_t)((xj_free - xj_code) >> 16);
		if (!xj_l2_pull(cpu, bk, lin, csbase, mode, &bytes))
			printf("xj_l2: a block just put isn't there\n");
	}
#endif
#endif
commit:
	/* its code's pieces: stores there take the slow way */
	if (!xj_code_mark(cpu, lin, bytes)) {
		xj_flush();
		return NULL;
	}
	{
		struct xj_cpage *c = xj_cpage_find(lin >> 12);
		xj_blen[xj_nblks] = bytes;
		xj_pnext[xj_nblks] = c->head;
		c->head = xj_nblks;
	}
	xj_used = true;
done:
	bk->hnext = xj_hash[xj_hashof(lin)];
	xj_hash[xj_hashof(lin)] = xj_nblks;
	xj_nblks++;
	xj_stat_blocks++;
	xj_change++;
	return bk;
}

static struct xj_blk *XJ_FUNC(xj_find)(uint32_t lin, uint32_t csbase, uint16_t mode)
{
	for (unsigned i = xj_hash[xj_hashof(lin)]; i; i = xj_blks[i].hnext) {
		struct xj_blk *bk = &xj_blks[i];
		if (bk->lin == lin && bk->csbase == csbase && bk->mode == mode)
			return bk;
	}
	return NULL;
}

/* the block a code address is in, and its instruction there (-1: none) */
static int xj_where(const uint16_t *pc, struct xj_blk **bkp)
{
	unsigned lo = 1, hi = xj_nblks;         /* (blocks are in the cache in order) */
#if !XJ_AOT
	if (xj_isfar(pc))
		lo = XJ_BLKS, hi = XJ_BLKS + xj_far_n;
	else if (xj_x1) {       /* (all but the pins past the cache) */
		if (pc >= xj_code + XJ_CODE_BYTES / 2)
			lo = xj_x0, hi = xj_x1;
		else if (pc >= xj_keep_free)
			lo = xj_x1;
		else
			hi = xj_x0;
	}
#endif
	while (hi - lo > 1) {
		unsigned mid = (lo + hi) / 2;
		if (xj_entry(&xj_blks[mid]) <= pc)
			lo = mid;
		else
			hi = mid;
	}
	while (lo > 1 && lo < XJ_BLKS && !xj_blks[lo].ninsn)
		lo--;
	struct xj_blk *bk = &xj_blks[lo];
	*bkp = bk;
	if (!bk->ninsn || pc < xj_entry(bk))
		return -1;
	const uint16_t *p = xj_entry(bk) + bk->ehw;
	for (int i = 0; i < bk->ninsn; i++) {
		p += xj_meta(bk, i)[0];
		if (pc < p)
			return i;
	}
	return -1;
}

#ifdef XJ_DEBUG_IND
/* (the dispatcher's last exits: the instruction an indirect one came from,
 * the site, where it went; ~C xjring) */
#define XJ_RING 64u
struct xj_ring { uint32_t src, site, cs, ip, kind; };
static struct xj_ring xj_ring[XJ_RING] XJ_PSRAM;
static uint32_t xj_ring_n;
/* (the restarts from a block's middle: the block, the instruction there, its bytes) */
#define XJ_RST 32u
struct xj_rst { uint32_t blk, lin, idx, flag; uint8_t b[6]; };
static struct xj_rst xj_rst[XJ_RST] XJ_PSRAM;
static uint32_t xj_rst_n;
void xj_ring_print(void)
{
	printf("xjrst: %lu restarts\n", (unsigned long)xj_rst_n);
	for (unsigned k = 0; k < XJ_RST; k++) {
		const struct xj_rst *e = &xj_rst[(xj_rst_n + k) & (XJ_RST - 1)];
		if (!e->lin)
			continue;
		printf("xjrst %s block %05lx insn %lu at %05lx: %02x %02x %02x %02x %02x %02x\n",
		       e->flag == XF_SMC ? "SMC   " : "MFAULT", (unsigned long)e->blk, (unsigned long)e->idx,
		       (unsigned long)e->lin, e->b[0], e->b[1], e->b[2], e->b[3], e->b[4], e->b[5]);
	}
	for (unsigned k = 0; k < XJ_RING; k++) {
		const struct xj_ring *e = &xj_ring[(xj_ring_n + k) & (XJ_RING - 1)];
		if (!e->site)
			continue;
		struct xj_blk *at = NULL;
		int i = xj_where((const uint16_t *)(uintptr_t)e->site - 1, &at);
		printf("xjring %s from %05lx (site in block %05lx insn %d) to %04lx:%04lx\n",
		       e->kind == XE_LINK ? "link" : e->kind >= 8 ? (e->kind == 8 + XF_SMC ? "SMC restart" : "MFAULT restart") : "ind ",
		       (unsigned long)e->src, at ? (unsigned long)at->lin : 0ul, i, (unsigned long)e->cs, (unsigned long)e->ip);
	}
}
#else
void xj_ring_print(void) {}
#endif

/* ---- the dispatcher ---- */

#if FCORE_ENABLE
/* (src/fcore is the dispatcher, xj_go its way in: this one, in flash, is
 * for tools/cpubench's comparisons) */
static bool __attribute__((noinline)) xj_exec(CPUI386 *cpu, int stepcount)
#else
static bool XJ_FUNC(xj_exec)(CPUI386 *cpu, int stepcount)
#endif
{
	if (!xj_stubs_end)
		xj_init();
#ifdef XJ_L2_TEST
	static uint32_t XJ_L2_TEST_AT l2t[(XJ_L2_TEST + 4096) / 4];
	if (!xj_l2)
		xj_l2_init(l2t, XJ_L2_TEST, 4096);
#endif
	/* (a native->guest call's return ends a slice, not the next ones: as fast_exec) */
	cpu->stop = false;
	for (;;) {
		if (stepcount <= 0 || cpu->halt || cpu->stop || (cpu->intr && (cpu->flags & IF))) {
			cpu->ip = cpu->next_ip;
			return true;
		}
		struct xj_blk *bk = NULL;
		if (xj_mode_ok(cpu)) {
			uint32_t csbase = cpu->seg[SEG_CS].base;
			uint32_t lin = csbase + cpu->next_ip;
			uint16_t mode = xj_mode(cpu);
			bk = xj_find(lin, csbase, mode);
			if (!bk) {
				/* not hot yet: cpu_exec1 runs the block */
				struct xj_heat *h = &xj_heat[xj_hashof(lin) & (XJ_HEAT - 1)];
				uint16_t tag = (lin ^ lin >> 16 ^ csbase >> 4 ^ mode << 13) & 0xffff;
				if (h->tag != tag || !h->n) {
					h->tag = tag;
					h->runs = 0;
					h->n = xj_block_len(cpu, lin, csbase, mode);
				}
				if (h->n && h->runs < XJ_HOT) {
					h->runs++;
					xj_stat_cold++;
					long c0 = cpu->cycle;
					cpu->ip = cpu->next_ip;
					if (!XJ_BASE(cpu, h->n < stepcount ? h->n : stepcount))
						return false;
					stepcount -= (int)(cpu->cycle - c0);
					continue;
				}
				bk = xj_translate(cpu, lin, csbase, mode);
			}
		}
		if (!bk || !bk->ninsn || (int)bk->ninsn > stepcount) {
interp1:		/* one instruction in cpu_exec1 */
			{
				long c0 = cpu->cycle;
				cpu->ip = cpu->next_ip;
#ifdef XJ_IOPS
				xj_count_iop(cpu);
#endif
				if (!XJ_BASE(cpu, 1))
					return false;
				stepcount -= (int)(cpu->cycle - c0);
			}
			continue;
		}
		cpu->xj_budget = stepcount;
		cpu->xj_flag = 0;
		uint32_t nzcv = xj_flags_in(cpu);
		xj_stat_enter++;
		const uint16_t *r = (const uint16_t *)xj_enter(cpu, (const void *)((uintptr_t)xj_entry(bk) | 1), nzcv);
		xj_flags_out(cpu);
		int ran = stepcount - cpu->xj_budget;
		uint32_t flag = cpu->xj_flag;
		if (flag == XF_EXIT || flag == XF_FAULT) {
			/* from an interpreted instruction: cpu_exec1 said leave */
			const struct xj_idata *d = &xj_left;
			ran -= d->rest + (flag == XF_FAULT);
			cpu->cycle += ran;
			if (flag == XF_FAULT)
				return false;   /* (cpu->ip, excno: cpu_exec1's) */
			stepcount -= ran;
			continue;
		}
		if (flag == XF_BUDGET) {
			/* (the block's entry: r is its count, after the BL) */
			struct xj_blk *at;
			xj_where(r - 2, &at);
			ran -= at->ninsn;
			cpu->cycle += ran;
			stepcount -= ran;
			cpu->next_ip = at->lin - at->csbase;
			continue;
		}
		if (flag) {
			/* from a memory stub, at the start of the instruction that
			 * called it: back to there, and on in cpu_exec1 */
			struct xj_blk *at;
			int i = xj_where(r - 1, &at);
			if (i < 0) {
				printf("xjit: lost at %p\n", (const void *)r);
				return false;
			}
			uint32_t eip = at->lin - at->csbase;
			for (int k = 0; k < i; k++)
				eip += xj_meta(at, k)[1] & XM_LEN;
			eip &= at->mode & 1 ? 0xffffffffu : 0xffff;
			uint8_t m = xj_meta(at, i)[1];
			if (m & XM_APSR)
				cpu->xj_nzcv = cpu->xj_apsr;
			if (m & XM_CNORM)
				cpu->xj_nzcv ^= 1u << 29;
			xj_flags_out(cpu);
			ran -= at->ninsn - i;
			cpu->cycle += ran;
			stepcount -= ran;
			cpu->next_ip = eip;
			cpu->ip = eip;
			if (flag == XF_MFAULT)
				return false;   /* (excno: translate's) */
			xj_stat_inval++;
			xj_flush();
			goto interp1;
		}
		const struct xj_exit *x = (const struct xj_exit *)r;
		const int kind = x->ka >> 14, aux = x->ka & 0x3fff;
		cpu->cycle += ran;
		stepcount -= ran;
		if (kind == XE_IND) {
			/* (next_ip: the block's) its block in the table, if it has one */
			xj_stat_ind++;
			if (xj_mode_ok(cpu)) {
				uint32_t csbase = cpu->seg[SEG_CS].base, lin = csbase + cpu->next_ip;
				uint16_t mode = xj_mode(cpu);
				struct xj_blk *to = xj_find(lin, csbase, mode);
				if (to && to->ninsn) {
					struct xj_ind *e = &xj_indt[(lin ^ lin >> 8) & (XJ_IND - 1)];
					*e = (struct xj_ind){ lin, csbase, (uintptr_t)xj_entry(to) | 1, mode + 1u };
				}
			}
			continue;
		}
		uint32_t eip = x->eip_lo | (uint32_t)x->eip_hi << 16;
		cpu->next_ip = eip;
		if (kind == XE_LINK && xj_mode_ok(cpu)) {
			/* the next block, and the exit straight to it from now on */
			uint32_t csbase = cpu->seg[SEG_CS].base;
			uint16_t mode = xj_mode(cpu);
			uint32_t gen = xj_gen;
			struct xj_blk *to = xj_find(csbase + eip, csbase, mode);
			if (to && to->ninsn && gen == xj_gen) {
#if !XJ_AOT
				xj_link(r, aux, xj_entry(to));
#endif
			}
		}
	}
}

#if FCORE_ENABLE
/* ---- under src/fcore: its loop finds hot code (fc_hot), this runs it ---- */

/* a hot block at lin: translated now (its entry), or NULL (none can be) */
static uint16_t *xj_hot_code(CPUI386 *cpu, uint32_t lin, uint32_t csbase, uint16_t mode)
{
	if (!xj_stubs_end)
		xj_init();
	if (!xj_mode_ok(cpu))
		return NULL;
	struct xj_blk *bk = xj_find(lin, csbase, mode);
	xj_stat_hot[bk ? bk->ninsn ? 0 : 1 : 2]++;
#if XJ_AOT
	/* (made and counted; fcore goes on running the code) */
	if (!bk) {
		bk = xj_translate(cpu, lin, csbase, mode);
		if (bk && bk->ninsn) {
			xj_aot[bk - xj_blks].runs++;
			xj_aot_succ(cpu, bk);
		}
	} else if (bk->ninsn)
		xj_aot[bk - xj_blks].runs++;
	return NULL;
#endif
	if (!bk) {
		if (!frk_hot_enough(lin, csbase, mode))
			return NULL;
		bk = xj_translate(cpu, lin, csbase, mode);
	}
	return bk && bk->ninsn ? xj_entry(bk) : NULL;
}

/* the RET the program wrote at eip, in a 32-bit block (xj_trapped left it
 * there), a near one without a prefix: done (false: the interpreter's).
 * Heretic ends every column and span with one. */
/* the trapped instruction whose BL is at pc: its block and index (-1: ask xj_where) */
static int xj_trap_where(const uint16_t *pc, struct xj_blk **bkp)
{
	for (unsigned i = 0; i < xj_ntrap; i++)
		for (unsigned k = 0; k < xj_traps[i].n; k++)
			if (xj_traps[i].p[k].at == pc) {
				*bkp = &xj_blks[xj_traps[i].p[k].blk];
				return xj_traps[i].p[k].idx;
			}
	return -1;
}

static bool XJ_FUNC(xj_trap_ret)(CPUI386 *cpu, const struct xj_blk *at, uint32_t eip)
{
	if (!(at->mode & 1) || cpu->sp_mask != 0xffffffffu || *(cpu->phys_mem + at->csbase + eip) != 0xc3 ||
	    cpu->halt || cpu->stop || (cpu->intr && (cpu->flags & IF)))
		return false;
	const uint32_t lin = cpu->seg[SEG_SS].base + cpu->gprx[4].r32;
	if (!segcheck(cpu, 1, SEG_SS, cpu->gprx[4].r32, 4) || lin >= (uint32_t)cpu->phys_mem_size - 4 ||
	    (lin >= 0xa0000 - 4 && lin < 0x100000) || (cpu->cr0 & CR0_PG))
		return false;
	cpu->next_ip = *(xj_u32u *)(cpu->phys_mem + lin);
	cpu->gprx[4].r32 += 4;
	xj_stat_tret++;
	return true;
}

/* run translated code from its entry until it hands the interpreter back
 * (cpu->next_ip); *left: the slice's count, the blocks' instructions taken
 * from it. 0: go on interpreting, 1: the slice is over (HLT, a stop, an
 * interrupt let in), -1: a fault (cpu->ip, excno set) */
static int XJ_FUNC(xj_go)(CPUI386 *cpu, uint16_t *code, int *left)
{
	for (;;) {
		if (*left <= 0)
			return 0;
		cpu->xj_budget = *left;
		cpu->xj_flag = 0;
		uint32_t nzcv = xj_flags_in(cpu);
		xj_stat_enter++;
		const uint16_t *r = (const uint16_t *)xj_enter(cpu, (const void *)((uintptr_t)code | 1), nzcv);
		xj_flags_out(cpu);
		int ran = *left - cpu->xj_budget;      /* (fewer: blocks entered past their test don't count) */
		uint32_t flag = cpu->xj_flag;
		const struct xj_exit *x = NULL;
		int kind, aux = 0;
		if (flag == XF_EXIT || flag == XF_FAULT) {
			const struct xj_idata *d = &xj_left;
			ran -= d->rest + (flag == XF_FAULT);
			*left -= ran > 0 ? ran : 0;
			if (flag == XF_FAULT)
				return -1;
			return cpu->halt || cpu->stop || (cpu->intr && (cpu->flags & IF)) ? 1 : 0;
		}
		if (flag == XF_BUDGET) {
			struct xj_blk *at;
			xj_where(r - 2, &at);
			ran -= at->ninsn;
			*left -= ran > 0 ? ran : 0;
			cpu->next_ip = at->lin - at->csbase;
			return 0;
		}
		if (flag) {
			/* a memory stub's way out, at the start of its instruction */
			struct xj_blk *at;
			int i = flag == XF_TRAP ? xj_trap_where(r - 2, &at) : -1;
			if (i < 0)
				i = xj_where(r - 1, &at);
			if (i < 0) {
				printf("xjit: lost at %p\n", (const void *)r);
#ifdef XJ_DEBUG_LOST
				printf("  flag %lu block %08lx entry %p ninsn %u ehw %u mode %u nblks %u\n",
				       (unsigned long)flag, (unsigned long)at->lin, (void *)xj_entry(at), at->ninsn, at->ehw,
				       at->mode, xj_nblks);
#endif
				return -1;
			}
			uint32_t eip = at->lin - at->csbase;
			for (int k = 0; k < i; k++)
				eip += xj_meta(at, k)[1] & XM_LEN;
			eip &= at->mode & 1 ? 0xffffffffu : 0xffff;
			uint8_t m = xj_meta(at, i)[1];
			if (m & XM_APSR)
				cpu->xj_nzcv = cpu->xj_apsr;
			if (m & XM_CNORM)
				cpu->xj_nzcv ^= 1u << 29;
			xj_flags_out(cpu);
			ran -= at->ninsn - i;
			*left -= ran > 0 ? ran : 0;
			cpu->next_ip = eip;
			cpu->ip = eip;
#ifdef XJ_DEBUG_IND
			{
				struct xj_rst *e = &xj_rst[xj_rst_n++ & (XJ_RST - 1)];
				const uint8_t *p = cpu->phys_mem + at->csbase + eip;
				*e = (struct xj_rst){ at->lin, at->csbase + eip, (uint32_t)i, flag,
						      { p[0], p[1], p[2], p[3], p[4], p[5] } };
			}
#endif
			if (flag == XF_MFAULT)
				return -1;
			/* (into translated code: those blocks went (xj_slow_st); the
			 * interpreter does it. A RET the program wrote there: here) */
			if (flag != XF_TRAP || !xj_trap_ret(cpu, at, eip))
				return 0;
			--*left;
			kind = XE_IND;
		} else {
			*left -= ran;
			x = (const struct xj_exit *)r;
			kind = x->ka >> 14;
			aux = x->ka & 0x3fff;
		}
		if (kind == XE_LINK)
			cpu->next_ip = x->eip_lo | (uint32_t)x->eip_hi << 16;
		else
			xj_stat_ind++;
#ifdef XJ_DEBUG_IND
		{
			struct xj_ring *e = &xj_ring[xj_ring_n++ & (XJ_RING - 1)];
			*e = (struct xj_ring){ kind == XE_LINK ? 0 : cpu->xj_tmp, (uint32_t)(uintptr_t)r,
					       cpu->seg[SEG_CS].sel, cpu->next_ip, kind };
		}
#endif
		if (!xj_mode_ok(cpu))
			return 0;
		uint32_t csbase = cpu->seg[SEG_CS].base, lin = csbase + cpu->next_ip;
		uint16_t mode = xj_mode(cpu);
		/* (fcore's table of entries first, in SRAM: the block table is
		 * PSRAM's and its lookup flash's, 2% of Doom 286's time) */
		struct fc_hot *fh = &fc_hott[FC_HOTI(lin)];
		uint16_t *tcode;
		unsigned tehw;
		if (fh->lin == lin && fh->csb == csbase && fh->mode == mode && fh->code) {
			tcode = fh->code;
			tehw = fh->pad;
		} else {
			struct xj_blk *to = xj_find(lin, csbase, mode);
			if (to && !to->ninsn)
				return 0;       /* (the interpreter's: xj_translate said so) */
			if (!to) {
				/* (not translated: its heat, as at fcore's branches. A
				 * sidecar's blocks too: taken at once, they filled the code
				 * cache with the whole program, 308 flushes a demo) */
				if (!fc_heat_run(lin) || !frk_hot_enough(lin, csbase, mode))
					return 0;
				uint32_t gen = xj_gen;
				to = xj_translate(cpu, lin, csbase, mode);
				if (!to || !to->ninsn)
					return 0;
				fc_hott[FC_HOTI(lin)] = (struct fc_hot){ lin, csbase, mode, to->ehw, xj_entry(to) };
				if (gen != xj_gen) {
					code = xj_entry(to);    /* (a full cache went: no site to patch) */
					continue;
				}
			}
			tcode = xj_entry(to);
			tehw = to->ehw;
			*fh = (struct fc_hot){ lin, csbase, mode, (uint16_t)tehw, tcode };
		}
		if (kind == XE_LINK) {
			/* (forward in the cache: past the target's budget test.
			 * Every loop has a link backward, which counts (PSRAM's
			 * blocks come before SRAM's); the blocks a forward link
			 * enters run uncounted) */
			uint16_t *tgt = tcode;
			if (XJ_LINK_FREE && tgt > r)
				tgt += tehw;
#if !XJ_AOT
			xj_link(r, aux, tgt);
#endif
		} else {
			struct xj_ind *e = &xj_indt[(lin ^ lin >> 8) & (XJ_IND - 1)];
			*e = (struct xj_ind){ lin, csbase, (uintptr_t)tcode | 1, mode + 1u };
		}
		code = tcode;
	}
}
#endif

/* (the console's ~C xjoff: everything translated goes, kept blocks too) */
void xj_flush_all(void)
{
	frk_n = 0;
#if XJ_AOT
	xj_keep_n = 0;
	if (xj_stubs_end)
		xj_flush();
#else
	xj_drop();
#endif
}

/* the variant leaves SRAM (cpui386_select_core): its stubs go with it */
static void xj_release(void)
{
	frk_n = 0;
	xj_keep_n = 0;
	xj_far_n = 0;
	xj_lent_back();
	xj_used = false;
	xj_ncpages = 0;
	xj_wok_all();
	xj_stubs_end = NULL;
}

/* ---- the hooks (i386.c's store trap; host writes) ---- */
#if !CPU_XLAT && !JIT16
static inline bool jit_page_marked(uword page)
{
	return xj_used && xj_page_marked(page);
}

/* (a running block sees the flush: xj_gen, xj_interp_c) */
static void jit_inval(uword lin, uword len)
{
	xj_note_write(lin, len);
}

void jit_note_write(uint32_t addr, uint32_t len)
{
#if TCORE_ENABLE
	if (tc_on) {
		tcore_note_write(addr, len);
		return;
	}
#endif
	xj_note_write(addr, len);
}

void jit_store_init(void *base, uint32_t bytes) { (void)base; (void)bytes; }

static void jit_flush(void)
{
	if (xj_used)
		xj_flush();
}
#endif

#else
/* (no translator: no sidecars) */
#include "frk.h"
void frk_init(void *store, uint32_t bytes) { (void)store; (void)bytes; }
bool frk_wanted(void) { return false; }
void frk_reloc_reset(void) {}
void frk_reloc(uint32_t lin) { (void)lin; }
void frk_attach(uint16_t psp, uint16_t paras, int kind, uint32_t ident, const char *name,
		frk_read_fn rd, void *ctx, uint32_t fsize)
{
	(void)psp; (void)paras; (void)kind; (void)ident; (void)name; (void)rd; (void)ctx; (void)fsize;
}
void frk_exit(uint16_t psp) { (void)psp; }
void frk_print(void) {}
#endif
