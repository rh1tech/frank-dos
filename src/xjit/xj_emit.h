/*
 * frank-dos — xjit: the Thumb-2 encoder (ARMv8-M Mainline, the RP2350's
 * Cortex-M33).
 *
 * Data processing is always the 32-bit encoding, with S only where a
 * function says so: the guest's flags live in NZCV, and the 16-bit forms
 * set them outside an IT block. Loads, stores and branches use 16-bit
 * forms where they exist and set no flags.
 *
 * Checked against GNU as by tools/xjtest (xj_emit_test.c).
 */
#ifndef XJ_EMIT_H
#define XJ_EMIT_H

#include <stdint.h>
#include <stdbool.h>

typedef struct {
	uint16_t *p;            /* the next halfword */
	uint16_t *end;          /* (p past it: overflow, the translation is dropped) */
	bool over;
} xj_buf;

enum { R0, R1, R2, R3, R4, R5, R6, R7, R8, R9, R10, R11, R12, SP = 13, LR = 14, PC = 15 };

/* condition codes */
enum { CC_EQ, CC_NE, CC_CS, CC_CC, CC_MI, CC_PL, CC_VS, CC_VC,
       CC_HI, CC_LS, CC_GE, CC_LT, CC_GT, CC_LE, CC_AL };

/* shift types (the shifted-register forms, register shifts) */
enum { SH_LSL, SH_LSR, SH_ASR, SH_ROR };

/* data processing opcodes (modified immediate and shifted register forms) */
enum {
	DP_AND = 0, DP_BIC = 1, DP_ORR = 2, DP_ORN = 3, DP_EOR = 4,
	DP_ADD = 8, DP_ADC = 10, DP_SBC = 11, DP_SUB = 13, DP_RSB = 14,
};

static inline void xe16(xj_buf *b, uint16_t h)
{
	if (b->p < b->end)
		*b->p++ = h;
	else
		b->over = true;
}

static inline void xe32(xj_buf *b, uint16_t h1, uint16_t h2)
{
	xe16(b, h1);
	xe16(b, h2);
}

/* ---- immediates ---- */

/* ThumbExpandImm's inverse: the 12-bit i:imm3:imm8 for v, or -1 */
static inline int xe_modimm(uint32_t v)
{
	if (v < 256)
		return v;
	uint32_t b = v & 0xff;
	if (v == (b | b << 16) && b)
		return 0x100 | b;
	if (v == (b << 8 | b << 24) && b)
		return 0x200 | b;
	if (v == (b | b << 8 | b << 16 | b << 24) && b)
		return 0x300 | b;
	/* an 8-bit value with its top bit set, rotated right by 8..31 */
	for (int rot = 8; rot < 32; rot++) {
		uint32_t x = v << rot | v >> (32 - rot);   /* rotate left: back to unrotated */
		if (x >= 0x80 && x < 0x100)
			return rot << 7 | (x & 0x7f);
	}
	return -1;
}

/* modified immediate data processing: op Rd, Rn, #imm (imm12 from xe_modimm) */
static inline void xe_dpi(xj_buf *b, int op, bool s, int rd, int rn, int imm12)
{
	xe32(b, 0xF000 | (imm12 >> 11 & 1) << 10 | op << 5 | s << 4 | rn,
	     (imm12 >> 8 & 7) << 12 | rd << 8 | (imm12 & 0xff));
}

/* shifted register data processing: op Rd, Rn, Rm, <type> #amt */
static inline void xe_dpr(xj_buf *b, int op, bool s, int rd, int rn, int rm, int type, int amt)
{
	xe32(b, 0xEA00 | op << 5 | s << 4 | rn,
	     (amt >> 2 & 7) << 12 | rd << 8 | (amt & 3) << 6 | type << 4 | rm);
}

/* ---- moves ---- */

static inline void xe_movw(xj_buf *b, int rd, uint32_t imm16)
{
	xe32(b, 0xF240 | (imm16 >> 11 & 1) << 10 | (imm16 >> 12 & 15),
	     (imm16 >> 8 & 7) << 12 | rd << 8 | (imm16 & 0xff));
}

static inline void xe_movt(xj_buf *b, int rd, uint32_t imm16)
{
	xe32(b, 0xF2C0 | (imm16 >> 11 & 1) << 10 | (imm16 >> 12 & 15),
	     (imm16 >> 8 & 7) << 12 | rd << 8 | (imm16 & 0xff));
}

