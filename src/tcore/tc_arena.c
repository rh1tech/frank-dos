/*
 * tcore: who has the SRAM of the traces (of murm386's src/fdos/xlat/
 * xlat_cache.c the parts for its JITMODE 2, MIT, see LICENSE).
 *
 * The arena is what the overlay's largest variant leaves behind this core's
 * code. In real mode all of it is for the traces of fast16. A program that
 * goes on in protected mode gets fast32 there, copied from flash: what all of
 * its variants have, and one of them (flat memory; paging or segments with a
 * base; 16-bit code), and behind it the traces for that.
 */
#include "hardware/structs/xip_ctrl.h"
#include "platform.h"
#include "tc_vga.h"
#include "lent_code.h"
#include "fast16_jit.h"
#include "tcore.h"
#include "xlat/xlat.h"
#include "../gfx_mem.h"
#include "hardware/structs/timer.h"
#include "hardware/structs/bus_ctrl.h"
#include <stdio.h>

#define ALIGN8(n) (((n) + 7u) & ~7u)

extern uint8_t __tc_arena_start__[], __xlat_arena_end__[];
extern uint8_t __fast32_start__[], __fast32_own__[];
extern uint8_t __fast32f_end__[], __fast32p_end__[], __fast32s_end__[];
extern const uint8_t __fast32_source__[], __fast32f_source__[], __fast32p_source__[], __fast32s_source__[];

uint8_t xlat_policy = XLAT_POLICY_FASTER;
xlat_stats_t xlat_stats;

/* ---- the x86 code that has traces ---------------------------------------- */
uint8_t xlat_code_map[XLAT_CODE_MAP_BYTES];
uint32_t xlat_write_lo, xlat_write_hi;

void __not_in_flash_func(xlat_record_write)(uint32_t linear, uint32_t len)
{
    if (fast32_loaded && !fast32_16) { jit32_note_write(linear, len); return; }  /* (the marks are fast32's traces') */
    if (!xlat_write_hi || linear < xlat_write_lo) xlat_write_lo = linear;
    if (linear + len > xlat_write_hi) xlat_write_hi = linear + len;
}
void __not_in_flash_func(xlat_note_host_write)(uint32_t linear, uint32_t len)
{
    if (!len || linear >= XLAT_CODE_LIMIT) return;
    if (len > XLAT_CODE_LIMIT - linear) len = XLAT_CODE_LIMIT - linear;
    const uint32_t end = (linear + len - 1u) >> XLAT_CODE_BLOCK_SHIFT;
    for (uint32_t b = linear >> XLAT_CODE_BLOCK_SHIFT; b <= end; ++b) {
        if (!(b & 7u) && !xlat_code_map[b >> 3]) { b |= 7u; continue; }
        if (xlat_code_map[b >> 3] & 1u << (b & 7u)) {
            const uint32_t from = b << XLAT_CODE_BLOCK_SHIFT;
            const uint32_t lo = linear > from ? linear : from;
            const uint32_t hi = linear + len < from + (1u << XLAT_CODE_BLOCK_SHIFT) ? linear + len : from + (1u << XLAT_CODE_BLOCK_SHIFT);
            xlat_record_write(lo, hi - lo);
        }
    }
}
void xlat_sync_code(void *start, uint32_t len)
{
    (void)start;
    (void)len;
    __asm volatile("dsb 0xf\n\tisb 0xf" ::: "memory");
}
static uint32_t tc_stack_least = ~0u;
uint32_t xlat_stack_free(void)
{
    extern char __scratch_y_end__[];
    volatile char here;
    const uint32_t room = (uint32_t)((uintptr_t)&here - (uintptr_t)__scratch_y_end__);
    if (room < tc_stack_least) tc_stack_least = room;
    return room;
}

/* ---- the traces' memory ---------------------------------------------------- */
static uint8_t *traces_block;
static bool stacks_there;               /* native stacks are in that memory: no traces */
volatile unsigned char arm_native_app_depth;    /* (murm386's name) a native program runs: no block goes past the XIP cache */
void tcore_memory(void *psram) { traces_block = psram; }
struct jit_spare jit_spare[2];
void tcore_spare(void *sram, uint32_t size)
{
    for (unsigned k = 0; k < 2u; ++k)
        if (!jit_spare[k].size) {
            jit_spare[k] = (struct jit_spare){ (uint8_t *)ALIGN8((uintptr_t)sram), (size - 8u) & ~7u };
            return;
        }
}
void *jit16_memory(uint32_t size)
{
    return size <= TCORE_TABLES && !stacks_there ? traces_block : NULL;
}

