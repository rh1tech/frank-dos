/*
 * frank-dos — fcore: the second x86 core (jit=5), an interpreter written
 * for the M33 from the start. Included by i386.c, so it has the CPU's
 * state, the TLB, the lazy flags and the protected-mode helpers.
 *
 * What makes it fast, against cpu_exec1:
 *  - fetch: a host pointer into the code's 4 KB page; one compare an
 *    instruction checks that 16 bytes from there are in the page (fc_window)
 *  - memory: without paging, conventional memory and memory from 1 MB are
 *    a compare and a direct access; with paging the TLB's tags, inline;
 *    the rest (VGA, a miss, a fault) translate_laddr's (fc_*_slow)
 *  - faults: longjmp out of the instruction (fc_raise), so nothing checks a
 *    result after every access; an instruction writes its registers after
 *    its memory accesses, so it starts again from its first byte
 *  - flags: cpu_exec1's lazy ones (cpu->cc), so they are the same by
 *    construction; a condition after CMP, SUB or a logical operation is a
 *    compare of the operands, not the flags rebuilt (fc_cond)
 *  - dispatch: computed goto on the opcode byte, prefixes to locals
 *
 * The instructions that hardly ever run (descriptor tables, control
 * registers, protected-mode far transfers and segment loads, BCD, a
 * fetch across a page's end, ...) are cpu_exec1's flash copy, one
 * instruction (fc_rare; FC_RAREOPS counts them by opcode).
 */
#if FCORE_ENABLE
#if defined(__arm__) && defined(__thumb2__)
/* (newlib's setjmp pulls in the C++ unwinder, 4 KB of SRAM on the board:
 * these keep what AAPCS says a callee keeps, r4-r11 sp lr d8-d15) */
typedef uint32_t fc_jmp_buf[26];
static int __attribute__((naked, returns_twice, noinline)) fc_setjmp(fc_jmp_buf b)
{
	__asm volatile ("mov r12, sp\n\t"
			"stmia r0!, {r4-r12, lr}\n\t"
			"vstmia r0, {d8-d15}\n\t"
			"movs r0, #0\n\t"
			"bx lr");
}
static void __attribute__((naked, noreturn, noinline)) fc_longjmp(fc_jmp_buf b)
{
	__asm volatile ("ldmia r0!, {r4-r12, lr}\n\t"
			"vldmia r0, {d8-d15}\n\t"
			"mov sp, r12\n\t"
			"movs r0, #1\n\t"
			"bx lr");
}
#else
#include <setjmp.h>
typedef jmp_buf fc_jmp_buf;
#define fc_setjmp setjmp
#define fc_longjmp(b) longjmp(b, 1)
#endif

#if EXEC1_OVERLAY
#define FC_FUNC(name) __attribute__((section(".ovl_fc." #name), noinline)) name
#define FC_DATA(name) __attribute__((section(".ovl_fc." #name)))
#else
#define FC_FUNC(name) __attribute__((noinline)) name
#define FC_DATA(name)
#endif

static fc_jmp_buf fc_jb;
static bool fc_on;                      /* the variant is in SRAM (or no overlay) */
bool fc_bypass;                         /* (tools/cpubench's replay: cpu_exec1 instead, to compare) */
uint32_t fc_stat_rare, fc_stat_slow;
#ifdef FC_OPHIST
uint32_t fc_ophist[0x200];
#endif
#ifdef FC_RAREOPS
uint32_t fc_stat_rop[0x200]
#if EXEC1_OVERLAY
	__attribute__((section(".psram_bss")))
#endif
	;
#endif

/* a fault (cpu->excno set): out of the instruction, cpu->ip at its start */
static void __attribute__((noreturn, noinline)) fc_raise(void)
{
	fc_longjmp(fc_jb);
}

/* ---- memory ---- */

/* the direct windows: linear addresses below conv3, and from 1 MB for
 * ext3 bytes (without paging; 3 bytes short so an access of up to 4 fits),
 * the same for stores (conv3w, ext3w: none while src/xjit has translated
 * code, whose pages only the TLB's write tags know), the segments that may
 * be used without segcheck (not null) */
struct fc_win {
	uword conv3, ext3, conv3w, ext3w;
	uword segok;
};
#if XJIT_ENABLE
static bool xj_trap_write(CPUI386 *cpu, uword lin, uint8_t v);
static bool fc_wslow;   /* (src/xjit: pages hold translated code) */
#else
#define fc_wslow false
#endif

static inline __attribute__((always_inline)) void fc_win_set(CPUI386 *cpu, struct fc_win *w)
{
	if (cpu->cr0 & CR0_PG) {
		w->conv3 = 0;
		w->ext3 = 0;
	} else {
		/* (VGA's window and the ROMs above it: translate_laddr's) */
		w->conv3 = 0xa0000 - 3;
		w->ext3 = cpu->phys_mem_size > 0x100000 + 3 ? cpu->phys_mem_size - 0x100000 - 3 : 0;
	}
	w->conv3w = fc_wslow ? 0 : w->conv3;
	w->ext3w = fc_wslow ? 0 : w->ext3;
	w->segok = 0x3f;
	if ((cpu->cr0 & 1) && !(cpu->flags & VM))
		for (int s = 0; s < 6; s++)
			if (cpu->seg[s].limit == 0)
				w->segok &= ~(1u << s);
}

/* the host address of [lin, lin + n), or NULL: the slow way */
static inline __attribute__((always_inline))
u8 *fc_host(CPUI386 *cpu, const struct fc_win *w, uword lin, int n, bool wr)
{
	if (likely(lin < (wr ? w->conv3w : w->conv3)))
		return cpu->phys_mem + lin;
	if (lin - 0x100000u < (wr ? w->ext3w : w->ext3))
		return cpu->phys_mem + lin;
	uword lpgno = lin >> 12;
	struct tlb_entry *e = &cpu->tlb.tab[lpgno % tlb_size];
	if ((wr ? e->wtag : e->rtag) == lpgno && (lin & 0xfff) <= 0x1000u - n)
		return (u8 *)(e->hbase + lin);
	return NULL;
}

static uword FC_FUNC(fc_ld_slow)(CPUI386 *cpu, int seg, uword lin, int n)
{
	OptAddr o;
	uint32_t pv;
	if (!(cpu->cr0 & CR0_PG) && segcheck(cpu, 1, seg, 0, n) && vga_pl_load(lin, &pv, n))
		return pv;
	fc_stat_slow++;
	if (!segcheck(cpu, 1, seg, 0, n) || !translate_laddr(cpu, &o, 1, lin, n, cpu->cpl))
		fc_raise();
	return n == 1 ? load8(cpu, &o) : n == 2 ? load16(cpu, &o) : load32(cpu, &o);
}

static void FC_FUNC(fc_st_slow)(CPUI386 *cpu, int seg, uword lin, int n, uword v)
{
	OptAddr o;
	if (!(cpu->cr0 & CR0_PG) && segcheck(cpu, 2, seg, 0, n) && vga_pl_store(lin, v, n))
		return;
	fc_stat_slow++;
	if (!(cpu->cr0 & CR0_PG) && segcheck(cpu, 2, seg, 0, n) && store_same(cpu, lin, n, v))
		return;
#if XJIT_ENABLE
	/* (a RET over translated code: src/xjit's) */
	if (n == 1 && fc_wslow && !(cpu->cr0 & CR0_PG) && segcheck(cpu, 2, seg, 0, 1) && xj_trap_write(cpu, lin, (uint8_t)v))
		return;
#endif
	if (!segcheck(cpu, 2, seg, 0, n) || !translate_laddr(cpu, &o, 2, lin, n, cpu->cpl))
		fc_raise();
	if (n == 1)
		store8(cpu, &o, v);
	else if (n == 2)
		store16(cpu, &o, v);
	else
		store32(cpu, &o, v);
}

/* a read-modify-write's check that it may write, before it reads (as
 * cpu_exec1's translate with 3) */
static void FC_FUNC(fc_wcheck_slow)(CPUI386 *cpu, int seg, uword lin, int n)
{
	OptAddr o;
	if (!segcheck(cpu, 3, seg, 0, n) || !translate_laddr(cpu, &o, 3, lin, n, cpu->cpl))
		fc_raise();
}

/* FC_SMALL (the board, under the JIT, where SRAM is short): the general
 * handlers' memory accesses, 32-bit EAs and conditions as calls */
#ifndef FC_SMALL
#define FC_SMALL 0
#endif
#if FC_SMALL && EXEC1_OVERLAY
#define FC_INL __attribute__((section(".ovl_fc.inl"), noinline))
#elif FC_SMALL
#define FC_INL __attribute__((noinline))
#else
#define FC_INL inline __attribute__((always_inline))
#endif

/* the 16-bit fast handlers (fcore_fast16.inc): not in the compact build,
 * whose hot code is the JIT's */
#ifndef FC_FAST16
#define FC_FAST16 (!FC_SMALL)
#endif

/* (pc, left: the instruction and the count, kept where a fault finds
 * them only on the way to the slow path: fc_sync) */
static const u8 *fc_cur;
static int fc_left;
#define fc_sync(pc, left) (fc_cur = (pc), fc_left = (left))

#define FC_LD(N, T)                                                             \
static FC_INL                                                                   \
T fc_ld##N(CPUI386 *cpu, const struct fc_win *w, int seg, uword off, const u8 *pc, int left) \
{                                                                               \
	uword lin = cpu->seg[seg].base + off;                                   \
	u8 *h = (w->segok >> seg & 1) ? fc_host(cpu, w, lin, N / 8, false) : NULL; \
	if (likely(h))                                                          \
		return *(T *)h;                                                 \
	fc_sync(pc, left);                                                      \
	return fc_ld_slow(cpu, seg, lin, N / 8);                                \
}                                                                               \
static FC_INL                                                                   \
void fc_st##N(CPUI386 *cpu, const struct fc_win *w, int seg, uword off, T v, const u8 *pc, int left) \
{                                                                               \
	uword lin = cpu->seg[seg].base + off;                                   \
	u8 *h = (w->segok >> seg & 1) ? fc_host(cpu, w, lin, N / 8, true) : NULL; \
	if (likely(h))                                                          \
		*(T *)h = v;                                                    \
	else {                                                                  \
		fc_sync(pc, left);                                              \
		fc_st_slow(cpu, seg, lin, N / 8, v);                            \
	}                                                                       \
}
typedef uint16_t __attribute__((aligned(1), may_alias)) fc_u16u;
typedef uint32_t __attribute__((aligned(1), may_alias)) fc_u32u;
FC_LD(8, u8)
FC_LD(16, fc_u16u)
FC_LD(32, fc_u32u)
#undef FC_LD

/* the host address of all of [lin, lin + len) when it is plain memory, in
 * one piece: conventional memory, the memory from 1 MB, or one page the
 * TLB has (a write: one without translated code); else NULL. REP MOVS and
 * STOS move such a range at once (DnCraptor's murm386 bb94315). */
static u8 *fc_span(CPUI386 *cpu, const struct fc_win *w, int seg, uword lin, uword len, bool wr)
{
	if (!(w->segok >> seg & 1) || !len)
		return NULL;
	uword last = lin + len - 1;
	if (last < lin)
		return NULL;
	if (last < 0xa0000u && (wr ? w->conv3w : w->conv3))
		return cpu->phys_mem + lin;
	uword ext = wr ? w->ext3w : w->ext3;
	if (lin >= 0x100000u && ext && last - 0x100000u < ext + 3)
		return cpu->phys_mem + lin;
	if ((lin ^ last) >> 12)
		return NULL;
	struct tlb_entry *e = &cpu->tlb.tab[(lin >> 12) % tlb_size];
	if ((wr ? e->wtag : e->rtag) != lin >> 12)
		return NULL;
	return (u8 *)(e->hbase + lin);
}

