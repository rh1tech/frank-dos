/*
 * FRANK DOS - the SD card's sectors in extended memory that nobody has
 *
 * DOS programs read the same parts of their files again and again (Doom its
 * WAD's lumps), and a sector takes the card 200-700 us but PSRAM 10. murm386's
 * SD driver lends the free end of the extended memory to such a cache; the
 * FreeDOS port kept its calls for that (fdos_2fh.c: the end of the last XMS
 * block and of the last native application's), and they end here.
 *
 *  - between FatFs and the driver, by the linker (--wrap=disk_read, ...): the
 *    SDK's drivers, SPI and SDIO, stay as they are;
 *  - write-through: nothing is only here;
 *  - every sector has a checksum over its data, its number and the cache's
 *    age: a program that writes to extended memory it never asked for
 *    makes a sector be read again, not a wrong file;
 *  - a read that goes on where the last one ended brings the next sectors too.
 *
 * Core 0 only, as all of FatFs. The state is in PSRAM: normal RAM has no room.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ff.h"
#include "diskio.h"
#include "sdcache.h"
#include "pico/time.h"

DRESULT __real_disk_read(BYTE drv, BYTE *buff, LBA_t sector, UINT count);
DRESULT __real_disk_write(BYTE drv, const BYTE *buff, LBA_t sector, UINT count);
DRESULT __real_disk_ioctl(BYTE drv, BYTE cmd, void *buff);
DSTATUS __real_disk_initialize(BYTE drv);

#define SEC   512u
#define AHEAD 8u                /* sectors, with a read that goes on */
#define LEAST 32u               /* fewer lines are not worth it */

typedef struct {
	uint32_t tag;
	uint32_t sum;
} tag_t;

/* the lines' data from base up, their tags behind them */
static struct {
	uintptr_t low, high;    /* what there is for it, at most */
	uintptr_t floor[SDCACHE_OWNERS];
	uint8_t *base;
	tag_t *tags;
	uint32_t n;             /* lines, 0: off */
	uint32_t age;
	uint32_t next;          /* the sector behind the last read */
	uint32_t hits, misses, ahead, bad;
	uint32_t card_us, card_reads, writes, resizes;
} c __attribute__((section(".psram_bss")));

/* In SRAM: the card is read (config.ini) before .psram_bss is zeroed, and
 * until then c is what the PSRAM had from before, or noise. */
static bool up;

static inline uint32_t seed(uint32_t sector) { return sector * 0x9E3779B1u + c.age * 0x85EBCA6Bu + 1u; }

/* copies a sector, returns its sum (dst NULL: the sum only) */
static uint32_t copy_sum(void *dst, const void *src, uint32_t s)
{
	typedef uint32_t __attribute__((aligned(1), may_alias)) u32u;
	const u32u *p = src;
	u32u *q = dst;
	if (q)
		for (int i = 0; i < 32; i++, p += 4, q += 4) {
			uint32_t a = p[0], b = p[1], d = p[2], e = p[3];
			q[0] = a; q[1] = b; q[2] = d; q[3] = e;
			s = (s << 5 | s >> 27) + a;
			s = (s << 5 | s >> 27) ^ b;
			s = (s << 5 | s >> 27) + d;
			s = (s << 5 | s >> 27) ^ e;
		}
	else
		for (int i = 0; i < 32; i++, p += 4) {
			s = (s << 5 | s >> 27) + p[0];
			s = (s << 5 | s >> 27) ^ p[1];
			s = (s << 5 | s >> 27) + p[2];
			s = (s << 5 | s >> 27) ^ p[3];
		}
	return s;
}

static bool get(uint32_t sector, void *dst)
{
	const uint32_t i = sector % c.n;
	tag_t *t = &c.tags[i];
	if (t->tag != sector)
		return false;
	if (copy_sum(dst, c.base + i * SEC, seed(sector)) == t->sum)
		return true;
	c.bad++;
	t->tag = ~sector;
	return false;
}

static void put(uint32_t sector, const void *src)
{
	const uint32_t i = sector % c.n;
	c.tags[i].tag = sector;
	c.tags[i].sum = copy_sum(c.base + i * SEC, src, seed(sector));
}

static void forget(uint32_t sector, uint32_t count)
{
	if (count >= c.n) {
		c.age++;
		return;
	}
	for (; count; count--, sector++) {
		tag_t *t = &c.tags[sector % c.n];
		if (t->tag == sector)
			t->tag = ~sector;
	}
}

/* ---- the room ------------------------------------------------------------ */

static void resize(void)
{
	uintptr_t lo = c.low;
	for (int i = 0; i < SDCACHE_OWNERS; i++)
		if (c.floor[i] > lo)
			lo = c.floor[i];
	lo = (lo + 7u) & ~(uintptr_t)7u;
	/* still under it, and not much more to have: the lines stay */
	if (c.n && lo <= (uintptr_t)c.base && (uintptr_t)c.base - lo < (128u << 10))
		return;
	const uint32_t n = lo < c.high ? (uint32_t)((c.high - lo) / (SEC + sizeof(tag_t))) : 0;
	c.age++;                        /* (another line for each sector) */
	c.next = ~0u;
	c.resizes++;
	c.n = n < LEAST ? 0 : n;
	c.base = (uint8_t *)lo;
	c.tags = (tag_t *)(lo + n * SEC);
}

