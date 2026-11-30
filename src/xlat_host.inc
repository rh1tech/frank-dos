/*
 * frank-dos — the host side of DnCraptor's x86 -> Thumb-2 translator
 * (src/fdos/xlat, murm386's, unchanged; see its UPSTREAM.md). Included by
 * i386.c in place of jit16.inc when built with CPU_XLAT, so the translator
 * sits where the JIT did: the overlay's jit=1 variant, entered from
 * cpu_exec1's loop-head hook (exec1.inc, jit_enter) and told of stores into
 * its code by the same TLB trap (jit_page_marked, jit_inval) and host
 * writes (jit_note_write).
 *
 * murm386 runs it on XRIP, whose lazy flags it shares. Here the flags go
 * in and out completed (rt->lazy_op 0, xlat_rt_resolve), and an instruction
 * the translated code hands back (xlat_interp_one) is one step of
 * cpu_exec1. That instruction's region goes on only if it fell through, so
 * the step need not be the exact one XRIP would take (a REP our interpreter
 * left half done just ends the region at its IP).
 *
 * Its SRAM (link tables, the code map, an 8 KB code arena, the hot
 * helpers) is libxlat's .bss and .time_critical, which the linker script
 * puts in the overlay's jit variant; so is the stack it runs on (core 0's,
 * at the top of SCRATCH_Y, is about 1 KB, and xlat wants 1 KB free).
 */
#include "fdos/xlat/xlat.h"
#include "fdos/xlat/xlat_write.h"
#include "hle/rom_layout.h"       /* TRAP_DOS, TRAP_CALLBACK: the kernel's traps */
#include "hardware/timer.h"      /* timer_hw: the microsecond clock */

#define XH_FUNC(name) __attribute__((section(".ovl_jit.xh_" #name), noinline)) name
#define XH_DATA(name) __attribute__((section(".ovl_jit.xh_" #name)))

/* xlat_run and what runs under it (an interpreted INT 21h's native
 * handlers, the FatFs of INT 13h) */
#define XH_STACK_BYTES (8u * 1024u)
static uint8_t XH_DATA(stack) xh_stack[XH_STACK_BYTES] __attribute__((aligned(8)));
/* xlat_cache.c's stack_free(): SP within these, or MSPLIM's room */
uintptr_t core0_stack_floor_runtime = (uintptr_t)xh_stack;
uintptr_t core0_stack_top_runtime = (uintptr_t)xh_stack + XH_STACK_BYTES;

static xlat_rt_t XH_DATA(rt) xh_rt;
static uint8_t XH_DATA(no_irq) xh_no_irq;      /* stays 0: the IRQ source with IF clear */
static CPUI386 *xh_cpu;
/* xlat_run on the stack: nested runs interpret. (volatile: set around a
 * call GCC sees into, xh_run_on_stack, it had dropped the store) */
static volatile bool xh_busy;
bool xh_enabled = true;                 /* (~C xlat N~: the translator off, for A/B) */
bool xh_no_escape, xh_no_cut;           /* (~C xlat 2~: no ROM escapes; 3: no cuts from the 16-bit loop) */
/* the 16-bit loop runs (xh_slice): cpu_exec1's fall backs from it are no
 * slice's start, where xlat_run would sample */
static bool xh_fast;
static uint32_t xh_built;               /* translations seen, for the TLB (xh_tlb_check) */
static bool xh_used;                    /* the cache may hold code (xlat_flush to drop) */

void jit_store_init(void *base, uint32_t bytes) { (void)base; (void)bytes; }

/* ---- stores into translated code ---- */

/* the pages with translated code (a 64-byte block of it in xlat_code_map),
 * as xh_tlb_check last found them: their TLB entries get no write tag, so
 * stores take translate_laddr. Outside the overlay: the other variants'
 * translate code reads it too (empty there). */
#define XH_PAGES (XLAT_CODE_LIMIT >> 12)
static uint32_t xh_pages[(XH_PAGES + 31) / 32];

/* A write watchpoint (~C watch LIN LEN~, a debugging aid): its page takes
 * the same slow way, and the stores into [lo, hi) are logged, the guest's
 * CS:IP or, for memory written without the CPU, the host's caller. */
#define XH_WATCH_N 16
uint32_t xh_watch_lo, xh_watch_hi, xh_watch_n;
struct xh_watch_hit { uint16_t cs, ip; uint32_t lin, len, host; } xh_watch_log[XH_WATCH_N];

