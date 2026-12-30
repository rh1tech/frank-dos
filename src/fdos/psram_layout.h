#ifndef FDOS_PSRAM_LAYOUT_H
#define FDOS_PSRAM_LAYOUT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Physical guest-memory offset immediately above the HMA.  Both XMS EMBs and
 * the native application PSRAM heap start here in direct-QSPI builds. */
#define FDOS_XMS_EMB_BASE_PHYS          0x00110000ul

/* Fixed top-of-QSPI native stack reserve.  The reclaimable FatFs L2 cache must
 * stay below this arena even while no native application is running. */
#define ARM_ELF_NATIVE_STACK_ARENA_SIZE (256u * 1024u)

/* Bottom of the native stack arena, outside the XMS and FatFs pools. */
#define FDOS_NATIVE_SPANS 64u
#define FDOS_NATIVE_SPAN_TABLE_SIZE 768u

/* (frank-dos) Not 0: the arena is not in the guest's RAM but above it, in the
 * traces' memory of jit=5 (tcore.h), which gives it up while a native
 * application has a stack. The arena's end, from PSRAM_BASE_ADDR; and where
 * the native spans' table is then. fdos_stacks_enter() may refuse. (dosrt.c) */
extern uint32_t fdos_stacks_top, fdos_spans_at;
extern bool (*fdos_stacks_enter)(void);
extern void (*fdos_stacks_leave)(void);

/* The guest RAM limit excludes any Lo-tech EMS backing store. */
static inline size_t fdos_native_stack_top(size_t usable, size_t guest)
{
    if (fdos_stacks_top)
        return fdos_stacks_top;
    return usable < guest ? usable : guest;
}

#endif