void sdcache_area(void *low, void *high)
{
	c.low = (uintptr_t)low;
	c.high = (uintptr_t)high & ~(uintptr_t)7u;
	resize();
	up = true;
}

void sdcache_floor(int owner, const void *floor)
{
	if ((unsigned)owner >= SDCACHE_OWNERS || !up)
		return;
	c.floor[owner] = (uintptr_t)floor;
	resize();
}

/* INT 15h AH=87h writes there: a program with memory of its own accounting */
void sdcache_taken(const void *from, uint32_t bytes)
{
	const uintptr_t end = (uintptr_t)from + bytes;
	if (up && c.n && end > (uintptr_t)c.base && (uintptr_t)from < c.high && end > c.floor[SDCACHE_RAW])
		sdcache_floor(SDCACHE_RAW, (const void *)end);
}

void sdcache_report(void)
{
#ifndef SDIO_PIN_CMD
	extern volatile uint8_t g_sd_hs_mode;   /* (the SPI driver: 80h no such mode, 81h it failed) */
	extern volatile uint32_t g_sd_sck_hz;
	printf("card: high speed %02x, %lu kHz\n", g_sd_hs_mode, (unsigned long)(g_sd_sck_hz / 1000));
#endif
	printf("sector cache: %lu KB, %lu hits, %lu misses, %lu ahead, %lu bad, %lu writes, %lu resizes\n"
	       "card: %lu reads, %lu us\n",
	       (unsigned long)(c.n / 2), (unsigned long)c.hits, (unsigned long)c.misses, (unsigned long)c.ahead,
	       (unsigned long)c.bad, (unsigned long)c.writes, (unsigned long)c.resizes,
	       (unsigned long)c.card_reads, (unsigned long)c.card_us);
	c.hits = c.misses = c.ahead = c.bad = c.writes = c.card_reads = c.card_us = 0;
}

/* ---- FatFs's calls -------------------------------------------------------- */

static DRESULT card_read(BYTE *buff, uint32_t sector, UINT count)
{
	const uint32_t t = time_us_32();
	const DRESULT r = __real_disk_read(0, buff, sector, count);
	c.card_us += time_us_32() - t;
	c.card_reads++;
	return r;
}

DRESULT __wrap_disk_read(BYTE drv, BYTE *buff, LBA_t sector, UINT count)
{
	if (drv || !up || !c.n || !count)
		return __real_disk_read(drv, buff, sector, count);
	const bool on = (uint32_t)sector == c.next;
	uint32_t s = (uint32_t)sector;
	c.next = s + count;
	for (; count && get(s, buff); count--, s++, buff += SEC)
		c.hits++;
	if (!count)
		return RES_OK;
	c.misses += count;

	/* a small read, and it goes on: into the lines, some more with it */
	const uint32_t i = s % c.n;
	if (on && count < AHEAD && i + AHEAD <= c.n) {
		for (uint32_t k = 0; k < AHEAD; k++)
			c.tags[i + k].tag = ~(s + k);
		if (card_read(c.base + i * SEC, s, AHEAD) == RES_OK) {
			for (uint32_t k = 0; k < AHEAD; k++) {
				c.tags[i + k].sum = copy_sum(k < count ? buff + k * SEC : NULL, c.base + (i + k) * SEC, seed(s + k));
				c.tags[i + k].tag = s + k;
			}
			c.ahead += AHEAD - count;
			return RES_OK;
		}
		/* (the card's end, say) */
	}
	const DRESULT r = card_read(buff, s, count);
	if (r != RES_OK)
		return r;
	/* (what comes is next: a read as large as the cache leaves its end) */
	for (; count; count--, s++, buff += SEC)
		put(s, buff);
	return RES_OK;
}

DRESULT __wrap_disk_write(BYTE drv, const BYTE *buff, LBA_t sector, UINT count)
{
	const DRESULT r = __real_disk_write(drv, buff, sector, count);
	if (drv || !up || !c.n)
		return r;
	c.writes += count;
	if (r != RES_OK)
		forget((uint32_t)sector, count);        /* (some of it may be on the card) */
	else
		for (UINT k = 0; k < count; k++)
			put((uint32_t)sector + k, buff + k * SEC);
	return r;
}

DRESULT __wrap_disk_ioctl(BYTE drv, BYTE cmd, void *buff)
{
	if (!drv && up && cmd == CTRL_TRIM)
		c.age++;
	return __real_disk_ioctl(drv, cmd, buff);
}

/* another card, maybe */
DSTATUS __wrap_disk_initialize(BYTE drv)
{
	if (!drv && up)
		c.age++;
	return __real_disk_initialize(drv);
}