#if FB16_ENABLE
/* (fastblock16.inc's: its pages with blocks, and the stores into them) */
static bool fb_used;
static inline bool fb_page_marked(uword page);
static void fb_note_write(uword lin, uword len);
#endif
#if XJIT_ENABLE
/* (src/xjit's: its pages with translated code, and the stores into it) */
static bool xj_used;
static inline bool xj_page_marked(uword page);
static bool xj_note_write(uword lin, uword len);
static void xj_flush(void);
#endif

static inline bool jit_page_marked(uword page)
{
	if (unlikely(xh_watch_hi) && page >= xh_watch_lo >> 12 && page <= (xh_watch_hi - 1) >> 12)
		return true;
#if FB16_ENABLE
	if (fb_used && fb_page_marked(page))
		return true;
#endif
#if XJIT_ENABLE
	if (xj_used && xj_page_marked(page))
		return true;
#endif
	return page < XH_PAGES && (xh_pages[page >> 5] >> (page & 31) & 1);
}

static void __attribute__((noinline)) xh_watch_note(CPUI386 *cpu, uint32_t lin, uint32_t len, uint32_t host)
{
	if (!xh_watch_hi || lin >= xh_watch_hi || lin + len <= xh_watch_lo)
		return;
	struct xh_watch_hit *h = &xh_watch_log[xh_watch_n++ % XH_WATCH_N];
	h->cs = cpu ? cpu->seg[SEG_CS].sel : 0;
	h->ip = cpu ? cpu->ip : 0;
	h->lin = lin;
	h->len = len;
	h->host = host;
}

void xh_watch_set(CPUI386 *cpu, uint32_t lin, uint32_t len)
{
	xh_watch_lo = lin;
	xh_watch_hi = len ? lin + len : 0;
	xh_watch_n = 0;
	tlb_clear(cpu);
}

/* (out of line, outside the overlay: translate_laddr is every variant's) */
static void __attribute__((noinline)) jit_inval(uword lin, uword len)
{
	if (xh_used)            /* (else the jit variant's code map isn't in SRAM: the watchpoint's page) */
		xlat_note_write_n(lin, len);
#if FB16_ENABLE
	fb_note_write(lin, len);
#endif
#if XJIT_ENABLE
	xj_note_write(lin, len);
#endif
}

/* (guest_mem.h, disk.c, netredirect.c, the kernel: memory written without the CPU) */
void jit_note_write(uint32_t addr, uint32_t len)
{
	if (unlikely(xh_watch_hi))
		xh_watch_note(NULL, addr, len, (uint32_t)__builtin_return_address(0));
#if FB16_ENABLE
	fb_note_write(addr, len);
#endif
#if XJIT_ENABLE
	xj_note_write(addr, len);
#endif
	if (xh_used)
		xlat_note_host_write(addr, len);
}

static void jit_flush(void)
{
#if XJIT_ENABLE
	if (xj_used)
		xj_flush();
#endif
	if (!xh_used)
		return;
	xlat_flush();
	memset(xh_pages, 0, sizeof xh_pages);
	xh_used = false;
}

/* new regions mark pages: xh_pages again from the code map, and the TLB
 * entries tagged writable before go (pages are only added: one whose code
 * went keeps taking the slow way until a flush) */
static void XH_FUNC(xh_pages_scan)(CPUI386 *cpu)
{
	for (unsigned p = 0; p < XH_PAGES; p++) {
		uint32_t w[2];
		memcpy(w, &xlat_code_map[p * 8u], 8);
		if (w[0] | w[1])
			xh_pages[p >> 5] |= 1u << (p & 31);
	}
	xh_used = true;
	tlb_clear(cpu);
}

static inline void xh_tlb_check(CPUI386 *cpu)
{
	if (xlat_stats.translations + xlat_stats.entries_added != xh_built) {
		xh_built = xlat_stats.translations + xlat_stats.entries_added;
		xh_pages_scan(cpu);
	}
}

/* ---- the guest state in and out ---- */

/* what translated code may run in: real mode, 16-bit code and stack,
 * plain real-mode segments (selector = base >> 4), no TF, inside 64 KB */
