/*
 * frank-dos — the guest's hot code, measured on the host (CPU_HOTMAP=1,
 * host builds only): how often each instruction ran, how often it was
 * entered from anywhere but 1..15 bytes before it, where the instruction
 * after it was when that was 1..15 bytes on (tools/hotmap.py tells a
 * fall-through from a short jump by the instruction's length), its bytes,
 * and how much distinct code each window of HOTMAP_WIN instructions
 * touched. The JIT's code cache is sized from it (tools/hotmap.py reads
 * the dump, HOTMAP_OUT=FILE, written at exit). HOTMAP_FROM and HOTMAP_TO
 * record only those windows (a run's W lines show where its phases are).
 *
 * Included by i386.c; hotmap_note() is called from cpu_exec1's loop head
 * with the instruction about to run.
 */
#ifndef HOTMAP_H
#define HOTMAP_H
#if CPU_HOTMAP

#define HOTMAP_BITS 20
#define HOTMAP_WIN  5000000u            /* instructions a window */
#define HOTMAP_NWIN 4096

struct hotmap_ent {
	uint32_t lin;                   /* CS base + IP (0: empty) */
	uint32_t count, entries, win;
	uint32_t small[16];             /* the next instruction 1..15 bytes on (fall through, or a short jump) */
	uint8_t mode;                   /* bit 0 code16, bit 1 PE */
	uint8_t bytes[15];
};
static struct hotmap_ent *hotmap_tab;
static struct hotmap_ent *hotmap_prev;
static uint32_t hotmap_total, hotmap_cur_win;
static uint32_t hotmap_win_distinct[HOTMAP_NWIN];
static uint32_t hotmap_from, hotmap_to = ~0u;   /* the windows recorded (HOTMAP_FROM, HOTMAP_TO) */

static void hotmap_dump(void)
{
	const char *path = getenv("HOTMAP_OUT");
	FILE *f = fopen(path ? path : "hotmap.txt", "w");
	if (!f)
		return;
	fprintf(f, "# total %u windows %u win %u\n", hotmap_total, hotmap_cur_win + 1, HOTMAP_WIN);
	for (uint32_t w = 0; w <= hotmap_cur_win && w < HOTMAP_NWIN; w++)
		fprintf(f, "W %u %u\n", w, hotmap_win_distinct[w]);
	for (uint32_t i = 0; i < (1u << HOTMAP_BITS); i++) {
		struct hotmap_ent *e = &hotmap_tab[i];
		if (!e->count)
			continue;
		fprintf(f, "I %08x %u %u %u ", e->lin, e->count, e->entries, e->mode);
		for (int k = 0; k < 15; k++)
			fprintf(f, "%02x", e->bytes[k]);
		for (int k = 1; k < 16; k++)
			if (e->small[k])
				fprintf(f, " %d:%u", k, e->small[k]);
		fputc('\n', f);
	}
	fclose(f);
}

static inline void hotmap_note(CPUI386 *cpu)
{
	if (!hotmap_tab) {
		hotmap_tab = calloc(1u << HOTMAP_BITS, sizeof *hotmap_tab);
		atexit(hotmap_dump);
		if (getenv("HOTMAP_FROM"))
			hotmap_from = atoi(getenv("HOTMAP_FROM"));
		if (getenv("HOTMAP_TO"))
			hotmap_to = atoi(getenv("HOTMAP_TO"));
	}
	if (hotmap_cur_win < hotmap_from || hotmap_cur_win > hotmap_to) {
		hotmap_prev = NULL;
		if (++hotmap_total % HOTMAP_WIN == 0)
			hotmap_cur_win++;
		return;
	}
	uint32_t lin = cpu->seg[1].base + cpu->ip;      /* (SEG_CS) */
	uint32_t h = (lin * 2654435761u) >> (32 - HOTMAP_BITS);
	struct hotmap_ent *e;
	for (;;) {
		e = &hotmap_tab[h];
		if (e->count == 0 || e->lin == lin)
			break;
		h = (h + 1) & ((1u << HOTMAP_BITS) - 1);
	}
	if (e->count == 0) {
		e->lin = lin;
		e->mode = (cpu->code16 ? 1 : 0) | (cpu->cr0 & 1 ? 2 : 0);
		e->win = ~0u;
		if (!(cpu->cr0 & 0x80000000u) && (long)lin + 15 <= cpu->phys_mem_size)
			memcpy(e->bytes, cpu->phys_mem + lin, 15);
	}
	e->count++;
	uint32_t d = hotmap_prev ? lin - hotmap_prev->lin : 0;
	if (d - 1u < 15u)
		hotmap_prev->small[d]++;
	else
		e->entries++;
	hotmap_prev = e;
	if (e->win != hotmap_cur_win) {
		e->win = hotmap_cur_win;
		if (hotmap_cur_win < HOTMAP_NWIN)
			hotmap_win_distinct[hotmap_cur_win]++;
	}
	if (++hotmap_total % HOTMAP_WIN == 0)
		hotmap_cur_win++;
}

#endif
#endif
