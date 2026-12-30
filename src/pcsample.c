/**
 * frank-386 — statistical PC sampling profiler for core 0.
 *
 * SPDX-License-Identifier: MIT
 *
 * The interpreter costs a measured 273 core cycles per guest instruction
 * (docs/C2_SPLIT_PLAN.md §6c) and it is compute-bound, so the useful
 * question is which code inside cpu_exec1's 119 KB actually burns them.
 *
 * Why sampling rather than instrumentation: adding DWT reads to the hot
 * loop measurably slows the machine — that mistake has already been made
 * twice here — and any figure taken from an instrumented build is
 * suspect. A SysTick interrupt that records the interrupted PC costs
 * ~0.1% at 10 kHz and does not distort what it measures.
 *
 * Why not halt over SWD and read PC: halting an RP2350 under OpenOCD
 * clears CPACR, and doing it repeatedly already left this board
 * unreachable once, needing a power cycle. Not something to do
 * unattended.
 *
 * SysTick is per-core and core 1 uses the alarm pool, so core 0's
 * SysTick is free.
 */
#include "pcsample.h"

#if PC_SAMPLE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include "hardware/structs/systick.h"
#include "i386.h"
#include "hardware/regs/addressmap.h"
#include "hardware/regs/xip.h"

/* Histogram over the RAM-resident text region. cpu_exec1 lives at
 * ~0x20002c5c and runs 119 KB; 0x20000000..0x20040000 at 64-byte
 * granularity covers it with room to spare for 16 KB of counters. */
/* (frank-dos: in PSRAM, with the kernel's data: the SRAM heap has no 12 KB to spare) */
uint32_t ps_hist[PS_BUCKETS] __attribute__((section(".psram_bss")));
uint16_t ps_fhist[PS_FBUCKETS] __attribute__((section(".psram_bss")));
/* frank-dos: the guest's CS:IP too, in real mode, by 256-byte block of
 * the first MB (~C gps~; cpu->ip is the instruction's own in cpu_exec1,
 * jit=0: the fast loops update it only when they leave). 16-bit counts,
 * saturating: 8 KB of the kernel's 64 KB PSRAM section. */
#ifndef PS_GSHIFT
#define PS_GSHIFT 14
#endif
#define PS_GBUCKETS (0x100000u >> PS_GSHIFT)
uint16_t ps_ghist[PS_GBUCKETS] __attribute__((section(".psram_bss")));
volatile uint32_t ps_total __attribute__((used));
volatile uint32_t ps_outside __attribute__((used));

/* Called from the naked handler with the interrupted PC. */
/* frank-dos: and the guest's mode at each sample (a DPMI host's question:
 * how much of a DOS extender's time is in real mode or V86) */
volatile uint32_t ps_real, ps_v86;
extern void *hle_pc;                    /* (hle.c: the PC, its CPU first) */

/* What the core waited for: a stalled load or store ends before the interrupt
 * is taken, so it is the instruction before the stacked PC. Its address, by
 * 4 KB of the PSRAM (~C pd~). */
