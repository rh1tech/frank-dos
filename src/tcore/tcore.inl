/*
 * tcore: the host side of the core, as the end of xrip.c (murm386 has its
 * murm_adapter.inl there). The machine's CPU is CPUI386: the BIOS, the DOS
 * kernel and the devices know no other. This core has its own state; a slice
 * begins with a copy of ours (tc_in) and ends with one back (tc_out), and so
 * does each trap (0F FF) on its way to native code.
 */
#include "tcore.h"
#include "tc_vga.h"
#include "xlat/xlat.h"
#include "hardware/structs/timer.h"

static CPU tc_cpu;
uint32_t tc_mem_size;
static uint32_t tc_retired;             /* `retired` when it was last added to CPUI386's cycle */

/* ---- memory past what XRIP reads directly ----------------------------- */
static bool open_bus(uint32_t address)
{
    return address >= phys_mem_size && !VGA_WINDOW(address);
}
static uint8_t physical_read_byte(uint32_t address)
{
    return open_bus(address) ? 0xff : pload8(address);
}
static void physical_write_byte(uint32_t address, uint8_t value)
{
    if (!open_bus(address))
        pstore8(address, value);
}
/* Split at unaligned accesses: the VGA's window and the top of RAM are decoded
 * for each byte when an operand crosses one of them. */
#define PHYSICAL_WIDE(bits, type)                                               \
static type bus_read##bits(uint32_t address)                                    \
{                                                                               \
    if (!(address & (sizeof(type) - 1u)))                                       \
        return open_bus(address) ? (type)~0u : pload##bits(address);            \
    type value = 0;                                                             \
    for (unsigned byte = 0; byte < sizeof(type); ++byte)                        \
        value |= (type)physical_read_byte(address + byte) << (byte * 8);        \
    return value;                                                               \
}                                                                               \
static void bus_write##bits(uint32_t address, type value)                       \
{                                                                               \
    if (!(address & (sizeof(type) - 1u))) {                                     \
        if (!open_bus(address)) pstore##bits(address, value);                   \
        return;                                                                 \
    }                                                                           \
    for (unsigned byte = 0; byte < sizeof(type); ++byte)                        \
        physical_write_byte(address + byte, (uint8_t)(value >> (byte * 8)));    \
}
PHYSICAL_WIDE(16, uint16_t)
PHYSICAL_WIDE(32, uint32_t)
#undef PHYSICAL_WIDE

uint32_t pc_guest_video_copy(uint32_t src, uint32_t dst, uint32_t len)
{
    if (src < 0xA0000u) {
        if (len > 0xA0000u - src) len = 0xA0000u - src;
    } else if (src - HMA_START < extended_memory_size) {
        if (len > extended_memory_size - (src - HMA_START)) len = extended_memory_size - (src - HMA_START);
    } else return 0;
    return pc_guest_video_write(src, PC_RAM + src, dst, len);
}
uint32_t pc_guest_video_write(uint32_t src, const uint8_t *data, uint32_t dst, uint32_t len)
{
    const uint32_t at = dst - 0xA0000u;
    if (at >= 0x10000u) return 0;
    if (len > 0x10000u - at) len = 0x10000u - at;
    if (vga_direct.linear) {
        uint8_t *d = (uint8_t *)vga_direct.linear + dst;
        /* (lent, the display memory is in PSRAM: whole lines of it past the cache) */
        const uint32_t head = -(uint32_t)(uintptr_t)d & 7u;
        uint32_t k = 0;
        if (len >= 64u && PAST_PSRAM(d)) {
            memcpy(d, data, head);
            k = head + past_copy(d + head, data + head, len - head);
        }
        memcpy(d + k, data + k, len - k);
        return len;
    }
    return vga_planes_run(at, data, 0, len);
}

/* ---- the two CPUs ------------------------------------------------------ */
enum { OURS_LDT = 6, OURS_TR = 7 };     /* (i386.c: SEG_LDT, SEG_TR) */
#define OURS_BIG (1u << 14)             /* (its SEG_D_BIT, SEG_B_BIT) */