/* a MOVW's immediate, rewritten in place */
static inline void xe_movw_at(uint16_t *at, uint32_t imm16)
{
	int rd = at[1] >> 8 & 15;
	at[0] = 0xF240 | (imm16 >> 11 & 1) << 10 | (imm16 >> 12 & 15);
	at[1] = (imm16 >> 8 & 7) << 12 | rd << 8 | (imm16 & 0xff);
}

/* Rd = v, flags untouched */
static inline void xe_movi(xj_buf *b, int rd, uint32_t v)
{
	int m = xe_modimm(v);
	if (m >= 0) {
		xe_dpi(b, DP_ORR, false, rd, PC, m);            /* MOV.W */
		return;
	}
	m = xe_modimm(~v);
	if (m >= 0) {
		xe_dpi(b, DP_ORN, false, rd, PC, m);            /* MVN.W */
		return;
	}
	xe_movw(b, rd, v & 0xffff);
	if (v >> 16)
		xe_movt(b, rd, v >> 16);
}

/* Rd = Rm (no flags: the 16-bit high-register form) */
static inline void xe_mov(xj_buf *b, int rd, int rm)
{
	xe16(b, 0x4600 | (rd >> 3) << 7 | rm << 3 | (rd & 7));
}

/* Rd = Rm <type> #amt; S sets N, Z (and C from the shift) */
static inline void xe_shi(xj_buf *b, bool s, int rd, int rm, int type, int amt)
{
	xe_dpr(b, DP_ORR, s, rd, PC, rm, type, amt);
}

/* Rd = Rn <type> Rm (register shift) */
static inline void xe_shr(xj_buf *b, bool s, int rd, int rn, int type, int rm)
{
	xe32(b, 0xFA00 | type << 5 | s << 4 | rn, 0xF000 | rd << 8 | rm);
}

/* ---- arithmetic with any 32-bit constant (scratch when it isn't a modified immediate) ---- */

/* Rd = Rn op v; op one of DP_*; via scratch if needed (scratch != rn) */
static inline void xe_opi(xj_buf *b, int op, bool s, int rd, int rn, uint32_t v, int scratch)
{
	int m = xe_modimm(v);
	if (m >= 0) {
		xe_dpi(b, op, s, rd, rn, m);
		return;
	}
	/* ADD/SUB of the negated value, AND of the inverse as BIC */
	if (op == DP_ADD || op == DP_SUB) {
		m = xe_modimm(-v);
		if (m >= 0) {
			xe_dpi(b, op == DP_ADD ? DP_SUB : DP_ADD, s, rd, rn, m);
			return;
		}
		if (!s && v < 4096) {           /* ADDW/SUBW */
			xe32(b, (op == DP_ADD ? 0xF200 : 0xF2A0) | (v >> 11 & 1) << 10 | rn,
			     (v >> 8 & 7) << 12 | rd << 8 | (v & 0xff));
			return;
		}
	}
	if (op == DP_AND || op == DP_BIC) {
		m = xe_modimm(~v);
		if (m >= 0) {
			xe_dpi(b, op == DP_AND ? DP_BIC : DP_AND, s, rd, rn, m);
			return;
		}
	}
	xe_movi(b, scratch, v);
	xe_dpr(b, op, s, rd, rn, scratch, SH_LSL, 0);
}

/* compare / test, Rn against a register */
static inline void xe_cmp(xj_buf *b, int rn, int rm)  { xe_dpr(b, DP_SUB, true, PC, rn, rm, SH_LSL, 0); }
static inline void xe_cmn(xj_buf *b, int rn, int rm)  { xe_dpr(b, DP_ADD, true, PC, rn, rm, SH_LSL, 0); }
static inline void xe_tst(xj_buf *b, int rn, int rm)  { xe_dpr(b, DP_AND, true, PC, rn, rm, SH_LSL, 0); }
static inline void xe_teq(xj_buf *b, int rn, int rm)  { xe_dpr(b, DP_EOR, true, PC, rn, rm, SH_LSL, 0); }
/* compare with an immediate that is a modified immediate (else via scratch) */
static inline void xe_cmpi(xj_buf *b, int rn, uint32_t v, int scratch)
{
	int m = xe_modimm(v);
	if (m >= 0) {
		xe_dpi(b, DP_SUB, true, PC, rn, m);
		return;
	}
	m = xe_modimm(-v);
	if (m >= 0) {
		xe_dpi(b, DP_ADD, true, PC, rn, m);     /* CMN #-v: the same flags but C for v = 0 */
		return;
	}
	xe_movi(b, scratch, v);
	xe_cmp(b, rn, scratch);
}

