/*
 * frank-dos — xjit: the x86 decoder (16- and 32-bit code, the integer
 * instructions the translator takes and the lengths of the rest).
 *
 * xj_decode() reads one instruction from a byte buffer: its prefixes, its
 * opcode (0F xx as 0x100 + xx), ModRM/SIB as an effective address (base,
 * index, scale, displacement, default segment), immediates and length.
 * Operand and address size are resolved from the code size and 66h/67h.
 * It doesn't judge whether an instruction is valid: an unknown one gets
 * XD_UNKNOWN and the translator ends the block before it.
 *
 * Checked against capstone's lengths by tools/xjtest (xj_decode_test.c).
 */
#ifndef XJ_DECODE_H
#define XJ_DECODE_H

#include <stdint.h>
#include <stdbool.h>

/* immediate kinds (the tables' bits 1..3) */
enum { XI_NONE, XI_B, XI_V, XI_W, XI_WB, XI_AP, XI_MOFFS, XI_TEST };

#define XM 1            /* a ModRM byte */
#define XU 0x80         /* unknown / not decoded (the block ends before it) */
#define T(imm) ((imm) << 1)

static const uint8_t xj_tab1[256] = {
	/* 00 */ XM, XM, XM, XM, T(XI_B), T(XI_V), 0, 0, XM, XM, XM, XM, T(XI_B), T(XI_V), 0, 0,
	/* 10 */ XM, XM, XM, XM, T(XI_B), T(XI_V), 0, 0, XM, XM, XM, XM, T(XI_B), T(XI_V), 0, 0,
	/* 20 */ XM, XM, XM, XM, T(XI_B), T(XI_V), XU, 0, XM, XM, XM, XM, T(XI_B), T(XI_V), XU, 0,
	/* 30 */ XM, XM, XM, XM, T(XI_B), T(XI_V), XU, 0, XM, XM, XM, XM, T(XI_B), T(XI_V), XU, 0,
	/* 40 */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	/* 50 */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	/* 60 */ 0, 0, XM, XM, XU, XU, XU, XU, T(XI_V), XM | T(XI_V), T(XI_B), XM | T(XI_B), 0, 0, 0, 0,
	/* 70 */ T(XI_B), T(XI_B), T(XI_B), T(XI_B), T(XI_B), T(XI_B), T(XI_B), T(XI_B),
		 T(XI_B), T(XI_B), T(XI_B), T(XI_B), T(XI_B), T(XI_B), T(XI_B), T(XI_B),
	/* 80 */ XM | T(XI_B), XM | T(XI_V), XM | T(XI_B), XM | T(XI_B), XM, XM, XM, XM,
		 XM, XM, XM, XM, XM, XM, XM, XM,
	/* 90 */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, T(XI_AP), 0, 0, 0, 0, 0,
	/* A0 */ T(XI_MOFFS), T(XI_MOFFS), T(XI_MOFFS), T(XI_MOFFS), 0, 0, 0, 0,
		 T(XI_B), T(XI_V), 0, 0, 0, 0, 0, 0,
	/* B0 */ T(XI_B), T(XI_B), T(XI_B), T(XI_B), T(XI_B), T(XI_B), T(XI_B), T(XI_B),
		 T(XI_V), T(XI_V), T(XI_V), T(XI_V), T(XI_V), T(XI_V), T(XI_V), T(XI_V),
	/* C0 */ XM | T(XI_B), XM | T(XI_B), T(XI_W), 0, XM, XM, XM | T(XI_B), XM | T(XI_V),
		 T(XI_WB), 0, T(XI_W), 0, 0, T(XI_B), 0, 0,
	/* D0 */ XM, XM, XM, XM, T(XI_B), T(XI_B), 0, 0, XM, XM, XM, XM, XM, XM, XM, XM,
	/* E0 */ T(XI_B), T(XI_B), T(XI_B), T(XI_B), T(XI_B), T(XI_B), T(XI_B), T(XI_B),
		 T(XI_V), T(XI_V), T(XI_AP), T(XI_B), 0, 0, 0, 0,
	/* F0 */ XU, 0, XU, XU, 0, 0, XM | T(XI_TEST), XM | T(XI_TEST), 0, 0, 0, 0, 0, 0, XM, XM,
};

