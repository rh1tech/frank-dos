/*
 * FRANK DOS — INT 13h on disk images on the SD card, native.
 *
 * Floppy (00h, 01h) and fixed disk (80h, 81h) images are files read through
 * FatFs: CHS and the extended (LBA) calls, the parameters a DOS asks for.
 * No controller is emulated; what a sector costs is one FatFs read.
 *
 * The images are opened for writing too (read-only if that fails: then a
 * write answers "write protected", 03h). A write goes into the image at once;
 * FatFs's own buffer and the directory entry are flushed by the timer tick
 * (int13_tick) a moment after the last write, not after each sector.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "pico/time.h"
#include "hle/hle.h"
#include "bulk_bounce.h"
#include "fdos/dosrt.h"

extern uint32_t fdos_disk_gen;  /* goes on with every change of a disk */

typedef struct {
	FIL f;
	bool open;
	bool ro;                    /* opened read-only */
	bool dirty;                 /* written since the last f_sync */
	bool floppy;
	const uint8_t *rom;         /* the built-in diskette (in flash), not a file */
	uint8_t type;               /* the CMOS diskette type (INT 13h 08h's BL) */
	uint32_t sectors;
	uint16_t cyl, heads, spt;
} disk_t;

bool hle_boot_sd;               /* boot=sd: the kernel from "drive 80h", the SD card as C: */
static disk_t fd[2], hd[2];
static char *img_path[4];       /* fda, fdb, hda, hdb (with their directory) */
static char *img_name[4];       /* the same as config.ini names them (in the directory) */
static const char *img_dir = "";
static bool fd_changed[2];      /* a floppy swapped: AH=16h says so once */
static int fd_drives = 1;       /* the drives (A: always, B: with an image for it at boot) */

/* The system diskette (floppy/, tools/mkfloppy.py): A: when config.ini
 * names no floppy for it, read-only, from flash; its empty end left out
 * (read as zeros). FRANKDOS.IMG in the card's frankdos folder, when there,
 * is A: instead (a copy to change). */
extern const uint8_t floppy_rom[];
extern const uint32_t floppy_rom_bytes;
#define FLOPPY_CARD_IMG "frankdos/FRANKDOS.IMG"   /* (board_config.h's CONFIG_LEGACY_DIR) */
#define FLOPPY_ROM_NAME "built-in system diskette"
static const char *fda_default(void)
{
	FILINFO fi;
	return f_stat(FLOPPY_CARD_IMG, &fi) == FR_OK ? FLOPPY_CARD_IMG : NULL;
}

/* the welcome's lines (ui/welcome.c): drive 0..3 = A:, B:, C:, D:; its image
 * file and size in KB, false: none */
bool int13_image_info(int i, const char **path, uint32_t *kb)
{
	const disk_t *d = i < 2 ? &fd[i] : i < 4 ? &hd[i - 2] : NULL;
	if (!d || (i >= 2 && hle_boot_sd))
		return false;
	if (d->open) {
		*path = d->rom ? FLOPPY_ROM_NAME : img_path[i] ? img_path[i] : i == 0 ? FLOPPY_CARD_IMG : "";
		*kb = d->sectors / 2;
		return true;
	}
	/* (before POST opens them: the welcome's) */
	if (i == 0 && !img_path[0]) {
		*path = fda_default() ? FLOPPY_CARD_IMG : FLOPPY_ROM_NAME;
		*kb = 1440;
		return true;
	}
	FILINFO fi;
	if (!img_path[i] || f_stat(img_path[i], &fi) != FR_OK)
		return false;
	*path = img_path[i];
	*kb = (uint32_t)(fi.fsize / 1024);
	return true;
}
static uint8_t last_status[2];  /* floppy, fixed */

static char *join(const char *dir, const char *name)
{
	if (!name || !name[0])
		return NULL;
	if (strchr(name, '/'))      /* (a path from the card's root, as config.ini is saved) */
		return strdup(name);
	size_t n = strlen(dir) + strlen(name) + 2;
	char *p = malloc(n);
	if (p)
		snprintf(p, n, "%s%s%s", dir, dir[0] ? "/" : "", name);
	return p;
}

