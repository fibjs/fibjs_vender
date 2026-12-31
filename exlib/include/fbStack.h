/*
 *  fbStack.h
 *  Created on: Sep 20, 2026
 *
 *  Copyright (c) 2026 by Leo Hoo
 *  lion@9465.net
 *
 *  Stack ownership model for exlib execution units.
 *
 *  Every execution unit (native thread, fiber, dedicated-service thread) can
 *  describe its stack through a StackDescriptor.  The descriptor is the single
 *  source of truth for:
 *
 *    - guard page layout, so an overflow faults at the overflowing store
 *      instead of silently corrupting the heap,
 *    - per-fiber stack limits, so upper layers (V8, N-API) can synchronize
 *      their own stack checks when they switch execution units,
 *    - diagnostics (stack usage, switch trace, guard hit report).
 *
 *  Fiber stacks on POSIX are carved out of a private mapping:
 *
 *      [ guard low ][ usable stack ][ guard high ]
 *
 *  so a downward overflow hits the guard page instead of the control block.
 *  The context handle and its bookkeeping live in a malloc block outside the
 *  stack mapping, so a carved stack no longer pays for a dedicated page just
 *  to hold a few kilobytes of context state.
 *  stack_alloc_carved_stack()/stack_delete_fiber() are implemented per platform
 *  (fb_api_posix.cpp / fb_api_win.cpp); the shared bookkeeping lives in
 *  fbStack.cpp.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace exlib {

struct StackDescriptor {
    enum class Kind {
        kUnknown = 0,
        // Stack owned by an OS thread, allocated by the OS.
        kNativeThread,
        // Fiber stack carved out of a private mapping with guard pages.
        kFiberMmap,
        // Fiber stack allocated by the OS (Windows fibers keep their own
        // stack with an OS guard page).
        kFiberWin32,
        // Fiber stack allocated as a single malloc block (legacy layout).
        kFiberMallocLegacy,
        // The ucontext wrapper of a unit that keeps using the stack it was
        // already running on (Service::main, converted native threads).
        kBorrowedNativeStack
    };

    // Lowest address of the writable stack area (the stack grows down to it).
    uintptr_t stack_base = 0;
    // Address below which the stack must not grow (== stack_base; kept as its
    // own field for upper layers that want a single "limit" value).
    uintptr_t stack_limit = 0;
    // Highest address of the writable stack area (one past the top): the
    // address the unit starts running at.
    uintptr_t stack_start = 0;
    // Whole reserved range of the stack allocation (guard pages and usable
    // stack); the context lives outside it, except in the legacy malloc layout
    // where both share one allocation.
    size_t reserved_size = 0;
    // Writable stack bytes between the guard pages.
    size_t usable_size = 0;
    // Guard (PROT_NONE / PAGE_NOACCESS) bytes below and above the stack.
    size_t guard_low_size = 0;
    size_t guard_high_size = 0;
    Kind kind = Kind::kUnknown;
    // Process-unique id of the owning execution unit.
    uint64_t stack_id = 0;
    // Debug label, borrowed (fiber name / thread name): must outlive the stack.
    const char* debug_name = nullptr;
    // Where the context/control block of the unit lives (outside the stack).
    void* control_block = nullptr;

    bool valid() const
    {
        return stack_base != 0 && usable_size != 0;
    }

    bool contains(uintptr_t addr) const
    {
        return valid() && addr >= stack_base && addr < stack_base + usable_size;
    }

    bool in_guard(uintptr_t addr) const
    {
        if (!valid())
            return false;
        if (guard_low_size && addr >= stack_base - guard_low_size && addr < stack_base)
            return true;
        return guard_high_size
            && addr >= stack_base + usable_size
            && addr < stack_base + usable_size + guard_high_size;
    }
};

// ---- layout of a carved stack ------------------------------------------
struct StackLayout {
    size_t guard_low_size;  // page rounded
    size_t stack_size;      // page rounded usable stack
    size_t guard_high_size; // page rounded
    size_t stack_offset;    // offset of stack_base in the mapping (== guard_low_size)
    size_t total_size;      // whole mapping
};

// Compute the layout for a standalone carved stack of `stacksize` usable
// bytes.  Honors EXLIB_STACK_GUARD.
bool stack_layout_for(size_t stacksize, StackLayout& out);

// ---- context/stack allocation (POSIX) ----------------------------------
// The ucontext handle and its descriptor live in one malloc block outside the
// stack mapping; these helpers fill `desc` and register it.  The returned
// pointer is the ucontext handle (the `ctx_bytes` area inside the block).
#ifndef _WIN32
void* stack_alloc_converted(size_t ctx_bytes);
void* stack_alloc_legacy_stack(size_t stacksize, size_t ctx_bytes,
    const char* name, StackDescriptor& desc);
void* stack_alloc_carved_stack(size_t stacksize, size_t ctx_bytes,
    const char* name, StackDescriptor& desc);
#endif

// Descriptor of a carved fiber context, or NULL.
const StackDescriptor* stack_desc_of(void* ctx);

// Base address of the stack mapping that holds the given stack context, or
// NULL for contexts that do not own a carved stack.
void* stack_carve_mapping(void* ctx);

// ---- platform helpers --------------------------------------------------
size_t stack_page_size();
size_t stack_guard_size();      // EXLIB_STACK_GUARD, default one page
bool stack_use_legacy_malloc(); // EXLIB_STACK_ALLOC=malloc
uintptr_t stack_pointer_now();  // stack pointer of the calling frame
bool stack_query_native(StackDescriptor& desc); // native stack of this thread
// Attach stack bounds to a context whose descriptor was not known at creation
// (the converted native stack used as a service main context).
void stack_set_context_desc(void* ctx, const StackDescriptor& desc);
// Publish the bounds of the context about to run in the per-thread slots the
// platform's stack probe helpers (Darwin x86_64 ___chkstk_darwin) and stack
// query read.  No-op where the platform has no such mechanism.
void stack_switch_thread_bounds(void* ctx);
void stack_register(const StackDescriptor& desc);
void stack_unregister(void* control_block);
// Reclaim the dead part of the current fiber stack below SP before it is
// switched out (POSIX madvise; controlled by EXLIB_STACK_RECLAIM).
void stack_reclaim_suspended(void* ctx);
// Re-arm pages previously marked reusable before the fiber resumes (Darwin
// MADV_FREE_REUSE); a no-op on platforms with immediate MADV_DONTNEED.
void stack_reclaim_resume(void* ctx);
uint64_t stack_next_id();

// Release a fiber context: carved/arena stacks are returned to their mapping
// owner, legacy and converted contexts are freed.
void stack_delete_fiber(void* ctx);

// ---- registry queries (diagnostics only) -------------------------------
bool stack_lookup(uintptr_t addr, StackDescriptor& out);
bool stack_describe(uintptr_t addr, char* buf, size_t len);
// Number of live descriptors; used by tests to prove that a torn down unit
// releases its entry instead of leaving a stale range behind.
size_t stack_registry_size();

// ---- fiber switch trace (debug facility) -------------------------------
// Enabled with EXLIB_STACK_TRACE=1.
struct StackTraceEntry {
    uint64_t seq;
    uint64_t stack_id;
    uintptr_t sp;
    uint64_t ts_us;
    const char* name;
};

size_t stack_trace_capacity();
size_t stack_trace_snapshot(StackTraceEntry* out, size_t max);
void stack_trace_record(uint64_t stack_id, uintptr_t sp, const char* name);

// ---- guard hit reporting -----------------------------------------------
// With EXLIB_STACK_GUARD_REPORT=1 a SIGSEGV/SIGBUS handler is installed that
// reports which stack/guard was hit and re-raises the signal.
bool stack_guard_report_enabled();
void stack_install_guard_reporter();

} // namespace exlib
