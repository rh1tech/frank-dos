/*
 * FRANK DOS - the QSPI bus: flash reads without a command, and what a miss of
 * the XIP cache costs (the console's ~C qmi~).
 *
 * qmi_flash_short() is murm386's (DnCraptor, qspi_short_reads()): a read of
 * flash that does not go on where the last one ended sends EBh on one line,
 * then the address and a mode byte on four: 8 clocks of some 38. After A0h for
 * the mode the chip takes the next read without a command. The boot ROM ends
 * that mode of the chip before it looks for a program, erases or writes. (The
 * SDK's flash functions leave the chip waiting for a command: not with jit=4,
 * which writes flash at run time.)
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include "hardware/structs/qmi.h"
#include "hardware/structs/xip_ctrl.h"
#include "hardware/sync.h"
#include "hardware/regs/addressmap.h"
#include "hardware/xip_cache.h"
#include "frank/flash.h"
#include "qmi.h"

#define RAMCODE(f) __no_inline_not_in_flash_func(f)
#define FLASH_RAW ((const volatile uint32_t *)XIP_NOCACHE_NOALLOC_BASE)
#define MODE_STAYS (0xA0u << QMI_M0_RCMD_SUFFIX_LSB)

static bool RAMCODE(reads_short)(uint32_t rcmd, uint32_t rfmt)
{
	uint32_t kept[32], wrong;
	const uint32_t irq = save_and_disable_interrupts();
	const uint32_t rcmd_was = qmi_hw->m[0].rcmd, rfmt_was = qmi_hw->m[0].rfmt;
	for (unsigned k = 0; k < 32u; k++)
		kept[k] = FLASH_RAW[k * 8191u];
	qmi_hw->m[0].rcmd = rcmd;
	__dsb();
	(void)FLASH_RAW[0];             /* (one with the command first) */
	__dsb();
	qmi_hw->m[0].rfmt = rfmt;
	__dsb();
	__isb();
	/* (a chip that still waits for a command gets 00h with this address: none) */
	wrong = FLASH_RAW[0] ^ kept[0];
	for (unsigned round = 0; !wrong && round < 64u; round++)
		for (unsigned k = 0; k < 32u; k++)
			wrong |= FLASH_RAW[k * 8191u] ^ kept[k];
	if (wrong) {                    /* with mode 00h it takes commands again */
		qmi_hw->m[0].rcmd = rcmd_was;
		__dsb();
		(void)FLASH_RAW[0];
		__dsb();
		qmi_hw->m[0].rfmt = rfmt_was;
		__dsb();
	}
	restore_interrupts(irq);
	return !wrong;
}

bool qmi_flash_short(void)
{
	frank_flash_info_t fi;
	if (frank_flash_probe(FRANK_FLASH_CORE1_IDLE, &fi) != FRANK_FLASH_OK)
		return false;           /* (a chip that is not known) */
	const uint32_t rcmd = qmi_hw->m[0].rcmd, rfmt = qmi_hw->m[0].rfmt;
	/* as the boot ROM sets it: EBh, all else on four lines, two clocks for the mode and four to wait */
	const uint32_t quad = QMI_M0_RFMT_ADDR_WIDTH_VALUE_Q << QMI_M0_RFMT_ADDR_WIDTH_LSB |
	                      QMI_M0_RFMT_SUFFIX_WIDTH_VALUE_Q << QMI_M0_RFMT_SUFFIX_WIDTH_LSB |
	                      QMI_M0_RFMT_DUMMY_WIDTH_VALUE_Q << QMI_M0_RFMT_DUMMY_WIDTH_LSB |
	                      QMI_M0_RFMT_DATA_WIDTH_VALUE_Q << QMI_M0_RFMT_DATA_WIDTH_LSB |
	                      QMI_M0_RFMT_SUFFIX_LEN_VALUE_8 << QMI_M0_RFMT_SUFFIX_LEN_LSB |
	                      4u << QMI_M0_RFMT_DUMMY_LEN_LSB;
	return (rcmd & 0xFFu) == 0xEBu && rfmt == (quad | QMI_M0_RFMT_PREFIX_LEN_BITS) &&
	       reads_short((rcmd & ~QMI_M0_RCMD_SUFFIX_BITS) | MODE_STAYS, quad);
}

/* ---- what a miss costs ---------------------------------------------------- */
static inline uint32_t cycles(void) { return *(volatile uint32_t *)0xE0001004u; }

