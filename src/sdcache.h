/*
 * FRANK DOS - the SD card's sectors in free extended memory (sdcache.c)
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */
#ifndef SDCACHE_H
#define SDCACHE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* who has memory from the bottom up (fdos_port.h's SDCARD_FF_QSPI_OWNER_*) */
enum { SDCACHE_RAW = 0, SDCACHE_XMS = 1, SDCACHE_NATIVE = 2, SDCACHE_OWNERS };

void sdcache_area(void *low, void *high);
void sdcache_floor(int owner, const void *floor);
void sdcache_taken(const void *from, uint32_t bytes);
void sdcache_report(void);

#ifdef __cplusplus
}
#endif

#endif
