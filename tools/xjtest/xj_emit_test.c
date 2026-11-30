/*
 * xjit's Thumb-2 encoder (src/xjit/xj_emit.h) against GNU as: every
 * encoder function with random operands, its assembly text to emit.s and
 * its halfwords to emit.bin; tools/xjtest/run.sh assembles emit.s and
 * compares the two.
 *
 *   cc -I src -o xj_emit_test tools/xjtest/xj_emit_test.c && ./xj_emit_test DIR
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xjit/xj_emit.h"

static uint16_t code[1 << 20];
static xj_buf B = { code, code + (1 << 20), false };
static FILE *S;
static uint32_t rs = 12345;

static uint32_t rnd(void)
{
	rs ^= rs << 13;
	rs ^= rs >> 17;
	rs ^= rs << 5;
	return rs;
}

static const char *const RN[] = { "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9",
				  "r10", "r11", "r12", "sp", "lr", "pc" };
static const char *const CN[] = { "eq", "ne", "cs", "cc", "mi", "pl", "vs", "vc", "hi", "ls",
				  "ge", "lt", "gt", "le" };
static const char *const DPN[] = { "and", "bic", "orr", "orn", "eor", 0, 0, 0, "add", 0, "adc", "sbc", 0, "sub", "rsb" };
static const char *const SHN[] = { "lsl", "lsr", "asr", "ror" };
static const int DPS[] = { DP_AND, DP_BIC, DP_ORR, DP_ORN, DP_EOR, DP_ADD, DP_ADC, DP_SBC, DP_SUB, DP_RSB };

/* a general register: not SP or PC */
static int gr(void) { int r; do r = rnd() % 15; while (r == SP); return r; }

static uint32_t rimm(void)
{
	switch (rnd() % 6) {
	case 0: return rnd() % 256;
	case 1: return rnd() % 65536;
	case 2: return (rnd() % 256) << (rnd() % 24);
	case 3: return -(rnd() % 4096);
	case 4: { uint32_t b = rnd() % 256; return b | b << 16; }
	default: return rnd();
	}
}