void int13_set_images(const char *dir, const char *fda, const char *fdb,
		      const char *hda, const char *hdb)
{
	const char *names[4] = { fda, fdb, hda, hdb };
	img_dir = dir;
	for (int i = 0; i < 4; i++) {
		img_path[i] = join(dir, names[i]);
		img_name[i] = names[i] && names[i][0] ? strdup(names[i]) : NULL;
	}
}

const char *int13_image_dir(void)
{
	return img_dir;
}

const char *int13_image_name(int i)
{
	return i >= 0 && i < 4 ? img_name[i] : NULL;
}

static uint32_t last_write_ms;

static bool write_lba(disk_t *d, uint32_t lba, const void *buf)
{
	UINT put;
	if (f_lseek(&d->f, (FSIZE_t)lba * 512) != FR_OK ||
	    f_write(&d->f, buf, 512, &put) != FR_OK || put != 512)
		return false;
	d->dirty = true;
	last_write_ms = to_ms_since_boot(get_absolute_time());
	return true;
}

/* (INT 08h, every tick) the images written to are flushed once writing has
 * paused for a quarter of a second */
void int13_tick(void)
{
	if (!last_write_ms || to_ms_since_boot(get_absolute_time()) - last_write_ms < 250)
		return;
	last_write_ms = 0;
	disk_t *all[4] = { &fd[0], &fd[1], &hd[0], &hd[1] };
	for (int i = 0; i < 4; i++)
		if (all[i]->open && all[i]->dirty) {
			f_sync(&all[i]->f);
			all[i]->dirty = false;
		}
}

static bool read_lba(disk_t *d, uint32_t lba, void *buf)
{
	if (d->rom) {
		const uint32_t off = lba * 512u, have = floppy_rom_bytes;
		memset(buf, 0, 512);
		if (off < have)
			memcpy(buf, d->rom + off, have - off < 512 ? have - off : 512);
		return lba < d->sectors;
	}
	UINT got;
	return f_lseek(&d->f, (FSIZE_t)lba * 512) == FR_OK &&
	       f_read(&d->f, buf, 512, &got) == FR_OK && got == 512;
}

static void floppy_geometry(disk_t *d)
{
	static const struct { uint32_t kb; uint16_t c, h, s; uint8_t t; } g[] = {
		{160, 40, 1, 8, 1}, {180, 40, 1, 9, 1}, {320, 40, 2, 8, 1}, {360, 40, 2, 9, 1},
		{720, 80, 2, 9, 3}, {1200, 80, 2, 15, 2}, {1440, 80, 2, 18, 4}, {2880, 80, 2, 36, 5},
	};
	uint32_t kb = d->sectors / 2;
	for (unsigned i = 0; i < sizeof g / sizeof g[0]; i++)
		if (g[i].kb == kb) {
			d->cyl = g[i].c;
			d->heads = g[i].h;
			d->spt = g[i].s;
			d->type = g[i].t;
			return;
		}
	d->cyl = 80;
	d->heads = 2;
	d->spt = 18;
	d->type = 4;
}

/* the geometry the partitions were made with (their end CHS), else 16/63 */
static void hd_geometry(disk_t *d)
{
	uint8_t *mbr = guest_bulk_buf;
	d->heads = 16;
	d->spt = 63;
	if (read_lba(d, 0, mbr) && mbr[510] == 0x55 && mbr[511] == 0xAA) {
		for (int i = 0; i < 4; i++) {
			const uint8_t *e = mbr + 446 + 16 * i;
			if (e[4] && (e[6] & 63)) {
				d->heads = e[5] + 1;
				d->spt = e[6] & 63;
				break;
			}
		}
	}
	uint32_t c = d->sectors / ((uint32_t)d->heads * d->spt);
	d->cyl = c > 1024 ? 1024 : (uint16_t)c;
}

