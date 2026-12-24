/*
 * frank-386 — the real-mode JIT's hook for memory written without the CPU
 * (DMA, the IDE and INT 13h disks, the H: redirector): a write into a page
 * holding compiled code flushes the cache before the next block runs.
 * See jit16.inc.
 */
#ifndef JIT16_H
#define JIT16_H
#include <stdint.h>
#include <stdbool.h>
#ifndef JIT16
#define JIT16 0
#endif
/* frank-dos: the PSRAM store of compiled blocks (jit16.inc), below the
 * kernel's data (fdos/dosrt.h): main.c takes it from the guest's RAM when
 * the JIT runs, and tells the JIT with jit_store_init() */
#define JIT_STORE_BYTES (512u * 1024u)
/* GFX_SPLIT builds: the VGA memory's top 64 KB, under the kernel's arena
 * (gfx_mem.h); these stores go below it */
#if GFX_SPLIT
#define GFX_PSRAM_BYTES (64u * 1024u)    /* (gfx_mem.h's GFX_HI_BYTES) */
#else
#define GFX_PSRAM_BYTES 0u
#endif
/* jit=4's (src/xjit) block table, the same way */
/* with sidecars: that, the log of links to undo, and the blocks run from
 * the store, far of them (about one per 112 bytes of it) */
#define XJ_PSRAM_BYTES(far) ((XJ_PSRAM_SMALL + 40u * 1024u + 22u * (far) + 4095u) & ~4095u)
#define XJ_FAR_FOR(store) ((store) / 112u < 8192u ? (store) / 112u : 8192u)
#define XJ_PSRAM_SMALL (120u * 1024u)    /* (frk=0: no sidecars) */
/* (jit=4: the translated blocks kept past the code cache, xj_l2.inc: a ring
 * and its table, powers of two) */
#define XJ_L2_RING (64u * 1024u)         /* (small: frk=0 leaves the RAM to the program, Duke Nukem 3D's 6.8 MB) */
#define XJ_L2_TAB  (4u * 1024u)
void xj_l2_init(void *at, uint32_t ring, uint32_t tab);
#if XJIT_ENABLE
void xj_psram_init(void *at, unsigned far);
#endif
#if JIT16 || XJIT_ENABLE
void jit_note_write(uint32_t addr, uint32_t len);
void jit_store_init(void *base, uint32_t bytes);
#else
static inline void jit_note_write(uint32_t addr, uint32_t len) { (void)addr; (void)len; }
#endif
#ifndef JIT_PROF_PFX
#define JIT_PROF_PFX 0  /* (JIT_PROF: the opcodes after 66/67/26 too; 3 KB the heap lacks with its address ring) */
#endif

#endif