static inline bool xh_mode_ok(const CPUI386 *cpu)
{
	return !(cpu->cr0 & 1) && cpu->code16 && cpu->sp_mask == 0xffff &&
	       !(cpu->flags & TF) && cpu->next_ip <= 0xffff &&
	       cpu->seg[SEG_ES].base == (uword)cpu->seg[SEG_ES].sel << 4 &&
	       cpu->seg[SEG_CS].base == (uword)cpu->seg[SEG_CS].sel << 4 &&
	       cpu->seg[SEG_SS].base == (uword)cpu->seg[SEG_SS].sel << 4 &&
	       cpu->seg[SEG_DS].base == (uword)cpu->seg[SEG_DS].sel << 4;
}

/* the interpreter must go first: HLT, a native->guest call returned, an IRQ to take */
static inline bool xh_moment_ok(const CPUI386 *cpu)
{
	return !(cpu->halt || cpu->stop || (cpu->intr && (cpu->flags & IF)));
}

static inline void xh_irq_source(xlat_rt_t *rt, const CPUI386 *cpu)
{
	xlat_irq_source(rt, (cpu->flags & IF) ? (const volatile uint8_t *)&cpu->intr : &xh_no_irq, false);
}

/* the segment registers rt holds, back into the CPU (translated code loads
 * ES and DS, and CS by a far transfer) */
static inline void xh_segs_in(CPUI386 *cpu, const xlat_rt_t *rt)
{
	if (cpu->seg[SEG_CS].sel != rt->cs || cpu->seg[SEG_CS].base != rt->seg_base[1]) {
		set_seg(cpu, SEG_CS, rt->cs);
		cpu->prefetch_base = (u32)-1;
	}
	if (cpu->seg[SEG_ES].base != rt->seg_base[0])
		set_seg(cpu, SEG_ES, rt->seg_base[0] >> 4);
	if (cpu->seg[SEG_DS].base != rt->seg_base[3])
		set_seg(cpu, SEG_DS, rt->seg_base[3] >> 4);
}

/* rt's flags completed, as the CPU's */
static inline void xh_flags_in(CPUI386 *cpu, xlat_rt_t *rt)
{
	const uint32_t f = rt->lazy_op ? xlat_rt_resolve(rt) : rt->eflags;
	cpu->flags = ((f & EFLAGS_MASK) | 2);
	cpu->cc.mask = 0;
}

static inline void xh_flags_out(CPUI386 *cpu, xlat_rt_t *rt)
{
	const uint32_t f = cpu_getflags(cpu);
	rt->eflags = f;
	rt->lazy_op = 0;
	rt->lazy_cf = f & CF;
}

static inline void xh_segs_out(const CPUI386 *cpu, xlat_rt_t *rt)
{
	rt->seg_base[0] = cpu->seg[SEG_ES].base;
	rt->seg_base[1] = cpu->seg[SEG_CS].base;
	rt->seg_base[2] = cpu->seg[SEG_SS].base;
	rt->seg_base[3] = cpu->seg[SEG_DS].base;
	rt->cs = cpu->seg[SEG_CS].sel;
}

static void cpu_exception(CPUI386 *cpu);

/* ---- called by translated code ---- */

/* the instruction at rt->cs:rt->ip, one step of the interpreter. 1: the
 * region may go on; 2: CS changed, the dispatcher may go on there; 0: the
 * interpreter takes over. */
/* (~C jit~: why xlat_interp_one / xlat_rt_io gave a region back) */
uint32_t xh_why[8];
enum { XW_STEPS, XW_INT, XW_MODE, XW_MOMENT, XW_INVALID, XW_DEADLINE, XW_STI, XW_IO };

