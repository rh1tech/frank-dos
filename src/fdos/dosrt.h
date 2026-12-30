/*
 * FRANK DOS — the FreeDOS kernel's runtime (dosrt.c): what the BIOS and the
 * main loop call. Plain C types only: included outside the port too.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */
#ifndef FDOS_DOSRT_H
#define FDOS_DOSRT_H

#include <stdbool.h>
#include <stdint.h>

struct CPUI386;

/* The native arena: the kernel's data, then its coroutine stacks. On the board
 * it is the PSRAM under the guest's VGA window A0000h-BFFFFh: all that the
 * guest, the BIOS and DOS read or write there goes to the VGA (gfx_buffer), so
 * that 128 KB of the PSRAM had no use, and the guest has the 256 KB at the top.
 * (Linked there: boards/memmap_frankdos.ld's PSRAM_FDOS; dosrt.c checks it.)
 * FDOS_ARENA_BYTES: what it takes off the guest's RAM. */
#ifdef FRANK_HOST
#define FDOS_ARENA_BYTES (256u * 1024u)
#else
#define FDOS_ARENA_BYTES 0u
#define FDOS_ARENA_AT    0xA0000u
#define FDOS_ARENA_END   0xC0000u
#endif

void dosrt_psram_init(void);    /* after pc_new(): the kernel's .data, .bss */

void dosrt_init(struct CPUI386 *cpu);
bool dosrt_boot(struct CPUI386 *cpu, uint8_t dl);    /* INT 19h: the kernel boots */
bool dosrt_int(struct CPUI386 *cpu, uint8_t n);      /* a DOS entry stub's trap */
bool dosrt_callback(struct CPUI386 *cpu);            /* the FFEFFh sentinel's trap */
bool dosrt_active(void);                             /* a kernel coroutine waits */
void dosrt_after_batch(void);                        /* the main loop: resume it */
void dosrt_report(void);                             /* the console's ~C regs~ */
/* around a native application's run on its own stack (task.c) */
void *dosrt_native_stack_enter(void);
void dosrt_native_stack_leave(void *old);

#endif