int main(int argc, char **argv)
{
	char path[512];
	snprintf(path, sizeof path, "%s/emit.s", argc > 1 ? argv[1] : ".");
	S = fopen(path, "w");
	fprintf(S, ".syntax unified\n.thumb\n.cpu cortex-m33\n.text\n");
	for (int n = 0; n < 4000; n++) {
		int k = rnd() % 26;
		int rd = gr(), rn = gr(), rm = gr();
		bool s = rnd() & 1;
		switch (k) {
		case 0: {       /* modified immediate data processing */
			uint32_t v = rimm();
			int m = xe_modimm(v);
			if (m < 0) { n--; continue; }
			int op = DPS[rnd() % 10];
			xe_dpi(&B, op, s, rd, rn, m);
			fprintf(S, "%s%s.w %s, %s, #%u\n", DPN[op], s ? "s" : "", RN[rd], RN[rn], v);
			break;
		}
		case 1: {       /* shifted register */
			int op = DPS[rnd() % 10], type = rnd() % 4, amt = rnd() % 32;
			if (op == DP_RSB && 0) break;
			if (amt == 0 && type != SH_LSL) type = SH_LSL;
			xe_dpr(&B, op, s, rd, rn, rm, type, amt);
			fprintf(S, "%s%s.w %s, %s, %s, %s #%d\n", DPN[op], s ? "s" : "", RN[rd], RN[rn], RN[rm], SHN[type], amt);
			break;
		}
		case 2: {
			uint32_t v = rimm();
			xe_movi(&B, rd, v);
			if (xe_modimm(v) >= 0)
				fprintf(S, "mov.w %s, #%u\n", RN[rd], v);
			else if (xe_modimm(~v) >= 0)
				fprintf(S, "mvn.w %s, #%u\n", RN[rd], ~v);
			else {
				fprintf(S, "movw %s, #%u\n", RN[rd], v & 0xffff);
				if (v >> 16) fprintf(S, "movt %s, #%u\n", RN[rd], v >> 16);
			}
			break;
		}
		case 3:
			xe_mov(&B, rd, rm);
			fprintf(S, "mov %s, %s\n", RN[rd], RN[rm]);
			break;
		case 4: {
			int type = rnd() % 4, amt = 1 + rnd() % 31;
			xe_shi(&B, s, rd, rm, type, amt);
			fprintf(S, "%s%s.w %s, %s, #%d\n", SHN[type], s ? "s" : "", RN[rd], RN[rm], amt);
			break;
		}
		case 5: {
			int type = rnd() % 4;
			xe_shr(&B, s, rd, rn, type, rm);
			fprintf(S, "%s%s.w %s, %s, %s\n", SHN[type], s ? "s" : "", RN[rd], RN[rn], RN[rm]);
			break;
		}
		case 6: {       /* xe_opi: whatever it picks, written out by the same rule */
			int op = (int[]){ DP_ADD, DP_SUB, DP_AND, DP_ORR, DP_EOR, DP_BIC }[rnd() % 6];
			uint32_t v = rimm();
			int sc = R12;
			if (rn == sc || rd == sc) { n--; continue; }
			uint16_t *at = B.p;
			xe_opi(&B, op, s, rd, rn, v, sc);
			int len = B.p - at;
			int m = xe_modimm(v);
			if (m >= 0)
				fprintf(S, "%s%s.w %s, %s, #%u\n", DPN[op], s ? "s" : "", RN[rd], RN[rn], v);
			else if ((op == DP_ADD || op == DP_SUB) && xe_modimm(-v) >= 0)
				fprintf(S, "%s%s.w %s, %s, #%u\n", DPN[op == DP_ADD ? DP_SUB : DP_ADD], s ? "s" : "", RN[rd], RN[rn], -v);
			else if ((op == DP_ADD || op == DP_SUB) && !s && v < 4096)
				fprintf(S, "%sw %s, %s, #%u\n", DPN[op], RN[rd], RN[rn], v);
			else if ((op == DP_AND || op == DP_BIC) && xe_modimm(~v) >= 0)
				fprintf(S, "%s%s.w %s, %s, #%u\n", DPN[op == DP_AND ? DP_BIC : DP_AND], s ? "s" : "", RN[rd], RN[rn], ~v);
			else {
				if (xe_modimm(~v) >= 0)
					fprintf(S, "mvn.w %s, #%u\n", RN[sc], ~v);
				else {
					fprintf(S, "movw %s, #%u\n", RN[sc], v & 0xffff);
					if (v >> 16) fprintf(S, "movt %s, #%u\n", RN[sc], v >> 16);
				}
				fprintf(S, "%s%s.w %s, %s, %s\n", DPN[op], s ? "s" : "", RN[rd], RN[rn], RN[sc]);
			}
			(void)len;
			break;
		}
		case 7: {
			static const char *const n4[] = { "cmp", "cmn", "tst", "teq" };
			int w = rnd() % 4;
			if (w == 0) xe_cmp(&B, rn, rm);
			if (w == 1) xe_cmn(&B, rn, rm);
			if (w == 2) xe_tst(&B, rn, rm);
			if (w == 3) xe_teq(&B, rn, rm);
			fprintf(S, "%s.w %s, %s\n", n4[w], RN[rn], RN[rm]);
			break;
		}
		case 8: {
			int lsb = rnd() % 32, w = 1 + rnd() % (32 - lsb);
			int which = rnd() % 4;
			if (which == 0) { xe_ubfx(&B, rd, rn, lsb, w); fprintf(S, "ubfx %s, %s, #%d, #%d\n", RN[rd], RN[rn], lsb, w); }
			if (which == 1) { xe_sbfx(&B, rd, rn, lsb, w); fprintf(S, "sbfx %s, %s, #%d, #%d\n", RN[rd], RN[rn], lsb, w); }
			if (which == 2) { xe_bfi(&B, rd, rn, lsb, w); fprintf(S, "bfi %s, %s, #%d, #%d\n", RN[rd], RN[rn], lsb, w); }
			if (which == 3) { xe_bfc(&B, rd, lsb, w); fprintf(S, "bfc %s, #%d, #%d\n", RN[rd], lsb, w); }
			break;
		}
		case 9: {
			int which = rnd() % 5;
			static const char *const nm[] = { "uxth", "uxtb", "sxth", "sxtb" };
			if (which < 4) {
				void (*f[])(xj_buf *, int, int) = { xe_uxth, xe_uxtb, xe_sxth, xe_sxtb };
				f[which](&B, rd, rm);
				fprintf(S, "%s.w %s, %s\n", nm[which], RN[rd], RN[rm]);
			} else {
				xe_uxtah(&B, rd, rn, rm);
				fprintf(S, "uxtah %s, %s, %s\n", RN[rd], RN[rn], RN[rm]);
			}
			break;
		}
		case 10: {
			int which = rnd() % 4;
			static const char *const nm[] = { "rev", "rev16", "clz", "rbit" };
			void (*f[])(xj_buf *, int, int) = { xe_rev, xe_rev16, xe_clz, xe_rbit };
			f[which](&B, rd, rm);
			fprintf(S, "%s.w %s, %s\n", nm[which], RN[rd], RN[rm]);
			break;
		}
		case 11: {
			int which = rnd() % 6, ra = gr();
			if (which == 0) { xe_mul(&B, rd, rn, rm); fprintf(S, "mul.w %s, %s, %s\n", RN[rd], RN[rn], RN[rm]); }
			if (which == 1) { if (rd == ra) { n--; continue; } xe_umull(&B, rd, ra, rn, rm); fprintf(S, "umull %s, %s, %s, %s\n", RN[rd], RN[ra], RN[rn], RN[rm]); }
			if (which == 2) { if (rd == ra) { n--; continue; } xe_smull(&B, rd, ra, rn, rm); fprintf(S, "smull %s, %s, %s, %s\n", RN[rd], RN[ra], RN[rn], RN[rm]); }
			if (which == 3) { xe_udiv(&B, rd, rn, rm); fprintf(S, "udiv %s, %s, %s\n", RN[rd], RN[rn], RN[rm]); }
			if (which == 4) { xe_sdiv(&B, rd, rn, rm); fprintf(S, "sdiv %s, %s, %s\n", RN[rd], RN[rn], RN[rm]); }
			if (which == 5) { xe_mls(&B, rd, rn, rm, ra); fprintf(S, "mls %s, %s, %s, %s\n", RN[rd], RN[rn], RN[rm], RN[ra]); }
			break;
		}
		case 12: case 13: {     /* ldr/str immediate */
			static const int kinds[] = { LS_STRB, LS_STRH, LS_STR, LS_LDRB, LS_LDRH, LS_LDR, LS_LDRSB, LS_LDRSH };
			static const char *const nm[] = { "strb", "strh", "str", "ldrb", "ldrh", "ldr", "ldrsb", "ldrsh" };
			int w = rnd() % 8;
			int base = (k == 13 && rnd() % 2) ? SP : rn;
			int off;
			switch (rnd() % 4) {
			case 0: off = rnd() % 128; break;
			case 1: off = (rnd() % 32) * 4; break;
			case 2: off = -(int)(1 + rnd() % 255); break;
			default: off = rnd() % 4096; break;
			}
			if (rd == PC || rd == SP) { n--; continue; }
			xe_ldst(&B, kinds[w], rd, base, off);
			fprintf(S, "%s %s, [%s, #%d]\n", nm[w], RN[rd], RN[base], off);
			break;
		}
		case 14: {      /* ldr/str register */
			static const int kinds[] = { LS_STRB, LS_STRH, LS_STR, LS_LDRB, LS_LDRH, LS_LDR, LS_LDRSB, LS_LDRSH };
			static const char *const nm[] = { "strb", "strh", "str", "ldrb", "ldrh", "ldr", "ldrsb", "ldrsh" };
			int w = rnd() % 8, sh = rnd() % 4;
			if (rd == PC || rm == PC || rn == PC) { n--; continue; }
			xe_ldstr(&B, kinds[w], rd, rn, rm, sh);
			if (sh)
				fprintf(S, "%s %s, [%s, %s, lsl #%d]\n", nm[w], RN[rd], RN[rn], RN[rm], sh);
			else
				fprintf(S, "%s %s, [%s, %s]\n", nm[w], RN[rd], RN[rn], RN[rm]);
			break;
		}
		case 15: {
			uint16_t list = (rnd() & 0x1fe0) | 0x30;     /* (two or more: one is UNPREDICTABLE) */
			if (rn == R4 || rn == R5) { n--; continue; }
			list &= ~(1 << rn);
			int which = rnd() % 4;
			char l[128] = "";
			for (int i = 0; i < 16; i++)
				if (list & (1 << i)) { strcat(l, l[0] ? ", " : ""); strcat(l, RN[i]); }
			if (which == 0) { xe_ldm(&B, rn, list); fprintf(S, "ldmia.w %s, {%s}\n", RN[rn], l); }
			if (which == 1) { xe_stm(&B, rn, list); fprintf(S, "stmia.w %s, {%s}\n", RN[rn], l); }
			if (which == 2) { list |= 0x4000; strcat(l, ", lr"); xe_push(&B, list); fprintf(S, "push.w {%s}\n", l); }
			if (which == 3) { xe_pop(&B, list); fprintf(S, "pop.w {%s}\n", l); }
			break;
		}
		case 16:
			xe_mrs_apsr(&B, rd);
			fprintf(S, "mrs %s, apsr\n", RN[rd]);
			break;
		case 17:
			xe_msr_apsr(&B, rn);
			fprintf(S, "msr apsr_nzcvq, %s\n", RN[rn]);
			break;
		case 18:
			xe_bx(&B, rm);
			fprintf(S, "bx %s\n", RN[rm]);
			break;
		case 19:
			xe_blx(&B, rm);
			fprintf(S, "blx %s\n", RN[rm]);
			break;
		case 20: case 21: {     /* B.W / BL, +-16 MB */
			int32_t off = ((int32_t)(rnd() % (1 << 24)) - (1 << 23)) & ~1;
			uint16_t *at = B.p;
			if (k == 20) xe_bw(&B, (char *)at + 4 + off - 4 + 4 - 4 + off * 0);
			else xe_bl(&B, (char *)at + off);
			if (k == 20) {
				/* (the target above is at + off) */
				B.p = at;
				xe_bw(&B, (char *)at + off);
			}
			fprintf(S, "%s .%+d\n", k == 20 ? "b.w" : "bl", off);
			break;
		}
		case 22: {      /* B<cond>.W, +-1 MB */
			int32_t off = ((int32_t)(rnd() % (1 << 20)) - (1 << 19)) & ~1;
			int cond = rnd() % 14;
			xe_bcondw(&B, cond, (char *)B.p + off);
			fprintf(S, "b%s.w .%+d\n", CN[cond], off);
			break;
		}
		case 23: {      /* forward branches, fixed later */
			int kind = rnd() % 4, cond = rnd() % 14, r = rnd() % 8;
			int skip = 1 + (kind >= FWD_CBZ ? rnd() % 60 : rnd() % 120);
			xj_fwd f = xe_fwd(&B, kind, kind == FWD_BCOND ? cond : r);
			if (kind == FWD_B) fprintf(S, "b 1f\n");
			if (kind == FWD_BCOND) fprintf(S, "b%s 1f\n", CN[cond]);
			if (kind == FWD_CBZ) fprintf(S, "cbz %s, 1f\n", RN[r]);
			if (kind == FWD_CBNZ) fprintf(S, "cbnz %s, 1f\n", RN[r]);
			for (int i = 0; i < skip; i++) { xe_nop(&B); fprintf(S, "nop\n"); }
			if (!xe_fix(&B, f)) { fprintf(stderr, "fix out of range\n"); return 1; }
			fprintf(S, "1:\n");
			break;
		}
		case 24: {
			int cond = rnd() % 14;
			xe_it(&B, cond, 8);
			xe_dpr(&B, DP_ADD, false, rd, rn, rm, SH_LSL, 0);
			fprintf(S, "it %s\nadd%s.w %s, %s, %s\n", CN[cond], CN[cond], RN[rd], RN[rn], RN[rm]);
			break;
		}
		case 25: {
			uint32_t v = rimm();
			int sc = R12;
			if (rn == sc) { n--; continue; }
			xe_cmpi(&B, rn, v, sc);
			if (xe_modimm(v) >= 0) fprintf(S, "cmp.w %s, #%u\n", RN[rn], v);
			else if (xe_modimm(-v) >= 0) fprintf(S, "cmn.w %s, #%u\n", RN[rn], -v);
			else {
				if (xe_modimm(~v) >= 0)
					fprintf(S, "mvn.w %s, #%u\n", RN[sc], ~v);
				else {
					fprintf(S, "movw %s, #%u\n", RN[sc], v & 0xffff);
					if (v >> 16) fprintf(S, "movt %s, #%u\n", RN[sc], v >> 16);
				}
				fprintf(S, "cmp.w %s, %s\n", RN[rn], RN[sc]);
			}
			break;
		}
		}
	}
	fclose(S);
	snprintf(path, sizeof path, "%s/emit.bin", argc > 1 ? argv[1] : ".");
	FILE *f = fopen(path, "wb");
	fwrite(code, 2, B.p - code, f);
	fclose(f);
	printf("%ld halfwords\n", (long)(B.p - code));
	return 0;
}