static const uint8_t xj_tab2[256] = {
	/* 00 */ XM, XM, XM, XM, XU, XU, 0, XU, 0, 0, XU, 0, XU, XU, XU, XU,
	/* 10 */ XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU,
	/* 20 */ XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU,      /* (MOV CRn/DRn: the interpreter's) */
	/* 30 */ 0, 0, 0, 0, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU,
	/* 40 */ XM, XM, XM, XM, XM, XM, XM, XM, XM, XM, XM, XM, XM, XM, XM, XM,
	/* 50 */ XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU,
	/* 60 */ XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU,
	/* 70 */ XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU,
	/* 80 */ T(XI_V), T(XI_V), T(XI_V), T(XI_V), T(XI_V), T(XI_V), T(XI_V), T(XI_V),
		 T(XI_V), T(XI_V), T(XI_V), T(XI_V), T(XI_V), T(XI_V), T(XI_V), T(XI_V),
	/* 90 */ XM, XM, XM, XM, XM, XM, XM, XM, XM, XM, XM, XM, XM, XM, XM, XM,
	/* A0 */ 0, 0, 0, XM, XM | T(XI_B), XM, XU, XU, 0, 0, XU, XM, XM | T(XI_B), XM, XU, XM,
	/* B0 */ XM, XM, XM, XM, XM, XM, XM, XM, XU, XU, XM | T(XI_B), XM, XM, XM, XM, XM,
	/* C0 */ XM, XM, XU, XU, XU, XU, XU, XM, 0, 0, 0, 0, 0, 0, 0, 0,
	/* D0 */ XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU,
	/* E0 */ XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU,
	/* F0 */ XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU, XU,
};
#undef T

/* registers (x86 numbering) */
enum { XR_AX, XR_CX, XR_DX, XR_BX, XR_SP, XR_BP, XR_SI, XR_DI, XR_NONE = 15 };
/* segments (i386.c's SEG_ES.. numbering) */
enum { XS_ES, XS_CS, XS_SS, XS_DS, XS_FS, XS_GS, XS_NONE = 15 };

typedef struct {
	uint16_t op;            /* the opcode: 0x00..0xff, 0x100 + xx for 0F xx */
	uint8_t len;            /* bytes, prefixes included */
	uint8_t osz, asz;       /* 2 or 4 */
	uint8_t seg;            /* the memory operand's segment (override or default), XS_NONE without one */
	uint8_t ovr;            /* the override, XS_NONE without */
	uint8_t rep;            /* 0, 0xF2, 0xF3 */
	bool lock;
	bool unknown;
	/* ModRM */
	bool modrm;
	bool mem;               /* the E operand is memory */
	uint8_t mod, reg, rm;
	uint8_t base, index, scale;     /* the address (XR_NONE: none); scale as a shift */
	int32_t disp;
	/* immediates: imm the first (sign-extended for ib forms where the
	 * opcode says so: the translator decides), imm2 ENTER's level or a far
	 * pointer's selector */
	uint32_t imm;
	uint16_t imm2;
	uint8_t immsz;          /* bytes of imm */
	uint8_t dispoff;        /* where a 32-bit disp is, from the start (0: none) */
	uint32_t vol, vdisp;    /* (the translator's: imm, disp are read from here at run time, xj_vol; 0: constants) */
} xj_insn;