/* ---- bit fields, extends ---- */

static inline void xe_ubfx(xj_buf *b, int rd, int rn, int lsb, int width)
{
	xe32(b, 0xF3C0 | rn, (lsb >> 2) << 12 | rd << 8 | (lsb & 3) << 6 | (width - 1));
}

static inline void xe_sbfx(xj_buf *b, int rd, int rn, int lsb, int width)
{
	xe32(b, 0xF340 | rn, (lsb >> 2) << 12 | rd << 8 | (lsb & 3) << 6 | (width - 1));
}

/* Rd[lsb, lsb + width) = Rn's low bits */
static inline void xe_bfi(xj_buf *b, int rd, int rn, int lsb, int width)
{
	xe32(b, 0xF360 | rn, (lsb >> 2) << 12 | rd << 8 | (lsb & 3) << 6 | (lsb + width - 1));
}

static inline void xe_bfc(xj_buf *b, int rd, int lsb, int width)
{
	xe_bfi(b, rd, PC, lsb, width);
}

static inline void xe_uxth(xj_buf *b, int rd, int rm) { xe32(b, 0xFA1F, 0xF080 | rd << 8 | rm); }
static inline void xe_uxtb(xj_buf *b, int rd, int rm) { xe32(b, 0xFA5F, 0xF080 | rd << 8 | rm); }
static inline void xe_sxth(xj_buf *b, int rd, int rm) { xe32(b, 0xFA0F, 0xF080 | rd << 8 | rm); }
static inline void xe_sxtb(xj_buf *b, int rd, int rm) { xe32(b, 0xFA4F, 0xF080 | rd << 8 | rm); }
/* Rd = Rn + uxth(Rm) */
static inline void xe_uxtah(xj_buf *b, int rd, int rn, int rm) { xe32(b, 0xFA10 | rn, 0xF080 | rd << 8 | rm); }

static inline void xe_rev(xj_buf *b, int rd, int rm)   { xe32(b, 0xFA90 | rm, 0xF080 | rd << 8 | rm); }
static inline void xe_rev16(xj_buf *b, int rd, int rm) { xe32(b, 0xFA90 | rm, 0xF090 | rd << 8 | rm); }
static inline void xe_clz(xj_buf *b, int rd, int rm)   { xe32(b, 0xFAB0 | rm, 0xF080 | rd << 8 | rm); }
static inline void xe_rbit(xj_buf *b, int rd, int rm)  { xe32(b, 0xFA90 | rm, 0xF0A0 | rd << 8 | rm); }

/* ---- multiply, divide ---- */

static inline void xe_mul(xj_buf *b, int rd, int rn, int rm) { xe32(b, 0xFB00 | rn, 0xF000 | rd << 8 | rm); }
static inline void xe_umull(xj_buf *b, int lo, int hi, int rn, int rm) { xe32(b, 0xFBA0 | rn, lo << 12 | hi << 8 | rm); }
static inline void xe_smull(xj_buf *b, int lo, int hi, int rn, int rm) { xe32(b, 0xFB80 | rn, lo << 12 | hi << 8 | rm); }
static inline void xe_udiv(xj_buf *b, int rd, int rn, int rm) { xe32(b, 0xFBB0 | rn, 0xF0F0 | rd << 8 | rm); }
static inline void xe_sdiv(xj_buf *b, int rd, int rn, int rm) { xe32(b, 0xFB90 | rn, 0xF0F0 | rd << 8 | rm); }
/* Rd = Ra - Rn * Rm */
static inline void xe_mls(xj_buf *b, int rd, int rn, int rm, int ra) { xe32(b, 0xFB00 | rn, ra << 12 | rd << 8 | 0x10 | rm); }

/* ---- loads and stores ---- */

enum { LS_STRB = 0, LS_STRH = 2, LS_STR = 4, LS_LDRB = 1, LS_LDRH = 3, LS_LDR = 5,
       LS_LDRSB = 0x11, LS_LDRSH = 0x13 };

