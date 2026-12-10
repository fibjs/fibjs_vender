#pragma once

#include <ucontext.h>

typedef ucontext_t ctx_ucontext_t;

/*
 * glibc's ppc64 setcontext() restores the Altivec/VSX register file only when
 * the VRSAVE word saved in the context is non-zero; a saved VRSAVE of zero
 * makes it skip the v0-v31 restore entirely (setcontext.S tests the saved
 * word and branches over every lvx).  ELFv2 made v20-v31 unconditionally
 * non-volatile and compilers stopped maintaining VRSAVE, so it is zero in
 * practice: every swapcontext() silently drops the vector registers,
 * including the callee-saved v20-v31 a compiler legitimately keeps live
 * across calls.  A fiber resumed on another stack then observes whatever
 * vector values the fiber that ran in between left behind - which is how a
 * 16-byte constant store compiled as stxvd2x vs63 wrote stale registers into
 * unrelated memory on ppc64.
 *
 * Mark the whole vector file live before a context is captured, so
 * getcontext() stores a non-zero VRSAVE (the vector state itself is already
 * saved whenever the CPU has Altivec) and setcontext() therefore restores
 * it.  Capturing is the only place the flag matters; setcontext() reinstates
 * the saved value.
 */
static inline void ctx_ppc_vrsave_all(void)
{
    unsigned long all = 0xffffffffUL;

    __asm__ __volatile__("mtspr 256,%0" : : "r"(all) : "memory");
}

#define ctx_getcontext(ctx) (ctx_ppc_vrsave_all(), getcontext(ctx))
#define ctx_makecontext makecontext
#define ctx_setcontext setcontext
#define ctx_swapcontext(from, to) \
    (ctx_ppc_vrsave_all(), swapcontext((from), (to)))
