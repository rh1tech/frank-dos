/*
 * tcore, jit=5: murm386's CPU core. fast16 and fast32 (threaded interpreters
 * in SRAM, fast16_m33.S and fast32_m33.S) run most instructions, their traces
 * (fast16_jit.c, fast32_jit.c) the hot paths, XRIP (xrip.c, in flash) the
 * rest. All of it is libtcore.a: its SRAM is the CPU's overlay .ovl_fast
 * (boards/memmap_frankdos.ld), which must be in place before any call here.
 */
#ifndef TCORE_H
#define TCORE_H
#include <stdbool.h>
#include <stdint.h>
struct CPUI386;
/* the traces' tables in PSRAM (TCORE_PSRAM bytes), before tcore_start(); at its
 * end what the VGA's lent SRAM had (gfx_mem.h), so it ends where gfx_hi begins */
#define TCORE_TABLES (208u << 10)
#define TCORE_PSRAM (TCORE_TABLES + (132u << 10))
/* It is also the native applications' stack arena (fdos/psram_layout.h): no
 * traces while one has a stack there. false: not now (a trace runs) */
bool tcore_stacks_enter(void);
void tcore_stacks_leave(void);
void tcore_memory(void *psram);
/* SRAM that this core has no use for otherwise, to its traces; before tcore_start() */
void tcore_spare(void *sram, uint32_t size);
void tcore_start(struct CPUI386 *cpu);
void tcore_step(struct CPUI386 *cpu);
void tcore_raise_irq(void);
/* n bytes of guest memory were written by somebody else (physical address) */
void tcore_note_write(uint32_t address, uint32_t n);
void tcore_flush(void);
void tcore_report(void);
unsigned long tcore_retired(void);
#endif