#define PD_PAGES 2048u
uint16_t pd_load[PD_PAGES] __attribute__((section(".psram_bss"))), pd_store[PD_PAGES] __attribute__((section(".psram_bss")));
uint32_t pd_kind[6] __attribute__((section(".psram_bss")));     /* no access, SRAM, PSRAM load, PSRAM store, flash, not known */
/* by the guest's EIP of the trace (tcore): samples, those at a PSRAM load, at a store */
extern uint32_t jit32_who(uint32_t pc) __attribute__((weak));
extern void jit32_dump(uint32_t ip) __attribute__((weak));
#define TS_N 448u
static struct { uint32_t ip; uint16_t n, load, store; } ts[TS_N] __attribute__((section(".psram_bss")));
static uint32_t ts_lost, ts_all, tf_ip;
static uint16_t tf[320] __attribute__((section(".psram_bss")));    /* "tf EIP": within that trace, by 2 bytes */
extern uint32_t jit32_who_at;
static int ts_last;
static void __not_in_flash_func(pd_note)(uint32_t pc, const uint32_t *frame, const uint32_t *high)
{
    #define REG(n) ((n) < 4 ? frame[n] : (n) < 12 ? high[(n) - 4] : (n) == 12 ? frame[4] : (n) == 13 ? (uint32_t)(frame + 8) : (n) == 14 ? frame[5] : pc)
    if ((pc >> 28) != 2 && (pc >> 28) != 1) return;
    const uint16_t *const p = (const uint16_t *)(uintptr_t)(pc & ~1u);
    const uint32_t a = p[-2], b = p[-1];
    uint32_t at = 0;
    bool store = false, known = true;
    if ((a & 0xF800u) == 0xF800u && (a & 0xFE00u) == 0xF800u) {             /* LDR/STR{B,H,W}, wide */
        const unsigned n = a & 15u, t = b >> 12;
        store = !(a & 0x10u);
        if (n == 15) at = (pc & ~3u) + (b & 0xFFFu);
        else if (a & 0x80u) at = REG(n) + (b & 0xFFFu);
        else if (b & 0x800u) at = (b & 0x400u) ? REG(n) + ((b & 0x200u) ? (b & 0xFFu) : -(b & 0xFFu)) : REG(n);
        else at = REG(n) + (REG(b & 15u) << ((b >> 4) & 3u));
        if (!store && n == t) known = false;
    } else if ((a & 0xFE40u) == 0xE840u) {                                  /* LDRD/STRD */
        store = !(a & 0x10u);
        at = REG(a & 15u) + ((a & 0x100u) ? ((a & 0x80u) ? 4u * (b & 0xFFu) : -4u * (b & 0xFFu)) : 0u);
    } else if ((b & 0xF000u) == 0x5000u) {                                  /* register offset */
        const unsigned op = b >> 9 & 7u;
        store = op < 3u;
        at = REG(b >> 3 & 7u) + REG(b >> 6 & 7u);
        if (!store && ((b & 7u) == (b >> 3 & 7u) || (b & 7u) == (b >> 6 & 7u))) known = false;
    } else if ((b & 0xE000u) == 0x6000u || (b & 0xF000u) == 0x8000u) {      /* immediate */
        const unsigned size = (b & 0xF000u) == 0x8000u ? 1u : (b & 0x1000u) ? 0u : 2u;
        store = !(b & 0x800u);
        at = REG(b >> 3 & 7u) + ((b >> 6 & 31u) << size);
        if (!store && (b & 7u) == (b >> 3 & 7u)) known = false;
    } else {
        pd_kind[0]++;
        return;
    }
    if (!known) { pd_kind[5]++; return; }
    at &= ~0x04000000u;                     /* (the alias that is not cached) */
    if (at - 0x11000000u < (PD_PAGES << 12)) {
        uint16_t *const h = (store ? pd_store : pd_load) + ((at - 0x11000000u) >> 12);
        if (*h != 0xFFFFu) ++*h;
        pd_kind[store ? 3 : 2]++;
        ts_last = store ? 2 : 1;
    } else
        pd_kind[at >> 28 == 1u ? 4 : 1]++;
}
void __not_in_flash_func(ps_record)(const uint32_t *frame, const uint32_t *high) {
    const uint32_t pc = frame[6];
    ps_total++;
    ts_last = 0;
    pd_note(pc, frame, high);
    if (jit32_who) {
        const uint32_t ip = jit32_who(pc);
        if (ip) {
            uint32_t k = (ip ^ ip >> 10) % TS_N;
            unsigned tries = 16;
            while (tries && ts[k].ip && ts[k].ip != ip) { k = (k + 1u) % TS_N; tries--; }
            ts_all++;
            if (ip == tf_ip && (pc - jit32_who_at) / 2u < 320u) tf[(pc - jit32_who_at) / 2u]++;
            if (!tries) ts_lost++;
            else if (ts[k].n < 0xFFFFu) { ts[k].ip = ip; ts[k].n++; ts[k].load += ts_last == 1; ts[k].store += ts_last == 2; }
        }
    }
    if (hle_pc) {
        const CPUI386 *cpu = *(CPUI386 *const *)hle_pc;     /* (PC's first field) */
        if (!(cpu->cr0 & 1)) {
            ps_real++;
            const uint32_t lin = cpu->seg[1].base + (cpu->ip & 0xffff);   /* (CS) */
            if (lin < 0x100000u && ps_ghist[lin >> PS_GSHIFT] != 0xffffu)
                ps_ghist[lin >> PS_GSHIFT]++;
        }
        else if (cpu->flags & 0x20000u)
            ps_v86++;
    }
    const uint32_t off = pc - PS_BASE;
    if (off >= PS_SPAN) {
        const uint32_t f = pc - PS_FBASE;
        if (f < PS_FSPAN)
            ps_fhist[f >> PS_FSHIFT]++;
        else
            ps_outside++;
        return;
    }
    ps_hist[off >> PS_SHIFT]++;
}

