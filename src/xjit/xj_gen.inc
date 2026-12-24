/*
 * frank-dos — xjit: the instructions translated to Thumb-2 (included by
 * xjit.inc). xj_native_ok() says which, xj_flags_ud() which flags they
 * read and write (for xj_translate's liveness), xj_emit_insn() emits one.
 *
 * Every result and flag is cpu_exec1's, the ones the 386 leaves undefined
 * too (tools/cpubench's fuzz compares the two). Registers: r0, r1, lr are
 * an instruction's own (a memory operand's offset, its value, a byte
 * register's copy), r2, r3 the ALU's and xj_mem_stub's. A load stub keeps
 * r1, a store stub takes the offset in r1 and the value in r0.
 *
 * C: t->cinv says whether ARM C is NOT CF (a subtraction's carry, as at a
 * block's edges) or CF (an addition's, a shift's).
 */

#define RG(x) (R4 + (x))

/* x86 conditions: the flags they read, and as ARM conditions with C NOT CF (-1: PF) */
static const uint8_t xj_cc_use[16] = {
	F_OF, F_OF, F_CF, F_CF, F_ZF, F_ZF, F_CF | F_ZF, F_CF | F_ZF,
	F_SF, F_SF, F_PF, F_PF, F_SF | F_OF, F_SF | F_OF, F_ZF | F_SF | F_OF, F_ZF | F_SF | F_OF,
};
static const int8_t xj_cc_arm[16] = {
	CC_VS, CC_VC, CC_CC, CC_CS, CC_EQ, CC_NE, CC_LS, CC_HI,
	CC_MI, CC_PL, -1, -1, CC_LT, CC_GE, CC_LE, CC_GT,
};

enum { A_ADD, A_OR, A_ADC, A_SBB, A_AND, A_SUB, A_XOR, A_CMP, A_TEST };

/* a shift's count (C0/C1: the byte, D0/D1: 1), masked as cpu_exec1 does */
static inline int xj_shcount(const xj_insn *d)
{
	return (d->op == 0xc0 || d->op == 0xc1 ? d->imm : 1) & 0x1f;
}

/* MOVS, STOS, LODS without REP, XCHG with memory: translated (else
 * cpu_exec1's, from the block) */
#ifndef XJ_NATIVE_STR
#define XJ_NATIVE_STR 1
#endif
#ifndef XJ_NATIVE_XCHGM
#define XJ_NATIVE_XCHGM 1
#endif

/* (a debugging aid, ~C xjoff MASK: instruction groups left to cpu_exec1,
 * to find which translation a program's misbehaviour comes from) */
enum { XO_STR = 1, XO_XCHGM = 2, XO_FAR = 4, XO_STACK = 8, XO_CALL = 16, XO_SHIFT = 32, XO_MUL = 64,
       XO_SETCC = 128, XO_JCC = 256, XO_MEM = 512, XO_ALU = 1024, XO_MOV = 2048, XO_ALL = 1u << 31 };
uint32_t xj_off;

static bool xj_native_group_off(const xj_insn *d)
{
	const uint32_t m = xj_off;
	if (m & XO_ALL)
		return true;
	if ((m & XO_MEM) && d->mem)
		return true;
	switch (d->op) {
	case 0xa4 ... 0xa7: case 0xaa ... 0xad:
		return m & XO_STR;
	case 0x86: case 0x87:
		return (m & XO_XCHGM) && d->mem;
	case 0x9a: case 0xea: case 0xca: case 0xcb: case 0x8e: case 0x07: case 0x1f: case 0x1a1: case 0x1a9:
	case 0xc4: case 0xc5:
		return m & XO_FAR;
	case 0x50 ... 0x5f: case 0x68: case 0x6a: case 0x06: case 0x0e: case 0x16: case 0x1e: case 0x1a0: case 0x1a8:
	case 0xc8: case 0xc9:
		return m & XO_STACK;
	case 0xe8: case 0xc2: case 0xc3:
		return m & XO_CALL;
	case 0xc0: case 0xc1: case 0xd0: case 0xd1: case 0xd2: case 0xd3:
	case 0x1a4: case 0x1a5: case 0x1ac: case 0x1ad:
		return m & XO_SHIFT;
	case 0x1af: case 0x69: case 0x6b:
		return m & XO_MUL;
	case 0xf6: case 0xf7:
		return (m & XO_MUL) && d->reg >= 4;
	case 0x190 ... 0x19f: case 0x1b6: case 0x1b7: case 0x1be: case 0x1bf:
		return m & XO_SETCC;
	case 0x70 ... 0x7f: case 0x180 ... 0x18f: case 0xe2: case 0xe3: case 0xe9: case 0xeb:
		return m & XO_JCC;
	case 0xff:
		return d->reg == 6 ? (m & XO_STACK) : d->reg >= 2 ? (m & (d->reg & 1 ? XO_FAR : XO_CALL)) : (m & XO_ALU);
	case 0x00 ... 0x05: case 0x08 ... 0x0d: case 0x10 ... 0x15: case 0x18 ... 0x1d:
	case 0x20 ... 0x25: case 0x28 ... 0x2d: case 0x30 ... 0x35: case 0x38 ... 0x3d:
	case 0x80 ... 0x85: case 0xa8: case 0xa9: case 0x40 ... 0x4f: case 0xfe:
		return m & XO_ALU;
	case 0x88 ... 0x8d: case 0xa0 ... 0xa3: case 0xb0 ... 0xbf: case 0xc6: case 0xc7: case 0x90 ... 0x99:
		return m & XO_MOV;
	}
	return false;
}

static bool xj_native_ok(const xj_insn *d, uint16_t mode)
{
	const bool pm = mode & 4, code32 = mode & 1;
	const int nat = code32 ? 4 : 2;         /* the code's own operand size */
	if (d->rep || d->lock || d->unknown)
		return false;
	if (xj_off && xj_native_group_off(d))
		return false;
	switch (d->op) {
	case 0x00 ... 0x05: case 0x08 ... 0x0d: case 0x10 ... 0x15: case 0x18 ... 0x1d:
	case 0x20 ... 0x25: case 0x28 ... 0x2d: case 0x30 ... 0x35: case 0x38 ... 0x3d:
	case 0x80 ... 0x85: case 0xa8: case 0xa9:
	case 0x40 ... 0x4f:
	case 0x50 ... 0x5f: case 0x68: case 0x6a:
	case 0x06: case 0x0e: case 0x16: case 0x1e: case 0x1a0: case 0x1a8:
	case 0x88 ... 0x8b: case 0x8d:
	case 0x90 ... 0x99:
	case 0xa0 ... 0xa3: case 0xb0 ... 0xbf:
	case 0xc9: case 0xd7:
	case 0xf5: case 0xf8: case 0xf9: case 0xfc: case 0xfd:
	case 0x1b6: case 0x1b7: case 0x1be: case 0x1bf:
		return true;
	case 0x8c:
		return d->reg < 6;
	case 0x8e:              /* MOV Sw, Ew: real mode, not CS or SS */
		return !pm && (d->reg == XS_ES || d->reg == XS_DS || d->reg == XS_FS || d->reg == XS_GS);
	case 0x07: case 0x1f: case 0x1a1: case 0x1a9:
		return !pm;
	case 0x86: case 0x87:
		return !d->mem || XJ_NATIVE_XCHGM;
	case 0xa4: case 0xa5: case 0xaa: case 0xab: case 0xac: case 0xad:     /* MOVS STOS LODS (no REP) */
		return XJ_NATIVE_STR && !pm;
	case 0xc6: case 0xc7:
		return d->reg == 0;
	case 0xfe:
		return d->reg <= 1;
	case 0xff:
		switch (d->reg) {
		case 0: case 1: case 6:
			return true;
		case 2: case 4:         /* CALL, JMP Ev */
			return d->osz == nat;
		case 3: case 5:         /* CALL, JMP Mp (real mode) */
			return !pm && d->osz == 2 && d->mem;
		}
		return false;
	case 0xf6: case 0xf7:
		return d->reg != 1;
	case 0x1af: case 0x69: case 0x6b:
		return true;
	case 0xc4: case 0xc5:           /* LES, LDS (real mode) */
		return !pm;
	case 0xca: case 0xcb: case 0x9a: case 0xea:     /* far transfers (real mode) */
		return !pm && d->osz == 2;
	case 0xc0: case 0xc1: case 0xd0: case 0xd1: {
		if (d->vol)             /* (a patched count: as by CL) */
			return d->reg != 2 && d->reg != 3;
		int c = xj_shcount(d), size = d->op & 1 ? d->osz * 8 : 8;
		switch (d->reg) {
		case 4: case 5: case 6:
			return c == 0 ? !d->mem : c < size;
		case 7:
			return c != 0 || !d->mem;
		case 2: case 3:
			return c == 1;
		}
		return c != 0;          /* ROL, ROR (CF or OF read: cpu_exec1's, xg_shift_dead) */
	}
	case 0xd2: case 0xd3:           /* by CL (a flag read after it: cpu_exec1's) */
		return d->reg != 2 && d->reg != 3;
	case 0x1a4: case 0x1ac: {       /* SHLD SHRD by an immediate (as above) */
		if (d->vol)
			return d->osz == 4;
		int c = d->imm & 0x1f;
		return c != 0 && c < d->osz * 8;
	}
	case 0x1a5: case 0x1ad:         /* by CL */
		return d->osz == 4;
	case 0x190 ... 0x19f:
		return (d->op & 15) != 0xa && (d->op & 15) != 0xb;
	case 0x70 ... 0x7f: case 0x180 ... 0x18f:
	case 0xe2: case 0xe3:
	case 0xe8: case 0xe9: case 0xeb:
	case 0xc2: case 0xc3:
		return d->osz == nat;
	case 0xc8:
		return d->imm2 == 0;
	}
	return false;
}