enum { N = 512 };
/* N accesses STEP bytes apart from AT, none in the cache; cycles for one */
static uint32_t RAMCODE(cost)(volatile uint32_t *at, uint32_t step, int kind)
{
	const uint32_t irq = save_and_disable_interrupts();
	uint32_t sum = 0;
	__dsb();
	const uint32_t t = cycles();
	for (unsigned k = 0; k < N; k++) {
		volatile uint32_t *const p = at + k * step / 4u;
		if (kind == 0)
			sum += *p;
		else
			*p = k;
	}
	__dsb();
	const uint32_t c = cycles() - t;
	restore_interrupts(irq);
	(void)sum;
	return c * 10u / N;
}

static void line(const char *name, uint32_t c) { printf("  %-34s %lu.%lu\n", name, (unsigned long)c / 10, (unsigned long)c % 10); }

static void RAMCODE(set)(volatile uint32_t *reg, uint32_t v)
{
	const uint32_t irq = save_and_disable_interrupts();
	__dsb();
	*reg = v;
	__dsb();
	restore_interrupts(irq);
}

/* (never a dirty line of somebody else's lost) */
static void empty(void)
{
	const uint32_t irq = save_and_disable_interrupts();
	xip_cache_clean_all();
	xip_cache_invalidate_all();
	restore_interrupts(irq);
}

/* "", or "t1 HEX", "r1 HEX": a register of the PSRAM's to try */
void qmi_report(const char *arg)
{
	if (!strncmp(arg, "t1 ", 3))
		set(&qmi_hw->m[1].timing, strtoul(arg + 3, NULL, 16));
	else if (!strncmp(arg, "r1 ", 3))
		set(&qmi_hw->m[1].rfmt, strtoul(arg + 3, NULL, 16));
	for (int k = 0; k < 2; k++)
		printf("%s: timing %08lx rcmd %08lx rfmt %08lx wcmd %08lx wfmt %08lx\n", k ? "PSRAM" : "flash",
		       qmi_hw->m[k].timing, qmi_hw->m[k].rcmd, qmi_hw->m[k].rfmt, qmi_hw->m[k].wcmd, qmi_hw->m[k].wfmt);
	*(volatile uint32_t *)0xE000EDFCu |= 1u << 24;  /* (TRCENA, CYCCNT) */
	*(volatile uint32_t *)0xE0001000u |= 1u;
	/* 4 MB..4.5 MB of the PSRAM, kept in the cache's own order: contents back at the end */
	const uint32_t base = XIP_BASE + 0x01400000u, raw = XIP_NOCACHE_NOALLOC_BASE + 0x01400000u;
	static uint32_t keep[N * 2] __attribute__((section(".psram_bss")));
	xip_cache_clean_all();
	for (unsigned k = 0; k < N; k++)
		keep[k] = *(volatile uint32_t *)(raw + k * 1032u), keep[N + k] = *(volatile uint32_t *)(raw + k * 8u);
	xip_cache_clean_all();
	printf("cycles for one access:\n");
	empty();
	line("flash, a miss", cost((volatile uint32_t *)(XIP_BASE + 0x40000u), 1032, 0));
	empty();
	line("flash, misses in a row", cost((volatile uint32_t *)(XIP_BASE + 0x40000u), 8, 0));
	empty();
	line("PSRAM, a miss", cost((volatile uint32_t *)base, 1032, 0));
	empty();
	line("PSRAM, a miss, the word at +4", cost((volatile uint32_t *)(base + 4), 1032, 0));
	empty();
	line("PSRAM, misses in a row", cost((volatile uint32_t *)base, 8, 0));
	empty();
	line("PSRAM, a write that misses", cost((volatile uint32_t *)base, 1032, 1));
	line("PSRAM, the same, dirty lines out", cost((volatile uint32_t *)(base + 0x80000u + 16384u), 1032, 0));
	empty();
	line("PSRAM, writes in a row", cost((volatile uint32_t *)base, 8, 1));
	xip_cache_clean_all();
	line("PSRAM, not cached: read", cost((volatile uint32_t *)raw, 1032, 0));
	line("PSRAM, not cached: write", cost((volatile uint32_t *)raw, 1032, 1));
	line("PSRAM, not cached: writes in a row", cost((volatile uint32_t *)raw, 4, 1));
	for (unsigned k = 0; k < N; k++)
		*(volatile uint32_t *)(raw + k * 8u) = keep[N + k];
	for (unsigned k = 0; k < N; k++)
		*(volatile uint32_t *)(raw + k * 1032u) = keep[k];
	__dsb();
	empty();
}