uint32_t XH_FUNC(xlat_interp_one)(xlat_rt_t *rt, uint32_t flags)
{
	CPUI386 *const cpu = xh_cpu;
	if (xlat_stack_free() < XLAT_STACK_NEEDED)
		return 0;
	xh_why[XW_STEPS]++;
	/* The HLE escape (0F FF, i386.c's UD0) goes to the interpreter, after
	 * the region: it runs native code, the kernel's on coroutines
	 * (fdos/dosrt.c) that come back to the main loop by a stack switch,
	 * not by returning. Entered from here they would leave xlat_run's
	 * frames suspended on xh_stack, and the next run would start over
	 * them. (An INT only jumps through the vector: its handler's escape
	 * is outside the region.) */
	const uint32_t at = rt->seg_base[1] + (uint16_t)rt->ip;
	if (at + 1 < rt->mem_size && rt->mem[at] == 0x0f && rt->mem[at + 1] == 0xff) {
		xh_why[XW_INT]++;
		return 0;
	}
	/* (a region made in this run: its pages trap the step's stores) */
	xh_tlb_check(cpu);
	cpu->next_ip = rt->ip;
	xh_flags_in(cpu, rt);
	xh_segs_in(cpu, rt);
	if (!exec1_fn(cpu, 1))
		cpu_exception(cpu);
	rt->ip = cpu->next_ip;
	xh_flags_out(cpu, rt);
	const bool changed_cs = cpu->seg[SEG_CS].sel != rt->cs || cpu->seg[SEG_CS].base != rt->seg_base[1];
	xh_segs_out(cpu, rt);
	xh_irq_source(rt, cpu);
	if (!xh_mode_ok(cpu))
		return xh_why[XW_MODE]++, 0;
	if (!xh_moment_ok(cpu))
		return xh_why[XW_MOMENT]++, 0;
	if (!xlat_region_still_valid(rt))
		return xh_why[XW_INVALID]++, 0;
	if (rt->wall_deadline && (int32_t)(*rt->clock - rt->wall_deadline) >= 0)
		return xh_why[XW_DEADLINE]++, 0;
	if (changed_cs) {
		rt->ip &= 0xffff;
		return 2;
	}
	return 1;
}

/* x87: the interpreter does it (fpu.c here takes segment and offset) */
uint32_t xlat_rt_fpu(xlat_rt_t *rt, uint32_t ctl, uint32_t addr)
{
	(void)rt; (void)ctl; (void)addr;
	return 0;
}

/* ports whose writes touch device state only: no DMA, no guest memory */
static bool xh_safe_out(uint16_t port, bool word)
{
	switch (port) {
	case 0x20: case 0x21: case 0xa0: case 0xa1:
	case 0x40: case 0x41: case 0x42: case 0x43:
	case 0x80: case 0xed:
	case 0x61:
		return !word;
	case 0x3c0 ... 0x3de:
		return true;
	case 0x3df:
		return !word;
	case 0x228: case 0x388: case 0x38a:
		return true;
	case 0x229: case 0x389: case 0x38b:
		return !word;
	default:
		return false;
	}
}

uint32_t XH_FUNC(xlat_rt_io)(xlat_rt_t *rt, uint32_t ctl, uint32_t value)
{
	CPUI386 *const cpu = xh_cpu;
	/* CLI, STI, and IF by POPF: the shadow after STI is the interpreter's */
	if (ctl & (XLAT_IO_CLI | XLAT_IO_STI | XLAT_IO_SET_IF)) {
		const bool enable = (ctl & XLAT_IO_STI) || ((ctl & XLAT_IO_SET_IF) && value);
		const bool shadow = (ctl & XLAT_IO_STI) && !(rt->eflags & IF);
		if (shadow)
			return xh_why[XW_STI]++, 0;
		rt->eflags = (rt->eflags & ~IF) | (enable ? IF : 0u);
		xlat_irq_source(rt, enable ? (const volatile uint8_t *)&cpu->intr : &xh_no_irq, true);
		return XLAT_IO_DONE | (*rt->intr ? XLAT_IO_BOUNDARY : 0u);
	}
	if (xlat_stack_free() < XLAT_STACK_NEEDED)
		return 0;
	const uint16_t port = (uint16_t)ctl;
	const bool word = (ctl >> 16 & 0xfu) == 2u;
	if (ctl & XLAT_IO_OUT) {
		if (!xh_safe_out(port, word))
			return xh_why[XW_IO]++, 0;
		if (word)
			cpu->cb.io_write16(cpu->cb.io, port, (u16)value);
		else
			cpu->cb.io_write8(cpu->cb.io, port, (u8)value);
		return XLAT_IO_DONE | (*rt->intr ? XLAT_IO_BOUNDARY : 0u);
	}
	return XLAT_IO_DONE | (word ? (uint32_t)cpu->cb.io_read16(cpu->cb.io, port)
				    : (uint32_t)cpu->cb.io_read8(cpu->cb.io, port));
}

/* physical memory past the direct window: VGA, ROM, upper memory */
uint32_t XH_FUNC(xlat_bus_read)(uint32_t address, unsigned bytes)
{
	CPUI386 *const cpu = xh_cpu;
	OptAddr a = { .res = ADDR_OK1, .addr1 = address };
	return bytes == 1 ? load8_slow(cpu, &a) : bytes == 2 ? load16_slow(cpu, &a) : load32_slow(cpu, &a);
}