static void xj_flags_ud(const xj_insn *d, uint16_t mode, uint8_t *use, uint8_t *def)
{
	*use = 0;
	*def = 0;
	if (!xj_native_ok(d, mode)) {
		*use = F_ALL;
		return;
	}
	switch (d->op) {
	case 0x00 ... 0x3d: {
		int op = d->op >> 3;
		if ((d->op & 7) >= 6)
			return;         /* (PUSH, POP of a segment register) */
		*def = F_ALL;
		if (op == A_ADC || op == A_SBB)
			*use = F_CF;
		return;
	}
	case 0x80 ... 0x83:
		*def = F_ALL;
		if (d->reg == A_ADC || d->reg == A_SBB)
			*use = F_CF;
		return;
	case 0x84: case 0x85: case 0xa8: case 0xa9:
		*def = F_ALL;
		return;
	case 0x40 ... 0x4f:
		*def = F_ALL & ~F_CF;
		return;
	case 0xfe: case 0xff:
		if (d->reg <= 1)
			*def = F_ALL & ~F_CF;
		return;
	case 0xf6: case 0xf7:
		if (d->reg >= 6)
			*use = F_ALL;   /* (DIV's way out is cpu_exec1's: all of them) */
		else if (d->reg != 2)
			*def = F_ALL;
		return;
	case 0x1af: case 0x69: case 0x6b:
		*def = F_ALL;
		return;
	case 0xc0: case 0xc1: case 0xd0: case 0xd1:
		if (d->vol || !xj_shcount(d))
			return;         /* (a patched count may be 0) */
		if (d->reg == 2 || d->reg == 3) {
			*use = F_CF;
			*def = F_CF | F_OF;
	} else if (d->reg < 2)
			*def = F_CF | F_OF;
		else
			*def = F_ALL;
		return;
	case 0x1a4: case 0x1ac:
		if (!d->vol)
			*def = F_ALL;
		return;
	case 0x70 ... 0x7f: case 0x180 ... 0x18f: case 0x190 ... 0x19f:
		*use = xj_cc_use[d->op & 15];
		return;
	case 0xf5:
		*use = *def = F_CF;
		return;
	case 0xf8: case 0xf9:
		*def = F_CF;
		return;
	}
}

/* a relative transfer's target */
static inline uint32_t xj_target(const xj_insn *d, uint32_t eip, uint32_t ipmask)
{
	int32_t rel = d->immsz == 1 ? (int8_t)d->imm : d->immsz == 2 ? (int16_t)d->imm : (int32_t)d->imm;
	return (eip + d->len + rel) & ipmask;
}

static uint8_t xj_live_at(CPUI386 *cpu, uint32_t csbase, uint32_t eip, uint16_t mode, uint32_t ipmask);

/* the flags live after a block's last instruction e (fall: the address after it) */
static uint8_t xj_exit_live(CPUI386 *cpu, uint32_t csbase, uint32_t fall, const xj_insn *e,
			    uint16_t mode, uint32_t ipmask)
{
	if (!xj_native_ok(e, mode))
		return F_ALL;
	uint32_t eip = (fall - e->len) & ipmask;
	switch (e->op) {
	case 0x70 ... 0x7f: case 0x180 ... 0x18f: case 0xe2: case 0xe3:
		return xj_live_at(cpu, csbase, fall, mode, ipmask) |
			xj_live_at(cpu, csbase, xj_target(e, eip, ipmask), mode, ipmask);
	case 0xe8: case 0xe9: case 0xeb:
		return xj_live_at(cpu, csbase, xj_target(e, eip, ipmask), mode, ipmask);
	}
	return F_ALL;
}

/* ---- operands ---- */

/* rd = an immediate the instruction carries (which: 1 its imm, 2 its imm2;
 * 0 one it computed). Under XJ_AOT a relocated word there (a segment the
 * loader patched) is a MOVW, noted for the board's loader to patch again
 * for its load segment (xj_frk.inc) */
static void xg_movimm(xj_tr *t, int rd, uint32_t v, int which)
{
#if XJ_AOT
	if (which && t->rwhich == which && v <= 0xffff) {
		xj_aot_movw(t->b.p, t->roff);
		xe_movw(&t->b, rd, v);
		t->rwhich = 0;
		return;
	}
#else
	(void)which;
#endif
	xe_movi(&t->b, rd, v);
}

/* rd = the n bytes at linear `at` in the code now (tmp: a scratch, not rd) */
static void xg_vol_at(xj_tr *t, int rd, int tmp, uint32_t at, int n)
{
	xe_ldst(&t->b, LS_LDR, tmp, R12, XJ_OFF(xj_mem));
	xe_movi(&t->b, rd, at);
	xe_ldstr(&t->b, n == 4 ? LS_LDR : n == 2 ? LS_LDRH : LS_LDRB, rd, tmp, rd, 0);
}

/* rd (not r2) = d's patched immediate, as it is in the code now (83: sign-extended) */
static void xg_vol(xj_tr *t, int rd, const xj_insn *d)
{
	xg_vol_at(t, rd, R2, d->vol, d->immsz);
	if (d->op == 0x83)
		xe_sxtb(&t->b, rd, rd);
}

/* rd = a shift's count at run time: CL's, or a patched one's (tmp: a scratch) */
static void xg_count(xj_tr *t, int rd, int tmp)
{
	if (t->cvol) {
		xg_vol_at(t, rd, tmp, t->cvol, 1);
		xe_ubfx(&t->b, rd, rd, 0, 5);
	} else
		xe_ubfx(&t->b, rd, RG(XR_CX), 0, 5);
}

static inline int xg_szi(int size)
{
	return size == 8 ? 0 : size == 16 ? 1 : 2;
}

/* a memory stub's call: the instruction's C is noted for a fault there */
static void xg_note_c(xj_tr *t)
{
	if (!(t->meta & XM_APSR))
		t->meta = (t->meta & ~XM_CNORM) | (t->cinv ? 0 : XM_CNORM);
}

/* flat protected mode: the access here when xj_wok has its page, else by
 * stub. r1 kept by a load */
static void xg_flat(xj_tr *t, bool st, int size, uint16_t *stub)
{
	static const int k[2][3] = { { LS_LDRB, LS_LDRH, LS_LDR }, { LS_STRB, LS_STRH, LS_STR } };
	xj_buf *b = &t->b;
	const int A = st ? R1 : R0;
	xj_flat_look(b, A);
	xj_fwd here = xe_fwd(b, FWD_CBNZ, R3);
	xe_bl(b, stub);
	xj_fwd done = xe_fwd(b, FWD_B, 0);
	xe_fix(b, here);
	xe_ldstr(b, k[st][xg_szi(size)], R0, R2, A, 0);
	xe_fix(b, done);
}
#define xg_isflat(t, seg) (((t)->mode & XJ_FLAT) && ((seg) == XS_ES || (seg) == XS_SS || (seg) == XS_DS))

/* r0 = [seg:r0] */
static void xg_ld(xj_tr *t, int seg, int size)
{
	xg_note_c(t);
	if (xg_isflat(t, seg)) {
		xg_flat(t, false, size, xj_ld[1][seg][xg_szi(size)]);
		return;
	}
	xe_bl(&t->b, t->eam ? xj_ldm[seg][xg_szi(size)] : xj_ld[t->mode >> 2 & 1][seg][xg_szi(size)]);
}

/* [seg:r1] = r0 */
static void xg_st(xj_tr *t, int seg, int size)
{
	xg_note_c(t);
	if (xg_isflat(t, seg)) {
		xg_flat(t, true, size, size == 32 ? xj_st[1][seg][2] : xj_fst[size == 16]);
		return;
	}
	xe_bl(&t->b, t->eam ? xj_stm[seg][xg_szi(size)] : xj_st[t->mode >> 2 & 1][seg][xg_szi(size)]);
}

/* the APSR as the instruction found it, for a read-modify-write that reads
 * CF (cpu_exec1 does it again from its start if the store leaves) */
static void xg_save_apsr(xj_tr *t)
{
	xe_mrs_apsr(&t->b, R2);
	xe_ldst(&t->b, LS_STR, R2, R12, XJ_OFF(xj_apsr));
	t->meta |= XM_APSR;
	t->meta = (t->meta & ~XM_CNORM) | (t->cinv ? 0 : XM_CNORM);
}

/* the memory operand's offset into rd */
static void xg_ea(xj_tr *t, const xj_insn *d, int rd)
{
	xj_buf *b = &t->b;
	uint32_t disp = d->disp;
	if (d->asz == 2) {
		if (d->base != XR_NONE && d->index != XR_NONE) {
			xe_dpr(b, DP_ADD, false, rd, RG(d->base), RG(d->index), SH_LSL, 0);
			if (disp)
				xe_opi(b, DP_ADD, false, rd, rd, disp, R3);
			xe_uxth(b, rd, rd);
		} else if (d->base != XR_NONE) {
			if (disp) {
				xe_opi(b, DP_ADD, false, rd, RG(d->base), disp, R3);
				xe_uxth(b, rd, rd);
			} else
				xe_uxth(b, rd, RG(d->base));
		} else
			xe_movi(b, rd, disp & 0xffff);
		return;
	}
	if (d->vdisp) {                 /* (the program patches it) */
		xg_vol_at(t, R3, R2, d->vdisp, 4);
		if (d->index != XR_NONE)
			xe_dpr(b, DP_ADD, false, R3, R3, RG(d->index), SH_LSL, d->scale);
		if (d->base != XR_NONE)
			xe_dpr(b, DP_ADD, false, rd, RG(d->base), R3, SH_LSL, 0);
		else
			xe_mov(b, rd, R3);
		return;
	}
	if (d->base != XR_NONE && d->index != XR_NONE)
		xe_dpr(b, DP_ADD, false, rd, RG(d->base), RG(d->index), SH_LSL, d->scale);
	else if (d->index != XR_NONE)
		xe_shi(b, false, rd, RG(d->index), SH_LSL, d->scale);
	else if (d->base != XR_NONE) {
		if (disp)
			xe_opi(b, DP_ADD, false, rd, RG(d->base), disp, R3);
		else if (rd != RG(d->base))
			xe_mov(b, rd, RG(d->base));
		return;
	} else {
		xe_movi(b, rd, disp);
		return;
	}
	if (disp)
		xe_opi(b, DP_ADD, false, rd, rd, disp, R3);
}

/* the same for the instruction's loads and stores only: in real mode with
 * 16-bit addressing the offset isn't masked here but in the stubs (t->eam:
 * xj_ldm, xj_stm), a UXTH less a memory operand */
static void xg_eam(xj_tr *t, const xj_insn *d, int rd)
{
	xj_buf *b = &t->b;
	if (d->asz != 2 || (t->mode & 4) || (d->base == XR_NONE)) {
		xg_ea(t, d, rd);
		return;
	}
	t->eam = true;
	uint32_t disp = d->disp;
	if (d->index != XR_NONE) {
		xe_dpr(b, DP_ADD, false, rd, RG(d->base), RG(d->index), SH_LSL, 0);
		if (disp)
			xe_opi(b, DP_ADD, false, rd, rd, disp, R3);
	} else if (disp)
		xe_opi(b, DP_ADD, false, rd, RG(d->base), disp, R3);
	else
		xe_mov(b, rd, RG(d->base));
}

/* a register's value, size bits, low in the returned register (tmp: AH..BH's copy) */
static int xg_rr(xj_tr *t, int r, int size, int tmp)
{
	if (size != 8 || r < 4)
		return RG(r);
	xe_ubfx(&t->b, tmp, RG(r - 4), 8, 8);
	return tmp;
}