bool jit16_lent;
static void traces_home(uint8_t *where, uint32_t size);
static void room_back(void);
static void room_offer(void);
uint8_t *jit16_arena(uint32_t *size)
{
    *size = (uint32_t)(__xlat_arena_end__ - __tc_arena_start__);
    traces_home(__tc_arena_start__, *size);
    gfx_offer = room_offer;
    return __tc_arena_start__;
}

/* ---- fast32 ------------------------------------------------------------------ */
bool fast32_loaded, fast32_paged, fast32_16;
uint8_t fast32_asked;
uint32_t fast32_ran[2];
uint32_t fast32_sixteen_many;

static void bring(uint8_t *to, const uint8_t *from, const uint8_t *end)
{
    memcpy(to, from, (size_t)(end - to));
    xlat_sync_code(to, 0);
}
static void fast32_put(unsigned variant)
{
    uint8_t *end;
    fast32_paged = variant == FAST32_PAGED;
    fast32_16 = variant == FAST32_16;
    fast32_ran[0] = fast32_ran[1] = 0;
    if (fast32_paged) bring(__fast32_own__, __fast32p_source__, end = __fast32p_end__);
    else if (fast32_16) bring(__fast32_own__, __fast32s_source__, end = __fast32s_end__);
    else bring(__fast32_own__, __fast32f_source__, end = __fast32f_end__);
    end = (uint8_t *)ALIGN8((uintptr_t)end);
    /* (f32p_pages is at the end) */
    const uint32_t size = (uint32_t)(__xlat_arena_end__ - end) - (fast32_paged ? F32P_TABLE_BYTES : 0u);
    traces_home(end, size);
    if (fast32_16) jit16_protected_start(end, size);
    else jit32_start(end, size, fast32_paged);
    if (fast32_paged) fast32p_start();
}
bool fast32_other(unsigned variant)
{
    /* Each time costs a copy of the code: not for a few instructions */
    if (jit16_busy || (variant != FAST32_16 && ++fast32_asked < 16u)) return false;
    fast32_asked = 0;
    room_back();
    fast32_tables_away();
    if (fast32_16) jit16_protected_stop();
    else jit32_stop();
    if (fast32_16 && fast32_sixteen_many < 64u * FAST32_MANY) fast32_sixteen_many *= 2u;  /* (it goes again) */
    fast32_put(variant);
    return true;
}
/* run_guest(), no trace on the stack: for nearly only 16-bit code of
 * protected mode its own variant. (32-bit code brings the others back.) */
void fast32_look(void)
{
    const uint32_t other = fast32_ran[0], own = fast32_ran[1];
    if (other / 8u + own < fast32_sixteen_many) return;
    fast32_ran[0] = fast32_ran[1] = 0;
    if (!fast32_16 && own / 7u > other) fast32_other(FAST32_16);
}
bool fast32_load(uint32_t now)
{
    /* Real-mode programs that only visit protected mode keep the traces:
     * of the instructions since the first of 64 calls (up to 1024 each)
     * a quarter must be protected-mode code. */
    static uint32_t from, calls;
    if (!calls++)
        from = now;
    if (calls < 64u)
        return false;
    calls = 0;
    if (now - from > 4u * 64u * 1024u || jit16_busy)    /* (busy: a trace is on the stack) */
        return false;
    room_back();
    jit16_lent = true;
    jit16_flush();
    bring(__fast32_start__, __fast32_source__, __fast32_own__);         /* what all have */
    fast32_sixteen_many = FAST32_MANY;
    fast32_put(FAST32_FLAT);
    return fast32_loaded = true;
}
void fast32_unload(void)
{
    if (!fast32_loaded) return;
    room_back();
    fast32_tables_away();
    fast32_loaded = false;
    if (fast32_16) jit16_protected_stop();
    else jit32_stop();
    fast32_16 = false;
    traces_home(__tc_arena_start__, (uint32_t)(__xlat_arena_end__ - __tc_arena_start__));
    jit16_lent = false;
    jit16_flush();
}