/* Rt, [Rn, #off] (-255..4095) */
static inline void xe_ldst(xj_buf *b, int kind, int rt, int rn, int off)
{
	/* the 16-bit forms: low registers, scaled offsets in range */
	if (rt < 8 && rn < 8 && off >= 0) {
		if (kind == LS_LDR && !(off & 3) && off < 128)  { xe16(b, 0x6800 | off >> 2 << 6 | rn << 3 | rt); return; }
		if (kind == LS_STR && !(off & 3) && off < 128)  { xe16(b, 0x6000 | off >> 2 << 6 | rn << 3 | rt); return; }
		if (kind == LS_LDRH && !(off & 1) && off < 64)  { xe16(b, 0x8800 | off >> 1 << 6 | rn << 3 | rt); return; }
		if (kind == LS_STRH && !(off & 1) && off < 64)  { xe16(b, 0x8000 | off >> 1 << 6 | rn << 3 | rt); return; }
		if (kind == LS_LDRB && off < 32)                { xe16(b, 0x7800 | off << 6 | rn << 3 | rt); return; }
		if (kind == LS_STRB && off < 32)                { xe16(b, 0x7000 | off << 6 | rn << 3 | rt); return; }
	}
	if (rn == SP && rt < 8 && off >= 0 && !(off & 3) && off < 1024 && (kind == LS_LDR || kind == LS_STR)) {
		xe16(b, (kind == LS_LDR ? 0x9800 : 0x9000) | rt << 8 | off >> 2);
		return;
	}
	static const uint16_t op[] = {
		[LS_STRB] = 0xF880, [LS_LDRB] = 0xF890, [LS_STRH] = 0xF8A0, [LS_LDRH] = 0xF8B0,
		[LS_STR] = 0xF8C0, [LS_LDR] = 0xF8D0, [LS_LDRSB] = 0xF990, [LS_LDRSH] = 0xF9B0,
	};
	if (off >= 0)
		xe32(b, op[kind] | rn, rt << 12 | off);
	else    /* imm8, negative: P=1 U=0 W=0 */
		xe32(b, (op[kind] & ~0x80) | rn, rt << 12 | 0x0C00 | -off);
}

/* Rt, [Rn, Rm, LSL #sh] */
static inline void xe_ldstr(xj_buf *b, int kind, int rt, int rn, int rm, int sh)
{
	if (sh == 0 && rt < 8 && rn < 8 && rm < 8) {
		static const uint16_t op16[] = {
			[LS_STR] = 0x5000, [LS_STRH] = 0x5200, [LS_STRB] = 0x5400, [LS_LDRSB] = 0x5600,
			[LS_LDR] = 0x5800, [LS_LDRH] = 0x5A00, [LS_LDRB] = 0x5C00, [LS_LDRSH] = 0x5E00,
		};
		xe16(b, op16[kind] | rm << 6 | rn << 3 | rt);
		return;
	}
	static const uint16_t op[] = {
		[LS_STRB] = 0xF800, [LS_LDRB] = 0xF810, [LS_STRH] = 0xF820, [LS_LDRH] = 0xF830,
		[LS_STR] = 0xF840, [LS_LDR] = 0xF850, [LS_LDRSB] = 0xF910, [LS_LDRSH] = 0xF930,
	};
	xe32(b, op[kind] | rn, rt << 12 | sh << 4 | rm);
}

/* LDMIA / STMIA Rn, {list} (no writeback; two registers or more) */
static inline void xe_ldm(xj_buf *b, int rn, uint16_t list) { xe32(b, 0xE890 | rn, list); }
static inline void xe_stm(xj_buf *b, int rn, uint16_t list) { xe32(b, 0xE880 | rn, list); }
static inline void xe_push(xj_buf *b, uint16_t list) { xe32(b, 0xE92D, list); }
static inline void xe_pop(xj_buf *b, uint16_t list)  { xe32(b, 0xE8BD, list); }

/* ---- flags ---- */

static inline void xe_mrs_apsr(xj_buf *b, int rd) { xe32(b, 0xF3EF, 0x8000 | rd << 8); }
/* APSR_nzcvq = Rn */
static inline void xe_msr_apsr(xj_buf *b, int rn) { xe32(b, 0xF380 | rn, 0x8800); }

/* ---- branches ---- */

