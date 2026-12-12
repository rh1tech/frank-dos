/*
 * frank-dos — xjit: what translated code takes for granted on the board,
 * for blocks made elsewhere (.FRK sidecars, src/xjit/xj_frk.inc): the
 * offsets of the CPU's fields it reads (the M33's 32-bit CPUI386; the
 * host's differs, xjit.inc's xj_board_off maps it).
 *
 * The CPU's fields below `fpu` are at the same offsets everywhere; those
 * in seg[] at XJB_SEG on; xj_budget and the xj_* fields after it at
 * XJB_XJ on. A change to CPUI386 that moves them fails the board build
 * here: change these, and FRK_ABI in xj_frk.inc.
 */
#ifndef XJ_ABI_H
#define XJ_ABI_H

#define XJB_SEG 68
#define XJB_XJ  460

#if UINTPTR_MAX == 0xffffffffu
_Static_assert(offsetof(CPUI386, seg) == XJB_SEG, "xj_abi.h: CPUI386's seg moved");
_Static_assert(offsetof(CPUI386, xj_budget) == XJB_XJ, "xj_abi.h: CPUI386's xj_budget moved");
#endif

#endif