/* ---- the VGA's SRAM past 64 KB, while the guest is in mode 13h -------------
 * gfx_offer: main.c, mode 13h for 100 ms (no trace on the stack there).
 * gfx_reclaim: vga.c, a register write that ends it: at once, or when a trace
 * runs (it may be in that memory) as soon as it is left: traces_room(). Until
 * then the VGA has a copy in PSRAM (gfx_near). */
_Static_assert(TCORE_PSRAM - TCORE_TABLES >= GFX_LENT_BYTES, "");
bool tc_in_trap;                        /* bios_escape(): no trace is on the stack */
static bool room_lent;
static uint32_t room_wait, room_next;   /* us */
static uint8_t *home_at;
static uint32_t home_bytes;
static void room_other(uint8_t *where, uint32_t size)
{
    if (fast32_loaded && !fast32_16) jit32_move(where, size);
    else jit16_move(where, size);
}
/* The functions of lent_code.h to there. A BL or B.W out of them would go
 * wrong: none, then. */
#define LENT_LEAST 0x18000u             /* what the traces must have beside it */
static bool lend_code(uint8_t *place, uint32_t size)
{
    const uint32_t by = (uint32_t)(uintptr_t)place - (uint32_t)(uintptr_t)__start_lent_text;
    const uint16_t *const code = (const uint16_t *)(const void *)place;
    memcpy(place, __start_lent_text, size);
    for (uint32_t k = 0; k + 1u < size / 2u; ++k) {
        const uint32_t a = code[k];
        if (a < 0xE800u) continue;                                      /* 16 bits */
        const uint32_t b = code[++k];
        if (a >> 11 != 0x1Eu || (b & 0x9000u) != 0x9000u || ((k & 1u) && b == 0xFFFFu)) continue;       /* (0xFFFFFnnn) */
        const uint32_t s = a >> 10 & 1u, i1 = ~(b >> 13 ^ s) & 1u, i2 = ~(b >> 11 ^ s) & 1u;
        const int32_t to = (int32_t)((s << 24 | i1 << 23 | i2 << 22 | (a & 0x3FFu) << 12 | (b & 0x7FFu) << 1) << 7) >> 7;
        if (2u * k + 2u + (uint32_t)to >= size) return false;
    }
    xlat_sync_code(place, size);
    fast32p_lent(by);
    return true;
}
static void room_back(void)
{
    if (!room_lent) return;
    room_lent = false;
    if (lent_code) fast32p_lent(0);
    bus_ctrl_hw->priority &= ~BUSCTRL_BUS_PRIORITY_PROC0_BITS;
    room_other(home_at, home_bytes);
    memcpy(gfx_buffer + GFX_LEND_FROM, gfx_hi - GFX_LENT_BYTES, GFX_LENT_BYTES);
    gfx_near = GFX_LO_BYTES;
    vga_direct_anew();
    gfx_reclaim = NULL;
    room_next = timer_hw->timerawl + room_wait;
    if (room_wait < 32u << 20) room_wait *= 2u;
}
static void room_reclaim(void)
{
    if (jit16_busy && !tc_in_trap) vga_lent_look = true;
    else room_back();
}
void traces_room(void)
{
    vga_lent_look = false;
    if (!vga_high_free()) room_back();
}
static void room_offer(void)
{
    if (room_lent || stacks_there || jit16_busy || (int32_t)(timer_hw->timerawl - room_next) < 0) return;
    if (!(fast32_loaded && !fast32_16 ? jit32_full() : jit16_full())) return;
    memcpy(gfx_hi - GFX_LENT_BYTES, gfx_buffer + GFX_LEND_FROM, GFX_LENT_BYTES);
    gfx_near = GFX_LEND_FROM;
    vga_direct_anew();
    room_lent = true;
    /* (core 1 waits when both want the same bank: it has a line's time to draw one) */
    bus_ctrl_hw->priority |= BUSCTRL_BUS_PRIORITY_PROC0_BITS;
    gfx_reclaim = room_reclaim;
    uint32_t size = GFX_LENT_BYTES;
    const uint32_t code = ((uint32_t)(__stop_lent_text - __start_lent_text) + 7u) & ~7u;      /* (constants are read relative to a PC that is a multiple of 4) */
    if (fast32_loaded && fast32_paged && size >= LENT_LEAST + code && lend_code(gfx_buffer + GFX_LEND_FROM + size - code, code))
        size -= code;
    room_other(gfx_buffer + GFX_LEND_FROM, size);
}
/* the traces begin anew, at home here */
static void traces_home(uint8_t *where, uint32_t size)
{
    room_back();
    home_at = where;
    home_bytes = size;
    room_wait = 1u << 18;
    room_next = timer_hw->timerawl;
}