/*
 * Naked so the exception frame is where the hardware left it. A normal C
 * handler's prologue would push registers first and the stacked PC would
 * no longer be at a known offset.
 *
 * EXC_RETURN bit 2 selects which stack the frame is on; the PC sits at
 * offset 24 of the eight-word hardware frame. r0-r3/r12 are already
 * stacked by the exception, so ps_record may clobber them freely.
 */
__attribute__((naked)) void __not_in_flash_func(isr_systick)(void) {
    __asm volatile(
        "mov   r0, lr            \n"
        "tst   r0, #4            \n"
        "ite   eq                \n"
        "mrseq r0, msp           \n"
        "mrsne r0, psp           \n"
        "push  {r3-r11, lr}      \n"   /* (keeps 8-byte alignment) */
        "add   r1, sp, #4        \n"
        "bl    ps_record         \n"
        "pop   {r3-r11, lr}      \n"
        "bx    lr                \n"
    );
}

void ps_init(uint32_t sys_hz, uint32_t sample_hz) {
    memset(ps_hist, 0, sizeof(ps_hist));
    ps_total = 0;
    ps_outside = 0;

    uint32_t reload = sys_hz / sample_hz;
    if (reload > 0x00FFFFFFu) reload = 0x00FFFFFFu;   /* 24-bit */
    if (reload < 2u) reload = 2u;

    systick_hw->csr = 0;
    systick_hw->rvr = reload - 1u;
    systick_hw->cvr = 0;
    /* CLKSOURCE=processor | TICKINT | ENABLE */
    systick_hw->csr = (1u << 2) | (1u << 1) | (1u << 0);
}

void ps_stop(void) { systick_hw->csr = 0; }

/* the XIP cache's own counters (every cached flash and PSRAM access, and
 * the hits among them; written to clear) */
#define XIP_CTR_HIT (*(volatile uint32_t *)(XIP_CTRL_BASE + XIP_CTR_HIT_OFFSET))
#define XIP_CTR_ACC (*(volatile uint32_t *)(XIP_CTRL_BASE + XIP_CTR_ACC_OFFSET))

static uint64_t ps_cycle0, ps_us0;          /* the guest's instructions, the time, at ps_clear */

static uint64_t ps_guest_insns(void) {
    if (!hle_pc)
        return 0;
    const CPUI386 *cpu = *(CPUI386 *const *)hle_pc;
    return cpu->cycle;
}

