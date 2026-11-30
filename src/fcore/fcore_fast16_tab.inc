/* fcore's 16-bit fast handlers in its 16-bit table (fc_run, once; the
 * handlers: fcore_fast16.inc) */
#define FA(OP) tab16[(OP) * 8 + 0] = &&f16_alu##OP##_0; tab16[(OP) * 8 + 1] = &&f16_alu##OP##_1; \
	tab16[(OP) * 8 + 2] = &&f16_alu##OP##_2; tab16[(OP) * 8 + 3] = &&f16_alu##OP##_3; \
	tab16[(OP) * 8 + 4] = &&f16_alu##OP##_4; tab16[(OP) * 8 + 5] = &&f16_alu##OP##_5;
			FA(0) FA(1) FA(2) FA(3) FA(4) FA(5) FA(6) FA(7)
#undef FA
			tab16[0x26] = &&f16_es; tab16[0x2e] = &&f16_cs;
			tab16[0x36] = &&f16_ss; tab16[0x3e] = &&f16_ds;
			for (int k = 0x40; k < 0x48; k++) tab16[k] = &&f16_inc;
			for (int k = 0x48; k < 0x50; k++) tab16[k] = &&f16_dec;
			for (int k = 0x50; k < 0x58; k++) tab16[k] = &&f16_push;
			for (int k = 0x58; k < 0x60; k++) tab16[k] = &&f16_pop;
			for (int k = 0x70; k < 0x80; k++) tab16[k] = &&f16_jcc;
			tab16[0x80] = tab16[0x82] = &&f16_grp1b;
			tab16[0x81] = &&f16_grp1w;
			tab16[0x83] = &&f16_grp1s;
			tab16[0x84] = &&f16_testb; tab16[0x85] = &&f16_testw;
			tab16[0x88] = &&f16_mov88; tab16[0x89] = &&f16_mov89;
			tab16[0x8a] = &&f16_mov8a; tab16[0x8b] = &&f16_mov8b;
			tab16[0x8d] = &&f16_lea;
			for (int k = 0xb0; k < 0xb8; k++) tab16[k] = &&f16_movr8;
			for (int k = 0xb8; k < 0xc0; k++) tab16[k] = &&f16_movr16;
			tab16[0xc3] = &&f16_ret;
			tab16[0xe8] = &&f16_call;
			tab16[0xe9] = &&f16_jmp16;
			tab16[0xeb] = &&f16_jmp8;
			tab16[0xe2] = &&f16_loop;
