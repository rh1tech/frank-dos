/*
 * frank-dos — .FRK sidecars: a program's x86 code translated to Thumb-2
 * ahead of time, by the host runner (host/, -frk DIR), and read from next
 * to the program (NAME.FRK beside NAME.EXE) when DOS loads it. jit=4's
 * translator (src/xjit) then takes a block from there instead of
 * translating it, once the block's x86 bytes are found unchanged.
 * See src/xjit/xj_frk.inc.
 *
 * The kernel (src/fdos/task.c) calls these; they live in i386.c's unit
 * (xjit.inc) and are empty without the translator.
 */
#ifndef FRK_H
#define FRK_H
#include <stdbool.h>
#include <stdint.h>

/* n bytes from the file at off into dst (a native pointer); 0: done */
typedef int (*frk_read_fn)(void *ctx, uint32_t off, void *dst, uint32_t n);

/* the board: the store (in PSRAM, taken off the guest's RAM at boot) */
void frk_init(void *store, uint32_t bytes);
/* a program's load is worth a look for its sidecar (a store, jit=4; the
 * host: recording or checking) */
bool frk_wanted(void);
/* the loader's relocations, before frk_attach: from 0 (reset), then each
 * relocated word's linear address (the host records them) */
void frk_reloc_reset(void);
void frk_reloc(uint32_t lin);
/* a program is loaded at psp (its memory block paras long; kind 0 EXE,
 * 1 COM; ident: a CRC of its header), name its path as DOS has it; rd:
 * its NAME.FRK of fsize bytes (NULL: none) */
void frk_attach(uint16_t psp, uint16_t paras, int kind, uint32_t ident, const char *name,
		frk_read_fn rd, void *ctx, uint32_t fsize);
/* the program at psp has ended */
void frk_exit(uint16_t psp);
/* the console's line about it (~C frk~) */
void frk_print(void);

/* the host runner: -frk DIR (record, write DIR/NAME.FRK), -frkcheck
 * (each block the translator makes compared with the sidecar's) */
extern const char *frk_rec_dir, *frk_rec_only;
extern bool frk_check_on;
extern bool frk_written;        /* (-frkonly's program's sidecar is written: the runner quits) */
void frk_host_finish(void);

#endif