static __attribute__((noinline)) void __not_in_flash_func(tc_in)(CPUI386 *o)
{
    CPU *const c = &tc_cpu;
    memcpy(c->gprx, o->gprx, sizeof(c->gprx));
    c->flags.value = cpu_getflags(o) | 2u;
    flags_op = 0;
    if (cr0 != (o->cr0 | CR0_ET)) set_cr0(o->cr0 | CR0_ET);
    cr2 = o->cr2;
    if (cr3 != o->cr3) { cr3 = o->cr3; flush_tlb(); }
    for (unsigned i = 0; i < 6u; ++i) {
        segregs[i] = (uint16_t)o->seg[i].sel;
        segment_base[i] = o->seg[i].base;
    }
    cpl = (uint8_t)ours_cpl(o);
    supervisor_access = 0;
    set_code32(!o->code16);
    stack32 = o->sp_mask == 0xffffffffu;
    gdtr = (table_register_t) {o->gdt.base, o->gdt.limit};
    idtr = (table_register_t) {o->idt.base, o->idt.limit};
    ldtr_selector = (uint16_t)o->seg[OURS_LDT].sel;
    ldtr = (table_register_t) {o->seg[OURS_LDT].base, o->seg[OURS_LDT].limit};
    tr_selector = (uint16_t)o->seg[OURS_TR].sel;
    tr = (table_register_t) {o->seg[OURS_TR].base, o->seg[OURS_TR].limit};
    tss32 = (o->seg[OURS_TR].flags & 8u) != 0;
    halted = o->halt;
    XRIP_IP = o->next_ip;
}

static __attribute__((noinline)) void __not_in_flash_func(tc_out)(CPUI386 *o)
{
    CPU *const c = &tc_cpu;
    memcpy(o->gprx, c->gprx, sizeof(c->gprx));
    o->cc.mask = 0;
    o->flags = flags_now()->value;
    o->cr0 = cr0;
    o->cr2 = cr2;
    if (o->cr3 != cr3) o->cr3 = cr3;
    for (unsigned i = 0; i < 6u; ++i) {
        const uint32_t big = i == regcs ? code32 : i == regss ? stack32 : 1u;
        const uint32_t kind = (i == regcs ? 0x9Bu : 0x93u) | (protected_mode && big ? OURS_BIG : 0u) | (uint32_t)cpl << 5;
        if (o->seg[i].sel == segregs[i] && o->seg[i].base == segment_base[i] && o->seg[i].flags == kind) continue;
        o->seg[i].sel = segregs[i];
        o->seg[i].base = segment_base[i];
        o->seg[i].limit = protected_mode && !v86 ? 0xffffffffu : 0xffffu;
        o->seg[i].flags = kind;
    }
    ours_set_cpl(o, cpl);
    o->code16 = !code32;
    o->sp_mask = stack32 ? 0xffffffffu : 0xffffu;
    o->gdt.base = gdtr.base, o->gdt.limit = gdtr.limit;
    o->idt.base = idtr.base, o->idt.limit = idtr.limit;
    o->seg[OURS_LDT].sel = ldtr_selector, o->seg[OURS_LDT].base = ldtr.base, o->seg[OURS_LDT].limit = ldtr.limit;
    o->seg[OURS_TR].sel = tr_selector, o->seg[OURS_TR].base = tr.base, o->seg[OURS_TR].limit = tr.limit;
    o->seg[OURS_TR].flags = (o->seg[OURS_TR].flags & ~0xFu) | (tss32 ? 0xBu : 0x3u);
    o->halt = halted;
    o->prefetch_base = (u32)-1;
    o->ip = o->next_ip = XRIP_IP;
    o->cycle += (long)((uint32_t)retired - tc_retired);
    tc_retired = (uint32_t)retired;
}

/* 0F FF <id>, at firstip: native code (hle/hle.c). It leaves our CPU where the
 * guest goes on; false: out of the slice, the kernel is next. */
static bool bios_escape(uint8_t id)
{
    CPU *const c = active_cpu;
    CPUI386 *const o = c->ours;
    (void)id;
    if (!o->hle_trap) return false;
    const uint32_t saved_ip = firstip, saved_esp = first_esp;
    tc_out(o);
    o->ip = firstip;
    o->next_ip = firstip + 2u;
    extern bool tc_in_trap;
    const bool was = tc_in_trap;
    tc_in_trap = true;
    const bool on = o->hle_trap(o);
    tc_in_trap = was;
    tc_in(o);
    c->native_done = !on;
    firstip = saved_ip;
    first_esp = saved_esp;
    return true;
}

/* INT 2Fh: the network redirector (the H: drive) sees it first, as in call_isr() */
static bool tc_int2f(void)
{
    CPUI386 *const o = active_cpu->ours;
    if (!o->int2f_handler) return false;
    tc_out(o);
    const bool done = o->int2f_handler(o, o->int2f_opaque);
    tc_in(o);
    return done;
}

static XRIP_RARE_FN void real_interrupt(uint8_t vector)
{
    if (vector == 0x2F && tc_int2f()) return;
    const uint32_t destination = mem_read32(idtr.base + vector * 4u);
    push(makeflagsword());
    push(XRIP_CS);
    push(XRIP_IP);
    load_segment(regcs, destination >> 16);
    XRIP_IP = (uint16_t)destination;
    ifl = tf = false;
}
static bool native_interrupt(uint8_t vector) { (void)vector; return false; }