/* how many n-byte elements from off on, ascending, before the offset
 * wraps (am: the address size's mask) or the linear address leaves its
 * page: a chunk REP MOVS/STOS may take at once */
static inline uword fc_chunk(uword off, uword lin, uword am, int n)
{
	uword room = am - off;                  /* bytes after the first */
	uword page = 0xfffu - (lin & 0xfffu);
	if (page < room)
		room = page;
	return room < (uword)(n - 1) ? 0 : (room - (n - 1)) / n + 1;
}

/* a read-modify-write operand: its host address when it may be written
 * directly (else NULL, after the check that it may be at all) */
static FC_INL
u8 *fc_rmw(CPUI386 *cpu, const struct fc_win *w, int seg, uword off, int n, const u8 *pc, int left)
{
	uword lin = cpu->seg[seg].base + off;
	u8 *h = (w->segok >> seg & 1) ? fc_host(cpu, w, lin, n, true) : NULL;
	if (!h) {
		fc_sync(pc, left);
		fc_wcheck_slow(cpu, seg, lin, n);
	}
	return h;
}

/* ---- conditions ---- */

/* x86 condition c (the Jcc nibble), from the lazy flags */
static FC_INL bool fc_cond(CPUI386 *cpu, int c)
{
	bool r;
	if (likely(cpu->cc.mask == (CF | PF | AF | ZF | SF | OF))) {
		uword s1 = cpu->cc.src1, s2 = cpu->cc.src2, d = cpu->cc.dst;
		switch (cpu->cc.op) {
		case CC_SUB:            /* (CMP: the operands, sign-extended) */
			switch (c >> 1) {
			case 1: r = s1 < s2; goto out;
			case 2: r = d == 0; goto out;
			case 3: r = s1 <= s2; goto out;
			case 4: r = (sword)d < 0; goto out;
			case 6: r = (sword)s1 < (sword)s2; goto out;
			case 7: r = (sword)s1 <= (sword)s2; goto out;
			}
			break;
		case CC_AND: case CC_OR: case CC_XOR:
			switch (c >> 1) {
			case 0: r = false; goto out;
			case 1: r = false; goto out;
			case 2: r = d == 0; goto out;
			case 3: r = d == 0; goto out;
			case 4: r = (sword)d < 0; goto out;
			case 6: r = (sword)d < 0; goto out;
			case 7: r = d == 0 || (sword)d < 0; goto out;
			}
			break;
		}
	}
	switch (c >> 1) {
	case 0: r = get_OF(cpu); break;
	case 1: r = get_CF(cpu); break;
	case 2: r = get_ZF(cpu); break;
	case 3: r = get_CF(cpu) || get_ZF(cpu); break;
	case 4: r = get_SF(cpu); break;
	case 5: r = get_PF(cpu); break;
	case 6: r = get_SF(cpu) != get_OF(cpu); break;
	default: r = get_ZF(cpu) || get_SF(cpu) != get_OF(cpu); break;
	}
out:
	return r ^ (c & 1);
}

/* ---- the code's page ---- */

/* the instruction at ip in a page of plain memory, 16 bytes of it there:
 * fc_fw.lo, .span (ip - lo <= span), .base (host = base + ip); false: no.
 * (Through a static: the caller's copies stay in registers.) */
static struct { uword lo, span; uintptr_t base; } fc_fw;

static bool FC_FUNC(fc_window)(CPUI386 *cpu, uword ip)
{
	uword csbase = cpu->seg[SEG_CS].base, lin = csbase + ip;
	uword page = lin & ~0xfffu;
	u8 *host;
	if (cpu->cr0 & CR0_PG) {
		struct tlb_entry *e = &cpu->tlb.tab[(page >> 12) % tlb_size];
		if (e->rtag != page >> 12)
			return false;
		host = (u8 *)(e->hbase + page);
	} else {
		/* (without paging, conventional memory and the memory from 1 MB
		 * are each one piece of host memory: the window is all of it
		 * the segment reaches, not a page; instructions near a page's
		 * end needn't be cpu_exec1's) */
		uword msz = (uword)cpu->phys_mem_size, l0 = 0, l1 = 0;
		if (lin >= csbase && lin < 0xa0000u - 16 && msz >= 0xa0000u) {
			l0 = csbase;
			l1 = 0xa0000u - 16;
		} else if (lin >= csbase && lin >= 0x100000u && msz > 0x100000u + 16 && lin < msz - 16) {
			l0 = csbase > 0x100000u ? csbase : 0x100000u;
			l1 = msz - 16;
		}
		if (l1) {
			if (cpu->code16 && l1 - csbase > 0xffffu - 15)
				l1 = csbase + 0xffffu - 15;
			if (lin <= l1) {
				fc_fw.lo = l0 - csbase;
				fc_fw.span = l1 - l0;
				fc_fw.base = (uintptr_t)(cpu->phys_mem + l0) - (intptr_t)(sword)(l0 - csbase);
				return true;
			}
		}
		if (!plain_page(cpu, page))
			return false;
		host = cpu->phys_mem + page;
	}
	uword first = page - csbase;            /* (the page's start as an EIP: may be "below 0") */
	sword sp = 0x1000 - 16;
	if (cpu->code16 && (sword)first + sp > 0xffff - 15)
		sp = (0xffff - 15) - (sword)first;      /* (IP wraps at 64 KB: never past it) */
	if (sp < 0 || (uword)(ip - first) > (uword)sp)
		return false;
	fc_fw.lo = first;
	fc_fw.span = sp;
	fc_fw.base = (uintptr_t)host - (intptr_t)(sword)first;  /* ("below 0": so on a 64-bit host too) */
	return true;
}

/* ---- hot code (with src/xjit): how often branch targets are reached
 * (fc_heat: a count and 8 bits of the address, by a hash of it), and the
 * translated code of the ones that got hot (fc_hott, exact) ---- */
#if XJIT_ENABLE
#ifndef XJ_HOT
#define XJ_HOT 16
#endif
#ifndef FC_HOT
#define FC_HOT (FC_SMALL ? 256u : 512u)
#endif
#define FC_HEAT 2048u
uint8_t fc_hot_runs = XJ_HOT;   /* (runs before a target is translated: ~C xjhot N~, 1..254; 0: never) */
struct fc_hot {
	uword lin, csb;
	uint16_t mode, pad;
	uint16_t *code;         /* (the translated entry; NULL: none) */
};
static struct fc_hot FC_DATA(hott) fc_hott[FC_HOT];
static uint16_t FC_DATA(heat) fc_heat[FC_HEAT];
#define FC_HOTI(lin) (((lin) ^ (lin) >> 7) & (FC_HOT - 1))
#define FC_HEATI(lin) (((lin) ^ (lin) >> 11) & (FC_HEAT - 1))
#define FC_HEATT(lin) (((lin) >> 11 ^ (lin) >> 19) << 8 & 0xff00u)
/* one more run of lin: true when it's hot (the count starts again) */
static inline __attribute__((always_inline)) bool fc_heat_run(uword lin)
{
#if XJ_AOT
	/* (the host runner's sidecars: every target, counted exactly by
	 * xj_hot_code; two that share a slot here would keep each other out) */
	(void)lin;
	return true;
#endif
	uint16_t *c = &fc_heat[FC_HEATI(lin)], t = FC_HEATT(lin);
	if ((*c & 0xff00u) != t) {
		*c = t | 1;
		return false;
	}
	if (++*c - t < fc_hot_runs)
		return false;
	*c = t;
	return true;
}
static inline uint16_t xj_mode(CPUI386 *cpu);
static uint16_t *xj_hot_code(CPUI386 *cpu, uint32_t lin, uint32_t csbase, uint16_t mode);
static int xj_go(CPUI386 *cpu, uint16_t *code, int *left);
uint32_t fc_stat_jit, fc_stat_jinsn;   /* (entries into translated code, the instructions run there) */
#endif
static int fc_depth;    /* (fc_exec's nesting: translated code's fallbacks run instructions in it) */

/* the variant in SRAM or not (cpui386_select_core) */
static void fc_select(bool on)
{
	fc_on = on;
#if XJIT_ENABLE
	if (on) {
		memset(fc_hott, 0, sizeof fc_hott);
		memset(fc_heat, 0, sizeof fc_heat);
	}
#endif
}

/* ---- the interpreter ---- */


#define R32(i) (cpu->gprx[i].r32)
#define R16(i) (cpu->gprx[i].r16)
#define R8(i) (((u8 *)&cpu->gprx[(i) & 3])[(i) >> 2])

/* one instruction in cpu_exec1's flash copy (the rare ones) */
static int FC_FUNC(fc_rare)(CPUI386 *cpu, uword ip)
{
	fc_stat_rare++;
#ifdef FC_RAREOPS
	{
		u8 b[2] = { 0, 0 };
		uword lin = cpu->seg[SEG_CS].base + ip;
		if (lin + 2 < (uword)cpu->phys_mem_size && !(cpu->cr0 & CR0_PG)) {
			int k = 0;
			while (k < 8 && (cpu->phys_mem[lin + k] == 0x66 || cpu->phys_mem[lin + k] == 0x67 ||
					 cpu->phys_mem[lin + k] == 0x26 || cpu->phys_mem[lin + k] == 0x2e ||
					 cpu->phys_mem[lin + k] == 0x36 || cpu->phys_mem[lin + k] == 0x3e ||
					 cpu->phys_mem[lin + k] == 0x64 || cpu->phys_mem[lin + k] == 0x65 ||
					 cpu->phys_mem[lin + k] == 0xf2 || cpu->phys_mem[lin + k] == 0xf3))
				k++;
			b[0] = cpu->phys_mem[lin + k];
			b[1] = cpu->phys_mem[lin + k + 1];
		}
		fc_stat_rop[b[0] == 0x0f ? 0x100 | b[1] : b[0]]++;
	}
#endif
	cpu->next_ip = ip;
	cpu->cycle--;           /* (cpu_exec1 counts it) */
	return cpu_exec1_cold(cpu, 1);
}

/* CF, inline for what sets it most (else get_CF) */
static inline __attribute__((always_inline)) int fc_cf(CPUI386 *cpu)
{
	if (!(cpu->cc.mask & CF))
		return !!(cpu->flags & CF);
	switch (cpu->cc.op) {
	case CC_ADD: return cpu->cc.dst < cpu->cc.src2;
	case CC_SUB: return cpu->cc.src1 < cpu->cc.src2;
	case CC_AND: case CC_OR: case CC_XOR: return 0;
	}
	return get_CF(cpu);
}

/* the 8 ALU operations on x, y at BIT bits, cpu_exec1's lazy flags; the
 * result (sign-extended) */
#define FC_ALU(BIT, OP, x, y) ({                                                \
	uword _x = (x), _y = (y), _r;                                           \
	switch (OP) {                                                           \
	case 0: case 5: case 7:                                                 \
		cpu->cc.src1 = sext##BIT(_x);                                   \
		cpu->cc.src2 = sext##BIT(_y);                                   \
		_r = cpu->cc.dst = sext##BIT((OP) == 0 ? _x + _y : _x - _y);     \
		cpu->cc.op = (OP) == 0 ? CC_ADD : CC_SUB;                       \
		break;                                                          \
	case 1: case 4: case 6:                                                 \
		_r = cpu->cc.dst = sext##BIT((OP) == 1 ? _x | _y : (OP) == 4 ? _x & _y : _x ^ _y); \
		cpu->cc.op = (OP) == 1 ? CC_OR : (OP) == 4 ? CC_AND : CC_XOR;   \
		break;                                                          \
	default: {                                                              \
		int _cf = fc_cf(cpu);                                           \
		cpu->cc.src1 = sext##BIT(_x);                                   \
		cpu->cc.src2 = sext##BIT(_y);                                   \
		if ((OP) == 2) {                                                \
			_r = cpu->cc.dst = sext##BIT(cpu->cc.src1 + cpu->cc.src2 + _cf); \
			cpu->cc.op = _cf ? CC_ADC : CC_ADD;                     \
		} else {                                                        \
			_r = cpu->cc.dst = sext##BIT(cpu->cc.src1 - cpu->cc.src2 - _cf); \
			cpu->cc.op = _cf ? CC_SBB : CC_SUB;                     \
		}                                                               \
		break;                                                          \
	}                                                                       \
	}                                                                       \
	cpu->cc.mask = CF | PF | AF | ZF | SF | OF;                             \
	_r;                                                                     \
})