/* a register = src's low size bits */
static void xg_wr(xj_tr *t, int r, int size, int src)
{
	if (size == 32) {
		if (src != RG(r))
			xe_mov(&t->b, RG(r), src);
	} else if (size == 16)
		xe_bfi(&t->b, RG(r), src, 0, 16);
	else if (r < 4)
		xe_bfi(&t->b, RG(r), src, 0, 8);
	else
		xe_bfi(&t->b, RG(r - 4), src, 8, 8);
}

/* ---- flags ---- */

/* C's meaning the other way round */
static void xg_cflip(xj_tr *t)
{
	xe_mrs_apsr(&t->b, R2);
	xe_dpi(&t->b, DP_EOR, false, R2, R2, xe_modimm(1u << 29));
	xe_msr_apsr(&t->b, R2);
	t->cinv = !t->cinv;
}

/* PF: the result into xj_pf (AF's too: bit 4 of xj_af ^ xj_pf) */
static void xg_pf(xj_tr *t, int res)
{
	if (t->live & (F_PF | F_AF))
		xe_ldst(&t->b, LS_STR, res, R12, XJ_OFF(xj_pf));
}

/* AF = 0: xj_af the result, as xj_pf */
static void xg_af0(xj_tr *t, int res)
{
	if (t->live & F_AF)
		xe_ldst(&t->b, LS_STR, res, R12, XJ_OFF(xj_af));
}

/* AF for a + b or a - b: a ^ b into xj_af, the result into xj_pf (xg_pf) */
static void xg_af_pre(xj_tr *t, int ra, int rb, uint32_t imm)
{
	if (!(t->live & F_AF))
		return;
	if (rb >= 0)
		xe_dpr(&t->b, DP_EOR, false, R2, ra, rb, SH_LSL, 0);
	else
		xe_opi(&t->b, DP_EOR, false, R2, ra, imm, R3);
	xe_ldst(&t->b, LS_STR, R2, R12, XJ_OFF(xj_af));
}


/* APSR.V = bit `bit` of rs (r3: the APSR, from mrs before) */
static void xg_setv(xj_tr *t, int rs, int bit)
{
	if (bit)
		xe_ubfx(&t->b, rs, rs, bit, 1);
	xe_bfi(&t->b, R3, rs, 28, 1);
}

/* ---- the ALU ---- */

/* rd = ra OP b at size bits (b: rb, or imm when rb < 0), the flags as
 * t->live wants them. rd, ra, rb: not r2 r3; rd may be ra or rb. CMP,
 * TEST: no rd. */
static void xg_alu(xj_tr *t, int op, int size, int rd, int ra, int rb, uint32_t imm)
{
	xj_buf *b = &t->b;
	const uint8_t lv = t->live;
	const bool fl = lv & F_NZCV;
	const int sh = 32 - size;
	const bool arith = op == A_ADD || op == A_ADC || op == A_SBB || op == A_SUB || op == A_CMP;
	static const int dp[] = { DP_ADD, DP_ORR, DP_ADC, DP_SBC, DP_AND, DP_SUB, DP_EOR, DP_SUB, DP_AND };
	if (size < 32)
		imm &= (1u << size) - 1;
	if (op == A_ADC && t->cinv)
		xg_cflip(t);
	if (op == A_SBB && !t->cinv)
		xg_cflip(t);
	if (arith)
		xg_af_pre(t, ra, rb, imm);
	/* CMP's and TEST's value goes to lr (TEST's first: its flags are of
	 * it; CMP's last, for PF and AF: ra may be lr) */
	int res = op == A_CMP || op == A_TEST ? LR : rd;
	if (op == A_TEST && ((lv & (F_PF | F_AF)) || fl)) {
		if (rb >= 0)
			xe_dpr(b, DP_AND, false, LR, ra, rb, SH_LSL, 0);
		else
			xe_opi(b, DP_AND, false, LR, ra, imm, R3);
	}
	if (!fl) {
		if (op != A_CMP && op != A_TEST) {
			if (rb >= 0)
				xe_dpr(b, dp[op], false, rd, ra, rb, SH_LSL, 0);
			else
				xe_opi(b, dp[op], false, rd, ra, imm, R3);
		}
	} else if (!arith) {
		/* logical: N Z from the result, and C V for CF = OF = 0 */
		if (op != A_TEST) {
			if (rb >= 0)
				xe_dpr(b, dp[op], false, rd, ra, rb, SH_LSL, 0);
			else
				xe_opi(b, dp[op], false, rd, ra, imm, R3);
		}
		if (size < 32) {
			xe_shi(b, false, R2, res, SH_LSL, sh);
			xe_cmpi(b, R2, 0, R3);
		} else
			xe_cmpi(b, res, 0, R3);
		t->cinv = true;
	} else if (size == 32) {
		int rdx = op == A_CMP ? PC : rd;
		if (rb >= 0)
			xe_dpr(b, dp[op], true, rdx, ra, rb, SH_LSL, 0);
		else if (xe_modimm(imm) >= 0)
			xe_dpi(b, dp[op], true, rdx, ra, xe_modimm(imm));
		else {
			xe_movi(b, R3, imm);
			xe_dpr(b, dp[op], true, rdx, ra, R3, SH_LSL, 0);
		}
		t->cinv = !(op == A_ADD || op == A_ADC);
	} else {
		/* 8, 16 bits: on the operands at the top of the register (the
		 * carry in of ADC through ones below its operand) */
		if (op == A_ADC) {
			xe_movi(b, R2, ~0u);
			xe_bfi(b, R2, ra, sh, size);
		} else
			xe_shi(b, false, R2, ra, SH_LSL, sh);
		int rdx = op == A_CMP ? PC : R2;
		if (rb >= 0)
			xe_dpr(b, dp[op], true, rdx, R2, rb, SH_LSL, sh);
		else if (xe_modimm(imm << sh) >= 0)
			xe_dpi(b, dp[op], true, rdx, R2, xe_modimm(imm << sh));
		else {
			xe_movi(b, R3, imm << sh);
			xe_dpr(b, dp[op], true, rdx, R2, R3, SH_LSL, 0);
		}
		if (op != A_CMP)
			xe_shi(b, false, rd, R2, SH_LSR, sh);
		if ((op == A_ADC || op == A_SBB) && (lv & F_ZF)) {
			/* (Z: ADC's ones below stay when CF is 0; SBB's borrow in
			 * turns the zeros below into ones) */
			xe_mrs_apsr(b, R3);
			xe_clz(b, R2, rd);
			xe_shi(b, false, R2, R2, SH_LSR, 5);
			xe_bfi(b, R3, R2, 30, 1);
			xe_msr_apsr(b, R3);
		}
		t->cinv = !(op == A_ADD || op == A_ADC);
	}
	if (op == A_CMP && (lv & (F_PF | F_AF))) {
		if (rb >= 0)
			xe_dpr(b, DP_SUB, false, LR, ra, rb, SH_LSL, 0);
		else
			xe_opi(b, DP_SUB, false, LR, ra, imm, R3);
	}
	xg_pf(t, res);
	if (!arith)
		xg_af0(t, res);
}

/* OP on the instruction's operands: dst E (else G or the accumulator),
 * the source G (srcreg), an immediate (srcreg -1) or E */
static void xg_alu_rm(xj_tr *t, const xj_insn *d, int op, int size, int dst, int srcreg, uint32_t imm)
{
	enum { DST_E, DST_G, DST_ACC };
	const bool wr = op != A_CMP && op != A_TEST;
	if (dst == DST_E && d->mem) {
		xg_eam(t, d, R0);
		xe_mov(&t->b, R1, R0);
		if (wr && (op == A_ADC || op == A_SBB))
			xg_save_apsr(t);
		xg_ld(t, d->seg, size);
		int rb = srcreg >= 0 ? xg_rr(t, srcreg, size, LR) : -1;
		if (d->vol)
			xg_vol(t, rb = LR, d);
		xg_alu(t, op, size, R0, R0, rb, imm);
		if (wr)
			xg_st(t, d->seg, size);
		return;
	}
	int dreg = dst == DST_E ? d->rm : dst == DST_G ? d->reg : 0;
	int rb = -1;
	if (dst == DST_G && d->mem) {
		xg_eam(t, d, R0);
		xg_ld(t, d->seg, size);
		rb = R0;
	} else if (dst == DST_G)
		rb = xg_rr(t, d->rm, size, R1);
	else if (srcreg >= 0)
		rb = xg_rr(t, srcreg, size, R1);
	else if (d->vol)
		xg_vol(t, rb = R1, d);
	int ra = xg_rr(t, dreg, size, LR);
	int rd = size == 32 ? RG(dreg) : R0;
	xg_alu(t, op, size, rd, ra, rb, imm);
	if (wr && size < 32)
		xg_wr(t, dreg, size, R0);
}

/* ---- INC DEC NEG NOT ---- */

static void xg_incdec_core(xj_tr *t, bool dec, int size, int rd, int ra)
{
	xj_buf *b = &t->b;
	const uint8_t lv = t->live;
	const bool fl = lv & (F_ZF | F_SF | F_OF), keepc = fl && (lv & F_CF);
	const int sh = 32 - size;
	xg_af_pre(t, ra, -1, 1);
	if (fl) {
		if (keepc)
			xe_mrs_apsr(b, R3);
		if (size == 32)
			xe_dpi(b, dec ? DP_SUB : DP_ADD, true, rd, ra, 1);
		else {
			xe_shi(b, false, R2, ra, SH_LSL, sh);
			xe_dpi(b, dec ? DP_SUB : DP_ADD, true, R2, R2, xe_modimm(1u << sh));
			xe_shi(b, false, rd, R2, SH_LSR, sh);
		}
		if (keepc) {
			xe_mrs_apsr(b, R2);
			xe_shi(b, false, R3, R3, SH_LSR, 29);
			xe_bfi(b, R2, R3, 29, 1);
			xe_msr_apsr(b, R2);
		}
	} else
		xe_dpi(b, dec ? DP_SUB : DP_ADD, false, rd, ra, 1);
	xg_pf(t, rd);
}

static void xg_incdec(xj_tr *t, const xj_insn *d, bool dec, int size, int reg)
{
	if (reg < 0 && d->mem) {
		xg_eam(t, d, R0);
		xe_mov(&t->b, R1, R0);
		xg_ld(t, d->seg, size);
		xg_incdec_core(t, dec, size, R0, R0);
		xg_st(t, d->seg, size);
		return;
	}
	if (reg < 0)
		reg = d->rm;
	int ra = xg_rr(t, reg, size, R1);
	int rd = size == 32 ? RG(reg) : R0;
	xg_incdec_core(t, dec, size, rd, ra);
	if (size < 32)
		xg_wr(t, reg, size, R0);
}

