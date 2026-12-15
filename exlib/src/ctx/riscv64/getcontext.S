/*
 * Copyright (c) 2020 Ariadne Conill <ariadne@dereferenced.org>
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * This software is provided 'as is' and without any warranty, express or
 * implied.  In no event shall the authors be liable for any damages arising
 * from the use of this software.
 */

#include "defs.h"

ALIAS(getcontext, ctx_getcontext)
ALIAS(__getcontext, ctx_getcontext)

FUNC(ctx_getcontext)
	sd ra, REG_OFFSET(REG_PC)(a0)
	sd ra, REG_OFFSET(REG_RA)(a0)
	sd sp, REG_OFFSET(REG_SP)(a0)

	/* first saved register block */
	sd s0, REG_OFFSET(REG_S0)(a0)
	sd s1, REG_OFFSET(REG_S1)(a0)

	/* return register block */
	sd zero, REG_OFFSET(REG_A0)(a0)
	sd a1, REG_OFFSET(REG_A1)(a0)

	/* second saved register block */
	sd s2, REG_OFFSET(REG_S2)(a0)
	sd s3, REG_OFFSET(REG_S3)(a0)
	sd s4, REG_OFFSET(REG_S4)(a0)
	sd s5, REG_OFFSET(REG_S5)(a0)
	sd s6, REG_OFFSET(REG_S6)(a0)
	sd s7, REG_OFFSET(REG_S7)(a0)
	sd s8, REG_OFFSET(REG_S8)(a0)
	sd s9, REG_OFFSET(REG_S9)(a0)
	sd s10, REG_OFFSET(REG_S10)(a0)
	sd s11, REG_OFFSET(REG_S11)(a0)

	/* save callee-saved FP registers and fcsr */
	fsd fs0, FP_REG_OFFSET(8)(a0)
	fsd fs1, FP_REG_OFFSET(9)(a0)
	fsd fs2, FP_REG_OFFSET(18)(a0)
	fsd fs3, FP_REG_OFFSET(19)(a0)
	fsd fs4, FP_REG_OFFSET(20)(a0)
	fsd fs5, FP_REG_OFFSET(21)(a0)
	fsd fs6, FP_REG_OFFSET(22)(a0)
	fsd fs7, FP_REG_OFFSET(23)(a0)
	fsd fs8, FP_REG_OFFSET(24)(a0)
	fsd fs9, FP_REG_OFFSET(25)(a0)
	fsd fs10, FP_REG_OFFSET(26)(a0)
	fsd fs11, FP_REG_OFFSET(27)(a0)
	frcsr t0
	sw t0, MCONTEXT_FCSR(a0)

	/* done saving, return 0 */
	mv a0, zero
	ret
END(ctx_getcontext)
