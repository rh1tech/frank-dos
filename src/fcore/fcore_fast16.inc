/*
 * fcore's fast handlers for 16-bit code (included in fc_run's loop): the
 * instructions real-mode programs run most, as they are without a 66h, 67h
 * or REP prefix (only the 16-bit table, tab16, has them). Each ends with the
 * next instruction's dispatch (F16_NEXT), not a jump back to the loop. The
 * E operand is a pointer: to a register, or into host memory when the
 * access is direct; memory that isn't (VGA, a TLB miss, a fault to come)
 * goes to the general handler, which starts the instruction again from its
 * first byte (f16_gen). The flags are the general handlers' (FC_ALU).
 */

/* the next instruction, from p: here, or the loop's head when it leaves the
 * window or the slice */
#define F16_NEXT do {                                                           \
	pc = p;                                                                 \
	if (unlikely((uintptr_t)(pc - plo) > span) || unlikely(left <= 0))      \
		goto top;                                                       \
	left--;                                                                 \
	ovr = -1;                                                               \
	b = *p++;                                                               \
	goto *tab16[b];                                                         \
} while (0)

/* a taken branch: p to its target (hot: translated code, FC_HOTCHK) */
#define F16_BR(a) do {                                                          \
	p = (const u8 *)(a);                                                    \
	pc = p;                                                                 \
	FC_HOTCHK(p);                                                           \
} while (0)

#define F16_R8P(i) ((u8 *)&cpu->gprx[(i) & 3] + ((i) >> 2))
#define F16_R16P(i) ((u8 *)&cpu->gprx[i].r16)
#define F16_REG (*p >> 3 & 7)

/* the E operand of the ModRM at p as a pointer (N bytes, WR: written) */
#define F16_E(ep, N, WR) do {                                                   \
	u8 _m = *p++;                                                           \
	if (_m >= 0xc0)                                                         \
		ep = (N) == 1 ? F16_R8P(_m & 7) : F16_R16P(_m & 7);             \
	else {                                                                  \
		uword _off;                                                     \
		int _sg;                                                        \
		p = fc_ea16(cpu, p, _m, &_off, &_sg);                           \
		if (ovr >= 0)                                                   \
			_sg = ovr;                                              \
		ep = (w.segok >> _sg & 1) ?                                     \
			fc_host(cpu, &w, cpu->seg[_sg].base + _off, N, WR) : NULL; \
		if (unlikely(!ep))                                              \
			goto f16_gen;                                           \
	}                                                                       \
} while (0)

	f16_gen:
		/* (the general handler, from the instruction's first byte) */
		p = pc;
		ovr = -1;
		b = *p++;
		goto *tab[b];

	/* ---- segment prefixes */
	f16_es: ovr = SEG_ES; b = *p++; goto *tab16[b];
	f16_cs: ovr = SEG_CS; b = *p++; goto *tab16[b];
	f16_ss: ovr = SEG_SS; b = *p++; goto *tab16[b];
	f16_ds: ovr = SEG_DS; b = *p++; goto *tab16[b];

	/* ---- the ALU */