uint32_t XH_FUNC(xlat_vga_read)(uint32_t address, unsigned bytes)
{
	return xlat_bus_read(address, bytes);
}

void XH_FUNC(xlat_vga_write)(uint32_t address, uint32_t value, unsigned bytes)
{
	CPUI386 *const cpu = xh_cpu;
	OptAddr a = { .res = ADDR_OK1, .addr1 = address };
	if (bytes == 1)
		store8_slow(cpu, &a, (u8)value);
	else if (bytes == 2)
		store16_slow(cpu, &a, (u16)value);
	else
		store32_slow(cpu, &a, value);
}

/* code translated only from conventional memory, which rt->mem maps */
bool xlat_code_direct(uint32_t linear, uint32_t len)
{
	return len == 0 || (xh_rt.mem_size && linear < xh_rt.mem_size && len <= xh_rt.mem_size - linear);
}

/* A far transfer or INT of translated code reached the ROM: a native BIOS
 * entry (its stub: 0F FF id, IRET) runs here, and its IRET, so the region
 * goes on (CheckIt polls INT 16h a million times; out to the interpreter
 * and back each time cost more than the translated code saved). Not the
 * kernel's entries or its callback sentinel (TRAP_DOS, TRAP_CALLBACK):
 * their coroutines (fdos/dosrt.c) leave by a stack switch. A handler that
 * waits (HLT) or jumps elsewhere ends the run there. */
uint32_t xh_esc[3];                     /* (~C jit~: escapes run, refused, ended early) */

bool XH_FUNC(xlat_try_native_escape)(xlat_rt_t *rt)
{
	CPUI386 *const cpu = xh_cpu;
	const uint16_t ip = (uint16_t)rt->ip;
	const uint32_t lin = rt->seg_base[1] + ip;
	if (xh_no_escape || lin < 0xf0000 || lin > 0xffffb || ip > 0xfffb || xlat_stack_free() < XLAT_STACK_NEEDED ||
	    xlat_bus_read(lin, 2) != 0xff0fu) {
		xh_esc[1]++;
		return false;
	}
	const uint32_t id = xlat_bus_read(lin + 2, 2);
	if ((id >= TRAP_DOS && id < TRAP_DOS + 0x100) || id == TRAP_CALLBACK) {
		xh_esc[1]++;
		return false;
	}
	cpu->next_ip = ip;
	xh_flags_in(cpu, rt);
	xh_segs_in(cpu, rt);
	int steps = 1;
	if (!exec1_fn(cpu, 1))
		cpu_exception(cpu);
	else if (!cpu->stop && cpu->seg[SEG_CS].base == rt->seg_base[1] && cpu->next_ip == ip + 4u &&
		 xlat_bus_read(lin + 4, 1) == 0xcf) {
		steps++;                /* (HLE_DONE: its IRET) */
		if (!exec1_fn(cpu, 1))
			cpu_exception(cpu);
	} else
		xh_esc[2]++;
	xh_esc[0]++;
	rt->ip = cpu->next_ip;
	xh_flags_out(cpu, rt);
	xh_segs_out(cpu, rt);
	xh_irq_source(rt, cpu);
	rt->budget -= steps;
	rt->exit_kind = xh_mode_ok(cpu) && xh_moment_ok(cpu) && xlat_region_still_valid(rt) &&
			(!rt->wall_deadline || (int32_t)(*rt->clock - rt->wall_deadline) < 0)
			? XLAT_EXIT_BRANCH : XLAT_EXIT_STOP;
	return true;
}
bool xlat_try_native_thunk(xlat_rt_t *rt, unsigned kind) { (void)rt; (void)kind; return false; }

/* ---- the entry ---- */