/* ModRM with 16-bit addressing (mod != 3): the offset, the segment */
static inline __attribute__((always_inline))
const u8 *fc_ea16(CPUI386 *cpu, const u8 *p, u8 m, uword *off, int *seg)
{
	int mod = m >> 6, rm = m & 7;
	uword a;
	if (mod == 0 && rm == 6) {
		a = *(const fc_u16u *)p;
		p += 2;
		*seg = SEG_DS;
	} else {
		switch (rm) {
		case 0: a = R16(3) + R16(6); break;
		case 1: a = R16(3) + R16(7); break;
		case 2: a = R16(5) + R16(6); break;
		case 3: a = R16(5) + R16(7); break;
		case 4: a = R16(6); break;
		case 5: a = R16(7); break;
		case 6: a = R16(5); break;
		default: a = R16(3); break;
		}
		*seg = (rm == 2 || rm == 3 || rm == 6) ? SEG_SS : SEG_DS;
		if (mod == 1)
			a += (s8)*p++;
		else if (mod == 2) {
			a += *(const fc_u16u *)p;
			p += 2;
		}
	}
	*off = a & 0xffff;
	return p;
}

/* ModRM with 32-bit addressing (mod != 3) */
static FC_INL
const u8 *fc_ea32(CPUI386 *cpu, const u8 *p, u8 m, uword *off, int *seg)
{
	int mod = m >> 6, rm = m & 7;
	uword a;
	*seg = SEG_DS;
	if (rm == 4) {
		u8 sib = *p++;
		int base = sib & 7, index = sib >> 3 & 7, scale = sib >> 6;
		if (base == 5 && mod == 0) {
			a = *(const fc_u32u *)p;
			p += 4;
		} else {
			a = R32(base);
			if (base == 4 || base == 5)
				*seg = SEG_SS;
		}
		if (index != 4)
			a += R32(index) << scale;
	} else if (rm == 5 && mod == 0) {
		a = *(const fc_u32u *)p;
		p += 4;
	} else {
		a = R32(rm);
		if (rm == 5)
			*seg = SEG_SS;
	}
	if (mod == 1)
		a += (s8)*p++;
	else if (mod == 2) {
		a += *(const fc_u32u *)p;
		p += 4;
	}
	*off = a;
	return p;
}

#if FC_SMALL
/* (the board builds i386.c at -O3: 40 KB and a 1.1 KB frame; core 0's
 * stack is 2 KB) */
__attribute__((optimize("Os")))
#endif
static bool FC_FUNC(fc_run)(CPUI386 *cpu, int stepcount)
{
	struct fc_win w;
	uword ip;
	const u8 *pc, *plo;             /* the instruction; the window's first */
	uword span;                     /* (pc - plo <= span: 16 bytes there) */
	uintptr_t fb;                   /* host = fb + IP */
	bool code32;
	uword spm;
	int left = stepcount;           /* (instructions left: cpu->cycle gets the rest at the end) */
	const u8 *p;                    /* the decoder's */
	bool o32, a32;                  /* operand, address size: 32 bits */
	int ovr, rep;                   /* the segment override (-1), REP (1) REPNE (2) */
	u8 b;
	const void *const *T;           /* the table the next instruction is dispatched by */
	uword csb;                      /* CS's base */
#if XJIT_ENABLE
	uint16_t hmode;                 /* the mode, as the JIT keys its blocks (xj_mode) */
	struct fc_hot *hot = NULL;      /* (a branch's target that is hot, and its IP) */
	uword hot_ip = 0;
	bool hotok;
#endif

		static const void *const FC_DATA(tab) tab[256] = {
#define L(n) &&op_##n
			L(alu0), L(alu0), L(alu0), L(alu0), L(alu0), L(alu0), L(pushseg), L(popseg),
			L(alu1), L(alu1), L(alu1), L(alu1), L(alu1), L(alu1), L(pushseg), L(0f),
			L(alu2), L(alu2), L(alu2), L(alu2), L(alu2), L(alu2), L(pushseg), L(popseg),
			L(alu3), L(alu3), L(alu3), L(alu3), L(alu3), L(alu3), L(pushseg), L(popseg),
			L(alu4), L(alu4), L(alu4), L(alu4), L(alu4), L(alu4), L(pfx), L(rare),
			L(alu5), L(alu5), L(alu5), L(alu5), L(alu5), L(alu5), L(pfx), L(rare),
			L(alu6), L(alu6), L(alu6), L(alu6), L(alu6), L(alu6), L(pfx), L(rare),
			L(alu7), L(alu7), L(alu7), L(alu7), L(alu7), L(alu7), L(pfx), L(rare),
			L(inc), L(inc), L(inc), L(inc), L(inc), L(inc), L(inc), L(inc),
			L(dec), L(dec), L(dec), L(dec), L(dec), L(dec), L(dec), L(dec),
			L(push), L(push), L(push), L(push), L(push), L(push), L(push), L(push),
			L(pop), L(pop), L(pop), L(pop), L(pop), L(pop), L(pop), L(pop),
			L(pusha), L(popa), L(rare), L(rare), L(pfx), L(pfx), L(pfx), L(pfx),
			L(pushi), L(imul3), L(pushi), L(imul3), L(rare), L(rare), L(rare), L(rare),
			L(jcc), L(jcc), L(jcc), L(jcc), L(jcc), L(jcc), L(jcc), L(jcc),
			L(jcc), L(jcc), L(jcc), L(jcc), L(jcc), L(jcc), L(jcc), L(jcc),
			L(grp1), L(grp1), L(grp1), L(grp1), L(test), L(test), L(xchg), L(xchg),
			L(mov), L(mov), L(mov), L(mov), L(movsw), L(lea), L(movsw), L(popev),
			L(nop), L(xchga), L(xchga), L(xchga), L(xchga), L(xchga), L(xchga), L(xchga),
			L(cbw), L(cwd), L(callf), L(rare), L(pushf), L(popf), L(sahf), L(lahf),
			L(movmo), L(movmo), L(movmo), L(movmo), L(str), L(str), L(str), L(str),
			L(testi), L(testi), L(str), L(str), L(str), L(str), L(str), L(str),
			L(movri), L(movri), L(movri), L(movri), L(movri), L(movri), L(movri), L(movri),
			L(movri), L(movri), L(movri), L(movri), L(movri), L(movri), L(movri), L(movri),
			L(shift), L(shift), L(ret), L(ret), L(lxs), L(lxs), L(movi), L(movi),
			L(enter), L(leave), L(retf), L(retf), L(rare), L(rare), L(rare), L(rare),
			L(shift), L(shift), L(shift), L(shift), L(rare), L(rare), L(rare), L(xlat),
			L(rare), L(rare), L(rare), L(rare), L(rare), L(rare), L(rare), L(rare),
			L(loop), L(loop), L(loop), L(jcxz), L(in), L(in), L(out), L(out),
			L(call), L(jmp), L(jmpf), L(jmp), L(in), L(in), L(out), L(out),
			L(pfx), L(rare), L(pfx), L(pfx), L(hlt), L(cmc), L(grp3), L(grp3),
			L(clc), L(stc), L(cli), L(sti), L(cld), L(std), L(grp4), L(grp5),
#undef L
		};
		/* 16-bit code's: the hot instructions as they are without 66h,
		 * 67h, REP (f16_*: fcore_fast16.inc), the rest the general ones */
		static const void *FC_DATA(tab16) tab16[256];
		if (unlikely(!tab16[0])) {
			for (int k = 0; k < 256; k++)
				tab16[k] = tab[k];
#if FC_FAST16
#include "fcore/fcore_fast16_tab.inc"
#endif
		}

	if (fc_setjmp(fc_jb)) {
		/* a fault (fc_raise): the instruction and the count from the
		 * slow path that raised it (fc_sync) */
		cpu->ip = (uword)((uintptr_t)fc_cur - fc_fw.base) & (cpu->code16 ? 0xffff : 0xffffffffu);
		cpu->next_ip = cpu->ip;
		cpu->cycle += stepcount - fc_left;
		return false;
	}
	cpu->stop = false;
	bool slow;
	ip = cpu->next_ip;
reload:
	/* what the mode says, again after anything that may change it */
	fc_win_set(cpu, &w);
	code32 = !cpu->code16;
	spm = cpu->sp_mask;
	slow = cpu->flags & (TF | VM);  /* (single steps, V86: cpu_exec1's) */
newcs:
	if (!code32)
		ip &= 0xffff;
	csb = cpu->seg[SEG_CS].base;
#if XJIT_ENABLE
	hmode = xj_mode(cpu);
	hotok = !slow && fc_depth == 1 && fc_hot_runs;   /* (0: nothing translated) */
#endif
	if (slow || !fc_window(cpu, ip))
		goto rare_ip;
	fb = fc_fw.base;
	plo = (const u8 *)(fb + fc_fw.lo);
	span = fc_fw.span;
	pc = (const u8 *)(fb + ip);
	T = code32 ? tab : tab16;

	for (;;) {
top:
		if (unlikely((uintptr_t)(pc - plo) > span)) {
			/* (out of the window: the next page, or the instruction
			 * isn't in plain memory: cpu_exec1's) */
			ip = (uword)((uintptr_t)pc - fb) & (code32 ? 0xffffffffu : 0xffff);
			if (left <= 0)
				goto out_ip;
			if (!fc_window(cpu, ip))
				goto rare_ip;
			fb = fc_fw.base;
			plo = (const u8 *)(fb + fc_fw.lo);
			span = fc_fw.span;
			pc = (const u8 *)(fb + ip);
		}
		if (left <= 0)
			break;
		left--;
		if (0) {
rare:
			/* (a rare instruction: cpu_exec1, from its first byte) */
			ip = (uword)((uintptr_t)pc - fb);
			left++;
rare_ip:
			if (left <= 0)
				goto out_ip;
			left--;
			cpu->cycle += stepcount - left;
			stepcount = left;
			cpu->ip = ip;
			fc_fw.base = (uintptr_t)-1;     /* (no window for a fault in it: fc_rare sets cpu->ip) */
			if (!fc_rare(cpu, ip))
				return false;
			if (cpu->halt || cpu->stop || (cpu->intr && (cpu->flags & IF)))
				return true;
			ip = cpu->next_ip;
			goto reload;
		}
		p = pc;
		o32 = a32 = code32;
		ovr = -1;
		rep = 0;
#ifdef FC_OPHIST
		{
			/* (tools/cpubench: what the loop runs, by opcode after its prefixes) */
			const u8 *q = p;
			while (q - p < 8 && (*q == 0x66 || *q == 0x67 || *q == 0x26 || *q == 0x2e || *q == 0x36 ||
					     *q == 0x3e || *q == 0x64 || *q == 0x65 || *q == 0xf2 || *q == 0xf3))
				q++;
			fc_ophist[*q == 0x0f ? 0x100 | q[1] : *q]++;
		}
#endif
#define NEXT_IP() (pc = p)
/* the next instruction's IP (after NEXT_IP), an IP's instruction */
#define IPN() ((uword)((uintptr_t)pc - fb))
#if XJIT_ENABLE
/* a taken branch to host address ptr: hot code there runs translated (jit) */
#define FC_HOTCHK(ptr) do {                                                     \
	if (likely(hotok)) {                                                    \
		uword _ip = (uword)((uintptr_t)(ptr) - fb), _lin = csb + _ip;  \
		struct fc_hot *_h = &fc_hott[FC_HOTI(_lin)];                    \
		hot = _h;                                                       \
		hot_ip = _ip;                                                   \
		if (_h->lin == _lin && _h->csb == csb && _h->mode == hmode && _h->code) \
			goto jit;                                               \
		if (unlikely(fc_heat_run(_lin)))                                \
			goto jit_hot;                                           \
	}                                                                       \
} while (0)
#else
#define FC_HOTCHK(ptr) ((void)0)
#endif
#define GOIP(v) do { pc = (const u8 *)(fb + (v)); FC_HOTCHK(pc); } while (0)
#define LD8(s, o) fc_ld8(cpu, &w, s, o, pc, left)
#define LD16(s, o) fc_ld16(cpu, &w, s, o, pc, left)
#define LD32(s, o) fc_ld32(cpu, &w, s, o, pc, left)
#define ST8(s, o, v) fc_st8(cpu, &w, s, o, v, pc, left)
#define ST16(s, o, v) fc_st16(cpu, &w, s, o, v, pc, left)
#define ST32(s, o, v) fc_st32(cpu, &w, s, o, v, pc, left)
#define RMW(s, o, n) fc_rmw(cpu, &w, s, o, n, pc, left)
#define EA() ({                                                                 \
		if (a32) p = fc_ea32(cpu, p, m, &off, &sg);                     \
		else p = fc_ea16(cpu, p, m, &off, &sg);                         \
		if (ovr >= 0) sg = ovr; })
