/*
 *  fb_api_ctx.cpp
 *  Created on: Apr 28, 2021
 *      Author: lion
 *
 *  POSIX fiber stacks.
 *
 *  A fiber stack is carved out of a private mapping so the layout is:
 *
 *      [ guard low ][ usable stack ][ guard high ]
 *
 *  The downward growing stack therefore ends on a PROT_NONE guard page instead
 *  of a heap chunk header.  The context handle and its descriptor live in a
 *  malloc block outside the stack mapping (see fbStack.cpp), so the stack no
 *  longer wastes a whole page on a few kilobytes of context state.
 *  EXLIB_STACK_ALLOC=malloc selects the legacy single-malloc layout (no guards)
 *  for experiments, EXLIB_STACK_GUARD overrides the guard size in bytes,
 *  EXLIB_STACK_ARENA enables shared-guard arenas, EXLIB_STACK_CACHE controls
 *  the default carved-mapping pool and EXLIB_STACK_RECLAIM controls madvise
 *  reclaim of parked stack pages.
 */

#ifndef _WIN32

#include <stdlib.h>

#include "fb_api.h"
#include "fbStack.h"
#include <ctx/ctx.h>

namespace exlib {

// Unit that keeps running on the stack it already has: only the context handle
// is allocated, the stack bounds come from stack_query_native() when captured.
void* convert_fiber(void* param)
{
    (void)param;
    return stack_alloc_converted(sizeof(ctx_ucontext_t));
}

void* create_fiber_named(size_t stacksize, fiber_func proc, void* param,
    const char* name, StackDescriptor* desc)
{
    StackDescriptor local;
    void* ctx;

    if (stack_use_legacy_malloc())
        ctx = stack_alloc_legacy_stack(stacksize, sizeof(ctx_ucontext_t), name, local);
    else {
        ctx = stack_alloc_carved_stack(stacksize, sizeof(ctx_ucontext_t), name, local);
        // Constrained environments (no address space for the mapping) still
        // run, without guard pages.
        if (!ctx)
            ctx = stack_alloc_legacy_stack(stacksize, sizeof(ctx_ucontext_t), name, local);
    }

    if (!ctx)
        return NULL;

    if (desc)
        *desc = local;

    ctx_ucontext_t* uc = (ctx_ucontext_t*)ctx;

    ctx_getcontext(uc);
    uc->uc_stack.ss_sp = (void*)local.stack_base;
    uc->uc_stack.ss_size = local.usable_size;
    uc->uc_stack.ss_flags = 0;
    uc->uc_link = NULL;

    ctx_makecontext(uc, (void (*)())proc, 1, param);

    return ctx;
}

void* create_fiber(size_t stacksize, fiber_func proc, void* param)
{
    return create_fiber_named(stacksize, proc, param, NULL, NULL);
}

void switch_fiber(void* from, void* to)
{
    stack_reclaim_suspended(from);
    stack_reclaim_resume(to);
#if defined(__APPLE__) && defined(__x86_64__)
    // Keep the thread's stack bounds in sync with the stack being resumed, as
    // late as possible: the context switch itself uses only a tiny frame.
    stack_switch_thread_bounds(to);
#endif
    ctx_swapcontext((ctx_ucontext_t*)from, (ctx_ucontext_t*)to);
}

void delete_fiber(void* fiber)
{
    stack_delete_fiber(fiber);
}

void release_converted_fiber(void* fiber)
{
    delete_fiber(fiber);
}
}
#endif