static bool open_image(disk_t *d, const char *path, bool floppy)
{
	memset(d, 0, sizeof *d);
	if (!path)
		return false;
	if (f_open(&d->f, path, FA_READ | FA_WRITE) != FR_OK) {
		if (f_open(&d->f, path, FA_READ) != FR_OK) {
			printf("int13: no image %s\n", path);
			return false;
		}
		d->ro = true;
	}
	d->open = true;
	d->floppy = floppy;
	d->sectors = (uint32_t)(f_size(&d->f) / 512);
	if (floppy)
		floppy_geometry(d);
	else
		hd_geometry(d);
	printf("int13: %s %s: %lu sectors, CHS %u/%u/%u%s\n", floppy ? "floppy" : "disk", path,
	       (unsigned long)d->sectors, d->cyl, d->heads, d->spt, d->ro ? " (read-only)" : "");
	return true;
}

static void open_rom(disk_t *d)
{
	memset(d, 0, sizeof *d);
	d->rom = floppy_rom;
	d->open = d->ro = d->floppy = true;
	d->sectors = 2880;
	floppy_geometry(d);
	printf("int13: floppy: the %s (%lu KB in flash)\n", FLOPPY_ROM_NAME,
	       (unsigned long)(floppy_rom_bytes / 1024));
}

static void close_disk(disk_t *d)
{
	if (d->open && !d->rom) {
		if (d->dirty)
			f_sync(&d->f);
		f_close(&d->f);
	}
	d->open = false;
}

/* the Disk Manager's and the console's: a floppy changes at once (the
 * change line tells DOS), a fixed disk at the next start (config.ini) */
bool int13_change_image(int i, const char *name)
{
	fdos_disk_gen++;
	if (i < 0 || i > 3)
		return false;
	if (name && !name[0])
		name = NULL;
	char *path = join(img_dir, name);
	if (name && !path)
		return false;
	if (i < 2) {
		disk_t *d = &fd[i];
		close_disk(d);
		if (path && !open_image(d, path, true)) {
			free(path);
			return false;
		}
		fd_changed[i] = true;
	}
	free(img_path[i]);
	free(img_name[i]);
	img_path[i] = path;
	img_name[i] = name ? strdup(name) : NULL;
	return true;
}

void int13_post(PC *pc)
{
	(void)pc;
	for (int i = 0; i < 2; i++) {
		close_disk(&fd[i]);
		close_disk(&hd[i]);
	}
	if (img_path[0])
		open_image(&fd[0], img_path[0], true);
	else if (!open_image(&fd[0], fda_default(), true))
		open_rom(&fd[0]);
	open_image(&fd[1], img_path[1], true);
	/* A: always there, empty or not, as on a PC: the Disk Manager puts a
	 * floppy in later (DOS has made its drive at boot) */
	fd_drives = img_path[1] ? 2 : 1;
	for (int i = 0; i < 2; i++)
		if (!fd[i].open)
			fd[i].type = i < fd_drives ? 4 : 0;     /* (1.44 MB) */
	/* (boot=sd: the card is C:, the images stay in config.ini only) */
	int nhd = hle_boot_sd ? 0 : open_image(&hd[0], img_path[2], false) + open_image(&hd[1], img_path[3], false);
	uint16_t eq = g_rd16(BDA(0x10)) & ~0x00C1;
	eq |= 0x0001 | ((fd_drives - 1) << 6);
	g_wr16(BDA(0x10), eq);
	g_wr8(BDA(0x75), nhd);
	/* CMOS 10h: the diskette types (DOS's own drivers read it) */
	outb(0x70, 0x10);
	outb(0x71, (uint8_t)(fd[0].type << 4 | fd[1].type));
}

/* a floppy put in A: first, then C:, then the system diskette */
int int13_boot_drive(void)
{
	if (fd[0].open && !fd[0].rom)
		return 0x00;
	if (hd[0].open)
		return 0x80;
	if (fd[0].open)
		return 0x00;
	return -1;
}