#define IMM8() (*p++)
#define IMM16() ({ uword _v = *(const fc_u16u *)p; p += 2; _v; })
#define IMM32() ({ uword _v = *(const fc_u32u *)p; p += 4; _v; })
#define IMMV() (o32 ? IMM32() : IMM16())
#define SPADJ(d) (R32(4) = (R32(4) & ~spm) | ((R32(4) + (d)) & spm))


		b = *p++;
		goto *T[b];
	dispatch:
		goto *tab[b];

	op_pfx:
		if (p - pc > 12)
			goto rare;      /* (more prefixes than any instruction needs) */
		switch (b) {
		case 0x26: ovr = SEG_ES; break;
		case 0x2e: ovr = SEG_CS; break;
		case 0x36: ovr = SEG_SS; break;
		case 0x3e: ovr = SEG_DS; break;
		case 0x64: ovr = SEG_FS; break;
		case 0x65: ovr = SEG_GS; break;
		case 0x66: o32 = !code32; break;
		case 0x67: a32 = !code32; break;
		case 0xf3: rep = 1; break;
		case 0xf2: rep = 2; break;
		default: break;         /* (F0, LOCK) */
		}
		b = *p++;
		goto dispatch;

	op_rare:
		goto rare;

	/* ---- the ALU: 00-3D, ADD OR ADC SBB AND SUB XOR CMP (a copy for
	 * each, its op a constant) */
#define FC_ALU_OP(OPN)                                                          \
	op_alu##OPN: {                                                          \
		const int op = OPN;                                             \
		int form = b & 7;                                               \
		FC_ALU_BODY                                                     \
	}
#define FC_ALU_BODY { \
		if (form >= 4) {        /* AL/eAX, immediate */ \
			if (form == 4) { \
				uword r = FC_ALU(8, op, R8(0), IMM8()); \
				if (op != 7) R8(0) = r; \
			} else if (o32) { \
				uword r = FC_ALU(32, op, R32(0), IMM32()); \
				if (op != 7) R32(0) = r; \
			} else { \
				uword r = FC_ALU(16, op, R16(0), IMM16()); \
				if (op != 7) R16(0) = r; \
			} \
			NEXT_IP(); \
			continue; \
		} \
		u8 m = *p++; \
		int reg = m >> 3 & 7; \
		bool byte = !(form & 1), tog = form & 2;      /* (tog: G is the destination) */ \
		if ((m >> 6) == 3) { \
			int rm = m & 7; \
			if (byte) { \
				uword r = tog ? FC_ALU(8, op, R8(reg), R8(rm)) : FC_ALU(8, op, R8(rm), R8(reg)); \
				if (op != 7) { if (tog) R8(reg) = r; else R8(rm) = r; } \
			} else if (o32) { \
				uword r = tog ? FC_ALU(32, op, R32(reg), R32(rm)) : FC_ALU(32, op, R32(rm), R32(reg)); \
				if (op != 7) { if (tog) R32(reg) = r; else R32(rm) = r; } \
			} else { \
				uword r = tog ? FC_ALU(16, op, R16(reg), R16(rm)) : FC_ALU(16, op, R16(rm), R16(reg)); \
				if (op != 7) { if (tog) R16(reg) = r; else R16(rm) = r; } \
			} \
			NEXT_IP(); \
			continue; \
		} \
		uword off; \
		int sg; \
		EA(); \
		if (tog) {              /* G = G op [E] */ \
			if (byte) { \
				uword r = FC_ALU(8, op, R8(reg), LD8(sg, off)); \
				if (op != 7) R8(reg) = r; \
			} else if (o32) { \
				uword r = FC_ALU(32, op, R32(reg), LD32(sg, off)); \
				if (op != 7) R32(reg) = r; \
			} else { \
				uword r = FC_ALU(16, op, R16(reg), LD16(sg, off)); \
				if (op != 7) R16(reg) = r; \
			} \
		} else if (op == 7) {   /* CMP [E], G */ \
			if (byte) FC_ALU(8, op, LD8(sg, off), R8(reg)); \
			else if (o32) FC_ALU(32, op, LD32(sg, off), R32(reg)); \
			else FC_ALU(16, op, LD16(sg, off), R16(reg)); \
		} else {                /* [E] = [E] op G */ \
			int n = byte ? 1 : o32 ? 4 : 2; \
			u8 *h = RMW(sg, off, n); \
			uword x = h ? (n == 1 ? *h : n == 2 ? *(fc_u16u *)h : *(fc_u32u *)h) \
				    : (n == 1 ? LD8(sg, off) : n == 2 ? LD16(sg, off) : LD32(sg, off)); \
			uword r = n == 1 ? FC_ALU(8, op, x, R8(reg)) : n == 2 ? FC_ALU(16, op, x, R16(reg)) : FC_ALU(32, op, x, R32(reg)); \
			if (h) { \
				if (n == 1) *h = r; else if (n == 2) *(fc_u16u *)h = r; else *(fc_u32u *)h = r; \
			} else { \
				if (n == 1) ST8(sg, off, r); \
				else if (n == 2) ST16(sg, off, r); \
				else ST32(sg, off, r); \
			} \
		} \
		NEXT_IP(); \
		continue; \
	 \
}
	FC_ALU_OP(0) FC_ALU_OP(1) FC_ALU_OP(2) FC_ALU_OP(3) FC_ALU_OP(4) FC_ALU_OP(5) FC_ALU_OP(6) FC_ALU_OP(7)
#undef FC_ALU_OP
#undef FC_ALU_BODY

	op_grp1: {                      /* 80 81 82 83: [E] op immediate */
		u8 m = *p++;
		int op = m >> 3 & 7, n = !(b & 1) ? 1 : o32 ? 4 : 2;
		uword off = 0;
		int sg = 0;
		if ((m >> 6) != 3)
			EA();
		uword imm = b == 0x81 ? IMMV() : b == 0x83 ? (uword)(sword)(s8)IMM8() : IMM8();
		if ((m >> 6) == 3) {
			int rm = m & 7;
			if (n == 1) { uword r = FC_ALU(8, op, R8(rm), imm); if (op != 7) R8(rm) = r; }
			else if (n == 4) { uword r = FC_ALU(32, op, R32(rm), imm); if (op != 7) R32(rm) = r; }
			else { uword r = FC_ALU(16, op, R16(rm), imm); if (op != 7) R16(rm) = r; }
		} else if (op == 7) {
			if (n == 1) FC_ALU(8, op, LD8(sg, off), imm);
			else if (n == 4) FC_ALU(32, op, LD32(sg, off), imm);
			else FC_ALU(16, op, LD16(sg, off), imm);
		} else {
			u8 *h = RMW(sg, off, n);
			uword x = h ? (n == 1 ? *h : n == 2 ? *(fc_u16u *)h : *(fc_u32u *)h)
				    : (n == 1 ? LD8(sg, off) : n == 2 ? LD16(sg, off) : LD32(sg, off));
			uword r = n == 1 ? FC_ALU(8, op, x, imm) : n == 2 ? FC_ALU(16, op, x, imm) : FC_ALU(32, op, x, imm);
			if (h) {
				if (n == 1) *h = r; else if (n == 2) *(fc_u16u *)h = r; else *(fc_u32u *)h = r;
			} else {
				if (n == 1) ST8(sg, off, r);
				else if (n == 2) ST16(sg, off, r);
				else ST32(sg, off, r);
			}
		}
		NEXT_IP();
		continue;
	}

	op_test: {                      /* 84 85 */
		u8 m = *p++;
		int reg = m >> 3 & 7;
		uword x;
		if ((m >> 6) == 3)
			x = b == 0x84 ? R8(m & 7) : o32 ? R32(m & 7) : R16(m & 7);
		else {
			uword off;
			int sg;
			EA();
			x = b == 0x84 ? LD8(sg, off) : o32 ? LD32(sg, off) : LD16(sg, off);
		}
		if (b == 0x84) FC_ALU(8, 4, x, R8(reg));
		else if (o32) FC_ALU(32, 4, x, R32(reg));
		else FC_ALU(16, 4, x, R16(reg));
		NEXT_IP();
		continue;
	}
	op_testi:                       /* A8 A9 */
		if (b == 0xa8) FC_ALU(8, 4, R8(0), IMM8());
		else if (o32) FC_ALU(32, 4, R32(0), IMM32());
		else FC_ALU(16, 4, R16(0), IMM16());
		NEXT_IP();
		continue;

	/* ---- INC DEC */
#define FC_INCDEC(BIT, x, DEC) ({                                               \
	int _cf = fc_cf(cpu);                                                   \
	uword _r = cpu->cc.dst = sext##BIT(sext##BIT(x) + ((DEC) ? -1 : 1));      \
	cpu->cc.op = (DEC) ? CC_DEC##BIT : CC_INC##BIT;                         \
	SET_BIT(cpu->flags, _cf, CF);                                           \
	cpu->cc.mask = PF | AF | ZF | SF | OF;                                  \
	_r; })
	op_inc:
		if (o32) R32(b & 7) = FC_INCDEC(32, R32(b & 7), false);
		else R16(b & 7) = FC_INCDEC(16, R16(b & 7), false);
		NEXT_IP();
		continue;
	op_dec:
		if (o32) R32(b & 7) = FC_INCDEC(32, R32(b & 7), true);
		else R16(b & 7) = FC_INCDEC(16, R16(b & 7), true);
		NEXT_IP();
		continue;

	/* ---- the stack */
#define PUSHV(v) do {                                                           \
		uword _sp = R32(4), _v = (v);                                   \
		if (o32) {                                                      \
			ST32(SEG_SS, (_sp - 4) & spm, _v);           \
			R32(4) = (_sp & ~spm) | ((_sp - 4) & spm);                \
		} else {                                                        \
			ST16(SEG_SS, (_sp - 2) & spm, _v);           \
			R32(4) = (_sp & ~spm) | ((_sp - 2) & spm);                \
		}                                                               \
	} while (0)