/* a triple fault, or the first start: tcore_step() and CPUI386 do the rest */
static void reset86(void)
{
    CPUI386 *const o = active_cpu->ours;
    cpui386_reset(o);
    memset(debug_registers, 0, sizeof(debug_registers));
    active_cpu->i286_irq_shadow = false;
    pending_trap = false;
    tc_in(o);
    flush_tlb();
}

void tcore_start(CPUI386 *o)
{
    memset(&tc_cpu, 0, sizeof(tc_cpu));
    active_cpu = &tc_cpu;
    tc_cpu.ours = o;
    tc_cpu.cb = o->cb;
    tc_cpu.flags_mask = o->flags_mask;
    tc_mem_size = ours_mem_size(o);
    if (o->fpu) tc_cpu.fpu = fpu_new();
    read86 = physical_read_byte;
    readw86 = bus_read16;
    readdw86 = bus_read32;
    write86 = physical_write_byte;
    writew86 = bus_write16;
    writedw86 = bus_write32;
    fast_memory = PC_RAM;
    fast_memory_size = 0xA0000u;
    extended_memory = PC_RAM + HMA_START;
    extended_memory_size = phys_mem_size - HMA_START;
    a20_enabled = true;
    set_cr0(CR0_ET);
    tc_in(o);
    flush_tlb();
}

void __not_in_flash_func(tcore_raise_irq)(void) { tc_cpu.intr = true; }

uint32_t tc_slices;
unsigned long tcore_retired(void) { return retired; }

/* Up to TC_SLICE_US of the guest */
#ifndef TC_SLICE_US
#define TC_SLICE_US 2000u       /* (the PIT has its own service, every 22 us; an IRQ ends a slice) */
#endif
#ifndef TC_SLICE_INSNS
#define TC_SLICE_INSNS 65536u
#endif
void __not_in_flash_func(tcore_step)(CPUI386 *o)
{
    CPU *const cpu = &tc_cpu;
    active_cpu = cpu;
    cpu->intr = o->intr;
    if (o->halt && !(cpu->intr && (cpu_getflags(o) & 0x200u))) {
        busy_wait_us_32(1);
        return;
    }
    tc_in(o);
    cpu->native_done = false;
    ++tc_slices;
    void *context[5];
    void **const outer_fault_point = fault_point;
    fault_point = context;
    const uint32_t t0 = timer_hw->timerawl;
    if (__builtin_setjmp(context)) {
        deliver_fault();
    } else {
        uint32_t left = TC_SLICE_INSNS;
        static uint32_t span = 1024u;           /* instructions for some 400 us */
        while (left) {
            const unsigned long r0 = retired;
            const uint32_t t = timer_hw->timerawl, chunk = left < span ? left : span;
            run_guest(chunk);
            const uint32_t ran = (uint32_t)(retired - r0), now = timer_hw->timerawl;
            if (chunk == span) {
                if (now - t < 500u && ran >= chunk) { if (span < 32768u) span *= 2u; }
                else if (now - t > 1000u) span = span > 2048u ? span / 2u : 1024u;
            }
            left = ran >= left ? 0 : left - ran;
            if (cpu->native_done || halted || !ran || now - t0 >= TC_SLICE_US) break;
        }
        if (cpu->intr && ifl && !cpu->i286_irq_shadow && !cpu->native_done && !pending_trap)
            xrip_deliver_irq(cpu);
    }
    fault_point = outer_fault_point;
    tc_out(o);
}

#define FPU_MEMORY(bits, type)                                                  \
LENT_CODE bool cpu_load##bits(void *cpu, int segment, uword address, type *value)          \
{                                                                              \
    (void)cpu; (void)segment; *value = lent_read##bits(address); return true;      \
}                                                                              \
LENT_CODE bool cpu_store##bits(void *cpu, int segment, uword address, type value)          \
{                                                                              \
    (void)cpu; (void)segment; lent_write##bits(address, value); return true;       \
}
FPU_MEMORY(8, uint8_t)
FPU_MEMORY(16, uint16_t)
FPU_MEMORY(32, uint32_t)
#undef FPU_MEMORY
/* fpu.c: an instruction that is none */
void cpu_setexc(void *cpu, int exception, uint32_t error)
{
    (void)cpu;
    if (fault_point) raise_fault((uint8_t)exception, NO_ERROR_CODE);
    (void)error;
}