bool tcore_stacks_enter(void)
{
    if (stacks_there) return true;
    if (jit16_busy && !tc_in_trap) return false;
    room_back();
    stacks_there = true;
    arm_native_app_depth = 1;
    if (!fast32_loaded) jit16_release();
    else if (fast32_16) jit16_protected_stop();
    else jit32_stop();
    return true;
}
void tcore_stacks_leave(void)
{
    if (!stacks_there) return;
    stacks_there = false;
    arm_native_app_depth = 0;
    traces_home(home_at, home_bytes);
    gfx_offer = room_offer;
    if (!fast32_loaded) return;         /* (jit16_ready() has them again) */
    if (fast32_16) jit16_protected_start(home_at, home_bytes);
    else jit32_start(home_at, home_bytes, fast32_paged);
}

/* ---- the machine's side -------------------------------------------------------- */
void __not_in_flash_func(tcore_note_write)(uint32_t address, uint32_t n)
{
    if (address < XLAT_CODE_LIMIT) xlat_note_host_write(address, n);
    if (fast32_loaded && !fast32_16 && address + n > 0x100000u) jit32_note_write(address, n);
}
void tcore_flush(void)
{
    xlat_write_hi = 0;
    memset(xlat_code_map, 0, sizeof(xlat_code_map));
    if (fast32_loaded && !fast32_16) jit32_flush();
    else jit16_flush();
}
bool fast32_keeps(void) { return fast32_loaded && fast32_paged; }
/* CR0.PG changed. (fast32p's traces have an epoch for that) */
void xlat_paging(void)
{
    if (!fast32_keeps()) tcore_flush();
}
static void report(const char *name, const jit16_stats_t *s)
{
    printf("%s: %lu traces (%lu now), %lu instructions, %lu bytes; %lu tried, %lu killed, %lu evicted, %lu flushes, %lu compactions, %lu cold, %lu from the shelf\n",
           name, s->traces, s->live, s->insns, s->bytes, s->attempts, s->killed, s->evicted, s->flushes, s->compactions, s->cold, s->shelved);
}
extern uint32_t tc_slices;
void tcore_past_report(void);           /* tcore.inl */
void jit32_room_report(void);
void tcore_report(void)
{
    static uint32_t r_at, r_us;
    const uint32_t us = timer_hw->timerawl, n = (uint32_t)tcore_retired(), hit = xip_ctrl_hw->ctr_hit, acc = xip_ctrl_hw->ctr_acc;
    const uint32_t ms = (us - r_us) / 1000u + 1u;
    printf("since the last report: %lu ms, %lu instructions/ms, XIP %lu accesses/ms, %lu misses/ms\n", ms, (n - r_at) / ms,
           acc / ms, (acc - hit) / ms);
    r_at = n; r_us = us;
    xip_ctrl_hw->ctr_hit = xip_ctrl_hw->ctr_acc = 0;
    report("fast16", &jit16_stats);
    report("fast32", &jit32_stats);
    if (fast32_loaded && !fast32_16) jit32_room_report();
    printf("display memory %s%s\n", room_lent ? "lent" : "not lent", lent_code ? ", with code" : "");
    tcore_past_report();
    printf("fast32 %s%s, stack free %lu, least %lu, slices %lu, instructions %lu\n",
           !fast32_loaded ? "out" : fast32_paged ? "paged" : fast32_16 ? "16-bit" : "flat", jit16_lent ? " (lent)" : "",
           (unsigned long)xlat_stack_free(), (unsigned long)tc_stack_least, (unsigned long)tc_slices, (unsigned long)tcore_retired());
}