/* xlat_run(rt) on xh_stack: MSPLIM off while SP moves, then the new floor */
static bool XH_FUNC(xh_run_on_stack)(xlat_rt_t *rt)
{
	register uint32_t r0 __asm("r0") = (uint32_t)rt;
	register uint32_t top __asm("r1") = (uint32_t)xh_stack + XH_STACK_BYTES;
	register uint32_t bot __asm("r2") = (uint32_t)xh_stack + 256u;   /* (room for the exception frame) */
	__asm volatile(
		"mov r4, sp\n\t"
		"mrs r5, msplim\n\t"
		"movs r3, #0\n\t"
		"msr msplim, r3\n\t"
		"mov sp, r1\n\t"
		"msr msplim, r2\n\t"
		"bl xlat_run\n\t"
		"movs r3, #0\n\t"
		"msr msplim, r3\n\t"
		"mov sp, r4\n\t"
		"msr msplim, r5\n\t"
		: "+r"(r0), "+r"(top), "+r"(bot)
		:
		: "r3", "r4", "r5", "r12", "lr", "memory", "cc");
	return (r0 & 0xff) != 0;
}

/* exec1.inc's loop head: translated code from CS:IP if the translator has
 * (or makes) a region there. add false: the slice's first instruction,
 * which is where xlat_run samples hot code; later ones only at an entry
 * it published (xlat_map_test). Returns the instructions run (0: none). */
/* (~C jit~: the hook's calls, those refused by mode / moment / no entry, xlat_run's) */
uint32_t xh_stat_calls, xh_stat_mode, xh_stat_moment, xh_stat_noentry, xh_stat_runs, xh_stat_ran;

static int XH_FUNC(jit_enter)(CPUI386 *cpu, int budget, bool add, bool *stop)
{
	*stop = false;
	xh_stat_calls++;
	if (xh_busy || !xh_enabled)
		return 0;
	/* (on xh_stack already, a context a coroutine switch left there: a run
	 * from its top would overwrite it) */
	uint32_t sp;
	__asm volatile("mov %0, sp" : "=r"(sp));
	if (sp >= (uint32_t)xh_stack && sp < (uint32_t)xh_stack + XH_STACK_BYTES) {
		xh_stat_mode++;
		return 0;
	}
	if (cpu->cr0 & CR0_PG) {        /* (linear pages need not be the physical ones) */
		jit_flush();
		return 0;
	}
	if (!xh_mode_ok(cpu)) {
		xh_stat_mode++;
		return 0;
	}
	if (!xh_moment_ok(cpu)) {
		xh_stat_moment++;
		return 0;
	}
	const uword lin = cpu->seg[SEG_CS].base + cpu->next_ip;
	if ((add || xh_fast) && !xlat_map_test(lin)) {
		xh_stat_noentry++;
		return 0;
	}
	xh_stat_runs++;
	xlat_rt_t *const rt = &xh_rt;
	const uint32_t t0 = timer_hw->timerawl;
	xh_cpu = cpu;
	rt->mem = cpu->phys_mem;
	rt->mem_size = cpu->phys_mem_size >= 0xa0000 ? 0xa0000u : 0;
	rt->umb_room = 0;
	xh_segs_out(cpu, rt);
	const uint32_t initial = budget < XLAT_SLICE_CHECK ? (uint32_t)budget : XLAT_SLICE_CHECK;
	rt->budget = (int32_t)initial;
	rt->clock = &timer_hw->timerawl;
	rt->wall_deadline = (t0 + XLAT_SLICE_US) | 1u;
	rt->budget_limit = 0;
	rt->deadline = rt->wall_deadline;
	rt->extra = 0;
	xh_irq_source(rt, cpu);
	rt->gpr = (uint32_t *)cpu->gprx;
	xh_flags_out(cpu, rt);
	rt->ip = cpu->next_ip;
	rt->fn_key = UINT32_MAX;
	xh_busy = true;
	const bool ran = xh_run_on_stack(rt);
	xh_busy = false;
	xh_tlb_check(cpu);
	if (!ran)
		return 0;
	xh_stat_ran++;
	cpu->next_ip = rt->ip;
	xh_flags_in(cpu, rt);
	xh_segs_in(cpu, rt);
	const int32_t used = (int32_t)(initial + rt->extra) - rt->budget;
	*stop = rt->exit_kind != XLAT_EXIT_BRANCH;
	return used > 0 ? used : 1;
}

/* after a slice (cpui386_step): the translator's compile time is paid out
 * of the time guest code ran */
static inline void xh_slice_done(uint32_t t0, uint32_t compile0)
{
	const uint32_t us = timer_hw->timerawl - t0;
	const uint32_t compile_us = xlat_stats.translate_us - compile0;
	if (us > compile_us) {
		const uint32_t guest_us = us - compile_us;
		xlat_compile_credit(guest_us < XLAT_SLICE_US ? guest_us : XLAT_SLICE_US);
	}
}
