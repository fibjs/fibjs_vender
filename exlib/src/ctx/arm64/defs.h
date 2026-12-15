#pragma once

#define REG_SZ (8)
#define MCONTEXT_GREGS (184)

#define R0_OFFSET REG_OFFSET(0)

#define SP_OFFSET 440
#define PC_OFFSET 448
#define PSTATE_OFFSET 456
#define FPSIMD_CONTEXT_OFFSET 472
/* Saved in the tail of mcontext.__reserved, after the q8-q15 block (272 bytes). */
#define FPCR_OFFSET (FPSIMD_CONTEXT_OFFSET + 272)
#define FPSR_OFFSET (FPCR_OFFSET + 8)

#ifndef FPSIMD_MAGIC
#define FPSIMD_MAGIC 0x46508001
#endif

#ifndef ESR_MAGIC
#define ESR_MAGIC 0x45535201
#endif

#define FETCH_LINKPTR(dest) \
    asm("mov	%0, x19"       \
        : "=r"((dest)))

#include "common-defs.h"
