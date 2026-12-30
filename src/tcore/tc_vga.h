/*
 * tcore: the VGA (../vga.c), as the interpreters and the traces reach it past
 * its functions.
 *
 * A byte written to A0000-AFFFF is one store, at base + (offset << shift),
 * when there is a base. The same less A0000 << shift for the traces, each made
 * for one shift: linear for 0, planar for 2, or 0. reads: 0, or a byte read is
 * that of the word reads + (address << 2) at bit read_shift, and the word goes
 * to *latch. planes: 0, or a byte written goes to these planes (FF where), as
 * it is or, latched, from the latch. plane_read: a byte read is that of plane
 * read_shift / 8, and sets the latch. All of planes: below VGA_LENT_FROM only
 * (the VGA memory's part in SRAM: ../gfx_mem.h).
 */
#ifndef TC_VGA_H
#define TC_VGA_H
#include "../vga.h"
#include "../gfx_mem.h"

#define VGA_LENDS 1
#define VGA_LENT_FROM 0x30400u          /* (fast16_m33.S, fast32_m33.S have it, and it / 4) */
_Static_assert(VGA_LENT_FROM <= sizeof(gfx_buffer), "the planes past the VGA memory's SRAM");
#define VGA_LENT_BYTES 0x3F000u         /* the traces' room at most: the CPU's overlay, or the VGA's memory */

typedef struct {
    uint8_t *base; uint32_t shift; uintptr_t linear, planar, reads; uint32_t *latch;
    uint32_t planes; uint8_t latched, plane_read, read_shift;
    uint8_t near, plain;
} vga_direct_t;
extern vga_direct_t vga_direct;
extern VGAState *vga_lender;
extern volatile bool vga_lent_look;
void vga_direct_anew(void);
bool vga_plane_write(uint32_t port, uint32_t value, uint32_t size);     /* OUT: only the planes to write to? */
/* REP STOS (from is NULL: the bytes of value again and again) or MOVS from RAM
 * to A0000 + at in planes: so many of n bytes were written; 0: one by one. */
uint32_t vga_planes_run(uint32_t at, const uint8_t *from, uint32_t value, uint32_t n);
uint32_t vga_planes_move(uint32_t to, uint32_t from, uint32_t n);
#endif