/* code: the bytes (at least 15 readable); code32: CS.D */
static inline void xj_decode(xj_insn *d, const uint8_t *code, bool code32)
{
	const uint8_t *p = code;
	bool p66 = false, p67 = false;
	*d = (xj_insn){ 0 };
	d->ovr = XS_NONE;
	d->seg = XS_NONE;
	d->base = d->index = XR_NONE;
	for (int n = 0; n < 14; n++) {
		uint8_t b = *p;
		if (b == 0x66) p66 = true;
		else if (b == 0x67) p67 = true;
		else if (b == 0x26) d->ovr = XS_ES;
		else if (b == 0x2e) d->ovr = XS_CS;
		else if (b == 0x36) d->ovr = XS_SS;
		else if (b == 0x3e) d->ovr = XS_DS;
		else if (b == 0x64) d->ovr = XS_FS;
		else if (b == 0x65) d->ovr = XS_GS;
		else if (b == 0xf2 || b == 0xf3) d->rep = b;
		else if (b == 0xf0) d->lock = true;
		else break;
		p++;
	}
	int osz = code32 != p66 ? 4 : 2, asz = code32 != p67 ? 4 : 2;
	uint8_t attr;
	uint16_t op = *p++;
	if (op == 0x0f) {
		op = 0x100 | *p++;
		attr = xj_tab2[op & 0xff];
	} else
		attr = xj_tab1[op];
	d->op = op;
	d->osz = osz;
	d->asz = asz;
	if (attr & XU) {
		d->unknown = true;
		d->len = p - code;
		return;
	}
	if (attr & XM) {
		uint8_t m = *p++;
		d->modrm = true;
		d->mod = m >> 6;
		d->reg = m >> 3 & 7;
		d->rm = m & 7;
		if (d->mod == 3 && (op == 0xc4 || op == 0xc5 || op == 0x8d || op == 0x62 ||
				    op == 0x1b2 || op == 0x1b4 || op == 0x1b5)) {
			d->unknown = true;      /* (a register where memory must be: #UD) */
			d->len = p - code;
			return;
		}
		if (d->mod != 3) {
			d->mem = true;
			if (asz == 2) {
				static const uint8_t b16[8] = { XR_BX, XR_BX, XR_BP, XR_BP, XR_SI, XR_DI, XR_BP, XR_BX };
				static const uint8_t i16[8] = { XR_SI, XR_DI, XR_SI, XR_DI, XR_NONE, XR_NONE, XR_NONE, XR_NONE };
				if (d->mod == 0 && d->rm == 6) {
					d->disp = (int16_t)(p[0] | p[1] << 8);
					p += 2;
					d->seg = XS_DS;
				} else {
					d->base = b16[d->rm];
					d->index = i16[d->rm];
					d->seg = d->base == XR_BP ? XS_SS : XS_DS;
					if (d->mod == 1)
						d->disp = (int8_t)*p++;
					else if (d->mod == 2) {
						d->disp = (int16_t)(p[0] | p[1] << 8);
						p += 2;
					}
				}
			} else {
				int rm = d->rm;
				if (rm == 4) {
					uint8_t sib = *p++;
					d->scale = sib >> 6;
					d->index = (sib >> 3 & 7) == 4 ? XR_NONE : sib >> 3 & 7;
					rm = sib & 7;
					if (rm == 5 && d->mod == 0) {
						d->base = XR_NONE;
						d->dispoff = p - code;
						d->disp = (int32_t)(p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24);
						p += 4;
					} else
						d->base = rm;
				} else if (rm == 5 && d->mod == 0) {
					d->dispoff = p - code;
					d->disp = (int32_t)(p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24);
					p += 4;
				} else
					d->base = rm;
				if (d->mod == 1)
					d->disp = (int8_t)*p++;
				else if (d->mod == 2) {
					d->dispoff = p - code;
					d->disp = (int32_t)(p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24);
					p += 4;
				}
				d->seg = (d->base == XR_BP || d->base == XR_SP) ? XS_SS : XS_DS;
			}
			if (d->ovr != XS_NONE)
				d->seg = d->ovr;
		}
	}
	int ik = attr >> 1 & 7;
	if (ik == XI_TEST)
		ik = d->reg < 2 ? (op == 0xf6 ? XI_B : XI_V) : XI_NONE;
	switch (ik) {
	case XI_B:
		d->imm = *p++;
		d->immsz = 1;
		break;
	case XI_V:
		if (osz == 2) {
			d->imm = p[0] | p[1] << 8;
			p += 2;
		} else {
			d->imm = p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
			p += 4;
		}
		d->immsz = osz;
		break;
	case XI_W:
		d->imm = p[0] | p[1] << 8;
		p += 2;
		d->immsz = 2;
		break;
	case XI_WB:
		d->imm = p[0] | p[1] << 8;
		d->imm2 = p[2];
		p += 3;
		d->immsz = 2;
		break;
	case XI_AP:
		if (op == 0xe8 || op == 0xe9)
			break;
		if (osz == 2) {
			d->imm = p[0] | p[1] << 8;
			p += 2;
		} else {
			d->imm = p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
			p += 4;
		}
		d->imm2 = p[0] | p[1] << 8;
		p += 2;
		d->immsz = osz;
		break;
	case XI_MOFFS:
		if (asz == 2) {
			d->disp = p[0] | p[1] << 8;
			p += 2;
		} else {
			d->dispoff = p - code;
			d->disp = (int32_t)(p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24);
			p += 4;
		}
		d->mem = true;
		d->seg = d->ovr != XS_NONE ? d->ovr : XS_DS;
		break;
	}
	d->len = p - code;
	if (d->len > 15)
		d->unknown = true;
}

#endif