#define POPV() ({                                                               \
		uword _sp = R32(4), _v;                                         \
		if (o32) {                                                      \
			_v = LD32(SEG_SS, _sp & spm);                \
			R32(4) = (_sp & ~spm) | ((_sp + 4) & spm);                \
		} else {                                                        \
			_v = LD16(SEG_SS, _sp & spm);                \
			R32(4) = (_sp & ~spm) | ((_sp + 2) & spm);                \
		}                                                               \
		_v; })
	op_push:
		PUSHV(R32(b & 7));
		NEXT_IP();
		continue;
	op_pop: {
		uword v = POPV();
		if (o32) R32(b & 7) = v; else R16(b & 7) = v;
		NEXT_IP();
		continue;
	}
	op_pushi:                       /* 68 6A */
		PUSHV(b == 0x6a ? (uword)(sword)(s8)IMM8() : IMMV());
		NEXT_IP();
		continue;
	op_pushseg:                     /* 06 0E 16 1E */
		PUSHV(cpu->seg[b >> 3].sel);
		NEXT_IP();
		continue;
	op_popseg:                      /* 07 17 1F: real mode, not SS */
		if ((cpu->cr0 & 1) || b == 0x17)
			goto rare;
		{
			uword v = POPV();
			int s = b >> 3;
			cpu->seg[s].sel = v & 0xffff;
			cpu->seg[s].base = (v & 0xffff) << 4;
			cpu->seg[s].limit = 0xffff;
			cpu->seg[s].flags = 0;
		}
		NEXT_IP();
		continue;
	op_pusha: {
		uword sp = R32(4);
		int n = o32 ? 4 : 2;
		/* (cpu_exec1 checks all eight before it stores any) */
		for (int k = 1; k <= 8; k++) {
			uword lin = cpu->seg[SEG_SS].base + ((sp - n * k) & spm);
			if (!((w.segok >> SEG_SS & 1) && fc_host(cpu, &w, lin, n, true)))
				{ fc_sync(pc, left); fc_wcheck_slow(cpu, SEG_SS, lin, n); }
		}
		for (int k = 0; k < 8; k++) {
			uword v = k == 4 ? sp : R32(k);
			if (o32) ST32(SEG_SS, (sp - 4 * (k + 1)) & spm, v);
			else ST16(SEG_SS, (sp - 2 * (k + 1)) & spm, v);
		}
		R32(4) = (sp & ~spm) | ((sp - n * 8) & spm);
		NEXT_IP();
		continue;
	}
	op_popa: {
		uword sp = R32(4), v[8];
		int n = o32 ? 4 : 2;
		for (int k = 0; k < 8; k++)
			if (k != 3)
				v[k] = o32 ? LD32(SEG_SS, (sp + n * k) & spm)
					   : LD16(SEG_SS, (sp + n * k) & spm);
		for (int k = 0; k < 8; k++)
			if (k != 3) {
				if (o32) R32(7 - k) = v[k]; else R16(7 - k) = v[k];
			}
		R32(4) = (sp & ~spm) | ((sp + n * 8) & spm);
		NEXT_IP();
		continue;
	}
	op_popev: {                     /* 8F /0: POP into memory or a register */
		u8 m = *p++;
		if ((m >> 3 & 7) || (m >> 6) != 3)
			goto rare;      /* (memory: the stack pointer's order is cpu_exec1's) */
		uword v = POPV();
		if (o32) R32(m & 7) = v; else R16(m & 7) = v;
		NEXT_IP();
		continue;
	}
	op_enter: {                     /* C8 n, 0 */
		uword n = IMM16();
		u8 level = IMM8();
		if (level % 32)
			goto rare;
		uword sp = R32(4);
		if (o32) {
			ST32(SEG_SS, (sp - 4) & spm, R32(5));
			R32(4) = (sp & ~spm) | ((sp - 4 - n) & spm);
			R32(5) = (sp - 4) & spm;
		} else {
			ST16(SEG_SS, (sp - 2) & spm, R16(5));
			R32(4) = (sp & ~spm) | ((sp - 2 - n) & spm);
			R16(5) = (sp - 2) & spm;
		}
		NEXT_IP();
		continue;
	}
	op_leave: {
		uword sp = R32(5);
		if (o32) {
			uword v = LD32(SEG_SS, sp & spm);
			R32(4) = (R32(4) & ~spm) | ((sp + 4) & spm);
			R32(5) = v;
		} else {
			uword v = LD16(SEG_SS, sp & spm);
			R32(4) = (R32(4) & ~spm) | ((sp + 2) & spm);
			R16(5) = v;
		}
		NEXT_IP();
		continue;
	}

	/* ---- moves */
	op_mov: {                       /* 88 89 8A 8B */
		u8 m = *p++;
		int reg = m >> 3 & 7;
		bool byte = !(b & 1), tog = b & 2;
		if ((m >> 6) == 3) {
			int rm = m & 7;
			int d = tog ? reg : rm, s = tog ? rm : reg;
			if (byte) R8(d) = R8(s);
			else if (o32) R32(d) = R32(s);
			else R16(d) = R16(s);
		} else {
			uword off;
			int sg;
			EA();
			if (tog) {
				if (byte) R8(reg) = LD8(sg, off);
				else if (o32) R32(reg) = LD32(sg, off);
				else R16(reg) = LD16(sg, off);
			} else {
				if (byte) ST8(sg, off, R8(reg));
				else if (o32) ST32(sg, off, R32(reg));
				else ST16(sg, off, R16(reg));
			}
		}
		NEXT_IP();
		continue;
	}
	op_movi: {                      /* C6 C7 /0 */
		u8 m = *p++;
		if (m >> 3 & 7)
			goto rare;
		if ((m >> 6) == 3) {
			if (b == 0xc6) R8(m & 7) = IMM8();
			else if (o32) R32(m & 7) = IMM32();
			else R16(m & 7) = IMM16();
		} else {
			uword off;
			int sg;
			EA();
			if (b == 0xc6) ST8(sg, off, IMM8());
			else if (o32) ST32(sg, off, IMM32());
			else ST16(sg, off, IMM16());
		}
		NEXT_IP();
		continue;
	}
	op_movri:                       /* B0-BF */
		if (b < 0xb8) R8(b & 7) = IMM8();
		else if (o32) R32(b & 7) = IMM32();
		else R16(b & 7) = IMM16();
		NEXT_IP();
		continue;
	op_movmo: {                     /* A0-A3: moffs */
		uword off = a32 ? IMM32() : IMM16();
		int sg = ovr >= 0 ? ovr : SEG_DS;
		switch (b) {
		case 0xa0: R8(0) = LD8(sg, off); break;
		case 0xa1: if (o32) R32(0) = LD32(sg, off); else R16(0) = LD16(sg, off); break;
		case 0xa2: ST8(sg, off, R8(0)); break;
		default: if (o32) ST32(sg, off, R32(0)); else ST16(sg, off, R16(0)); break;
		}
		NEXT_IP();
		continue;
	}
	op_movsw: {                     /* 8C: Ew = Sw; 8E: Sw = Ew (real mode, not CS SS) */
		u8 m = *p++;
		int reg = m >> 3 & 7;
		if (b == 0x8c) {
			if (reg > 5)
				goto rare;
			uword v = cpu->seg[reg].sel;
			if ((m >> 6) == 3) {
				if (o32) R32(m & 7) = v; else R16(m & 7) = v;
			} else {
				uword off;
				int sg;
				EA();
				ST16(sg, off, v);
			}
		} else {
			if ((cpu->cr0 & 1) || reg == SEG_CS || reg == SEG_SS || reg > 5)
				goto rare;
			uword v;
			if ((m >> 6) == 3)
				v = R16(m & 7);
			else {
				uword off;
				int sg;
				EA();
				v = LD16(sg, off);
			}
			cpu->seg[reg].sel = v;
			cpu->seg[reg].base = v << 4;
			cpu->seg[reg].limit = 0xffff;
			cpu->seg[reg].flags = 0;
		}
		NEXT_IP();
		continue;
	}
	op_lea: {
		u8 m = *p++;
		if ((m >> 6) == 3)
			goto rare;
		uword off;
		int sg;
		EA();
		(void)sg;
		if (o32) R32(m >> 3 & 7) = off; else R16(m >> 3 & 7) = off;
		NEXT_IP();
		continue;
	}
	op_lxs: {                       /* C4 C5: LES LDS, real mode */
		u8 m = *p++;
		if ((cpu->cr0 & 1) || (m >> 6) == 3)
			goto rare;
		uword off;
		int sg;
		EA();
		if (!a32)
			off &= 0xffff;
		uword r = o32 ? LD32(sg, off) : LD16(sg, off);
		uword s = LD16(sg, off + (o32 ? 4 : 2));
		int seg = b == 0xc4 ? SEG_ES : SEG_DS;
		cpu->seg[seg].sel = s;
		cpu->seg[seg].base = s << 4;
		cpu->seg[seg].limit = 0xffff;
		cpu->seg[seg].flags = 0;
		if (o32) R32(m >> 3 & 7) = r; else R16(m >> 3 & 7) = r;
		NEXT_IP();
		continue;
	}
	op_xchg: {                      /* 86 87 */
		u8 m = *p++;
		int reg = m >> 3 & 7, n = b == 0x86 ? 1 : o32 ? 4 : 2;
		if ((m >> 6) == 3) {
			int rm = m & 7;
			if (n == 1) { u8 t = R8(rm); R8(rm) = R8(reg); R8(reg) = t; }
			else if (n == 4) { u32 t = R32(rm); R32(rm) = R32(reg); R32(reg) = t; }
			else { u16 t = R16(rm); R16(rm) = R16(reg); R16(reg) = t; }
		} else {
			uword off;
			int sg;
			EA();
			u8 *h = RMW(sg, off, n);
			uword x = n == 1 ? (h ? *h : LD8(sg, off)) :
				  n == 2 ? (h ? *(fc_u16u *)h : LD16(sg, off)) :
					   (h ? *(fc_u32u *)h : LD32(sg, off));
			if (n == 1) { if (h) *h = R8(reg); else ST8(sg, off, R8(reg)); R8(reg) = x; }
			else if (n == 2) { if (h) *(fc_u16u *)h = R16(reg); else ST16(sg, off, R16(reg)); R16(reg) = x; }
			else { if (h) *(fc_u32u *)h = R32(reg); else ST32(sg, off, R32(reg)); R32(reg) = x; }
		}
		NEXT_IP();
		continue;
	}
	op_nop:
		if (rep == 1 || rep == 0) {
			NEXT_IP();
			continue;
		}
		goto rare;
	op_xchga:
		if (o32) { u32 t = R32(0); R32(0) = R32(b & 7); R32(b & 7) = t; }
		else { u16 t = R16(0); R16(0) = R16(b & 7); R16(b & 7) = t; }
		NEXT_IP();
		continue;
	op_cbw:
		if (o32) R32(0) = sext16(R16(0)); else R16(0) = sext8(R8(0));
		NEXT_IP();
		continue;
	op_cwd:
		if (o32) R32(2) = (sword)R32(0) >> 31; else R16(2) = (s16)R16(0) >> 15;
		NEXT_IP();
		continue;
	op_xlat: {
		int sg = ovr >= 0 ? ovr : SEG_DS;
		uword off = a32 ? R32(3) + R8(0) : (R16(3) + R8(0)) & 0xffff;
		R8(0) = LD8(sg, off);
		NEXT_IP();
		continue;
	}

	/* ---- flags */
	op_pushf:
		if (cpu->flags & VM)
			goto rare;
		{
			uword sp = R32(4);
			int n = o32 ? 4 : 2;
			uword lin = cpu->seg[SEG_SS].base + ((sp - n) & spm);
			if (!((w.segok >> SEG_SS & 1) && fc_host(cpu, &w, lin, n, true)))
				{ fc_sync(pc, left); fc_wcheck_slow(cpu, SEG_SS, lin, n); }
			refresh_flags(cpu);
			cpu->cc.mask = 0;
			if (o32) ST32(SEG_SS, (sp - 4) & spm, cpu->flags & ~(RF | VM));
			else ST16(SEG_SS, (sp - 2) & spm, cpu->flags);
			R32(4) = (sp & ~spm) | ((sp - n) & spm);
		}
		NEXT_IP();
		continue;
	op_popf:
		if (cpu->cr0 & 1)
			goto rare;
		{
			uword v = POPV();
			if (o32) cpu->flags = (cpu->flags & VM) | (v & ~VM);
			else cpu->flags = (cpu->flags & (0xffff0000 | VM)) | (v & ~VM);
			cpu->flags &= EFLAGS_MASK;
			cpu->flags |= 0x2;
			cpu->cc.mask = 0;
		}
		NEXT_IP();
		if (cpu->intr && (cpu->flags & IF))
			goto out;
		if (cpu->flags & TF) {
			ip = IPN();
			cpu->cycle += stepcount - left;
			stepcount = left;
			goto reload;
		}
		continue;
	op_sahf:
		cpu->cc.mask &= OF;
		cpu->flags = (cpu->flags & (wordmask ^ 0xff)) | R8(4);
		cpu->flags &= EFLAGS_MASK;
		cpu->flags |= 0x2;
		NEXT_IP();
		continue;
	op_lahf:
		refresh_flags(cpu);
		cpu->cc.mask = 0;
		R8(4) = cpu->flags;
		NEXT_IP();
		continue;
	op_cmc: {
		int cf = get_CF(cpu);
		cpu->cc.mask &= ~CF;
		SET_BIT(cpu->flags, !cf, CF);
		NEXT_IP();
		continue;
	}
	op_clc:
		cpu->cc.mask &= ~CF;
		cpu->flags &= ~CF;
		NEXT_IP();
		continue;
	op_stc:
		cpu->cc.mask &= ~CF;
		cpu->flags |= CF;
		NEXT_IP();
		continue;
	op_cld:
		cpu->flags &= ~DF;
		NEXT_IP();
		continue;
	op_std:
		cpu->flags |= DF;
		NEXT_IP();
		continue;
	op_cli:
		if (cpu->cr0 & 1)
			goto rare;
		cpu->flags &= ~IF;
		NEXT_IP();
		continue;
	op_sti:
		if (cpu->cr0 & 1)
			goto rare;
		cpu->flags |= IF;
		/* (interrupts after the next instruction: it runs, then out) */
		if (cpu->intr || left < 1)
			left = 1;
		NEXT_IP();
		continue;
	op_hlt:
		if (cpu->cpl != 0)
			goto rare;
		NEXT_IP();
		cpu->halt = true;
		goto out;

	/* ---- transfers */
	op_jcc: {
		s8 d = IMM8();
		NEXT_IP();
		if (fc_cond(cpu, b & 15))
			GOIP((IPN() + d) & (o32 ? 0xffffffffu : 0xffff));
		continue;
	}
	op_jmp: {                       /* E9 EB */
		uword d = b == 0xeb ? (uword)(sword)(s8)IMM8() : o32 ? IMM32() : (uword)(sword)(s16)IMM16();
		NEXT_IP();
		GOIP((IPN() + d) & (o32 ? 0xffffffffu : 0xffff));
		continue;
	}
	op_call: {                      /* E8 */
		uword d = o32 ? IMM32() : (uword)(sword)(s16)IMM16();
		NEXT_IP();
		PUSHV(IPN());
		GOIP((IPN() + d) & (o32 ? 0xffffffffu : 0xffff));
		continue;
	}
	op_ret: {                       /* C2 C3 */
		uword n = b == 0xc2 ? IMM16() : 0;
		uword v = POPV();
		SPADJ(n);
		GOIP(o32 ? v : v & 0xffff);
		continue;
	}
	op_loop: {                      /* E0 E1 E2 */
		s8 d = IMM8();
		NEXT_IP();
		uword cx;
		if (a32) cx = --R32(1); else cx = --R16(1);
		bool go = cx != 0;
		if (b == 0xe1) go = go && get_ZF(cpu);
		else if (b == 0xe0) go = go && !get_ZF(cpu);
		if (go)
			GOIP((IPN() + d) & (o32 ? 0xffffffffu : 0xffff));
		continue;
	}
	op_jcxz: {
		s8 d = IMM8();
		NEXT_IP();
		if ((a32 ? R32(1) : R16(1)) == 0)
			GOIP((IPN() + d) & (o32 ? 0xffffffffu : 0xffff));
		continue;
	}
	op_callf:                       /* 9A: real mode */
		if ((cpu->cr0 & 1) || o32)
			goto rare;
		{
			uword off = IMM16(), sel = IMM16();
			NEXT_IP();
			uword sp = R32(4);
			ST16(SEG_SS, (sp - 2) & spm, cpu->seg[SEG_CS].sel);
			ST16(SEG_SS, (sp - 4) & spm, IPN());
			R32(4) = (sp & ~spm) | ((sp - 4) & spm);
			cpu->seg[SEG_CS].sel = sel;
			cpu->seg[SEG_CS].base = sel << 4;
			cpu->seg[SEG_CS].limit = 0xffff;
			cpu->seg[SEG_CS].flags = 0;
			ip = off;
			goto newcs;
		}
		continue;
	op_jmpf:                        /* EA: real mode */
		if ((cpu->cr0 & 1) || o32)
			goto rare;
		{
			uword off = IMM16(), sel = IMM16();
			cpu->seg[SEG_CS].sel = sel;
			cpu->seg[SEG_CS].base = sel << 4;
			cpu->seg[SEG_CS].limit = 0xffff;
			cpu->seg[SEG_CS].flags = 0;
			ip = off;
			goto newcs;
		}
		continue;
	op_retf:                        /* CA CB: real mode */
		if ((cpu->cr0 & 1) || o32)
			goto rare;
		{
			uword n = b == 0xca ? IMM16() : 0;
			uword sp = R32(4);
			uword nip = LD16(SEG_SS, sp & spm);
			uword sel = LD16(SEG_SS, (sp + 2) & spm);
			R32(4) = (sp & ~spm) | ((sp + 4 + n) & spm);
			cpu->seg[SEG_CS].sel = sel;
			cpu->seg[SEG_CS].base = sel << 4;
			cpu->seg[SEG_CS].limit = 0xffff;
			cpu->seg[SEG_CS].flags = 0;
			ip = nip;
			goto newcs;
		}
		continue;

	/* ---- shifts and rotates: cpu_exec1's macros on a value */
	op_shift: {                     /* C0 C1 D0 D1 D2 D3 */
		u8 m = *p++;
		int op = m >> 3 & 7, n = !(b & 1) ? 1 : o32 ? 4 : 2;
		uword off = 0;
		int sg = 0;
		u8 *h = NULL;
		bool mem = (m >> 6) != 3;
		if (mem)
			EA();
		uword cnt = b <= 0xc1 ? IMM8() : b <= 0xd1 ? 1 : R8(1);
		if (op == 6)
			goto rare;      /* (SAL's undocumented twin: cpu_exec1's #UD or not) */
		uword xv;
		if (mem) {
			h = RMW(sg, off, n);
			xv = n == 1 ? (h ? *h : LD8(sg, off)) :
			    n == 2 ? (h ? *(fc_u16u *)h : LD16(sg, off)) :
				     (h ? *(fc_u32u *)h : LD32(sg, off));
		} else
			xv = n == 1 ? R8(m & 7) : n == 2 ? R16(m & 7) : R32(m & 7);
		uword rv = xv;
		bool wrv = false;
#define SV(a, v) (rv = (v), wrv = true)
#define LV(a) (xv)
#define LC(c) (cnt)
		switch (op) {
		case 0: if (n == 1) { ROLb(0, cnt, LV, SV, LC, 0) } else if (n == 2) { ROLw(0, cnt, LV, SV, LC, 0) } else { ROLd(0, cnt, LV, SV, LC, 0) } break;
		case 1: if (n == 1) { RORb(0, cnt, LV, SV, LC, 0) } else if (n == 2) { RORw(0, cnt, LV, SV, LC, 0) } else { RORd(0, cnt, LV, SV, LC, 0) } break;
		case 2: if (n == 1) { RCLb(0, cnt, LV, SV, LC, 0) } else if (n == 2) { RCLw(0, cnt, LV, SV, LC, 0) } else { RCLd(0, cnt, LV, SV, LC, 0) } break;
		case 3: if (n == 1) { RCRb(0, cnt, LV, SV, LC, 0) } else if (n == 2) { RCRw(0, cnt, LV, SV, LC, 0) } else { RCRd(0, cnt, LV, SV, LC, 0) } break;
		case 4: if (n == 1) { SHLb(0, cnt, LV, SV, LC, 0) } else if (n == 2) { SHLw(0, cnt, LV, SV, LC, 0) } else { SHLd(0, cnt, LV, SV, LC, 0) } break;
		case 5: if (n == 1) { SHRb(0, cnt, LV, SV, LC, 0) } else if (n == 2) { SHRw(0, cnt, LV, SV, LC, 0) } else { SHRd(0, cnt, LV, SV, LC, 0) } break;
		default: if (n == 1) { SARb(0, cnt, LV, SV, LC, 0) } else if (n == 2) { SARw(0, cnt, LV, SV, LC, 0) } else { SARd(0, cnt, LV, SV, LC, 0) } break;
		}
#undef SV
#undef LV
#undef LC
		if (wrv) {
			if (mem) {
				if (h) {
					if (n == 1) *h = rv; else if (n == 2) *(fc_u16u *)h = rv; else *(fc_u32u *)h = rv;
				} else {
					if (n == 1) ST8(sg, off, rv);
					else if (n == 2) ST16(sg, off, rv);
					else ST32(sg, off, rv);
				}
			} else if (n == 1) R8(m & 7) = rv;
			else if (n == 2) R16(m & 7) = rv;
			else R32(m & 7) = rv;
		}
		NEXT_IP();
		continue;
	}

	/* ---- group 3: TEST NOT NEG MUL IMUL DIV IDIV */
	op_grp3: {
		u8 m = *p++;
		int op = m >> 3 & 7, n = b == 0xf6 ? 1 : o32 ? 4 : 2;
		uword off = 0;
		int sg = 0;
		bool mem = (m >> 6) != 3;
		if (mem)
			EA();
		uword imm = 0;
		if (op < 2)
			imm = n == 1 ? IMM8() : n == 2 ? IMM16() : IMM32();
		u8 *h = NULL;
		uword xv;
		if (mem) {
			if (op == 2 || op == 3)
				h = RMW(sg, off, n);
			xv = n == 1 ? (h ? *h : LD8(sg, off)) :
			    n == 2 ? (h ? *(fc_u16u *)h : LD16(sg, off)) :
				     (h ? *(fc_u32u *)h : LD32(sg, off));
		} else
			xv = n == 1 ? R8(m & 7) : n == 2 ? R16(m & 7) : R32(m & 7);
		uword rv = 0;
		bool wrv = false;
#define SV(a, v) (rv = (v), wrv = true)
#define LV(a) (xv)
		switch (op) {
		case 0: case 1:
			if (n == 1) FC_ALU(8, 4, xv, imm); else if (n == 2) FC_ALU(16, 4, xv, imm); else FC_ALU(32, 4, xv, imm);
			break;
		case 2: rv = ~xv; wrv = true; break;
		case 3: if (n == 1) { NEGb(0, LV, SV) } else if (n == 2) { NEGw(0, LV, SV) } else { NEGd(0, LV, SV) } break;
		case 4: if (n == 1) { MULb(0, LV, SV) } else if (n == 2) { MULw(0, LV, SV) } else { MULd(0, LV, SV) } break;
		case 5: if (n == 1) { IMULb(0, LV, SV) } else if (n == 2) { IMULw(0, LV, SV) } else { IMULd(0, LV, SV) } break;
		case 6:
			if (n == 1) {
				uword src1 = R16(0), src2 = xv;
				if (src2 == 0 || src1 / src2 > 0xff || (src1 == 5 && src2 == 2))
					goto rare;      /* (#DE, and cpu_exec1's ZF for 5 / 2) */
				R8(0) = src1 / src2;
				R8(4) = src1 % src2;
			} else if (n == 2) {
				uword src1 = R16(0) | (uword)R16(2) << 16, src2 = xv;
				if (src2 == 0 || src1 / src2 > 0xffff || (src1 == 0x5555 && src2 == 2))
					goto rare;
				R16(0) = src1 / src2;
				R16(2) = src1 % src2;
			} else {
				uint64_t src1 = (uint64_t)R32(2) << 32 | R32(0);
				if (xv == 0 || src1 / xv > 0xffffffffu)
					goto rare;
				R32(0) = src1 / xv;
				R32(2) = src1 % xv;
			}
			break;
		default:
			if (n == 1) {
				sword src1 = (s16)R16(0), src2 = (s8)xv;
				if (src2 == 0 || src1 / src2 > 127 || src1 / src2 < -128)
					goto rare;
				R8(0) = src1 / src2;
				R8(4) = src1 % src2;
			} else if (n == 2) {
				sword src1 = (s32)(R16(0) | (uword)R16(2) << 16), src2 = (s16)xv;
				if (src2 == 0 || src1 / src2 > 32767 || src1 / src2 < -32768)
					goto rare;
				R16(0) = src1 / src2;
				R16(2) = src1 % src2;
			} else {
				int64_t src1 = (int64_t)((uint64_t)R32(2) << 32 | R32(0)), src2 = (sword)xv;
				if (src2 == 0 || (src2 == -1 && src1 == INT64_MIN))
					goto rare;
				int64_t q = src1 / src2;
				if (q > 2147483647 || q < -2147483648LL)
					goto rare;
				R32(0) = q;
				R32(2) = src1 % src2;
			}
			break;
		}
#undef SV
#undef LV
		if (wrv) {
			if (mem) {
				if (h) {
					if (n == 1) *h = rv; else if (n == 2) *(fc_u16u *)h = rv; else *(fc_u32u *)h = rv;
				} else {
					if (n == 1) ST8(sg, off, rv);
					else if (n == 2) ST16(sg, off, rv);
					else ST32(sg, off, rv);
				}
			} else if (n == 1) R8(m & 7) = rv;
			else if (n == 2) R16(m & 7) = rv;
			else R32(m & 7) = rv;
		}
		NEXT_IP();
		continue;
	}
	op_imul3: {                     /* 69 6B: G = E * immediate */
		u8 m = *p++;
		int reg = m >> 3 & 7;
		uword xv;
		if ((m >> 6) == 3)
			xv = o32 ? R32(m & 7) : R16(m & 7);
		else {
			uword off;
			int sg;
			EA();
			xv = o32 ? LD32(sg, off) : LD16(sg, off);
		}
		uword imm = b == 0x6b ? IMM8() : IMMV();
		uword rv = 0;
#define SV(a, v) (rv = (v))
#define LV(a) (xv)
		if (o32) {
			if (b == 0x6b) { IMUL2dIb(0, 0, imm, 0, SV, LV, 0) } else { IMUL2dId(0, 0, imm, 0, SV, LV, 0) }
			R32(reg) = rv;
		} else {
			if (b == 0x6b) { IMUL2wIb(0, 0, imm, 0, SV, LV, 0) } else { IMUL2wIw(0, 0, imm, 0, SV, LV, 0) }
			R16(reg) = rv;
		}
#undef SV
#undef LV
		NEXT_IP();
		continue;
	}

	/* ---- group 4 and 5: INC DEC CALL JMP PUSH */
	op_grp4: {
		u8 m = *p++;
		int op = m >> 3 & 7;
		if (op > 1)
			goto rare;
		if ((m >> 6) == 3)
			R8(m & 7) = FC_INCDEC(8, R8(m & 7), op);
		else {
			uword off;
			int sg;
			EA();
			u8 *h = RMW(sg, off, 1);
			uword r = FC_INCDEC(8, h ? *h : LD8(sg, off), op);
			if (h) *h = r; else ST8(sg, off, r);
		}
		NEXT_IP();
		continue;
	}
	op_grp5: {
		u8 m = *p++;
		int op = m >> 3 & 7, n = o32 ? 4 : 2;
		bool mem = (m >> 6) != 3;
		uword off = 0;
		int sg = 0;
		if (op == 7 || ((op == 3 || op == 5) && ((cpu->cr0 & 1) || o32 || !mem)))
			goto rare;
		if (mem)
			EA();
		if (op <= 1) {
			if (!mem) {
				if (o32) R32(m & 7) = FC_INCDEC(32, R32(m & 7), op);
				else R16(m & 7) = FC_INCDEC(16, R16(m & 7), op);
			} else {
				u8 *h = RMW(sg, off, n);
				uword x = n == 4 ? (h ? *(fc_u32u *)h : LD32(sg, off))
						 : (h ? *(fc_u16u *)h : LD16(sg, off));
				uword r = n == 4 ? FC_INCDEC(32, x, op) : FC_INCDEC(16, x, op);
				if (h) { if (n == 4) *(fc_u32u *)h = r; else *(fc_u16u *)h = r; }
				else if (n == 4) ST32(sg, off, r);
				else ST16(sg, off, r);
			}
			NEXT_IP();
			continue;
		}
		uword v = !mem ? (o32 ? R32(m & 7) : R16(m & 7))
			       : (o32 ? LD32(sg, off) : LD16(sg, off));
		switch (op) {
		case 2:                 /* CALL Ev */
			NEXT_IP();
			PUSHV(IPN());
			GOIP(v);
			continue;
		case 4:                 /* JMP Ev */
			GOIP(v);
			continue;
		case 6:                 /* PUSH Ev */
			PUSHV(v);
			NEXT_IP();
			continue;
		default: {              /* CALL, JMP Mp (real mode) */
			uword sel = LD16(sg, off + 2);
			NEXT_IP();
			if (op == 3) {
				uword sp = R32(4);
				ST16(SEG_SS, (sp - 2) & spm, cpu->seg[SEG_CS].sel);
				ST16(SEG_SS, (sp - 4) & spm, IPN());
				R32(4) = (sp & ~spm) | ((sp - 4) & spm);
			}
			cpu->seg[SEG_CS].sel = sel;
			cpu->seg[SEG_CS].base = sel << 4;
			cpu->seg[SEG_CS].limit = 0xffff;
			cpu->seg[SEG_CS].flags = 0;
			ip = v;
			goto newcs;
		}
		}
	}

	/* ---- strings: MOVS STOS LODS CMPS SCAS, REP as cpu_exec1 (all of
	 * a REP in one instruction) */
	op_str: {
		int n = (b & 1) ? (o32 ? 4 : 2) : 1;
		int sg = ovr >= 0 ? ovr : SEG_DS;
		sword dir = (cpu->flags & DF) ? -n : n;
		uword am = a32 ? 0xffffffffu : 0xffff;
#define SI() (R32(6) & am)
#define DI() (R32(7) & am)
#define SETSI(v) (R32(6) = (R32(6) & ~am) | ((v) & am))
#define SETDI(v) (R32(7) = (R32(7) & ~am) | ((v) & am))
#define LDN(sg, o) (n == 1 ? LD8(sg, o) : n == 2 ? LD16(sg, o) : LD32(sg, o))
#define STN(sg, o, v) do { if (n == 1) ST8(sg, o, v); else if (n == 2) ST16(sg, o, v); else ST32(sg, o, v); } while (0)
#define CMPN(a, c) do { if (n == 1) FC_ALU(8, 7, a, c); else if (n == 2) FC_ALU(16, 7, a, c); else FC_ALU(32, 7, a, c); } while (0)
		switch (b) {
		case 0xa4: case 0xa5:   /* MOVS */
			if (!rep) {
				uword v = LDN(sg, SI());
				STN(SEG_ES, DI(), v);
				SETSI(SI() + dir);
				SETDI(DI() + dir);
				break;
			}
			/* (a VGA destination: cpu_exec1's string callback) */
			if (cpu->cb.iomem_write_string && !(cpu->cr0 & CR0_PG) &&
			    in_iomem(cpu->seg[SEG_ES].base + DI()))
				goto rare;
			while (a32 ? R32(1) : R16(1)) {
				/* ascending: a chunk of plain memory at once, as
				 * the elements one by one would leave it */
				uword cnt = a32 ? R32(1) : R16(1);
				if (dir > 0 && cnt > 1) {
					uword ls = cpu->seg[sg].base + SI(), ld = cpu->seg[SEG_ES].base + DI();
					uword k = fc_chunk(SI(), ls, am, n), kd = fc_chunk(DI(), ld, am, n);
					if (kd < k) k = kd;
					if (cnt < k) k = cnt;
					uword len = k * n;
					u8 *hs = k ? fc_span(cpu, &w, sg, ls, len, false) : NULL;
					u8 *hd = hs ? fc_span(cpu, &w, SEG_ES, ld, len, true) : NULL;
					if (hd) {
						if (hd > hs && hd < hs + len)   /* (overlap ahead: element by element) */
							for (uword i = 0; i < len; i += n)
								if (n == 1) hd[i] = hs[i];
								else if (n == 2) *(fc_u16u *)(hd + i) = *(fc_u16u *)(hs + i);
								else *(fc_u32u *)(hd + i) = *(fc_u32u *)(hs + i);
						else
							memmove(hd, hs, len);
						SETSI(SI() + len);
						SETDI(DI() + len);
						if (a32) R32(1) -= k; else R16(1) -= k;
						continue;
					}
				}
				uword v = LDN(sg, SI());
				STN(SEG_ES, DI(), v);
				SETSI(SI() + dir);
				SETDI(DI() + dir);
				if (a32) R32(1)--; else R16(1)--;
			}
			break;
		case 0xaa: case 0xab:   /* STOS */
			if (!rep) {
				STN(SEG_ES, DI(), R32(0));
				SETDI(DI() + dir);
				break;
			}
			while (a32 ? R32(1) : R16(1)) {
				uword cnt = a32 ? R32(1) : R16(1);
				if (dir > 0 && cnt > 1) {
					uword ld = cpu->seg[SEG_ES].base + DI();
					uword k = fc_chunk(DI(), ld, am, n);
					if (cnt < k) k = cnt;
					uword len = k * n;
					u8 *hd = k ? fc_span(cpu, &w, SEG_ES, ld, len, true) : NULL;
					if (hd) {
						if (n == 1)
							memset(hd, R8(0), len);
						else if (n == 2)
							for (uword i = 0; i < len; i += 2) *(fc_u16u *)(hd + i) = R16(0);
						else
							for (uword i = 0; i < len; i += 4) *(fc_u32u *)(hd + i) = R32(0);
						SETDI(DI() + len);
						if (a32) R32(1) -= k; else R16(1) -= k;
						continue;
					}
				}
				STN(SEG_ES, DI(), R32(0));
				SETDI(DI() + dir);
				if (a32) R32(1)--; else R16(1)--;
			}
			break;
		case 0xac: case 0xad:   /* LODS */
			do {
				if (rep && !(a32 ? R32(1) : R16(1)))
					break;
				uword v = LDN(sg, SI());
				if (n == 1) R8(0) = v; else if (n == 2) R16(0) = v; else R32(0) = v;
				SETSI(SI() + dir);
				if (rep) { if (a32) R32(1)--; else R16(1)--; }
			} while (rep);
			break;
		case 0xae: case 0xaf: { /* SCAS */
			uword a = R32(0);
			do {
				if (rep && !(a32 ? R32(1) : R16(1)))
					break;
				uword v = LDN(SEG_ES, DI());
				SETDI(DI() + dir);
				if (rep) { if (a32) R32(1)--; else R16(1)--; }
				CMPN(a, v);
				if (rep && (cpu->cc.dst == 0) != (rep == 1))
					break;
			} while (rep);
			break;
		}
		default: {              /* A6 A7: CMPS */
			do {
				if (rep && !(a32 ? R32(1) : R16(1)))
					break;
				uword a = LDN(sg, SI());
				uword v = LDN(SEG_ES, DI());
				SETSI(SI() + dir);
				SETDI(DI() + dir);
				if (rep) { if (a32) R32(1)--; else R16(1)--; }
				CMPN(a, v);
				if (rep && (cpu->cc.dst == 0) != (rep == 1))
					break;
			} while (rep);
			break;
		}
		}
#undef SI
#undef DI
#undef SETSI
#undef SETDI
#undef LDN
#undef STN
#undef CMPN
		NEXT_IP();
		continue;
	}

	/* ---- ports (real mode) */
	op_in: {
		if (cpu->cr0 & 1)
			goto rare;
		int port = b < 0xec ? IMM8() : R16(2);
		if (!(b & 1)) R8(0) = cpu->cb.io_read8(cpu->cb.io, port);
		else if (o32) R32(0) = cpu->cb.io_read32(cpu->cb.io, port);
		else R16(0) = cpu->cb.io_read16(cpu->cb.io, port);
		NEXT_IP();
		continue;
	}
	op_out: {
		if (cpu->cr0 & 1)
			goto rare;
		int port = b < 0xec ? IMM8() : R16(2);
		NEXT_IP();
		if (!(b & 1)) cpu->cb.io_write8(cpu->cb.io, port, R8(0));
		else if (o32) cpu->cb.io_write32(cpu->cb.io, port, R32(0));
		else cpu->cb.io_write16(cpu->cb.io, port, R16(0));
		/* (an OUT may raise an interrupt or change the mode: out) */
		if (cpu->intr && (cpu->flags & IF))
			goto out;
		continue;
	}

	/* ---- 0F xx */
	op_0f: {
		u8 b2 = *p++;
		switch (b2) {
		case 0x80 ... 0x8f: {   /* Jcc near */
			uword d = o32 ? IMM32() : (uword)(sword)(s16)IMM16();
			NEXT_IP();
			if (fc_cond(cpu, b2 & 15))
				GOIP((IPN() + d) & (o32 ? 0xffffffffu : 0xffff));
			continue;
		}
		case 0x90 ... 0x9f: {   /* SETcc */
			u8 m = *p++;
			u8 v = fc_cond(cpu, b2 & 15);
			if ((m >> 6) == 3)
				R8(m & 7) = v;
			else {
				uword off;
				int sg;
				EA();
				ST8(sg, off, v);
			}
			NEXT_IP();
			continue;
		}
		case 0xb6: case 0xb7: case 0xbe: case 0xbf: {   /* MOVZX MOVSX */
			u8 m = *p++;
			uword x;
			bool w16 = b2 & 1;
			if ((m >> 6) == 3)
				x = w16 ? R16(m & 7) : R8(m & 7);
			else {
				uword off;
				int sg;
				EA();
				x = w16 ? LD16(sg, off) : LD8(sg, off);
			}
			if (b2 >= 0xbe)
				x = w16 ? sext16(x) : sext8(x);
			if (o32) R32(m >> 3 & 7) = x; else R16(m >> 3 & 7) = x;
			NEXT_IP();
			continue;
		}
		case 0xaf: {            /* IMUL G, E */
			u8 m = *p++;
			int reg = m >> 3 & 7;
			uword xv;
			if ((m >> 6) == 3)
				xv = o32 ? R32(m & 7) : R16(m & 7);
			else {
				uword off;
				int sg;
				EA();
				xv = o32 ? LD32(sg, off) : LD16(sg, off);
			}
			uword rv = 0;
#define SV(a, v) (rv = (v))
#define LA(a) (o32 ? R32(reg) : R16(reg))
#define LB(a) (xv)
			if (o32) { IMUL2d(0, 0, LA, SV, LB, 0) R32(reg) = rv; }
			else { IMUL2w(0, 0, LA, SV, LB, 0) R16(reg) = rv; }
#undef SV
#undef LA
#undef LB
			NEXT_IP();
			continue;
		}
		case 0xa0: case 0xa8:   /* PUSH FS GS */
			PUSHV(cpu->seg[b2 == 0xa0 ? SEG_FS : SEG_GS].sel);
			NEXT_IP();
			continue;
		case 0xa4: case 0xa5: case 0xac: case 0xad: {   /* SHLD SHRD */
			u8 m = *p++;
			int reg = m >> 3 & 7, n = o32 ? 4 : 2;
			uword off = 0;
			int sg = 0;
			bool mem = (m >> 6) != 3;
			if (mem)
				EA();
			uword cnt = (b2 & 1) ? R8(1) : IMM8();
			u8 *h = NULL;
			uword xv;
			if (mem) {
				h = RMW(sg, off, n);
				xv = n == 2 ? (h ? *(fc_u16u *)h : LD16(sg, off))
					    : (h ? *(fc_u32u *)h : LD32(sg, off));
			} else
				xv = n == 2 ? R16(m & 7) : R32(m & 7);
			uword yv = n == 2 ? R16(reg) : R32(reg), rv = xv;
			bool wrv = false;
#define SV(a, v) (rv = (v), wrv = true)
#define LA(a) (xv)
#define LB(a) (yv)
#define LC(a) (cnt)
			if (b2 < 0xac) {
				if (n == 2) { SHLDw(0, 0, 0, LA, SV, LB, 0, LC, 0) } else { SHLDd(0, 0, 0, LA, SV, LB, 0, LC, 0) }
			} else {
				if (n == 2) { SHRDw(0, 0, 0, LA, SV, LB, 0, LC, 0) } else { SHRDd(0, 0, 0, LA, SV, LB, 0, LC, 0) }
			}
#undef SV
#undef LA
#undef LB
#undef LC
			if (wrv) {
				if (mem) {
					if (h) { if (n == 2) *(fc_u16u *)h = rv; else *(fc_u32u *)h = rv; }
					else if (n == 2) ST16(sg, off, rv);
					else ST32(sg, off, rv);
				} else if (n == 2) R16(m & 7) = rv;
				else R32(m & 7) = rv;
			}
			NEXT_IP();
			continue;
		}
		case 0xbc: case 0xbd: { /* BSF BSR */
			u8 m = *p++;
			int reg = m >> 3 & 7;
			uword xv;
			if ((m >> 6) == 3)
				xv = o32 ? R32(m & 7) : R16(m & 7);
			else {
				uword off;
				int sg;
				EA();
				xv = o32 ? LD32(sg, off) : LD16(sg, off);
			}
			uword rv = 0;
			bool wrv = false;
#define SV(a, v) (rv = (v), wrv = true)
#define LB(a) (xv)
			if (b2 == 0xbc) {
				if (o32) { BSFd(0, 0, 0, SV, LB, 0) } else { BSFw(0, 0, 0, SV, LB, 0) }
			} else {
				if (o32) { BSRd(0, 0, 0, SV, LB, 0) } else { BSRw(0, 0, 0, SV, LB, 0) }
			}
#undef SV
#undef LB
			if (wrv) { if (o32) R32(reg) = rv; else R16(reg) = rv; }
			NEXT_IP();
			continue;
		}
		case 0xa3: case 0xab: case 0xb3: case 0xbb: case 0xba: {       /* BT BTS BTR BTC */
			u8 m = *p++;
			int reg = m >> 3 & 7, bits = o32 ? 32 : 16, op;
			if (b2 == 0xba) {
				op = reg & 3;
				if (reg < 4)
					goto rare;
			} else
				op = b2 == 0xa3 ? 0 : b2 == 0xab ? 1 : b2 == 0xb3 ? 2 : 3;
			uword off = 0;
			int sg = 0;
			bool mem = (m >> 6) != 3;
			if (mem)
				EA();
			uword bitno = b2 == 0xba ? IMM8() : (o32 ? R32(reg) : R16(reg));
			if (mem && b2 != 0xba)
				goto rare;      /* (a register's bit number reaches past the operand: cpu_exec1's) */
			u8 *h = NULL;
			uword x;
			if (mem) {
				if (op)
					h = RMW(sg, off, bits / 8);
				x = bits == 16 ? (h ? *(fc_u16u *)h : LD16(sg, off))
					       : (h ? *(fc_u32u *)h : LD32(sg, off));
			} else
				x = bits == 16 ? R16(m & 7) : R32(m & 7);
			int bn = bitno % bits;
			bool bit = x >> bn & 1;
			cpu->cc.mask &= ~CF;
			SET_BIT(cpu->flags, bit, CF);
			if (op) {
				uword r = op == 1 ? x | 1u << bn : op == 2 ? x & ~(1u << bn) : x ^ 1u << bn;
				if (mem) {
					if (h) { if (bits == 16) *(fc_u16u *)h = r; else *(fc_u32u *)h = r; }
					else if (bits == 16) ST16(sg, off, r);
					else ST32(sg, off, r);
				} else if (bits == 16) R16(m & 7) = r;
				else R32(m & 7) = r;
			}
			NEXT_IP();
			continue;
		}
		}
		goto rare;
	}
