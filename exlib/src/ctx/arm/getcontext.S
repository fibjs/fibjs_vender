/*
 * Copyright (c) 2018, 2020 Ariadne Conill <ariadne@dereferenced.org>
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
	/* copy all of the current registers into the ucontext structure */
	add	r1, r0, #REG_OFFSET(4)
	stmia	r1, {r4-r12}
	str	r13, [r0, #REG_OFFSET(13)]
	str	r14, [r0, #REG_OFFSET(15)]

	/* if vfp detected, save d8-d15 */
	.fpu	vfp
	add	r1, r0, #VFP_D8_OFFSET
	vstmia	r1, {d8-d15}
	vmrs	r2, fpscr
	str	r2, [r0, #FPSCR_OFFSET]
	.fpu	softvfp

	/* getcontext returns 0, and a resumed context starts with r0 = 0 */
	mov	r2, #0
	str	r2, [r0, #REG_OFFSET(0)]

	/* return 0 */
	mov	r0, #0
	mov	pc, lr
END(ctx_getcontext)