static disk_t *drive(uint8_t dl)
{
	if (dl < 2)
		return fd[dl].open ? &fd[dl] : NULL;
	if (dl >= 0x80 && dl < 0x82)
		return hd[dl - 0x80].open ? &hd[dl - 0x80] : NULL;
	return NULL;
}

/* count sectors from lba into ES:BX-style linear dst; returns those done */
static int xfer_read(disk_t *d, uint32_t lba, int count, uint32_t dst)
{
	int done = 0;
	if (lba >= d->sectors)
		return 0;
	if ((uint32_t)count > d->sectors - lba)
		count = (int)(d->sectors - lba);
	/* plain memory: all of it at once */
	const uint32_t n = (uint32_t)count * 512u;
	if (!d->rom && count > 0 && dst < hle_ram_size && n <= hle_ram_size - dst &&
	    (dst + n <= 0xA0000u || dst >= 0x100000u)) {
		UINT got = 0;
		if (f_lseek(&d->f, (FSIZE_t)lba * 512) == FR_OK)
			f_read(&d->f, hle_ram + dst, n, &got);
		jit_note_write(dst, n);
		return (int)(got / 512);
	}
	while (done < count) {
		if (lba + done >= d->sectors || !read_lba(d, lba + done, guest_bulk_buf))
			break;
		g_write(dst + done * 512u, guest_bulk_buf, 512);
		done++;
	}
	return done;
}

/* (fdos/filemap.cpp) bytes of C:'s or D:'s image to plain memory */
bool int13_read_bytes(int disk, uint64_t from, uint32_t to, uint32_t bytes)
{
	disk_t *d = &hd[disk];
	UINT got = 0;
	if (!d->open || d->rom)
		return false;
	if (f_tell(&d->f) != from && f_lseek(&d->f, (FSIZE_t)from) != FR_OK)
		return false;
	const FRESULT r = f_read(&d->f, hle_ram + to, bytes, &got);
	jit_note_write(to, bytes);
	return r == FR_OK && got == bytes;
}

/* count sectors from linear src into the image at lba; returns those done */
static int xfer_write(disk_t *d, uint32_t lba, int count, uint32_t src)
{
	fdos_disk_gen++;                    /* (filemap.cpp) */
	int done = 0;
	if (lba >= d->sectors)
		return 0;
	if ((uint32_t)count > d->sectors - lba)
		count = (int)(d->sectors - lba);
	const uint32_t n = (uint32_t)count * 512u;
	if (count > 0 && src < hle_ram_size && n <= hle_ram_size - src &&
	    (src + n <= 0xA0000u || src >= 0x100000u)) {
		UINT put = 0;
		if (f_lseek(&d->f, (FSIZE_t)lba * 512) == FR_OK)
			f_write(&d->f, hle_ram + src, n, &put);
		if (put) {
			d->dirty = true;
			last_write_ms = to_ms_since_boot(get_absolute_time());
		}
		return (int)(put / 512);
	}
	while (done < count) {
		if (lba + done >= d->sectors)
			break;
		g_read(guest_bulk_buf, src + done * 512u, 512);
		if (!write_lba(d, lba + done, guest_bulk_buf))
			break;
		done++;
	}
	return done;
}

int int13_dbg_left;                         /* (console "~C dbg13 N~": the next N requests logged) */

static enum hle_result finish(CPUI386 *cpu, uint8_t dl, uint8_t status)
{
	if (int13_dbg_left > 0) {
		int13_dbg_left--;
		printf("int13 dl %02x -> %02x\n", dl, status);
	}
	last_status[dl >= 0x80] = status;
	if (dl < 0x80)
		g_wr8(BDA(0x41), status);
	else
		g_wr8(BDA(0x74), status);
	AH = status;
	hle_cf(cpu, status != 0);
	return HLE_DONE;
}