/* The instructions the 486 has more: as i386.c does them. False: none of them. */
static __attribute__((noinline)) bool op_0f_486(uint8_t opcode)
{
    CPU *const c = active_cpu;
    if (c->ours->gen < 4) return false;
    switch (opcode) {
    case 0x08: case 0x09:               /* INVD, WBINVD */
        if (cpl) raise_fault(13, 0);
        return true;
    case 0x31: {                        /* RDTSC */
        const uint64_t us = time_us_64();
        dwordregs[regax] = (uint32_t)us;
        dwordregs[regdx] = (uint32_t)(us >> 32);
        return true;
    }
    case 0xA2:                          /* CPUID */
        switch (dwordregs[regax]) {
        case 0:
            dwordregs[regax] = 1;
            dwordregs[regbx] = 0x594e4954;
            dwordregs[regdx] = 0x20363833;
            dwordregs[regcx] = 0x20555043;
            break;
        case 1:
            dwordregs[regax] = (uint32_t)c->ours->gen << 8;
            dwordregs[regbx] = dwordregs[regcx] = 0;
            dwordregs[regdx] = 0x100u | (c->fpu ? 1u : 0u);
            break;
        default:
            dwordregs[regax] = dwordregs[regbx] = dwordregs[regcx] = dwordregs[regdx] = 0;
        }
        return true;
    case 0xB0: case 0xB1: {             /* CMPXCHG */
        modregrm();
        if (opcode == 0xB0) {
            const uint8_t was = readrm8(rm);
            sub_flags(8, XRIP_AL, was);
            if (was == XRIP_AL) writerm8(rm, getreg8(reg));
            else XRIP_AL = was;
            return true;
        }
        const uint32_t was = readrm_sized(rm), a = getreg_sized(regax);
        sub_flags(opsize32 ? 32 : 16, a, was);
        if (was == a) writerm_sized(rm, getreg_sized(reg));
        else putreg_sized(regax, was);
        return true;
    }
    case 0xC0: case 0xC1: {             /* XADD */
        modregrm();
        if (opcode == 0xC0) {
            const uint8_t was = readrm8(rm), more = getreg8(reg);
            writerm8(rm, (uint8_t)(was + more));
            if (mode != 3 || rm != reg) putreg8(reg, was);
            add_flags(8, was, more);
            return true;
        }
        const uint32_t was = readrm_sized(rm), more = getreg_sized(reg);
        writerm_sized(rm, was + more);
        if (mode != 3 || rm != reg) putreg_sized(reg, was);
        add_flags(opsize32 ? 32 : 16, was, more);
        return true;
    }
    case 0xC8 ... 0xCF:                 /* BSWAP */
        if (!opsize32) return false;
        dwordregs[opcode & 7u] = __builtin_bswap32(dwordregs[opcode & 7u]);
        return true;
    default:
        return false;
    }
}

/* ~C tc~: memory past the XIP cache (past_pages.inl) */
void tcore_past_report(void)
{
#if F32_PAST_PAGES
    printf("past the cache: %u pages now, ", past_count ? (unsigned)past_stats.pages : 0u);
    for (unsigned k = 0; k < past_count; ++k) printf("%06lx-%06lx, ", past_range[k].lo, past_range[k].hi);
    printf("%lu ms, begun %lu, touched %lu, spoilt %lu, moved %lu; traps %s\n",
           (past_stats.us + (past_count ? timer_hw->timerawl - past_stats.since : 0u)) / 1000u,
           past_stats.begun, past_stats.touched, past_stats.spoilt, past_stats.moved, f32p_traps ? "on" : "off");
    if (near_run.hi) printf("in SRAM: %06lx-%06lx at %08lx, %s; ", near_run.lo, near_run.hi, (uint32_t)(uintptr_t)fast_memory + near_run.lo + near_run.by, near_on ? "there" : "not now");
    printf("in SRAM: begun %lu, left %lu, touched within a trace %lu\n", near_stats.begun, near_stats.left, near_stats.inside);
    printf("watched for choices: %lu ms, %lu instructions/ms; for looks: %lu ms, %lu instructions/ms\n", near_stats.us[0] / 1000u, near_stats.insns[0] / (near_stats.us[0] / 1000u + 1u),
           near_stats.us[1] / 1000u, near_stats.insns[1] / (near_stats.us[1] / 1000u + 1u));
    for (unsigned k = near_pasts > NEAR_PASTS ? near_pasts - NEAR_PASTS : 0u; k < near_pasts; ++k)
        printf("  at %lu s: %x-%x, worth %ld (that of now %ld); %u ms, %u traces\n", near_past[k % NEAR_PASTS].at / 977u, near_past[k % NEAR_PASTS].lo, near_past[k % NEAR_PASTS].hi, near_past[k % NEAR_PASTS].worth, near_past[k % NEAR_PASTS].was, near_past[k % NEAR_PASTS].ms, near_past[k % NEAR_PASTS].made);
    for (unsigned k = 0; k < PAST_NOTES && k < past_stats.touched; ++k)
        printf("  touched %08lx by %08lx (lr %08lx)\n", past_stats.note[k].host, past_stats.note[k].pc, past_stats.note[k].lr);
#endif
}