static void xg_neg_core(xj_tr *t, int size, int rd, int ra)
{
	xj_buf *b = &t->b;
	const uint8_t lv = t->live;
	const int sh = 32 - size;
	if (lv & F_AF)          /* (0 ^ a ^ the result) */
		xe_ldst(b, LS_STR, ra, R12, XJ_OFF(xj_af));
	if (lv & F_NZCV) {
		if (size == 32)
			xe_dpi(b, DP_RSB, true, rd, ra, 0);
		else {
			xe_shi(b, false, R2, ra, SH_LSL, sh);
			xe_dpi(b, DP_RSB, true, R2, R2, 0);
			xe_shi(b, false, rd, R2, SH_LSR, sh);
		}
		t->cinv = true;
	} else
		xe_dpi(b, DP_RSB, false, rd, ra, 0);
	xg_pf(t, rd);
}

/* F6/F7 /2 /3 */
static void xg_notneg(xj_tr *t, const xj_insn *d, bool neg, int size)
{
	if (d->mem) {
		xg_eam(t, d, R0);
		xe_mov(&t->b, R1, R0);
		xg_ld(t, d->seg, size);
		if (neg)
			xg_neg_core(t, size, R0, R0);
		else
			xe_dpr(&t->b, DP_ORN, false, R0, PC, R0, SH_LSL, 0);    /* MVN */
		xg_st(t, d->seg, size);
		return;
	}
	int ra = xg_rr(t, d->rm, size, R1);
	int rd = size == 32 ? RG(d->rm) : R0;
	if (neg)
		xg_neg_core(t, size, rd, ra);
	else
		xe_dpr(&t->b, DP_ORN, false, rd, PC, ra, SH_LSL, 0);    /* MVN */
	if (size < 32)
		xg_wr(t, d->rm, size, R0);
}

/* ---- shifts ---- */

/* by c, or by r1 (c < 0) */
static void xg_shc(xj_buf *b, bool s, int rd, int rn, int type, int c)
{
	if (c < 0)
		xe_shr(b, s, rd, rn, type, R1);
	else
		xe_shi(b, s, rd, rn, type, c);
}

/* SHL SHR SAR by c (1..31; < 0: r1's 1..31, size 32), RCL RCR by 1: rd = ra's, size bits */
static void xg_shift_core(xj_tr *t, int kind, int size, int c, int rd, int ra)
{
	xj_buf *b = &t->b;
	const uint8_t lv = t->live;
	const bool fl = lv & F_NZCV;
	const int sh = 32 - size;
	switch (kind) {
	case 4: case 6:         /* SHL */
		if (fl) {
			xg_shc(b, true, R2, ra, SH_LSL, c < 0 ? c : sh + c);
			if (sh)
				xe_shi(b, false, rd, R2, SH_LSR, sh);
			else
				xe_mov(b, rd, R2);
			if (lv & F_OF) {        /* the result's top ^ CF */
				xe_mrs_apsr(b, R3);
				xe_dpr(b, DP_EOR, false, R2, R3, R3, SH_LSL, 2);
				xg_setv(t, R2, 31);
				xe_msr_apsr(b, R3);
			}
			t->cinv = false;
		} else
			xg_shc(b, false, rd, ra, SH_LSL, c);
		xg_pf(t, rd);
		xg_af0(t, rd);
		return;
	case 5: {               /* SHR */
		int src = ra;
		if (size < 32) {
			if (size == 8)
				xe_uxtb(b, R2, ra);
			else
				xe_uxth(b, R2, ra);
			src = R2;
		}
		if (fl) {
			if (lv & F_OF)  /* (the operand's top: before rd may overwrite it) */
				xe_ubfx(b, LR, ra, size - 1, 1);
			xg_shc(b, true, rd, src, SH_LSR, c);
			if (lv & F_OF) {
				xe_mrs_apsr(b, R3);
				xg_setv(t, LR, 0);
				xe_msr_apsr(b, R3);
			}
			t->cinv = false;
		} else
			xg_shc(b, false, rd, src, SH_LSR, c);
		xg_pf(t, rd);
		xg_af0(t, rd);
		return;
	}
	case 7: {               /* SAR */
		int src = ra;
		if (size < 32) {
			if (size == 8)
				xe_sxtb(b, R2, ra);
			else
				xe_sxth(b, R2, ra);
			src = R2;
		}
		if (fl) {
			xg_shc(b, true, rd, src, SH_ASR, c);
			if (lv & F_OF) {
				xe_mrs_apsr(b, R3);
				xe_dpi(b, DP_BIC, false, R3, R3, xe_modimm(1u << 28));
				xe_msr_apsr(b, R3);
			}
			t->cinv = false;
		} else
			xg_shc(b, false, rd, src, SH_ASR, c);
		xg_pf(t, rd);
		xg_af0(t, rd);
		return;
	}
	case 2: {               /* RCL 1: ZF SF PF AF as they were */
		const bool keepnz = (lv & (F_ZF | F_SF)) && (lv & (F_CF | F_OF));
		if (t->cinv)
			xg_cflip(t);
		if (!(lv & (F_CF | F_OF))) {
			xe_dpr(b, DP_ADC, false, rd, ra, ra, SH_LSL, 0);
			return;
		}
		if (keepnz)
			xe_mrs_apsr(b, LR);
		if (size == 32)
			xe_dpr(b, DP_ADC, true, rd, ra, ra, SH_LSL, 0);
		else {
			xe_movi(b, R2, ~0u);
			xe_bfi(b, R2, ra, sh, size);
			xe_dpr(b, DP_ADC, true, R2, R2, ra, SH_LSL, sh);
			xe_shi(b, false, rd, R2, SH_LSR, sh);
		}
		if (keepnz) {
			xe_mrs_apsr(b, R3);
			xe_shi(b, false, LR, LR, SH_LSR, 30);
			xe_bfi(b, R3, LR, 30, 2);
			xe_msr_apsr(b, R3);
		}
		t->cinv = false;
		return;
	}
	case 3: {               /* RCR 1 */
		const bool keepnz = (lv & (F_ZF | F_SF)) && (lv & (F_CF | F_OF));
		if (t->cinv)
			xg_cflip(t);
		if (size == 32) {
			if (!(lv & (F_CF | F_OF))) {
				xe_shi(b, false, rd, ra, SH_ROR, 0);    /* RRX */
				return;
			}
			if (keepnz)
				xe_mrs_apsr(b, LR);
			xe_shi(b, true, rd, ra, SH_ROR, 0);
		} else {
			/* the operand with CF above it, shifted right once */
			xe_movi(b, R3, 0);
			xe_dpi(b, DP_ADC, false, R3, R3, 0);
			if (size == 8)
				xe_uxtb(b, R2, ra);
			else
				xe_uxth(b, R2, ra);
			xe_dpr(b, DP_ORR, false, R2, R2, R3, SH_LSL, size);
			if (!(lv & (F_CF | F_OF))) {
				xe_shi(b, false, rd, R2, SH_LSR, 1);
				return;
			}
			if (keepnz)
				xe_mrs_apsr(b, LR);
			xe_shi(b, true, rd, R2, SH_LSR, 1);
		}
		/* OF: the result's top two bits differ */
		xe_mrs_apsr(b, R3);
		xe_dpr(b, DP_EOR, false, R2, rd, rd, SH_LSL, 1);
		xg_setv(t, R2, size - 1);
		if (keepnz) {
			xe_shi(b, false, LR, LR, SH_LSR, 30);
			xe_bfi(b, R3, LR, 30, 2);
		}
		xe_msr_apsr(b, R3);
		t->cinv = false;
		return;
	}
	}
}

/* rd = ra shifted or rotated (kind) by an immediate (c) or by CL (c < 0);
 * no flags: nothing after it reads them (r2, r3) */
static void xg_shift_dead(xj_tr *t, int kind, int size, int c, int rd, int ra)
{
	xj_buf *b = &t->b;
	int v = ra, type = kind == 5 ? SH_LSR : kind == 7 ? SH_ASR : kind < 2 ? SH_ROR : SH_LSL;
	if (size < 32 && kind != 4 && kind != 6) {
		v = R2;
		if (kind == 7)
			(size == 8 ? xe_sxtb : xe_sxth)(b, R2, ra);
		else
			(size == 8 ? xe_uxtb : xe_uxth)(b, R2, ra);
		if (kind < 2) {         /* (the operand over all 32 bits: a 32-bit rotate's low part) */
			if (size == 8)
				xe_dpr(b, DP_ORR, false, R2, R2, R2, SH_LSL, 8);
			xe_dpr(b, DP_ORR, false, R2, R2, R2, SH_LSL, 16);
		}
	}
	if (c >= 0) {                   /* (ROL, ROR) */
		c = (kind ? c : 32 - c) & 31;
		if (c)
			xe_shi(b, false, rd, v, type, c);
		else if (rd != v)
			xe_mov(b, rd, v);
		return;
	}
	xg_count(t, R3, LR);            /* (v may be r2) */
	if (kind == 0)
		xe_dpi(b, DP_RSB, false, R3, R3, 32);
	xe_shr(b, false, rd, v, type, R3);
}

/* SHLD, SHRD without flags: rd = ra with ry's bits shifted in */
static void xg_shd_dead(xj_tr *t, bool right, int size, int c, int rd, int ra, int ry)
{
	xj_buf *b = &t->b;
	const int in = right ? SH_LSL : SH_LSR, sh = right ? SH_LSR : SH_LSL;
	if (c < 0) {                    /* (by CL, 32 bits: by 0 the shift by 32 gives 0) */
		xg_count(t, R3, R2);
		xe_dpi(b, DP_RSB, false, R2, R3, 32);
		xe_shr(b, false, R2, ry, in, R2);
		xe_shr(b, false, R3, ra, sh, R3);
		xe_dpr(b, DP_ORR, false, rd, R2, R3, SH_LSL, 0);
	} else if (size == 32) {
		xe_shi(b, false, R2, ry, in, 32 - c);
		xe_dpr(b, DP_ORR, false, rd, R2, ra, sh, c);
	} else {
		xe_uxth(b, R2, right ? ra : ry);
		if (right) {
			xe_shi(b, false, R2, R2, SH_LSR, c);
			xe_dpr(b, DP_ORR, false, rd, R2, ry, SH_LSL, 16 - c);
		} else {
			xe_shi(b, false, R2, R2, SH_LSR, 16 - c);
			xe_dpr(b, DP_ORR, false, rd, R2, ra, SH_LSL, c);
		}
	}
}

