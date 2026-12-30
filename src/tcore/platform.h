/*
 * tcore (jit=5): what the CPU core of murm386 (XRIP, fast16, fast32 and their
 * traces, MIT, see LICENSE and LICENSE.pico-286) sees of the machine. It has a
 * CPU of its own, with the fields where its assembler code expects them;
 * tcore.inl fills it from CPUI386 before a slice and around each of our traps
 * (0F FF), and writes it back after.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "hardware/sync.h"
#include "../i386.h"            /* CPUI386, CPU_CB */
#include "tc_names.h"
/* (what macros of the core name, too) */
static inline int ours_cpl(const CPUI386 *o) { return o->cpl; }
static inline void ours_set_cpl(CPUI386 *o, int level) { o->cpl = level; }
static inline uint32_t ours_mem_size(const CPUI386 *o) { return (uint32_t)o->phys_mem_size; }

#define regax 0
#define regcx 1
#define regdx 2
#define regbx 3
#define regsp 4
#define regbp 5
#define regsi 6
#define regdi 7

typedef union {
    uint32_t value;
    struct {
        unsigned CF : 1, _1 : 1, PF : 1, _3 : 1, AF : 1, _5 : 1, ZF : 1, SF : 1;
        unsigned TF : 1, IF : 1, DF : 1, OF : 1, IOPL : 2, NT : 1, _15 : 1;
        unsigned RF : 1, VM : 1, AC : 1, VIF : 1, VIP : 1, ID : 1;
    } bits;
} x86_flags_t;

/* The offsets are those of murm386's struct CPU: fast16_m33.S has them */
typedef struct CPU {
    union {
        uint32_t r32;
        uint16_t r16;
        uint8_t r8[2];
    } gprx[8];
    uint32_t ip, next_ip;
    x86_flags_t flags;                  /* 40 */
    uint32_t flags_mask;
    volatile bool intr;                 /* 48 */
    CPU_CB cb;
    CPUI386 *ours;
    uint8_t pad0[1204 - 56 - sizeof(CPU_CB)];
    uint8_t i286_irq_shadow;            /* 1204: IRQs wait for one more instruction */
    bool native_done;                   /* leave: a trap said so */
    FPU *fpu;
    int excno;
    uint32_t excerr;
} CPU;
_Static_assert(offsetof(CPU, flags) == 40 && offsetof(CPU, intr) == 48 && offsetof(CPU, i286_irq_shadow) == 1204,
               "fast16_m33.S uses these offsets");

#include "tc_mem.h"
#include "tc_fpu.h"
#include "cpu.h"

#undef StepIP
#define StepIP(delta) (xrip_ip += (delta))
#define INLINE inline
#define HMA_START 0x100000u
#define dwordregs ((uint32_t *)active_cpu->gprx)
#define wordregs ((uint16_t *)active_cpu->gprx)
#define byteregs ((uint8_t *)active_cpu->gprx)
#define x86_flags active_cpu->flags
#ifndef CR0_PG
#define CR0_PG 0x80000000u
#endif

void resolve_flags(void);
#ifdef TC_INTERPRETER           /* xrip.c */
static inline x86_flags_t *flags_now(void);
typedef uint8_t (*read86_t)(uint32_t);
typedef uint16_t (*read86w_t)(uint32_t);
typedef uint32_t (*read86dw_t)(uint32_t);
typedef void (*write86_t)(uint32_t, uint8_t);
typedef void (*write86w_t)(uint32_t, uint16_t);
typedef void (*write86dw_t)(uint32_t, uint32_t);
static read86_t read86;
static read86w_t readw86;
static read86dw_t readdw86;
static write86_t write86;
static write86w_t writew86;
static write86dw_t writedw86;
static void load_segment_protected(uint8_t index, uint16_t selector);
#endif