#define F16_ALU_OPS(OP)                                                         \
	f16_alu##OP##_0: {      /* Eb, Gb */                                    \
		u8 *rp = F16_R8P(F16_REG), *ep;                                 \
		F16_E(ep, 1, (OP) != 7);                                        \
		uword r = FC_ALU(8, OP, *ep, *rp);                              \
		if ((OP) != 7) *ep = r;                                         \
		F16_NEXT;                                                       \
	}                                                                       \
	f16_alu##OP##_1: {      /* Ew, Gw */                                    \
		u8 *rp = F16_R16P(F16_REG), *ep;                                \
		F16_E(ep, 2, (OP) != 7);                                        \
		uword r = FC_ALU(16, OP, *(fc_u16u *)ep, *(u16 *)rp);           \
		if ((OP) != 7) *(fc_u16u *)ep = r;                              \
		F16_NEXT;                                                       \
	}                                                                       \
	f16_alu##OP##_2: {      /* Gb, Eb */                                    \
		u8 *rp = F16_R8P(F16_REG), *ep;                                 \
		F16_E(ep, 1, false);                                            \
		uword r = FC_ALU(8, OP, *rp, *ep);                              \
		if ((OP) != 7) *rp = r;                                         \
		F16_NEXT;                                                       \
	}                                                                       \
	f16_alu##OP##_3: {      /* Gw, Ew */                                    \
		u8 *rp = F16_R16P(F16_REG), *ep;                                \
		F16_E(ep, 2, false);                                            \
		uword r = FC_ALU(16, OP, *(u16 *)rp, *(fc_u16u *)ep);           \
		if ((OP) != 7) *(u16 *)rp = r;                                  \
		F16_NEXT;                                                       \
	}                                                                       \
	f16_alu##OP##_4: {      /* AL, Ib */                                    \
		uword r = FC_ALU(8, OP, R8(0), *p);                             \
		p++;                                                            \
		if ((OP) != 7) R8(0) = r;                                       \
		F16_NEXT;                                                       \
	}                                                                       \
	f16_alu##OP##_5: {      /* AX, Iw */                                    \
		uword r = FC_ALU(16, OP, R16(0), *(const fc_u16u *)p);          \
		p += 2;                                                         \
		if ((OP) != 7) R16(0) = r;                                      \
		F16_NEXT;                                                       \
	}
	F16_ALU_OPS(0) F16_ALU_OPS(1) F16_ALU_OPS(2) F16_ALU_OPS(3)
	F16_ALU_OPS(4) F16_ALU_OPS(5) F16_ALU_OPS(6) F16_ALU_OPS(7)
#undef F16_ALU_OPS

	/* group 1: Eb, Ib / Ew, Iw / Ew, Ib sign-extended */
	f16_grp1b: {
		int op = F16_REG;
		u8 *ep;
		F16_E(ep, 1, op != 7);
		uword imm = *p++, r;
		switch (op) {
		case 0: r = FC_ALU(8, 0, *ep, imm); break;
		case 1: r = FC_ALU(8, 1, *ep, imm); break;
		case 2: r = FC_ALU(8, 2, *ep, imm); break;
		case 3: r = FC_ALU(8, 3, *ep, imm); break;
		case 4: r = FC_ALU(8, 4, *ep, imm); break;
		case 5: r = FC_ALU(8, 5, *ep, imm); break;
		case 6: r = FC_ALU(8, 6, *ep, imm); break;
		default: FC_ALU(8, 7, *ep, imm); F16_NEXT;
		}
		*ep = r;
		F16_NEXT;
	}
#define F16_GRP1W(IMM)                                                          \
		int op = F16_REG;                                               \
		u8 *ep;                                                         \
		F16_E(ep, 2, op != 7);                                          \
		uword imm = IMM, x = *(fc_u16u *)ep, r;                         \
		switch (op) {                                                   \
		case 0: r = FC_ALU(16, 0, x, imm); break;                       \
		case 1: r = FC_ALU(16, 1, x, imm); break;                       \
		case 2: r = FC_ALU(16, 2, x, imm); break;                       \
		case 3: r = FC_ALU(16, 3, x, imm); break;                       \
		case 4: r = FC_ALU(16, 4, x, imm); break;                       \
		case 5: r = FC_ALU(16, 5, x, imm); break;                       \
		case 6: r = FC_ALU(16, 6, x, imm); break;                       \
		default: FC_ALU(16, 7, x, imm); F16_NEXT;                       \
		}                                                               \
		*(fc_u16u *)ep = r;                                             \
		F16_NEXT;
	f16_grp1w: { F16_GRP1W(({ uword _v = *(const fc_u16u *)p; p += 2; _v; })) }
	f16_grp1s: { F16_GRP1W((uword)(sword)(s8)*p++) }
