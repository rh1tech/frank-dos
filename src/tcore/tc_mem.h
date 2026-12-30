/*
 * tcore: the guest's memory. RAM is the PSRAM from its start, but for the VGA's
 * window; each store tells of code that has traces (xlat_code_map, jit32).
 */
#ifndef TC_MEM_H
#define TC_MEM_H
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "xlat/xlat_write.h"

#if EMULATE_LTEMS
#error "tcore: EMM=ON builds have no jit=5"
#endif
#ifndef likely
#define likely(x)   __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#endif

#define PC_RAM ((uint8_t *)0x11000000u)
extern uint32_t tc_mem_size;
extern void *guest_iomem;
#define phys_mem_size tc_mem_size
#define g_pc guest_iomem

#define VGA_WINDOW(addr) ((((addr) - 0xa0000u) < 0x20000u) | ((addr) >= 0xe0000000u))

uint8_t iomem_read8(void *iomem, uint32_t addr);
uint16_t iomem_read16(void *iomem, uint32_t addr);
uint32_t iomem_read32(void *iomem, uint32_t addr);
void iomem_write8(void *iomem, uint32_t addr, uint8_t val);
void iomem_write16(void *iomem, uint32_t addr, uint16_t val);
void iomem_write32(void *iomem, uint32_t addr, uint32_t val);

#define guest_note_write_n(addr, len) xlat_note_write_n(addr, len)
#define guest_note_write_range(addr, len) xlat_note_host_write(addr, len)

static inline __attribute__((always_inline)) uint8_t pload8(uint32_t a)
{
    return unlikely(VGA_WINDOW(a)) ? iomem_read8(g_pc, a) : PC_RAM[a];
}
static inline __attribute__((always_inline)) uint16_t pload16(uint32_t a)
{
    return unlikely(VGA_WINDOW(a)) ? iomem_read16(g_pc, a) : *(uint16_t *)(PC_RAM + a);
}
static inline __attribute__((always_inline)) uint32_t pload32(uint32_t a)
{
    return unlikely(VGA_WINDOW(a)) ? iomem_read32(g_pc, a) : *(uint32_t *)(PC_RAM + a);
}
#define TC_PSTORE(bits, type)                                                           \
static inline __attribute__((always_inline)) void pstore##bits(uint32_t a, type v)      \
{                                                                                       \
    if (unlikely(VGA_WINDOW(a))) { iomem_write##bits(g_pc, a, v); return; }             \
    guest_note_write_n(a, bits / 8u);                                                   \
    *(type *)(PC_RAM + a) = v;                                                          \
}
TC_PSTORE(8, uint8_t)
TC_PSTORE(16, uint16_t)
TC_PSTORE(32, uint32_t)
#undef TC_PSTORE

/* RAM to the VGA's window, up to len bytes: how many it took (0: one by one) */
uint32_t pc_guest_video_copy(uint32_t src, uint32_t dst, uint32_t len);
/* The same from anywhere: guest memory by the address it has now (past_pages.inl), a pattern */
uint32_t pc_guest_video_write(uint32_t src, const uint8_t *data, uint32_t dst, uint32_t len);
#endif