/* the shifts translated only without flags (by CL, ROL, ROR, SHLD, SHRD) */
static void xg_shift2(xj_tr *t, const xj_insn *d, int size)
{
	const bool two = d->op >= 0x100, rot = !two && d->reg < 2;
	t->cvol = d->vol;
	if ((d->op == 0xd3 || (d->op == 0xc1 && d->vol)) && d->reg >= 4 && !d->mem && size == 32 && (t->live & F_ALL)) {
		/* (by 0: nothing, the flags as they were, so C as the shift leaves it) */
		if ((t->live & F_NZCV) && t->cinv)
			xg_cflip(t);
		xg_count(t, R1, R2);
		xj_fwd none = xe_fwd(&t->b, FWD_CBZ, R1);
		xg_shift_core(t, d->reg, size, -1, RG(d->rm), RG(d->rm));
		xe_fix(&t->b, none);
		return;
	}
	if ((d->op == 0x1a4 || d->op == 0x1ac) && !d->vol && !d->mem && size == 32 && (t->live & F_ALL)) {
		/* (by an immediate: ORRS's shifted operand leaves CF in C, the
		 * last bit out; OF: the top changed; AF 0. Heretic's sound
		 * mixer has 8000 a second) */
		const bool right = d->op == 0x1ac;
		const int c = d->imm & 0x1f, r = RG(d->rm);
		if (t->live & F_OF)
			xe_mov(&t->b, LR, r);
		xe_shi(&t->b, false, R2, RG(d->reg), right ? SH_LSL : SH_LSR, 32 - c);
		xe_dpr(&t->b, DP_ORR, true, r, R2, r, right ? SH_LSR : SH_LSL, c);
		if (t->live & F_OF) {
			xe_mrs_apsr(&t->b, R3);
			xe_dpr(&t->b, DP_EOR, false, R2, LR, r, SH_LSL, 0);
			xg_setv(t, R2, 31);
			xe_msr_apsr(&t->b, R3);
		}
		t->cinv = false;
		xg_pf(t, r);
		xg_af0(t, r);
		return;
	}
	if (t->live & (rot ? F_CF | F_OF : F_ALL)) {
		xj_emit_interp(t, d);
		return;
	}
	const bool cl = d->vol || d->op == 0xd2 || d->op == 0xd3 || d->op == 0x1a5 || d->op == 0x1ad;
	const int c = cl ? -1 : two ? (int)(d->imm & 0x1f) : xj_shcount(d);
	int ra = R0, rd = R0;
	if (d->mem) {
		xg_eam(t, d, R0);
		xe_mov(&t->b, R1, R0);
		xg_ld(t, d->seg, size);
	} else {
		ra = xg_rr(t, d->rm, size, R0);
		if (size == 32)
			rd = RG(d->rm);
	}
	if (two)
		xg_shd_dead(t, d->op >= 0x1ac, size, c, rd, ra, RG(d->reg));
	else
		xg_shift_dead(t, d->reg, size, c, rd, ra);
	if (d->mem)
		xg_st(t, d->seg, size);
	else if (size < 32)
		xg_wr(t, d->rm, size, R0);
}

static void xg_shift(xj_tr *t, const xj_insn *d, int size)
{
	if (d->reg < 2 || d->vol) {
		xg_shift2(t, d, size);
		return;
	}
	int c = xj_shcount(d), kind = d->reg;
	if (c == 0)
		return;         /* (a register by 0: nothing, not even the flags) */
	if (d->mem) {
		xg_eam(t, d, R0);
		xe_mov(&t->b, R1, R0);
		if (kind == 2 || kind == 3)
			xg_save_apsr(t);
		xg_ld(t, d->seg, size);
		xg_shift_core(t, kind, size, c, R0, R0);
		xg_st(t, d->seg, size);
		return;
	}
	int ra = xg_rr(t, d->rm, size, R1);
	int rd = size == 32 ? RG(d->rm) : R0;
	xg_shift_core(t, kind, size, c, rd, ra);
	if (size < 32)
		xg_wr(t, d->rm, size, R0);
}

/* ---- the stack ---- */

/* [SS:(E)SP - size/8] = r0, then (E)SP -= size/8 */
static void xg_push(xj_tr *t, int size)
{
	xj_buf *b = &t->b;
	const bool ss32 = t->mode & 2;
	const int n = size / 8;
	if (size >= 16) {
		/* (the stub moves (E)SP: xj_mem_stub's XJ_STK_PUSH) */
		xg_note_c(t);
		if ((t->mode & XJ_FLAT) && size == 32) {
			xe_bl(b, xj_fpush);
			return;
		}
		xe_bl(b, xj_push[t->mode >> 2 & 1][ss32][size == 32]);
		return;
	}
	xe_dpi(b, DP_SUB, false, R1, RG(XR_SP), n);
	if (!ss32)
		xe_uxth(b, R1, R1);
	xg_st(t, XS_SS, size);
	if (ss32)
		xe_dpi(b, DP_SUB, false, RG(XR_SP), RG(XR_SP), n);
	else {
		xe_dpi(b, DP_SUB, false, R0, RG(XR_SP), n);
		xe_bfi(b, RG(XR_SP), R0, 0, 16);
	}
}

/* r0 = [SS:(E)SP], then (E)SP += size/8 + extra */
static void xg_pop(xj_tr *t, int size, uint32_t extra)
{
	xj_buf *b = &t->b;
	const bool ss32 = t->mode & 2;
	if (size >= 16 && !extra) {
		/* (the stub moves (E)SP: xj_mem_stub's XJ_STK_POP) */
		xg_note_c(t);
		if ((t->mode & XJ_FLAT) && size == 32) {
			xe_bl(b, xj_fpop);
			return;
		}
		xe_bl(b, xj_pop[t->mode >> 2 & 1][ss32][size == 32]);
		return;
	}
	if (ss32)
		xe_mov(b, R0, RG(XR_SP));
	else
		xe_uxth(b, R0, RG(XR_SP));
	xg_ld(t, XS_SS, size);
	uint32_t n = size / 8 + extra;
	if (ss32)
		xe_opi(b, DP_ADD, false, RG(XR_SP), RG(XR_SP), n, R3);
	else {
		xe_opi(b, DP_ADD, false, R1, RG(XR_SP), n, R3);
		xe_bfi(b, RG(XR_SP), R1, 0, 16);
	}
}

/* a real-mode segment register = r0's low 16 bits (set_seg's real-mode half) */
static void xg_rmseg(xj_tr *t, int seg)
{
	xj_buf *b = &t->b;
	if (seg < 6) {
		xe_bl(b, xj_rmseg_stub[seg]);   /* (the same, out of line) */
		return;
	}
	xe_uxth(b, R0, R0);
	xe_ldst(b, LS_STR, R0, R12, XJ_OFF(seg[seg].sel));
	xe_shi(b, false, R1, R0, SH_LSL, 4);
	xe_ldst(b, LS_STR, R1, R12, XJ_OFF(seg[seg].base));
	xe_movi(b, R1, 0xffff);
	xe_ldst(b, LS_STR, R1, R12, XJ_OFF(seg[seg].limit));
	xe_movi(b, R1, 0);
	xe_ldst(b, LS_STR, R1, R12, XJ_OFF(seg[seg].flags));
}

/* ---- transfers ---- */

/* a two-way exit: taken (to target) when the branch at `tsite` is, else to fall */
static void xg_two_way(xj_tr *t, uint16_t *tsite, uint32_t target, uint32_t fall)
{
	xj_emit_link_stub(t, t->b.p, fall);
	xj_emit_link_stub(t, tsite, target);
}

/* the same with a CBZ/CBNZ (16-bit, forward only): it jumps over the
 * fall-through's exit to the taken one's */
static void xg_two_way_cb(xj_tr *t, xj_fwd cb, uint32_t target, uint32_t fall)
{
	xj_emit_link_stub(t, t->b.p, fall);
	xe_fix(&t->b, cb);
	xj_emit_link_stub(t, t->b.p, target);
}

/* r1 = PF, from xj_pf */
static void xg_pf_value(xj_tr *t)
{
	xj_buf *b = &t->b;
	xe_ldst(b, LS_LDR, R0, R12, XJ_OFF(xj_pf));
	xe_dpr(b, DP_EOR, false, R0, R0, R0, SH_LSR, 4);
	xe_dpi(b, DP_AND, false, R0, R0, 15);
	xe_movi(b, R1, 0x9669);
	xe_shr(b, false, R1, R1, SH_LSR, R0);
	xe_dpi(b, DP_AND, false, R1, R1, 1);
}

/* ---- MUL IMUL DIV ---- */

/* the flags as a multiply leaves them: SF ZF of sres, CF = OF = cfr != 0
 * (C: NOT CF), PF of pfr, AF 0. sres, cfr, pfr: not r2 r3 */
static void xg_mulflags(xj_tr *t, int sres, int cfr, int pfr)
{
	xj_buf *b = &t->b;
	if (t->live & F_NZCV) {
		xe_dpi(b, DP_AND, false, R3, sres, xe_modimm(0x80000000u));
		xe_clz(b, R2, sres);
		xe_shi(b, false, R2, R2, SH_LSR, 5);
		xe_dpr(b, DP_ORR, false, R3, R3, R2, SH_LSL, 30);
		xe_clz(b, R2, cfr);
		xe_shi(b, false, R2, R2, SH_LSR, 5);
		xe_dpr(b, DP_ORR, false, R3, R3, R2, SH_LSL, 29);
		xe_dpi(b, DP_EOR, false, R2, R2, 1);
		xe_dpr(b, DP_ORR, false, R3, R3, R2, SH_LSL, 28);
		xe_msr_apsr(b, R3);
		t->cinv = true;
	}
	xg_pf(t, pfr);
	xg_af0(t, pfr);
}

/* the E operand's value into r0 (size bits, low) */
static void xg_e_r0(xj_tr *t, const xj_insn *d, int size)
{
	if (d->mem) {
		xg_eam(t, d, R0);
		xg_ld(t, d->seg, size);
	} else {
		int v = xg_rr(t, d->rm, size, R0);
		if (v != R0)
			xe_mov(&t->b, R0, v);
	}
}

/* F6 F7 /4 /5: (E)DX:(E)AX or AX = the accumulator * E */
static void xg_mul1(xj_tr *t, const xj_insn *d, int size, bool sgn)
{
	xj_buf *b = &t->b;
	xg_e_r0(t, d, size);
	if (size == 8) {
		(sgn ? xe_sxtb : xe_uxtb)(b, R1, RG(XR_AX));
		(sgn ? xe_sxtb : xe_uxtb)(b, R0, R0);
		xe_mul(b, R0, R1, R0);
		xe_bfi(b, RG(XR_AX), R0, 0, 16);
		if (sgn) {              /* (CF: the product isn't its low byte sign-extended) */
			xe_sxtb(b, R1, R0);
			xe_dpr(b, DP_SUB, false, R1, R1, R0, SH_LSL, 0);
			xg_mulflags(t, R0, R1, R0);
		} else {                /* (SF: the 16-bit product's top) */
			xe_shi(b, false, R1, R0, SH_LSR, 8);
			xe_shi(b, false, LR, R0, SH_LSL, 16);
			xg_mulflags(t, LR, R1, R0);
		}
	} else if (size == 16) {
		(sgn ? xe_sxth : xe_uxth)(b, R1, RG(XR_AX));
		(sgn ? xe_sxth : xe_uxth)(b, R0, R0);
		xe_mul(b, R0, R1, R0);
		xe_shi(b, false, R1, R0, SH_LSR, 16);
		xe_bfi(b, RG(XR_AX), R0, 0, 16);
		xe_bfi(b, RG(XR_DX), R1, 0, 16);
		if (sgn) {
			xe_sxth(b, R1, R0);
			xe_dpr(b, DP_SUB, false, R1, R1, R0, SH_LSL, 0);
		}
		xg_mulflags(t, R0, R1, R0);
	} else {
		if (sgn)
			xe_smull(b, R0, R1, RG(XR_AX), R0);
		else
			xe_umull(b, R0, R1, RG(XR_AX), R0);
		xe_mov(b, RG(XR_AX), R0);
		xe_mov(b, RG(XR_DX), R1);
		if (sgn) {
			xe_shi(b, false, LR, R0, SH_ASR, 31);
			xe_dpr(b, DP_EOR, false, R1, LR, R1, SH_LSL, 0);
		}
		xg_mulflags(t, R0, R1, R0);
	}
}

