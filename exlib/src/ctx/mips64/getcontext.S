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

LOCALSZ = 1

#include "defs.h"

ALIAS(getcontext, ctx_getcontext)
ALIAS(__getcontext, ctx_getcontext)

FUNC(ctx_getcontext)
	/* copy $gp, $sp, $fp to temporary registers so we don't clobber them */
	move	$a2, $gp
	move	$a3, $sp
	move	$a4, $fp

	PUSH_FRAME(ctx_getcontext)

	/* set registers */
	sd	$s0, REG_OFFSET(16)($a0)
	sd	$s1, REG_OFFSET(17)($a0)
	sd	$s2, REG_OFFSET(18)($a0)
	sd	$s3, REG_OFFSET(19)($a0)
	sd	$s4, REG_OFFSET(20)($a0)
	sd	$s5, REG_OFFSET(21)($a0)
	sd	$s6, REG_OFFSET(22)($a0)
	sd	$s7, REG_OFFSET(23)($a0)

	sd	$a2, REG_OFFSET(28)($a0)
	sd	$a3, REG_OFFSET(29)($a0)
	sd	$a4, REG_OFFSET(30)($a0)
	sd	$ra, REG_OFFSET(31)($a0)
	sd	$ra, (MCONTEXT_PC)($a0)

	/* The FP registers f24-f31 are callee-saved in the N64 ABI. */
	cfc1	$t0, $31
	sw	$t0, (MCONTEXT_FPC_CSR)($a0)
	sdc1	$f24, FP_REG_OFFSET(24)($a0)
	sdc1	$f25, FP_REG_OFFSET(25)($a0)
	sdc1	$f26, FP_REG_OFFSET(26)($a0)
	sdc1	$f27, FP_REG_OFFSET(27)($a0)
	sdc1	$f28, FP_REG_OFFSET(28)($a0)
	sdc1	$f29, FP_REG_OFFSET(29)($a0)
	sdc1	$f30, FP_REG_OFFSET(30)($a0)
	sdc1	$f31, FP_REG_OFFSET(31)($a0)

	POP_FRAME(ctx_getcontext)

	move	$v0, $zero
	jr	$ra
END(ctx_getcontext)