enum hle_result hle_int13(CPUI386 *cpu)
{
	uint8_t dl = DL;
	disk_t *d = drive(dl);
	if (int13_dbg_left > 0)
		printf("int13 ax %04x bx %04x cx %04x dx %04x es %04x ds:si %04x:%04x\n", AX, BX, CX, DX, ES, DS, SI);
	switch (AH) {
	case 0x00:                              /* reset */
	case 0x0D:
		return finish(cpu, dl, d || dl < 0x80 ? 0 : 0x01);
	case 0x01:
		AL = last_status[dl >= 0x80];
		return finish(cpu, dl, 0);
	case 0x02:                              /* read CHS */
	case 0x04: {                            /* verify */
		if (!d)
			return finish(cpu, dl, dl < 0x80 ? 0x80 : 0x01);
		unsigned c = CH | ((CL & 0xC0) << 2), h = DH, s = CL & 0x3F;
		int n = AL;
		if (!s || s > d->spt || h >= d->heads || !n)
			return finish(cpu, dl, 0x04);
		uint32_t lba = ((uint32_t)c * d->heads + h) * d->spt + s - 1;
		int done = n;
		if (AH == 0x02)
			done = xfer_read(d, lba, n, LIN(ES, BX));
		AL = (uint8_t)done;
		return finish(cpu, dl, done == n ? 0 : 0x04);
	}
	case 0x03: {                            /* write CHS */
		if (!d)
			return finish(cpu, dl, dl < 0x80 ? 0x80 : 0x01);
		if (d->ro) {
			AL = 0;
			return finish(cpu, dl, 0x03);
		}
		unsigned c = CH | ((CL & 0xC0) << 2), h = DH, s = CL & 0x3F;
		int n = AL;
		if (!s || s > d->spt || h >= d->heads || !n)
			return finish(cpu, dl, 0x04);
		uint32_t lba = ((uint32_t)c * d->heads + h) * d->spt + s - 1;
		int done = xfer_write(d, lba, n, LIN(ES, BX));
		AL = (uint8_t)done;
		return finish(cpu, dl, done == n ? 0 : 0x04);
	}
	case 0x05:                              /* format a track: not here */
		if (!d)
			return finish(cpu, dl, dl < 0x80 ? 0x80 : 0x01);
		AL = 0;
		return finish(cpu, dl, d->ro ? 0x03 : 0x01);
	case 0x08: {                            /* parameters */
		if (!d && dl < fd_drives) {         /* a drive with no floppy in it: the drive's */
			CH = 79;
			CL = 18;
			DH = 1;
			BL = 4;
			BH = 0;
			DL = (uint8_t)fd_drives;
			seg_set(cpu, HS_ES, ROM_SEG);
			DI = ROM_DPT;
			AX = 0;
			return finish(cpu, dl, 0);
		}
		if (!d) {
			if (dl < 0x80) {                /* a drive the machine lacks */
				AX = 0;
				BX = 0;
				CX = 0;
				DX = 0;
				return finish(cpu, dl, 0);
			}
			return finish(cpu, dl, 0x07);
		}
		unsigned maxc = d->cyl - 1;
		CH = maxc & 0xFF;
		CL = (uint8_t)(((maxc >> 2) & 0xC0) | d->spt);
		DH = (uint8_t)(d->heads - 1);
		if (d->floppy) {
			BL = d->type;
			BH = 0;
			DL = (uint8_t)fd_drives;
			seg_set(cpu, HS_ES, ROM_SEG);
			DI = ROM_DPT;
		} else
			DL = g_rd8(BDA(0x75));
		AX = 0;
		return finish(cpu, dl, 0);
	}
	case 0x09: case 0x0C: case 0x10: case 0x11: case 0x14:
		return finish(cpu, dl, d ? 0 : 0x01);
	case 0x15:                              /* type */
		if (!d && dl < fd_drives) {         /* (empty) */
			AH = 0x02;
			hle_cf(cpu, false);
			return HLE_DONE;
		}
		if (!d) {
			AH = 0;
			hle_cf(cpu, dl >= 0x80);
			return HLE_DONE;
		}
		if (d->floppy)
			AH = 0x02;                      /* with change line */
		else {
			AH = 0x03;
			CX = (uint16_t)(d->sectors >> 16);
			DX = (uint16_t)d->sectors;
		}
		hle_cf(cpu, false);
		return HLE_DONE;
	case 0x16:                              /* change line: once after a swap */
		if (dl < 2 && fd_changed[dl]) {
			fd_changed[dl] = false;
			return finish(cpu, dl, 0x06);
		}
		return finish(cpu, dl, d ? 0 : 0x80);
	case 0x41:                              /* extensions */
		if (BX != 0x55AA || !d || d->floppy)
			return finish(cpu, dl, 0x01);
		BX = 0xAA55;
		AH = 0x21;
		CX = 0x0001;
		last_status[1] = 0;
		hle_cf(cpu, false);
		return HLE_DONE;
	case 0x42: case 0x43: case 0x44: {      /* extended read / write / verify, DS:SI the packet */
		if (!d || d->floppy)
			return finish(cpu, dl, 0x01);
		uint32_t p = LIN(DS, SI);
		uint16_t n = g_rd16(p + 2);
		uint32_t buf = LIN(g_rd16(p + 6), g_rd16(p + 4));
		uint32_t lba = g_rd32(p + 8);
		if (AH == 0x43 && d->ro) {
			g_wr16(p + 2, 0);
			return finish(cpu, dl, 0x03);
		}
		int done = AH == 0x42 ? xfer_read(d, lba, n, buf) : AH == 0x43 ? xfer_write(d, lba, n, buf) : n;
		g_wr16(p + 2, (uint16_t)done);
		return finish(cpu, dl, done == n ? 0 : 0x04);
	}
	case 0x48: {                            /* extended parameters */
		if (!d || d->floppy)
			return finish(cpu, dl, 0x01);
		uint32_t p = LIN(DS, SI);
		uint16_t size = g_rd16(p);
		if (size < 26)
			return finish(cpu, dl, 0x01);
		g_wr16(p, 26);
		g_wr16(p + 2, 0x0002);              /* CHS valid */
		g_wr32(p + 4, d->cyl);
		g_wr32(p + 8, d->heads);
		g_wr32(p + 12, d->spt);
		g_wr32(p + 16, d->sectors);
		g_wr32(p + 20, 0);
		g_wr16(p + 24, 512);
		return finish(cpu, dl, 0);
	}
	default:
		return finish(cpu, dl, 0x01);
	}
}