/* 0F AF, 69, 6B: G = (G or the immediate) * E, signed */
static void xg_imul2(xj_tr *t, const xj_insn *d, int size, bool useimm, uint32_t imm)
{
	xj_buf *b = &t->b;
	xg_e_r0(t, d, size);
	if (size == 16) {
		xe_sxth(b, R1, R0);
		if (useimm)
			xe_movi(b, R0, imm);
		else
			xe_sxth(b, R0, RG(d->reg));
		xe_mul(b, R0, R1, R0);
		xe_bfi(b, RG(d->reg), R0, 0, 16);
		xe_sxth(b, R1, R0);
		xe_dpr(b, DP_SUB, false, R1, R1, R0, SH_LSL, 0);
	} else {
		if (useimm)
			xe_movi(b, R1, imm);
		else
			xe_mov(b, R1, RG(d->reg));
		xe_smull(b, R0, R1, R1, R0);
		xe_mov(b, RG(d->reg), R0);
		xe_shi(b, false, LR, R0, SH_ASR, 31);
		xe_dpr(b, DP_EOR, false, R1, LR, R1, SH_LSL, 0);
	}
	xg_mulflags(t, R0, R1, R0);
}

/* F6 F7 /6 /7: the quotient and the remainder; a #DE, an overflow, or
 * cpu_exec1's CPU-detection cases (its ZF for 5 / 2 and 5555h / 2) are
 * cpu_exec1's, the instruction run there */
static void xg_div(xj_tr *t, const xj_insn *d, int size, bool sgn)
{
	xj_buf *b = &t->b;
	xj_fwd fb[4];
	int nfb = 0;
	xj_canon(t);            /* (the same C either way out) */
	xg_e_r0(t, d, size);
	if (size == 8)
		(sgn ? xe_sxtb : xe_uxtb)(b, R0, R0);
	else if (size == 16)
		(sgn ? xe_sxth : xe_uxth)(b, R0, R0);
	fb[nfb++] = xe_fwd(b, FWD_CBZ, R0);
	if (size < 32) {
		/* the dividend: AX, or DX:AX */
		if (size == 8)
			(sgn ? xe_sxth : xe_uxth)(b, R1, RG(XR_AX));
		else {
			xe_uxth(b, R1, RG(XR_AX));
			xe_dpr(b, DP_ORR, false, R1, R1, RG(XR_DX), SH_LSL, 16);
		}
		if (!sgn) {
			xe_movi(b, R3, size == 8 ? 5 : 0x5555);
			xe_dpr(b, DP_EOR, false, R2, R1, R3, SH_LSL, 0);
			xe_dpi(b, DP_EOR, false, R3, R0, 2);
			xe_dpr(b, DP_ORR, false, R2, R2, R3, SH_LSL, 0);
			fb[nfb++] = xe_fwd(b, FWD_CBZ, R2);
			xe_udiv(b, R2, R1, R0);
			xe_shi(b, false, R3, R2, SH_LSR, size);
		} else {
			xe_sdiv(b, R2, R1, R0);
			(size == 8 ? xe_sxtb : xe_sxth)(b, R3, R2);
			xe_dpr(b, DP_EOR, false, R3, R3, R2, SH_LSL, 0);
		}
		fb[nfb++] = xe_fwd(b, FWD_CBNZ, R3);
		xe_mls(b, R3, R2, R0, R1);
		if (size == 8) {
			xe_bfi(b, RG(XR_AX), R2, 0, 8);
			xe_bfi(b, RG(XR_AX), R3, 8, 8);
		} else {
			xe_bfi(b, RG(XR_AX), R2, 0, 16);
			xe_bfi(b, RG(XR_DX), R3, 0, 16);
		}
	} else {
		/* EDX:EAX: only what fits a 32-bit divide */
		if (!sgn)
			fb[nfb++] = xe_fwd(b, FWD_CBNZ, RG(XR_DX));
		else {
			xe_shi(b, false, R1, RG(XR_AX), SH_ASR, 31);
			xe_dpr(b, DP_EOR, false, R1, R1, RG(XR_DX), SH_LSL, 0);
			fb[nfb++] = xe_fwd(b, FWD_CBNZ, R1);
			xe_dpi(b, DP_ADD, false, R1, R0, 1);
			xe_dpi(b, DP_EOR, false, R2, RG(XR_AX), xe_modimm(0x80000000u));
			xe_dpr(b, DP_ORR, false, R1, R1, R2, SH_LSL, 0);
			fb[nfb++] = xe_fwd(b, FWD_CBZ, R1);
		}
		(sgn ? xe_sdiv : xe_udiv)(b, R2, RG(XR_AX), R0);
		xe_mls(b, R3, R2, R0, RG(XR_AX));
		xe_mov(b, RG(XR_AX), R2);
		xe_mov(b, RG(XR_DX), R3);
	}
	xj_fwd done = xe_fwd(b, FWD_B, 0);
	for (int i = 0; i < nfb; i++)
		xe_fix(b, fb[i]);
	xj_emit_interp(t, d);
	xe_fix(b, done);
}

/* ---- far transfers, real mode ---- */

/* r0 = [seg:off], [seg:off + n] into xj_tmp (LES's pair, a far pointer) */
static void xg_ld_far(xj_tr *t, const xj_insn *d, int osz)
{
	xj_buf *b = &t->b;
	xg_ea(t, d, R0);
	xe_mov(b, R1, R0);
	xe_dpi(b, DP_ADD, false, R0, R0, osz / 8);    /* (no 64 KB wrap: cpu_exec1's LSEGw has none) */
	xg_ld(t, d->seg, 16);
	xe_ldst(b, LS_STR, R0, R12, XJ_OFF(xj_tmp));
	xe_mov(b, R0, R1);
	xg_ld(t, d->seg, osz);
}

/* rd = the low half of lo, the low half of hi above it (PKHBT) */
static void xg_pack(xj_tr *t, int rd, int lo, int hi)
{
	xe16(&t->b, 0xEAC0 | lo);
	xe16(&t->b, 0x4000 | rd << 8 | hi);
}

/* push CS, then the return IP (16 bits each): one store of both */
static void xg_push_far(xj_tr *t, uint32_t ret)
{
	xe_ldst(&t->b, LS_LDR, R0, R12, XJ_OFF(seg[XS_CS].sel));
	xe_movi(&t->b, R1, ret);
	xg_pack(t, R0, R1, R0);
	xg_push(t, 32);
}

/* what a 16-bit PUSH or a near CALL pushes: the register that has it in
 * its low half (-1: not one of these; tmp: for what isn't in one) */
static int xg_pushed(xj_tr *t, const xj_insn *d, int tmp, uint32_t next, bool emit)
{
	int seg;
	if (d->osz != 2)
		return -1;
	switch (d->op) {
	case 0x50 ... 0x53: case 0x55 ... 0x57:         /* (not SP) */
		return RG(d->op & 7);
	case 0x06: case 0x0e: case 0x16: case 0x1e:
		seg = d->op >> 3;
		if (emit)
			xe_ldst(&t->b, LS_LDR, tmp, R12, XJ_OFF(seg[seg].sel));
		return tmp;
	case 0x6a:
		if (emit)
			xe_movi(&t->b, tmp, (uint32_t)(int8_t)d->imm & 0xffff);
		return tmp;
	case 0xe8:
		if (emit)
			xe_movi(&t->b, tmp, next & 0xffff);
		return tmp;
	}
	return -1;
}

static inline bool xg_pop_reg(const xj_insn *d)
{
	return d->osz == 2 && d->op >= 0x58 && d->op <= 0x5f && d->op != 0x5c;
}

/* two instructions of 16 bits on the stack as one access of 32: PUSH PUSH,
 * PUSH CALL, POP POP, POP RET (false: not such a pair, nothing emitted). All of it is the
 * first's: left on the way (a write into code), both start again. */
#ifndef XJ_STK_PAIR
#define XJ_STK_PAIR 1
#endif
static bool xg_stk_pair(xj_tr *t, const xj_insn *a, const xj_insn *c, bool *ended)
{
	xj_buf *b = &t->b;
	if (!XJ_STK_PAIR || (xj_off & (XO_STACK | XO_CALL)))
		return false;
	*ended = false;
	if (a->op != 0xe8 && xg_pushed(t, a, R0, 0, false) >= 0 && xg_pushed(t, c, R1, 0, false) >= 0) {
		const uint32_t eip = (t->eip + a->len) & t->ipmask, next = (eip + c->len) & t->ipmask;
		const int hi = xg_pushed(t, a, R0, 0, true), lo = xg_pushed(t, c, R1, next, true);
		xg_pack(t, R0, lo, hi);
		xg_push(t, 32);
		if (c->op == 0xe8) {
			xj_emit_link(t, xj_target(c, eip, t->ipmask));
			*ended = true;
		}
		return true;
	}
	if (xg_pop_reg(a) && (xg_pop_reg(c) || (c->op == 0xc3 && c->osz == 2))) {
		xg_pop(t, 32, 0);
		xg_wr(t, a->op & 7, 16, R0);
		xe_shi(b, false, R0, R0, SH_LSR, 16);
		if (c->op == 0xc3) {
			xe_ldst(b, LS_STR, R0, R12, XJ_OFF(next_ip));
			xj_emit_ind(t);
			*ended = true;
		} else
			xg_wr(t, c->op & 7, 16, R0);
		return true;
	}
	return false;
}

/* ---- one instruction (true: it ended the block, its exits emitted) ---- */