static inline void xe_bx(xj_buf *b, int rm)  { xe16(b, 0x4700 | rm << 3); }
static inline void xe_blx(xj_buf *b, int rm) { xe16(b, 0x4780 | rm << 3); }
static inline void xe_nop(xj_buf *b)         { xe16(b, 0xBF00); }
/* IT <firstcond>, mask as the encoding has it (8: one instruction) */
static inline void xe_it(xj_buf *b, int cond, int mask) { xe16(b, 0xBF00 | cond << 4 | mask); }

/* B.W / BL encodings, from the address of the instruction (at) to the target */
static inline void xe_bw_at(uint16_t *at, const void *target, bool link)
{
	int32_t off = (int32_t)((intptr_t)target - ((intptr_t)at + 4));
	uint32_t s = off < 0;
	uint32_t i1 = off >> 23 & 1, i2 = off >> 22 & 1;
	uint32_t j1 = !i1 ^ s, j2 = !i2 ^ s;
	at[0] = 0xF000 | s << 10 | (off >> 12 & 0x3ff);
	at[1] = (link ? 0xD000 : 0x9000) | j1 << 13 | j2 << 11 | (off >> 1 & 0x7ff);
}

static inline bool xe_room(xj_buf *b, int halfwords)
{
	if (b->p + halfwords <= b->end)
		return true;
	b->over = true;
	return false;
}

/* (XJ_AOT, the desktop's translator: every branch to a stub is noted, for
 * the board to aim it at its own stubs: src/xjit/xj_frk.inc) */
#ifndef XE_STUB_HOOK
#define XE_STUB_HOOK(at, target, link) ((void)0)
#endif

static inline void xe_bw(xj_buf *b, const void *target)
{
	if (xe_room(b, 2)) {
		XE_STUB_HOOK(b->p, target, false);
		xe_bw_at(b->p, target, false);
		b->p += 2;
	}
}

static inline void xe_bl(xj_buf *b, const void *target)
{
	if (xe_room(b, 2)) {
		XE_STUB_HOOK(b->p, target, true);
		xe_bw_at(b->p, target, true);
		b->p += 2;
	}
}

/* B<cond>.W (T3, +-1 MB) at `at` */
static inline void xe_bcondw_at(uint16_t *at, int cond, const void *target)
{
	int32_t off = (int32_t)((intptr_t)target - ((intptr_t)at + 4));
	uint32_t s = off < 0;
	uint32_t j1 = off >> 18 & 1, j2 = off >> 19 & 1;
	at[0] = 0xF000 | s << 10 | cond << 6 | (off >> 12 & 0x3f);
	at[1] = 0x8000 | j1 << 13 | j2 << 11 | (off >> 1 & 0x7ff);
}

static inline void xe_bcondw(xj_buf *b, int cond, const void *target)
{
	if (xe_room(b, 2)) {
		xe_bcondw_at(b->p, cond, target);
		b->p += 2;
	}
}

/* the 16-bit forward branches, patched when the target is known:
 * xe_fwd() leaves a hole, xe_fix() fills it with a jump to the buffer's
 * current position */
enum { FWD_B, FWD_BCOND, FWD_CBZ, FWD_CBNZ };
typedef struct { uint16_t *at; uint8_t kind, cond, rn; } xj_fwd;

static inline xj_fwd xe_fwd(xj_buf *b, int kind, int cond_or_rn)
{
	xj_fwd f = { b->p, (uint8_t)kind, (uint8_t)cond_or_rn, (uint8_t)cond_or_rn };
	xe16(b, 0xBF00);
	return f;
}

/* (false: out of range; the caller emits a long form instead) */
static inline bool xe_fix(xj_buf *b, xj_fwd f)
{
	if (b->over || !f.at)
		return true;
	int32_t off = (int32_t)((intptr_t)b->p - ((intptr_t)f.at + 4));
	switch (f.kind) {
	case FWD_B:
		if (off < -2048 || off > 2046)
			return false;
		*f.at = 0xE000 | (off >> 1 & 0x7ff);
		return true;
	case FWD_BCOND:
		if (off < -256 || off > 254)
			return false;
		*f.at = 0xD000 | f.cond << 8 | (off >> 1 & 0xff);
		return true;
	default:
		if (off < 0 || off > 126 || f.rn > 7)
			return false;
		*f.at = (f.kind == FWD_CBZ ? 0xB100 : 0xB900) | (off >> 6 & 1) << 9 | (off >> 1 & 31) << 3 | f.rn;
		return true;
	}
}

#endif