#undef F16_GRP1W

	f16_testb: {
		u8 *rp = F16_R8P(F16_REG), *ep;
		F16_E(ep, 1, false);
		FC_ALU(8, 4, *ep, *rp);
		F16_NEXT;
	}
	f16_testw: {
		u8 *rp = F16_R16P(F16_REG), *ep;
		F16_E(ep, 2, false);
		FC_ALU(16, 4, *(fc_u16u *)ep, *(u16 *)rp);
		F16_NEXT;
	}

	/* ---- INC DEC (16 bits) */
	f16_inc:
		R16(b & 7) = FC_INCDEC(16, R16(b & 7), false);
		F16_NEXT;
	f16_dec:
		R16(b & 7) = FC_INCDEC(16, R16(b & 7), true);
		F16_NEXT;

	/* ---- moves */
	f16_mov88: {
		u8 *rp = F16_R8P(F16_REG), *ep;
		F16_E(ep, 1, true);
		*ep = *rp;
		F16_NEXT;
	}
	f16_mov89: {
		u8 *rp = F16_R16P(F16_REG), *ep;
		F16_E(ep, 2, true);
		*(fc_u16u *)ep = *(u16 *)rp;
		F16_NEXT;
	}
	f16_mov8a: {
		u8 *rp = F16_R8P(F16_REG), *ep;
		F16_E(ep, 1, false);
		*rp = *ep;
		F16_NEXT;
	}
	f16_mov8b: {
		u8 *rp = F16_R16P(F16_REG), *ep;
		F16_E(ep, 2, false);
		*(u16 *)rp = *(fc_u16u *)ep;
		F16_NEXT;
	}
	f16_movr8:
		R8(b & 7) = *p++;
		F16_NEXT;
	f16_movr16:
		R16(b & 7) = *(const fc_u16u *)p;
		p += 2;
		F16_NEXT;
	f16_lea: {
		u8 m = *p++;
		if (m >= 0xc0)
			goto f16_gen;
		uword off;
		int sg;
		p = fc_ea16(cpu, p, m, &off, &sg);
		R16(m >> 3 & 7) = off;
		F16_NEXT;
	}

	/* ---- the stack */
#define F16_SP(d) ((R32(4) + (d)) & spm)
#define F16_STACK(hp, at, N, WR) do {                                           \
	hp = (w.segok >> SEG_SS & 1) ?                                          \
		fc_host(cpu, &w, cpu->seg[SEG_SS].base + (at), N, WR) : NULL;   \
	if (unlikely(!hp))                                                      \
		goto f16_gen;                                                   \
} while (0)
	f16_push: {
		u8 *hp;
		F16_STACK(hp, F16_SP(-2), 2, true);
		*(fc_u16u *)hp = R16(b & 7);
		R32(4) = (R32(4) & ~spm) | F16_SP(-2);
		F16_NEXT;
	}
	f16_pop: {
		u8 *hp;
		F16_STACK(hp, F16_SP(0), 2, false);
		uword v = *(fc_u16u *)hp;
		R32(4) = (R32(4) & ~spm) | F16_SP(2);
		R16(b & 7) = v;
		F16_NEXT;
	}

	/* ---- transfers */
	f16_jcc: {
		s8 d = *p++;
		if (fc_cond(cpu, b & 15))
			F16_BR(fb + (((uword)((uintptr_t)p - fb) + d) & 0xffff));
		F16_NEXT;
	}
	f16_jmp8: {
		s8 d = *p++;
		F16_BR(fb + (((uword)((uintptr_t)p - fb) + d) & 0xffff));
		F16_NEXT;
	}
	f16_jmp16: {
		uword d = *(const fc_u16u *)p;
		p += 2;
		F16_BR(fb + (((uword)((uintptr_t)p - fb) + d) & 0xffff));
		F16_NEXT;
	}
	f16_call: {
		uword d = *(const fc_u16u *)p;
		u8 *hp;
		F16_STACK(hp, F16_SP(-2), 2, true);
		p += 2;
		uword nip = (uword)((uintptr_t)p - fb);
		*(fc_u16u *)hp = nip;
		R32(4) = (R32(4) & ~spm) | F16_SP(-2);
		F16_BR(fb + ((nip + d) & 0xffff));
		F16_NEXT;
	}
	f16_ret: {
		u8 *hp;
		F16_STACK(hp, F16_SP(0), 2, false);
		uword v = *(fc_u16u *)hp;
		R32(4) = (R32(4) & ~spm) | F16_SP(2);
		F16_BR(fb + v);
		F16_NEXT;
	}
	f16_loop: {
		s8 d = *p++;
		if (--R16(1))
			F16_BR(fb + (((uword)((uintptr_t)p - fb) + d) & 0xffff));
		F16_NEXT;
	}
#undef F16_SP
#undef F16_STACK
#undef F16_NEXT
#undef F16_BR
#undef F16_R8P
#undef F16_R16P
#undef F16_REG
#undef F16_E
