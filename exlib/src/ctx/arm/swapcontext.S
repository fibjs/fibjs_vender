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

ALIAS(swapcontext, ctx_swapcontext)
ALIAS(__swapcontext, ctx_swapcontext)

FUNC(ctx_swapcontext)
	/* copy all of the current registers into the ucontext structure */
	add	r2, r0, #REG_OFFSET(0)
	stmia	r2, {r0-r12}
	str	r13, [r0,#REG_OFFSET(13)]
	str	r14, [r0,#REG_OFFSET(15)]

	/* if vfp in use, save and restore d8-d15 and FPSCR */
	.fpu	vfp
	add	r2, r0, #VFP_D8_OFFSET
	vstmia	r2, {d8-d15}
	vmrs	r2, fpscr
	str	r2, [r0, #FPSCR_OFFSET]

	/* swapcontext returns 0 when this context is resumed */
	mov	r2, #0
	str	r2, [r0, #REG_OFFSET(0)]

	add	r14, r1, #VFP_D8_OFFSET
	vldmia	r14, {d8-d15}
	ldr	r2, [r1, #FPSCR_OFFSET]
	vmsr	fpscr, r2
	.fpu	softvfp

	/* load new registers from the second ucontext structure */
	add	r14, r1, #REG_OFFSET(0)
	ldmia	r14, {r0-r12}
	ldr	r13, [r14, #52]
	add	r14, r14, #56
	ldmia	r14, {r14, pc}
END(ctx_swapcontext)