void ps_clear(void) {
    XIP_CTR_HIT = 0;
    XIP_CTR_ACC = 0;
    ps_cycle0 = ps_guest_insns();
    ps_us0 = time_us_64();
    extern uint32_t cpu_stat_pe_switches;
    cpu_stat_pe_switches = 0;
    ps_real = ps_v86 = 0;
    memset(ps_hist, 0, sizeof(ps_hist));
    memset(ps_fhist, 0, sizeof(ps_fhist));
    memset(ps_ghist, 0, sizeof(ps_ghist));
    memset(pd_load, 0, sizeof(pd_load));
    memset(pd_store, 0, sizeof(pd_store));
    memset(pd_kind, 0, sizeof(pd_kind));
    memset(ts, 0, sizeof(ts));
    ts_lost = ts_all = 0;
    ps_total = 0;
    ps_outside = 0;
}

/* the PSRAM pages waited for: "pd PAGE LOADS STORES" */
void pd_report(int top) {
    static uint8_t taken[PD_PAGES / 8] __attribute__((section(".psram_bss")));
    memset(taken, 0, sizeof taken);
    static const char *const kinds[6] = { "no access", "SRAM", "PSRAM loads", "PSRAM stores", "flash", "not known" };
    printf("pd: %lu samples:", (unsigned long)ps_total);
    for (int k = 0; k < 6; k++)
        printf(" %s %lu%s", kinds[k], (unsigned long)pd_kind[k], k < 5 ? "," : "\n");
    for (int k = 0; k < top; k++) {
        uint32_t best = 0;
        int bi = -1;
        for (unsigned i = 0; i < PD_PAGES; i++)
            if (!(taken[i >> 3] & (1u << (i & 7))) && (uint32_t)pd_load[i] + pd_store[i] > best) {
                best = (uint32_t)pd_load[i] + pd_store[i];
                bi = (int)i;
            }
        if (bi < 0) break;
        taken[bi >> 3] |= 1u << (bi & 7);
        printf("pd %06lx %u %u\n", (unsigned long)bi << 12, pd_load[bi], pd_store[bi]);
    }
}

/* "ts EIP SAMPLES LOADS STORES", all; "ts EIP": that trace's code */
void ts_report(const char *arg)
{
    if (*arg == 'f') { tf_ip = strtoul(arg + 1, NULL, 16); memset(tf, 0, sizeof tf); return; }
    if (*arg == 'p') { for (unsigned k = 0; k < 320u; k++) if (tf[k]) printf("tf %03x %u\n", k * 2u, tf[k]); return; }
    if (*arg) { if (jit32_dump) jit32_dump(strtoul(arg, NULL, 16)); return; }
    printf("ts: %lu in traces, %lu lost\n", ts_all, ts_lost);
    for (unsigned k = 0; k < TS_N; k++)
        if (ts[k].n > ts_all / 1000u) printf("ts %08lx %u %u %u\n", ts[k].ip, ts[k].n, ts[k].load, ts[k].store);
}

/* the guest's hottest 256-byte blocks: "gps LINEAR COUNT" */
void ps_greport(int top) {
    static uint8_t taken[PS_GBUCKETS / 8];
    memset(taken, 0, sizeof taken);
    uint32_t total = 0;
    for (unsigned i = 0; i < PS_GBUCKETS; i++)
        total += ps_ghist[i];
    printf("gps: %lu real-mode samples\n", (unsigned long)total);
    for (int k = 0; k < top; k++) {
        uint32_t best = 0;
        int bi = -1;
        for (unsigned i = 0; i < PS_GBUCKETS; i++)
            if (!(taken[i >> 3] & (1u << (i & 7))) && ps_ghist[i] > best) {
                best = ps_ghist[i];
                bi = (int)i;
            }
        if (bi < 0)
            break;
        taken[bi >> 3] |= 1u << (bi & 7);
        printf("gps %05lx %lu %lu.%lu%%\n", (unsigned long)((uint32_t)bi << PS_GSHIFT), (unsigned long)best,
               (unsigned long)(best * 100u / (total ? total : 1)), (unsigned long)(best * 1000u / (total ? total : 1) % 10));
    }
}

/* the hottest buckets, SRAM and flash together: "ps ADDR COUNT" lines, the
 * addresses for addr2line / nm against the ELF */