#if FC_FAST16
#include "fcore/fcore_fast16.inc"
#endif
#if XJIT_ENABLE
	jit_hot: {
		/* (the branch is done; its target got hot: translated, or its
		 * translation found) */
		uint16_t *code = xj_hot_code(cpu, csb + hot_ip, csb, hmode);
		if (!code) {
			pc = (const u8 *)(fb + hot_ip);
			goto top;
		}
		/* (after it: a full cache was flushed, fc_hott with it) */
		*hot = (struct fc_hot){ csb + hot_ip, csb, hmode, 0, code };
	}
	jit: {
		fc_stat_jit++;
		cpu->next_ip = hot_ip;
		int l0 = left;
		int r = xj_go(cpu, hot->code, &left);
		fc_stat_jinsn += l0 - left;
		if (r < 0) {
			cpu->cycle += stepcount - left;
			return false;
		}
		ip = cpu->next_ip;
		if (r > 0)
			goto out_ip;
		goto reload;
	}
#endif
	}
out:
	ip = (uword)((uintptr_t)pc - fb);
out_ip:
	cpu->next_ip = ip;
	cpu->ip = ip;
	cpu->cycle += stepcount - left;
	return true;
#undef NEXT_IP
#undef EA
#undef IMM8
#undef IMM16
#undef IMM32
#undef IMMV
#undef SPADJ
#undef PUSHV
#undef POPV
#undef FC_INCDEC
}

/* a slice (the native BIOS may run guest code inside guest code: the outer
 * run's jmp_buf comes back after the inner one) */

static bool FC_FUNC(fc_exec)(CPUI386 *cpu, int stepcount)
{
	if (likely(!fc_depth)) {
		fc_depth = 1;
		bool ok = fc_run(cpu, stepcount);
		fc_depth = 0;
		return ok;
	}
#if FC_SMALL
	/* (guest code the native kernel runs from inside an instruction:
	 * cpu_exec1's flash copy, whose frame is half fc_run's) */
	return cpu_exec1_cold(cpu, stepcount);
#endif
	fc_jmp_buf saved;
	memcpy(saved, fc_jb, sizeof saved);
	fc_depth++;
	bool ok = fc_run(cpu, stepcount);
	fc_depth--;
	memcpy(fc_jb, saved, sizeof saved);
	return ok;
}

#undef R32
#undef R16
#undef R8

#endif