static bool xj_emit_insn(xj_tr *t, const xj_insn *d)
{
	enum { DST_E, DST_G, DST_ACC };
	xj_buf *b = &t->b;
	const int osz = d->osz * 8;
	const uint32_t next = (t->eip + d->len) & t->ipmask;
	switch (d->op) {
	/* ---- the ALU */
	case 0x00 ... 0x05: case 0x08 ... 0x0d: case 0x10 ... 0x15: case 0x18 ... 0x1d:
	case 0x20 ... 0x25: case 0x28 ... 0x2d: case 0x30 ... 0x35: case 0x38 ... 0x3d: {
		int op = d->op >> 3, form = d->op & 7, size = form & 1 ? osz : 8;
		if (form < 2)
			xg_alu_rm(t, d, op, size, DST_E, d->reg, 0);
		else if (form < 4)
			xg_alu_rm(t, d, op, size, DST_G, -1, 0);
		else
			xg_alu_rm(t, d, op, size, DST_ACC, -1, d->imm);
		return false;
	}
	case 0x80: case 0x82:
		xg_alu_rm(t, d, d->reg, 8, DST_E, -1, d->imm);
		return false;
	case 0x81:
		xg_alu_rm(t, d, d->reg, osz, DST_E, -1, d->imm);
		return false;
	case 0x83:
		xg_alu_rm(t, d, d->reg, osz, DST_E, -1, (uint32_t)(int8_t)d->imm);
		return false;
	case 0x84: case 0x85:
		xg_alu_rm(t, d, A_TEST, d->op & 1 ? osz : 8, DST_E, d->reg, 0);
		return false;
	case 0xa8: case 0xa9:
		xg_alu_rm(t, d, A_TEST, d->op & 1 ? osz : 8, DST_ACC, -1, d->imm);
		return false;
	case 0xf6: case 0xf7: {
		int size = d->op & 1 ? osz : 8;
		if (d->reg == 0)
			xg_alu_rm(t, d, A_TEST, size, DST_E, -1, d->imm);
		else if (d->reg <= 3)
			xg_notneg(t, d, d->reg == 3, size);
		else if (d->reg <= 5)
			xg_mul1(t, d, size, d->reg == 5);
		else
			xg_div(t, d, size, d->reg == 7);
		return false;
	}
	case 0x1af:
		xg_imul2(t, d, osz, false, 0);
		return false;
	case 0x69:
		xg_imul2(t, d, osz, true, osz == 16 ? (uint32_t)(int16_t)d->imm : d->imm);
		return false;
	case 0x6b:
		xg_imul2(t, d, osz, true, (uint32_t)(int8_t)d->imm);
		return false;
	case 0xc4: case 0xc5:           /* LES, LDS */
		xg_ld_far(t, d, osz);
		xg_wr(t, d->reg, osz, R0);
		xe_ldst(b, LS_LDR, R0, R12, XJ_OFF(xj_tmp));
		xg_rmseg(t, d->op == 0xc4 ? XS_ES : XS_DS);
		return false;
	case 0x40 ... 0x4f:
		xg_incdec(t, d, d->op >= 0x48, osz, d->op & 7);
		return false;
	case 0xfe:
		xg_incdec(t, d, d->reg == 1, 8, -1);
		return false;
	case 0xff:
		switch (d->reg) {
		case 0: case 1:
			xg_incdec(t, d, d->reg == 1, osz, -1);
			return false;
		case 6:                 /* PUSH Ev */
			xg_e_r0(t, d, osz);
			xg_push(t, osz);
			return false;
		case 2: case 4:         /* CALL, JMP Ev */
			xg_e_r0(t, d, osz);
			if (osz == 16)
				xe_uxth(b, R0, R0);
			if (d->reg == 2) {
				xe_ldst(b, LS_STR, R0, R12, XJ_OFF(xj_tmp));
				xe_movi(b, R0, next);
				xg_push(t, osz);
				xe_ldst(b, LS_LDR, R0, R12, XJ_OFF(xj_tmp));
			}
			xe_ldst(b, LS_STR, R0, R12, XJ_OFF(next_ip));
			xj_emit_ind(t);
			return true;
		default:                /* CALL, JMP Mp */
			xg_ld_far(t, d, 16);
			if (d->reg == 3) {
				xe_ldst(b, LS_STR, R0, R12, XJ_OFF(xj_apsr));  /* (the offset: a scratch here) */
				xg_push_far(t, next);
				xe_ldst(b, LS_LDR, R0, R12, XJ_OFF(xj_apsr));
			}
			xe_ldst(b, LS_STR, R0, R12, XJ_OFF(next_ip));
			xe_ldst(b, LS_LDR, R0, R12, XJ_OFF(xj_tmp));
			xg_rmseg(t, XS_CS);
			xj_emit_ind(t);
			return true;
		}
	case 0xc0: case 0xc1: case 0xd0: case 0xd1:
		xg_shift(t, d, d->op & 1 ? osz : 8);
		return false;

	/* ---- moves */
	case 0x88: case 0x89: {
		int size = d->op & 1 ? osz : 8;
		if (d->mem) {
			xg_eam(t, d, R1);
			int v = xg_rr(t, d->reg, size, R0);
			if (v != R0)
				xe_mov(b, R0, v);
			xg_st(t, d->seg, size);
		} else
			xg_wr(t, d->rm, size, xg_rr(t, d->reg, size, R0));
		return false;
	}
	case 0x8a: case 0x8b: {
		int size = d->op & 1 ? osz : 8;
		if (d->mem) {
			xg_eam(t, d, R0);
			xg_ld(t, d->seg, size);
			xg_wr(t, d->reg, size, R0);
		} else
			xg_wr(t, d->reg, size, xg_rr(t, d->rm, size, R0));
		return false;
	}
	case 0xc6: case 0xc7: {
		int size = d->op & 1 ? osz : 8;
		if (d->mem) {
			xg_eam(t, d, R1);
			xg_movimm(t, R0, d->imm, 1);
			xg_st(t, d->seg, size);
		} else if (size == 32)
			xe_movi(b, RG(d->rm), d->imm);
		else {
			xg_movimm(t, R0, d->imm, 1);
			xg_wr(t, d->rm, size, R0);
		}
		return false;
	}
	case 0xb0 ... 0xb7:
		if (d->vol)
			xg_vol(t, R0, d);
		else
			xe_movi(b, R0, d->imm);
		xg_wr(t, d->op & 7, 8, R0);
		return false;
	case 0xb8 ... 0xbf:
		if (d->vol) {
			xg_vol(t, R0, d);
			xg_wr(t, d->op & 7, osz, R0);
		} else if (osz == 32)
			xe_movi(b, RG(d->op & 7), d->imm);
		else {
			xg_movimm(t, R0, d->imm, 1);
			xg_wr(t, d->op & 7, 16, R0);
		}
		return false;
	case 0xa0: case 0xa1: {
		int size = d->op & 1 ? osz : 8;
		if (d->vdisp)
			xg_vol_at(t, R0, R2, d->vdisp, 4);
		else
			xe_movi(b, R0, d->asz == 2 ? (uint32_t)d->disp & 0xffff : (uint32_t)d->disp);
		xg_ld(t, d->seg, size);
		xg_wr(t, XR_AX, size, R0);
		return false;
	}
	case 0xa2: case 0xa3: {
		int size = d->op & 1 ? osz : 8;
		if (d->vdisp)
			xg_vol_at(t, R1, R2, d->vdisp, 4);
		else
			xe_movi(b, R1, d->asz == 2 ? (uint32_t)d->disp & 0xffff : (uint32_t)d->disp);
		xe_mov(b, R0, RG(XR_AX));
		xg_st(t, d->seg, size);
		return false;
	}
	case 0xd2: case 0xd3:
		xg_shift2(t, d, d->op & 1 ? osz : 8);
		return false;
	case 0x1a4: case 0x1a5: case 0x1ac: case 0x1ad:
		xg_shift2(t, d, osz);
		return false;
	case 0x8c:              /* MOV Ew, Sw */
		xe_ldst(b, LS_LDR, R0, R12, XJ_OFF(seg[d->reg].sel));
		if (d->mem) {
			xg_eam(t, d, R1);
			xg_st(t, d->seg, 16);
		} else
			xg_wr(t, d->rm, osz, R0);
		return false;
	case 0x8e:              /* MOV Sw, Ew (real mode) */
		if (d->mem) {
			xg_eam(t, d, R0);
			xg_ld(t, d->seg, 16);
		} else
			xe_mov(b, R0, RG(d->rm));
		xg_rmseg(t, d->reg);
		return false;
	case 0x8d:
		xg_ea(t, d, R0);
		xg_wr(t, d->reg, osz, R0);
		return false;
	case 0x90:
		return false;
	case 0xa4: case 0xa5: case 0xaa: case 0xab: case 0xac: case 0xad: {
		/* MOVS, STOS, LODS (real mode, no REP): the accesses, then SI/DI
		 * by +-size (DF from the flags word: no ARM flags touched) */
		int size = d->op & 1 ? osz : 8, n = size / 8, sh = n == 1 ? 1 : n == 2 ? 2 : 3;
		const bool a16 = d->asz == 2, ld = d->op != 0xaa && d->op != 0xab, st = d->op <= 0xab;
		int sseg = d->ovr != XS_NONE ? d->ovr : XS_DS;
		if (ld) {
			if (a16)
				xe_uxth(b, R0, RG(XR_SI));
			else
				xe_mov(b, R0, RG(XR_SI));
			xg_ld(t, sseg, size);
		} else {
			int v = xg_rr(t, XR_AX, size, R0);
			if (v != R0)
				xe_mov(b, R0, v);
		}
		if (st) {
			if (a16)
				xe_uxth(b, R1, RG(XR_DI));
			else
				xe_mov(b, R1, RG(XR_DI));
			xg_st(t, XS_ES, size);
		} else
			xg_wr(t, XR_AX, size, R0);
		/* r3 = n - 2n * DF */
		xe_ldst(b, LS_LDR, R2, R12, XJ_OFF(flags));
		xe_ubfx(b, R2, R2, 10, 1);
		xe_movi(b, R3, n);
		xe_dpr(b, DP_SUB, false, R3, R3, R2, SH_LSL, sh);
		for (int k = 0; k < 2; k++) {
			int r = k ? XR_DI : XR_SI;
			if (k ? !st : !ld)
				continue;
			if (a16) {
				xe_dpr(b, DP_ADD, false, R2, RG(r), R3, SH_LSL, 0);
				xe_bfi(b, RG(r), R2, 0, 16);
			} else
				xe_dpr(b, DP_ADD, false, RG(r), RG(r), R3, SH_LSL, 0);
		}
		return false;
	}
	case 0x91 ... 0x97: {
		int r = d->op & 7;
		xe_mov(b, R0, RG(XR_AX));
		xg_wr(t, XR_AX, osz, RG(r));
		xg_wr(t, r, osz, R0);
		return false;
	}
	case 0x86: case 0x87:           /* XCHG with memory: the register last (a fault starts it again) */
		if (d->mem) {
			int size = d->op & 1 ? osz : 8;
			xg_eam(t, d, R0);
			xe_mov(b, R1, R0);
			xe_ldst(b, LS_STR, R1, R12, XJ_OFF(xj_tmp));
			xg_ld(t, d->seg, size);
			xe_ldst(b, LS_LDR, R1, R12, XJ_OFF(xj_tmp));
			xe_ldst(b, LS_STR, R0, R12, XJ_OFF(xj_tmp));
			int v = xg_rr(t, d->reg, size, R0);
			if (v != R0)
				xe_mov(b, R0, v);
			xg_st(t, d->seg, size);
			xe_ldst(b, LS_LDR, R0, R12, XJ_OFF(xj_tmp));
			xg_wr(t, d->reg, size, R0);
			return false;
		}
		{
		int size = d->op & 1 ? osz : 8;
		int a = xg_rr(t, d->reg, size, R0), c = xg_rr(t, d->rm, size, R1);
		if (a != R0) {
			xe_mov(b, R0, a);
			a = R0;
		}
		if (c != R1) {
			xe_mov(b, R1, c);
			c = R1;
		}
		xg_wr(t, d->reg, size, c);
		xg_wr(t, d->rm, size, a);
		return false;
	}
	case 0xd7: {            /* XLAT: AL = [DS:(E)BX + AL] */
		int seg = d->ovr != XS_NONE ? d->ovr : XS_DS;
		xe_uxtb(b, R0, RG(XR_AX));
		xe_dpr(b, DP_ADD, false, R0, R0, RG(XR_BX), SH_LSL, 0);
		t->eam = d->asz == 2 && !(t->mode & 4);         /* (the stub masks it) */
		if (d->asz == 2 && !t->eam)
			xe_uxth(b, R0, R0);
		xg_ld(t, seg, 8);
		xg_wr(t, XR_AX, 8, R0);
		return false;
	}
	case 0x98:
		if (osz == 16) {
			xe_sxtb(b, R0, RG(XR_AX));
			xg_wr(t, XR_AX, 16, R0);
		} else
			xe_sxth(b, RG(XR_AX), RG(XR_AX));
		return false;
	case 0x99:
		if (osz == 16) {
			xe_sbfx(b, R0, RG(XR_AX), 15, 1);
			xg_wr(t, XR_DX, 16, R0);
		} else
			xe_shi(b, false, RG(XR_DX), RG(XR_AX), SH_ASR, 31);
		return false;
	case 0x1b6: case 0x1b7: case 0x1be: case 0x1bf: {
		int ssz = d->op & 1 ? 16 : 8;
		bool sx = d->op >= 0x1be;
		int v;
		if (d->mem) {
			xg_eam(t, d, R0);
			xg_ld(t, d->seg, ssz);
			v = R0;
		} else
			v = xg_rr(t, d->rm, ssz, R0);
		if (ssz == 8)
			(sx ? xe_sxtb : xe_uxtb)(b, R0, v);
		else
			(sx ? xe_sxth : xe_uxth)(b, R0, v);
		xg_wr(t, d->reg, osz, R0);
		return false;
	}

	/* ---- the stack */
	case 0x50 ... 0x57:
		xe_mov(b, R0, RG(d->op & 7));
		xg_push(t, osz);
		return false;
	case 0x58 ... 0x5f:
		xg_pop(t, osz, 0);
		xg_wr(t, d->op & 7, osz, R0);
		return false;
	case 0x68: case 0x6a:
		xg_movimm(t, R0, d->op == 0x6a ? (uint32_t)(int8_t)d->imm : d->imm, d->op == 0x68);
		xg_push(t, osz);
		return false;
	case 0x06: case 0x0e: case 0x16: case 0x1e: case 0x1a0: case 0x1a8: {
		int seg = d->op == 0x1a0 ? XS_FS : d->op == 0x1a8 ? XS_GS : d->op >> 3;
		xe_ldst(b, LS_LDR, R0, R12, XJ_OFF(seg[seg].sel));
		xg_push(t, osz);
		return false;
	}
	case 0x07: case 0x1f: case 0x1a1: case 0x1a9: {         /* (real mode) */
		int seg = d->op == 0x1a1 ? XS_FS : d->op == 0x1a9 ? XS_GS : d->op >> 3;
		xg_pop(t, osz, 0);
		xg_rmseg(t, seg);
		return false;
	}
	case 0xc9: {            /* LEAVE: (E)SP = (E)BP, then POP (E)BP */
		const bool ss32 = t->mode & 2;
		if (ss32)
			xe_mov(b, R0, RG(XR_BP));
		else
			xe_uxth(b, R0, RG(XR_BP));
		xg_ld(t, XS_SS, osz);
		if (ss32)
			xe_dpi(b, DP_ADD, false, RG(XR_SP), RG(XR_BP), d->osz);
		else {
			xe_dpi(b, DP_ADD, false, R1, RG(XR_BP), d->osz);
			xe_bfi(b, RG(XR_SP), R1, 0, 16);
		}
		xg_wr(t, XR_BP, osz, R0);
		return false;
	}
	case 0xc8: {            /* ENTER n, 0 */
		const bool ss32 = t->mode & 2;
		xe_mov(b, R0, RG(XR_BP));
		xg_push(t, osz);
		/* (E)BP: the new (E)SP, as the stack's size masks it */
		if (ss32)
			xg_wr(t, XR_BP, osz, RG(XR_SP));
		else {
			xe_uxth(b, R0, RG(XR_SP));
			xg_wr(t, XR_BP, osz, R0);
		}
		if (d->imm) {
			if (ss32)
				xe_opi(b, DP_SUB, false, RG(XR_SP), RG(XR_SP), d->imm, R3);
			else {
				xe_opi(b, DP_SUB, false, R0, RG(XR_SP), d->imm, R3);
				xe_bfi(b, RG(XR_SP), R0, 0, 16);
			}
		}
		return false;
	}

	/* ---- flags */
	case 0xf8: case 0xf9: case 0xf5:        /* CLC STC CMC (C is NOT CF) */
		if (!(t->live & F_CF))
			return false;
		xe_mrs_apsr(b, R2);
		if (d->op == 0xf5)
			xe_dpi(b, DP_EOR, false, R2, R2, xe_modimm(1u << 29));
		else {
			xe_dpi(b, d->op == 0xf8 ? DP_ORR : DP_BIC, false, R2, R2, xe_modimm(1u << 29));
			t->cinv = true;
		}
		xe_msr_apsr(b, R2);
		return false;
	case 0xfc: case 0xfd:
		xe_ldst(b, LS_LDR, R0, R12, XJ_OFF(flags));
		xe_dpi(b, d->op == 0xfc ? DP_BIC : DP_ORR, false, R0, R0, xe_modimm(DF));
		xe_ldst(b, LS_STR, R0, R12, XJ_OFF(flags));
		return false;
	case 0x190 ... 0x19f: {         /* SETcc Eb */
		xj_canon(t);
		xe_movi(b, R0, 0);
		xe_it(b, xj_cc_arm[d->op & 15], 8);
		xe_dpi(b, DP_ORR, false, R0, PC, 1);
		if (d->mem) {
			xg_eam(t, d, R1);
			xg_st(t, d->seg, 8);
		} else
			xg_wr(t, d->rm, 8, R0);
		return false;
	}

	/* ---- transfers */
	case 0x70 ... 0x7f: case 0x180 ... 0x18f: {
		int cc = d->op & 15;
		uint32_t target = xj_target(d, t->eip, t->ipmask);
		xj_canon(t);
		if (xj_cc_arm[cc] < 0) {
			xg_pf_value(t);
			xg_two_way_cb(t, xe_fwd(b, cc == 0xa ? FWD_CBNZ : FWD_CBZ, R1), target, next);
		} else {
			uint16_t *tsite = b->p;
			xe_bcondw(b, xj_cc_arm[cc], tsite);
			xg_two_way(t, tsite, target, next);
		}
		return true;
	}
	case 0xe2: {            /* LOOP */
		uint32_t target = xj_target(d, t->eip, t->ipmask);
		xj_canon(t);
		if (d->asz == 2) {
			xe_dpi(b, DP_SUB, false, R0, RG(XR_CX), 1);
			xe_bfi(b, RG(XR_CX), R0, 0, 16);
			xe_shi(b, false, R0, R0, SH_LSL, 16);
			xg_two_way_cb(t, xe_fwd(b, FWD_CBNZ, R0), target, next);
		} else {
			xe_dpi(b, DP_SUB, false, RG(XR_CX), RG(XR_CX), 1);
			xg_two_way_cb(t, xe_fwd(b, FWD_CBNZ, RG(XR_CX)), target, next);
		}
		return true;
	}
	case 0xe3: {            /* JCXZ */
		uint32_t target = xj_target(d, t->eip, t->ipmask);
		xj_canon(t);
		if (d->asz == 2) {
			xe_shi(b, false, R0, RG(XR_CX), SH_LSL, 16);
			xg_two_way_cb(t, xe_fwd(b, FWD_CBZ, R0), target, next);
		} else
			xg_two_way_cb(t, xe_fwd(b, FWD_CBZ, RG(XR_CX)), target, next);
		return true;
	}
	case 0xe9: case 0xeb:
		xj_emit_link(t, xj_target(d, t->eip, t->ipmask));
		return true;
	case 0xe8:
		xe_movi(b, R0, next);
		xg_push(t, osz);
		xj_emit_link(t, xj_target(d, t->eip, t->ipmask));
		return true;
	case 0xc2: case 0xc3:
		xg_pop(t, osz, d->op == 0xc2 ? d->imm : 0);
		xe_ldst(b, LS_STR, R0, R12, XJ_OFF(next_ip));
		xj_emit_ind(t);
		return true;
	case 0xca: case 0xcb:           /* RETF (real mode) */
		xg_pop(t, 32, d->op == 0xca ? d->imm : 0);      /* (IP, CS above it) */
		xe_uxth(b, R1, R0);
		xe_ldst(b, LS_STR, R1, R12, XJ_OFF(next_ip));
		xe_shi(b, false, R0, R0, SH_LSR, 16);
		xg_rmseg(t, XS_CS);
		xj_emit_ind(t);
		return true;
	case 0x9a:                      /* CALL ptr16:16 (real mode) */
		xg_push_far(t, next);
		xg_movimm(t, R0, d->imm2, 2);
		xg_rmseg(t, XS_CS);
		xj_emit_link(t, d->imm & 0xffff);
		return true;
	case 0xea:                      /* JMP ptr16:16 (real mode) */
		xg_movimm(t, R0, d->imm2, 2);
		xg_rmseg(t, XS_CS);
		xj_emit_link(t, d->imm & 0xffff);
		return true;
	}
	/* (xj_native_ok and this switch disagree) */
	xj_emit_interp(t, d);
	return false;
}