bool hle_native_dos = true;     /* INT 19h starts the FreeDOS kernel (else: the boot sector) */

/* INT 19h: the boot sector to 0000:7C00, DL its drive; AX 0 if one was found.
 * With the native DOS, the kernel starts instead, on the same drive. */
enum hle_result hle_int19(CPUI386 *cpu)
{
	if (hle_native_dos) {
		int drv = hle_boot_sd ? 0x80 : int13_boot_drive();
		printf("int19: native FreeDOS from drive %02x\n", drv < 0 ? 0 : drv);
		cpui386_load_seg(cpu, HS_SS, 0);
		SP = 0x7C00;
		if (dosrt_boot(cpu, (uint8_t)(drv < 0 ? 0 : drv)))
			return HLE_JUMPED;
		printf("int19: the kernel did not start\n");
	}
	static const uint8_t order[] = {0x00, 0x80};
	for (unsigned i = 0; i < sizeof order; i++) {
		disk_t *d = drive(order[i]);
		if (!d || !read_lba(d, 0, guest_bulk_buf))
			continue;
		if (!d->floppy && (guest_bulk_buf[510] != 0x55 || guest_bulk_buf[511] != 0xAA))
			continue;
		g_write(0x7C00, guest_bulk_buf, 512);
		DX = order[i];
		AX = 0;
		printf("int19: booting drive %02x\n", order[i]);
		return HLE_DONE;
	}
	AX = 1;
	return HLE_DONE;
}

enum hle_result hle_int18(CPUI386 *cpu)
{
	(void)cpu;
	int10_puts("No bootable disk.\r\n");
	printf("int18: no bootable disk\n");
	return HLE_DONE;
}