extern void xj_who(uint32_t at, uint32_t n) __attribute__((weak));
#define ps_who xj_who
void ps_report(int top) {
    static uint8_t taken_r[PS_BUCKETS / 8];
    static uint8_t taken_f[PS_FBUCKETS / 8] __attribute__((section(".psram_bss")));
    memset(taken_r, 0, sizeof taken_r);
    memset(taken_f, 0, sizeof taken_f);
    uint32_t total = ps_total, flash = 0;
    for (unsigned i = 0; i < PS_FBUCKETS; i++)
        flash += ps_fhist[i];
    printf("ps: total %lu sram %lu flash %lu other %lu\n", (unsigned long)total,
           (unsigned long)(total - flash - ps_outside), (unsigned long)flash, (unsigned long)ps_outside);
    {
        uint32_t acc = XIP_CTR_ACC, hit = XIP_CTR_HIT;
        printf("ps: XIP cache accesses %lu hits %lu (%lu.%lu%%), misses %lu\n", (unsigned long)acc,
               (unsigned long)hit, (unsigned long)(acc ? (uint64_t)hit * 100u / acc : 0),
               (unsigned long)(acc ? (uint64_t)hit * 1000u / acc % 10 : 0), (unsigned long)(acc - hit));
    }
    {
        uint64_t n = ps_guest_insns() - ps_cycle0, us = time_us_64() - ps_us0;
        uint32_t mhz = clock_get_hz(clk_sys) / 1000000u;
        printf("ps: guest instructions %llu in %llu ms: %lu k/s, %lu.%lu cycles each\n",
               (unsigned long long)n, (unsigned long long)(us / 1000), (unsigned long)(us ? n * 1000u / us : 0),
               (unsigned long)(n ? us * mhz / n : 0), (unsigned long)(n ? us * mhz * 10u / n % 10 : 0));
    }
    extern uint32_t cpu_stat_pe_switches;
    printf("ps: guest real mode %lu.%lu%% v86 %lu.%lu%%, PE switches %lu\n",
           (unsigned long)(ps_real * 100u / (total ? total : 1)), (unsigned long)(ps_real * 1000u / (total ? total : 1) % 10),
           (unsigned long)(ps_v86 * 100u / (total ? total : 1)), (unsigned long)(ps_v86 * 1000u / (total ? total : 1) % 10),
           (unsigned long)cpu_stat_pe_switches);
    for (int k = 0; k < top; k++) {
        uint32_t best = 0, addr = 0;
        int bi = -1, bf = 0;
        for (unsigned i = 0; i < PS_BUCKETS; i++)
            if (!(taken_r[i >> 3] & (1u << (i & 7))) && ps_hist[i] > best) {
                best = ps_hist[i]; bi = (int)i; bf = 0;
            }
        for (unsigned i = 0; i < PS_FBUCKETS; i++)
            if (!(taken_f[i >> 3] & (1u << (i & 7))) && ps_fhist[i] > best) {
                best = ps_fhist[i]; bi = (int)i; bf = 1;
            }
        if (bi < 0 || !best)
            break;
        if (bf) {
            taken_f[bi >> 3] |= 1u << (bi & 7);
            addr = PS_FBASE + ((uint32_t)bi << PS_FSHIFT);
        } else {
            taken_r[bi >> 3] |= 1u << (bi & 7);
            addr = PS_BASE + ((uint32_t)bi << PS_SHIFT);
        }
        printf("ps %08lx %c %lu %lu.%lu%%", (unsigned long)addr, bf ? 'f' : 's', (unsigned long)best,
               (unsigned long)(best * 100u / (total ? total : 1)), (unsigned long)(best * 1000u / (total ? total : 1) % 10));
        if (!bf && ps_who)
            ps_who(addr, 1u << PS_SHIFT);
        printf("\n");
    }
}
#endif /* PC_SAMPLE */
