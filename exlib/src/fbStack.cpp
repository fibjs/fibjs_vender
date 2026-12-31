/*
 *  fbStack.cpp
 *  Created on: Sep 20, 2026
 *
 *  Copyright (c) 2026 by Leo Hoo
 *  lion@9465.net
 *
 *  Shared stack bookkeeping for exlib: layout, context bookkeeping, registry,
 *  diagnostics (switch trace, guard hit report) and native stack query.
 *
 *  The per-platform allocation itself lives in fb_api_posix.cpp /
 *  fb_api_win.cpp; everything here is platform neutral apart from the few
 *  #ifdef'ed system queries.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#else
#include <windows.h>
#endif

#include <vector>
#include <atomic>

#include "osconfig.h"
#include "utils.h"
#include "fiber.h"
#include "fbStack.h"

namespace exlib {

// Bookkeeping header allocated in front of every context handle (POSIX).  It
// lives in the same malloc block as the ucontext, outside the stack mapping.
#define EXLIB_CTX_MAGIC 0x4354584Du /* 'CTXM' */

enum CtxKind : uint32_t {
    kCtxConverted = 1,
    kCtxLegacy,
    kCtxCarved,
    kCtxArena,
};

struct FiberCtx {
    uint32_t magic;
    uint32_t kind;
    StackDescriptor desc;
    uintptr_t mapping_base;
    size_t mapping_size;
    void* arena;
    uint32_t arena_slot;
    uintptr_t min_sp; // lowest SP seen since the last reclaim (POSIX)
    uint32_t reclaim_countdown; // switches until the next full stack scan
    uintptr_t reclaimed_lo; // range marked reusable on Darwin, awaiting MADV_FREE_REUSE
    uintptr_t reclaimed_hi;
};

#ifndef _WIN32
static void stack_arena_release_slot(FiberCtx* hdr);
static bool stack_cache_put(uintptr_t mapping_base, size_t mapping_size,
    const StackDescriptor& desc);
#endif

static inline size_t ctx_header_size()
{
    return (sizeof(FiberCtx) + 15) & ~(size_t)15;
}

static inline size_t ctx_aligned_bytes(size_t ctx_bytes)
{
    return (ctx_bytes + 15) & ~(size_t)15;
}

static inline void* ctx_area(FiberCtx* hdr)
{
    return (char*)hdr + ctx_header_size();
}

static FiberCtx* ctx_header(void* ctx)
{
    if (!ctx)
        return NULL;

    FiberCtx* hdr = (FiberCtx*)((char*)ctx - ctx_header_size());
    if (hdr->magic != EXLIB_CTX_MAGIC)
        return NULL;

    return hdr;
}

static FiberCtx* alloc_ctx_header(size_t ctx_bytes, size_t tail_bytes, CtxKind kind)
{
    size_t hs = ctx_header_size();
    size_t cb = ctx_aligned_bytes(ctx_bytes);
    FiberCtx* hdr = (FiberCtx*)malloc(hs + cb + tail_bytes);

    if (!hdr)
        return NULL;

    memset(hdr, 0, hs);
    hdr->magic = EXLIB_CTX_MAGIC;
    hdr->kind = (uint32_t)kind;
    return hdr;
}

static void init_stack_desc(StackDescriptor& desc, uintptr_t base, size_t usable,
    size_t guard_low, size_t guard_high, size_t reserved,
    StackDescriptor::Kind kind, const char* name, void* control)
{
    memset(&desc, 0, sizeof(desc));
    desc.stack_base = base;
    desc.stack_limit = base;
    desc.stack_start = base + usable;
    desc.reserved_size = reserved;
    desc.usable_size = usable;
    desc.guard_low_size = guard_low;
    desc.guard_high_size = guard_high;
    desc.kind = kind;
    desc.stack_id = stack_next_id();
    desc.debug_name = name;
    desc.control_block = control;
}

#ifndef _WIN32
static void publish_mapped_stack(FiberCtx* hdr, void* ctx, const char* name,
    uintptr_t stack_base, size_t usable, size_t guard_low, size_t guard_high,
    size_t reserved, StackDescriptor& desc)
{
    StackDescriptor local;

    init_stack_desc(local, stack_base, usable, guard_low, guard_high, reserved,
        StackDescriptor::Kind::kFiberMmap, name, ctx);
    hdr->desc = local;
    hdr->min_sp = local.stack_start;

    stack_register(local);
    if (stack_trace_capacity())
        stack_trace_record(local.stack_id, local.stack_start, name);

    desc = local;
}

static void* stack_reserve(const StackLayout& layout, StackDescriptor& desc,
    size_t ctx_bytes, const char* name)
{
    void* base = mmap(NULL, layout.total_size, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED)
        return NULL;

    uintptr_t low = (uintptr_t)base + layout.stack_offset;
    uintptr_t high = low + layout.stack_size;

    bool ok = true;
    if (layout.guard_low_size
        && mprotect((void*)(uintptr_t)base, layout.guard_low_size, PROT_NONE) != 0)
        ok = false;
    if (ok && layout.guard_high_size
        && mprotect((void*)high, layout.guard_high_size, PROT_NONE) != 0)
        ok = false;

    FiberCtx* hdr = ok ? alloc_ctx_header(ctx_bytes, 0, kCtxCarved) : NULL;
    if (!hdr) {
        munmap(base, layout.total_size);
        return NULL;
    }

    void* ctx = ctx_area(hdr);
    hdr->mapping_base = (uintptr_t)base;
    hdr->mapping_size = layout.total_size;
    publish_mapped_stack(hdr, ctx, name, low, layout.stack_size,
        layout.guard_low_size, layout.guard_high_size, layout.total_size, desc);

    return ctx;
}
#endif

static size_t s_page_size = 0;
static int s_guard_override = -1;
static int s_legacy_malloc = -1;
static int s_trace_enabled = -1;
static int s_guard_report = -1;
static int s_reclaim_enabled = -1;
static long long s_reclaim_interval = -1;
static long long s_reclaim_min_bytes = -1;

size_t stack_page_size()
{
    if (s_page_size == 0) {
#ifndef _WIN32
        long ps = sysconf(_SC_PAGESIZE);
        s_page_size = ps > 0 ? (size_t)ps : 4096;
#else
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        s_page_size = si.dwPageSize ? si.dwPageSize : 4096;
#endif
    }

    return s_page_size;
}

size_t stack_guard_size()
{
    if (s_guard_override < 0) {
        const char* v = ::getenv("EXLIB_STACK_GUARD");
        s_guard_override = (v && *v) ? atoi(v) : 0;
    }

    // 0 or an unset variable means "one page"; the exact value is rounded up to
    // the page size by stack_layout_for().
    return s_guard_override > 0 ? (size_t)s_guard_override : stack_page_size();
}

bool stack_use_legacy_malloc()
{
    if (s_legacy_malloc < 0) {
        const char* v = ::getenv("EXLIB_STACK_ALLOC");
        s_legacy_malloc = (v && !strcmp(v, "malloc")) ? 1 : 0;
    }

    return s_legacy_malloc == 1;
}

uintptr_t stack_pointer_now()
{
#if defined(_MSC_VER) && !defined(__clang__)
    return (uintptr_t)_AddressOfReturnAddress();
#else
    return (uintptr_t)__builtin_frame_address(0);
#endif
}

static inline size_t page_align_up(size_t v)
{
    size_t ps = stack_page_size();
    return (v + ps - 1) & ~(ps - 1);
}

static inline uintptr_t page_align_down(uintptr_t v)
{
    size_t ps = stack_page_size();
    return v & ~(uintptr_t)(ps - 1);
}

#ifndef _WIN32
static bool env_is_false(const char* v)
{
    return v && (!strcmp(v, "0") || !strcmp(v, "off") || !strcmp(v, "false") || !strcmp(v, "no"));
}

#if defined(__APPLE__) && defined(MADV_FREE_REUSABLE)
// On Darwin MADV_DONTNEED is only a hint and does not lower the footprint;
// MADV_FREE_REUSABLE does, but requires MADV_FREE_REUSE before the range is
// used again.
#define EXLIB_RECLAIM_ADVICE MADV_FREE_REUSABLE
#define EXLIB_RECLAIM_NEEDS_REUSE 1
#elif defined(MADV_DONTNEED)
#define EXLIB_RECLAIM_ADVICE MADV_DONTNEED
#endif

static uintptr_t stack_sp_now()
{
#if defined(__aarch64__)
    uintptr_t sp;
    __asm__ __volatile__("mov %0, sp" : "=r"(sp));
    return sp;
#elif defined(__x86_64__)
    uintptr_t sp;
    __asm__ __volatile__("mov %%rsp, %0" : "=r"(sp));
    return sp;
#elif defined(__i386__)
    uintptr_t sp;
    __asm__ __volatile__("mov %%esp, %0" : "=r"(sp));
    return sp;
#elif defined(__arm__)
    uintptr_t sp;
    __asm__ __volatile__("mov %0, sp" : "=r"(sp));
    return sp;
#elif defined(__riscv)
    uintptr_t sp;
    __asm__ __volatile__("mv %0, sp" : "=r"(sp));
    return sp;
#elif defined(__loongarch__)
    uintptr_t sp;
    __asm__ __volatile__("move %0, $sp" : "=r"(sp));
    return sp;
#elif defined(__powerpc64__) || defined(__powerpc__)
    uintptr_t sp;
    __asm__ __volatile__("mr %0, 1" : "=r"(sp));
    return sp;
#else
    return stack_pointer_now();
#endif
}

static bool stack_reclaim_enabled()
{
    if (s_reclaim_enabled < 0) {
        const char* v = ::getenv("EXLIB_STACK_RECLAIM");
        s_reclaim_enabled = env_is_false(v) ? 0 : 1;
    }
    return s_reclaim_enabled == 1;
}

static uint32_t stack_reclaim_interval()
{
    if (s_reclaim_interval < 0) {
        const char* v = ::getenv("EXLIB_STACK_RECLAIM_INTERVAL");
        long long n = (v && *v) ? atoll(v) : 256;

        if (n < 1)
            n = 1;
        if (n > 1000000000LL)
            n = 1000000000LL;
        s_reclaim_interval = n;
    }
    return (uint32_t)s_reclaim_interval;
}

static size_t stack_reclaim_min_bytes()
{
    if (s_reclaim_min_bytes < 0) {
        const char* v = ::getenv("EXLIB_STACK_RECLAIM_MIN");
        long long n = (v && *v) ? atoll(v) : 0;

        if (n <= 0)
            n = (long long)stack_page_size() * 2;
        s_reclaim_min_bytes = n;
    }
    return (size_t)s_reclaim_min_bytes;
}

// Called on the fiber that is about to be switched out, while its live frames
// are still on its own stack.  Everything strictly below the current stack
// page is dead: madvise(MADV_DONTNEED) drops those pages back to the kernel
// (the next write faults in a fresh zero page), cutting RSS for fibers that
// once used their stack deeply and are now parked near the top.
//
// The syscall is not free, so a fiber normally only scans for a range that was
// observed to be deeper since the last reclaim (min_sp).  Every
// EXLIB_STACK_RECLAIM_INTERVAL switches (default 256) the fiber does one full
// scan from stack_base, which also catches deep usage that happened between
// two switches (synchronous recursion followed by a park).
//
// A 4 KiB margin below SP keeps the current page and the calls made between
// this helper and swapcontext() from immediately faulting a reclaimed page.
void stack_reclaim_suspended(void* ctx)
{
    if (!ctx || !stack_reclaim_enabled())
        return;

    FiberCtx* hdr = ctx_header(ctx);
    if (!hdr || (hdr->kind != kCtxCarved && hdr->kind != kCtxArena))
        return;

    const StackDescriptor& d = hdr->desc;
    if (!d.valid())
        return;

    uintptr_t sp = stack_sp_now();
    if (sp <= d.stack_base || sp > d.stack_start)
        return;

    if (hdr->reclaim_countdown > 0) {
        hdr->reclaim_countdown--;
    } else {
        hdr->reclaim_countdown = stack_reclaim_interval();
        hdr->min_sp = d.stack_base; // full scan
    }

    if (hdr->min_sp > sp)
        hdr->min_sp = sp;
    if (hdr->min_sp < d.stack_base)
        hdr->min_sp = d.stack_base;

    uintptr_t dead_lo = page_align_down(hdr->min_sp);
    const uintptr_t margin = 4096;
    uintptr_t safe = sp > d.stack_base + margin ? sp - margin : d.stack_base;
    uintptr_t dead_hi = page_align_down(safe);

    if (dead_lo < d.stack_base)
        dead_lo = d.stack_base;
    if (dead_hi > d.stack_start)
        dead_hi = d.stack_start;

    if (dead_hi > dead_lo && (dead_hi - dead_lo) >= stack_reclaim_min_bytes()) {
#if defined(EXLIB_RECLAIM_ADVICE)
        if (madvise((void*)dead_lo, dead_hi - dead_lo, EXLIB_RECLAIM_ADVICE) == 0) {
#if defined(EXLIB_RECLAIM_NEEDS_REUSE)
            hdr->reclaimed_lo = dead_lo;
            hdr->reclaimed_hi = dead_hi;
#endif
        }
#else
        (void)dead_lo;
        (void)dead_hi;
#endif
    }
    hdr->min_sp = sp;
}

static void stack_reclaim_reuse(FiberCtx* hdr)
{
#if defined(EXLIB_RECLAIM_NEEDS_REUSE)
    if (hdr && hdr->reclaimed_hi > hdr->reclaimed_lo) {
        madvise((void*)hdr->reclaimed_lo, hdr->reclaimed_hi - hdr->reclaimed_lo,
            MADV_FREE_REUSE);
        hdr->reclaimed_lo = 0;
        hdr->reclaimed_hi = 0;
    }
#else
    (void)hdr;
#endif
}

// Called on the context that is about to be resumed, before swapcontext()
// makes its pages live again.
void stack_reclaim_resume(void* ctx)
{
#if defined(EXLIB_RECLAIM_NEEDS_REUSE)
    if (!ctx)
        return;

    FiberCtx* hdr = ctx_header(ctx);
    if (hdr && (hdr->kind == kCtxCarved || hdr->kind == kCtxArena))
        stack_reclaim_reuse(hdr);
#else
    (void)ctx;
#endif
}
#endif

bool stack_layout_for(size_t stacksize, StackLayout& out)
{
    size_t ps = stack_page_size();

    if (stacksize < ps * 2)
        stacksize = ps * 2;

    // mprotect() works on whole pages and the guard sits directly below
    // stack_base, so an unrounded EXLIB_STACK_GUARD would either be widened by
    // the kernel over the bottom of the usable stack or leave stack_base
    // unaligned.  Round it up to whole pages as documented on
    // stack_guard_size().
    size_t guard = page_align_up(stack_guard_size());

    out.guard_low_size = guard;
    out.stack_size = page_align_up(stacksize);
    out.guard_high_size = guard;
    out.stack_offset = guard;
    out.total_size = guard + out.stack_size + guard;

    return true;
}

// ---- registry ----------------------------------------------------------

// Registration sequence: stack_unregister() fills holes by swapping the last
// element into the removed slot, so the vector is not kept in registration
// order.  A lookup that reuses a released address range has to resolve to the
// freshest owner, which is tracked explicitly instead of relying on vector
// position.
struct StackRegistryEntry {
    StackDescriptor desc;
    uint64_t seq;
};

struct StackRegistry {
    std::vector<StackRegistryEntry> stacks;
    spinlock lock;
    uint64_t next_seq = 0;
    size_t dropped = 0;
    size_t high_water = 0;
};

static StackRegistry s_registry;
static atomic s_next_stack_id;

uint64_t stack_next_id()
{
    return (uint64_t)s_next_stack_id.inc();
}

void stack_delete_fiber(void* ctx)
{
    if (!ctx)
        return;

#ifdef _WIN32
    return;
#else
    FiberCtx* hdr = ctx_header(ctx);
    if (!hdr)
        return;

    // POSIX contexts are registered under their context handle: carved,
    // arena and legacy stacks set control_block to ctx when created, and
    // converted stacks are registered by bind_main_stack() with the same key.
    stack_unregister(ctx);
    stack_reclaim_reuse(hdr);

    switch (hdr->kind) {
    case kCtxCarved:
        if (hdr->mapping_base
            && !stack_cache_put(hdr->mapping_base, hdr->mapping_size, hdr->desc))
            munmap((void*)hdr->mapping_base, hdr->mapping_size);
        break;
    case kCtxArena:
        stack_arena_release_slot(hdr);
        break;
    default:
        break;
    }

    hdr->magic = 0;
    free(hdr);
#endif
}

void stack_register(const StackDescriptor& desc)
{
    s_registry.lock.lock();
    if (s_registry.stacks.size() < 65536) {
        StackRegistryEntry entry;

        entry.desc = desc;
        entry.seq = ++s_registry.next_seq;
        s_registry.stacks.push_back(entry);
    } else
        s_registry.dropped++;
    if (s_registry.stacks.size() > s_registry.high_water)
        s_registry.high_water = s_registry.stacks.size();
    s_registry.lock.unlock();
}

void stack_unregister(void* control_block)
{
    // A null key identifies nothing.  Matching it would drop whatever entry
    // happens to lack a control block instead of the unit being torn down.
    if (!control_block)
        return;

    s_registry.lock.lock();
    for (size_t i = 0; i < s_registry.stacks.size();) {
        if (s_registry.stacks[i].desc.control_block == control_block) {
            s_registry.stacks[i] = s_registry.stacks.back();
            s_registry.stacks.pop_back();
        } else
            i++;
    }
    s_registry.lock.unlock();
}

bool stack_lookup(uintptr_t addr, StackDescriptor& out)
{
    bool found = false;
    uint64_t best_seq = 0;

    // Copy candidates first: lookups may be called from diagnostics while other
    // fibers register/unregister.
    std::vector<StackRegistryEntry> copy;

    s_registry.lock.lock();
    copy = s_registry.stacks;
    s_registry.lock.unlock();

    for (size_t i = 0; i < copy.size(); i++) {
        // Freshest match wins: a range that reuses a released address space (a
        // fiber mapped where a thread stack used to be) is registered after the
        // stale entry it sits in.  Vector order is not registration order
        // because removals swap the last element into the hole.
        if (!(copy[i].desc.in_guard(addr) || copy[i].desc.contains(addr)))
            continue;

        if (!found || copy[i].seq > best_seq) {
            out = copy[i].desc;
            best_seq = copy[i].seq;
            found = true;
        }
    }

    return found;
}

size_t stack_registry_size()
{
    s_registry.lock.lock();
    size_t n = s_registry.stacks.size();
    s_registry.lock.unlock();

    return n;
}

bool stack_describe(uintptr_t addr, char* buf, size_t len)
{
    StackDescriptor desc;

    if (!stack_lookup(addr, desc))
        return false;

    const char* where = desc.in_guard(addr) ? "GUARD" : "stack";

    snprintf(buf, len,
        "%s of %s stack %llu [base=%p limit=%p start=%p usable=%zuKB guard=%zuKB/%zuKB id=%llu]",
        where,
        desc.kind == StackDescriptor::Kind::kFiberMmap      ? "fiber"
            : desc.kind == StackDescriptor::Kind::kFiberWin32 ? "fiber(win32)"
            : desc.kind == StackDescriptor::Kind::kFiberMallocLegacy ? "fiber(legacy)"
                                                                     : "native",
        (unsigned long long)desc.stack_id,
        (void*)desc.stack_base, (void*)desc.stack_limit, (void*)desc.stack_start,
        desc.usable_size / 1024, desc.guard_low_size / 1024, desc.guard_high_size / 1024,
        (unsigned long long)desc.stack_id);

    return true;
}

// ---- POSIX context/stack allocation -----------------------------------

#ifndef _WIN32

void* stack_alloc_converted(size_t ctx_bytes)
{
    FiberCtx* hdr = alloc_ctx_header(ctx_bytes, 0, kCtxConverted);

    return hdr ? ctx_area(hdr) : NULL;
}

void* stack_alloc_legacy_stack(size_t stacksize, size_t ctx_bytes,
    const char* name, StackDescriptor& desc)
{
    stacksize = (stacksize + 255) & ~(size_t)255;

    // The context handle shares this malloc block, but it must not eat into
    // the usable stack the caller asked for: every fiber layout has to cover
    // at least the requested stack size.
    size_t ctx_aligned = ctx_aligned_bytes(ctx_bytes);
    size_t usable = stacksize > 256 ? stacksize : 256;
    FiberCtx* hdr = alloc_ctx_header(ctx_bytes, usable, kCtxLegacy);
    if (!hdr)
        return NULL;

    void* ctx = ctx_area(hdr);
    uintptr_t stack_base = (uintptr_t)(char*)ctx + ctx_aligned;
    size_t reserved = ctx_header_size() + ctx_aligned + usable;

    init_stack_desc(desc, stack_base, usable, 0, 0, reserved,
        StackDescriptor::Kind::kFiberMallocLegacy, name, ctx);
    hdr->desc = desc;
    hdr->min_sp = desc.stack_start;

    stack_register(desc);
    return ctx;
}

// ---- stack arena -------------------------------------------------------
//
// Stacks of the same usable size are packed into arenas of contiguous slots:
//
//   [ guard ][ stack 0 ][ guard ][ stack 1 ][ guard ] ... [ stack N ][ guard ]
//
// A middle guard page is both the high guard of the slot below it and the low
// guard of the slot above it, so each slot pays for one guard page instead of
// two, and allocating/freeing a slot needs no mmap/mprotect/munmap once the
// arena exists.  Guard pages are protected lazily when the first adjacent slot
// is handed out.

struct StackArenaClass;

struct StackArena {
    StackArenaClass* cls = NULL;
    uintptr_t base = 0;
    size_t total_size = 0;
    size_t usable_size = 0;
    size_t guard_size = 0;
    size_t stride = 0; // usable_size + guard_size
    uint32_t slot_count = 0;
    uint32_t used_count = 0;
    std::vector<uint32_t> free_slots;
    std::atomic<unsigned char>* guards = NULL; // slot_count + 1 entries
};

struct StackArenaClass {
    size_t usable_size = 0;
    size_t guard_size = 0;
    std::vector<StackArena*> arenas;
};

static spinlock s_arena_lock;
static std::vector<StackArenaClass*> s_arena_classes;
static int s_arena_enabled = -1;
static long s_arena_slots = -2; // -2: uninitialised, 0: adaptive, >0: fixed
static int s_arena_keep = -1;
static long long s_arena_keep_bytes = -1;
static long long s_arena_max_bytes = -1;

static bool stack_use_arena()
{
    if (s_arena_enabled < 0) {
        const char* v = ::getenv("EXLIB_STACK_ARENA");
        // Opt-in: packing stacks into shared-guard arenas reduces VMAs and
        // guard VA at high occupancy, but an arena reserves every slot up
        // front, so a partially used batch can cost more VA than it saves.
        // The default is a pool of standalone carved mappings (no wasted
        // slots).
        s_arena_enabled = (v && *v && !env_is_false(v)) ? 1 : 0;
    }

    return s_arena_enabled == 1;
}

static size_t stack_arena_slots_per_batch()
{
    if (s_arena_slots == -2) {
        const char* v = ::getenv("EXLIB_STACK_ARENA_SLOTS");

        if (v && *v) {
            long n = atol(v);

            if (n < 1)
                n = 1;
            if (n > 1024)
                n = 1024;
            s_arena_slots = n;
        } else
            s_arena_slots = 0; // adaptive batch sizing
    }

    return (size_t)s_arena_slots;
}

static bool stack_arena_keep_empty()
{
    if (s_arena_keep < 0) {
        const char* v = ::getenv("EXLIB_STACK_ARENA_KEEP");
        s_arena_keep = (v && *v) ? (env_is_false(v) ? 0 : 1) : 1;
    }

    return s_arena_keep == 1;
}

static size_t stack_arena_keep_bytes()
{
    if (s_arena_keep_bytes < 0) {
        const char* v = ::getenv("EXLIB_STACK_ARENA_KEEP_BYTES");
        long long n = (v && *v) ? atoll(v) : 4LL * 1024 * 1024;

        if (n < 0)
            n = 0;
        s_arena_keep_bytes = n;
    }

    return (size_t)s_arena_keep_bytes;
}

static size_t stack_arena_max_bytes()
{
    if (s_arena_max_bytes < 0) {
        const char* v = ::getenv("EXLIB_STACK_ARENA_MAX_BYTES");
        long long n = (v && *v) ? atoll(v) : 4LL * 1024 * 1024;

        if (n < 1)
            n = 1;
        s_arena_max_bytes = n;
    }

    return (size_t)s_arena_max_bytes;
}

// In adaptive mode (the default) an arena starts with a single slot, so the
// first fiber of a size class costs exactly the same address space as the
// standalone carved layout (one guard on each side of its stack).  Each time
// the class runs out of free slots a new arena is added with as many slots as
// the class already has in total, doubling concurrency capacity while keeping
// the batch bounded by the byte budget and a hard slot cap.  This avoids
// reserving a multi-megabyte arena for a process that only ever runs one fiber
// of that size, while still sharing guard pages at high concurrency.
static size_t stack_arena_next_batch(StackArenaClass* cls, size_t stride)
{
    size_t fixed = stack_arena_slots_per_batch();
    if (fixed)
        return fixed;

    size_t total = 0;
    for (StackArena* a : cls->arenas)
        total += a->slot_count;

    size_t n = total ? total : 1;
    size_t bytes_cap = stack_arena_max_bytes() / stride;
    if (bytes_cap < 1)
        bytes_cap = 1;

    size_t cap = bytes_cap < 16 ? bytes_cap : 16;
    size_t pow2 = 1;
    while (pow2 * 2 <= cap)
        pow2 *= 2;

    if (n > pow2)
        n = pow2;
    if (n < 1)
        n = 1;

    return n;
}

static StackArenaClass* arena_get_class(size_t usable, size_t guard)
{
    for (StackArenaClass* c : s_arena_classes) {
        if (c->usable_size == usable && c->guard_size == guard)
            return c;
    }

    StackArenaClass* c = new StackArenaClass();
    c->usable_size = usable;
    c->guard_size = guard;
    s_arena_classes.push_back(c);
    return c;
}

static StackArena* arena_new(size_t usable, size_t guard, size_t slots)
{
    size_t stride = usable + guard;

    if (slots > (SIZE_MAX - guard) / stride)
        return NULL;

    size_t total = slots * stride + guard;
    void* base = mmap(NULL, total, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED)
        return NULL;

    StackArena* arena = new StackArena();
    arena->base = (uintptr_t)base;
    arena->total_size = total;
    arena->usable_size = usable;
    arena->guard_size = guard;
    arena->stride = stride;
    arena->slot_count = (uint32_t)slots;
    arena->free_slots.reserve(slots);
    for (size_t i = slots; i > 0; i--)
        arena->free_slots.push_back((uint32_t)(i - 1));
    arena->guards = new std::atomic<unsigned char>[slots + 1];
    for (size_t i = 0; i <= slots; i++)
        arena->guards[i].store(0, std::memory_order_relaxed);

    return arena;
}

// Make sure the guard page at `index` is PROT_NONE before a stack adjacent to
// it can run.  Concurrent callers may race on the same shared guard; mprotect
// is idempotent so both succeeding is harmless.
static bool arena_protect_guard(StackArena* arena, uint32_t index)
{
    if (index > arena->slot_count)
        return false;

    if (arena->guards[index].load(std::memory_order_acquire) == 1)
        return true;

    void* addr = (void*)(arena->base + (uintptr_t)index * arena->stride);
    if (mprotect(addr, arena->guard_size, PROT_NONE) != 0)
        return false;

    arena->guards[index].store(1, std::memory_order_release);
    return true;
}

static void arena_remove_class(StackArenaClass* cls, StackArena* arena)
{
    for (size_t i = 0; i < cls->arenas.size(); i++) {
        if (cls->arenas[i] == arena) {
            cls->arenas[i] = cls->arenas.back();
            cls->arenas.pop_back();
            return;
        }
    }
}

static void stack_arena_put_slot(StackArena* arena, uint32_t slot)
{
    StackArena* unmap = NULL;
    StackArena* unmap_other = NULL;

    s_arena_lock.lock();

    arena->used_count--;
    arena->free_slots.push_back(slot);

    if (arena->used_count == 0) {
        StackArenaClass* cls = arena->cls;
        bool keep = stack_arena_keep_empty()
            && arena->total_size <= stack_arena_keep_bytes();

        if (keep) {
            // Keep at most one empty arena per size class, and prefer the
            // smallest one: a churn loop still avoids a fresh mapping, while
            // a burst leaves the smallest possible cached arena behind.
            for (StackArena* other : cls->arenas) {
                if (other != arena && other->used_count == 0) {
                    if (other->total_size <= arena->total_size) {
                        keep = false;
                        break;
                    }
                    if (!unmap_other || other->total_size < unmap_other->total_size)
                        unmap_other = other;
                }
            }
        }

        if (unmap_other) {
            arena_remove_class(cls, unmap_other);
            unmap = unmap_other;
        } else if (!keep) {
            arena_remove_class(cls, arena);
            unmap = arena;
        }
    }

    s_arena_lock.unlock();

    if (unmap) {
        munmap((void*)unmap->base, unmap->total_size);
        delete[] unmap->guards;
        delete unmap;
    }
}

static void stack_arena_release_slot(FiberCtx* hdr)
{
    if (hdr->arena)
        stack_arena_put_slot((StackArena*)hdr->arena, hdr->arena_slot);
}

static void* stack_alloc_arena_slot(const StackLayout& layout, size_t ctx_bytes,
    const char* name, StackDescriptor& desc)
{
    StackArena* arena = NULL;
    uint32_t slot = 0;
    size_t batch = 1;

    s_arena_lock.lock();

    StackArenaClass* cls = arena_get_class(layout.stack_size, layout.guard_low_size);
    for (StackArena* a : cls->arenas) {
        if (!a->free_slots.empty()) {
            arena = a;
            slot = a->free_slots.back();
            a->free_slots.pop_back();
            a->used_count++;
            break;
        }
    }

    if (!arena)
        batch = stack_arena_next_batch(cls, layout.stack_size + layout.guard_low_size);

    s_arena_lock.unlock();

    if (!arena) {
        StackArena* created = arena_new(layout.stack_size, layout.guard_low_size, batch);
        if (!created)
            return NULL;

        s_arena_lock.lock();

        cls = arena_get_class(layout.stack_size, layout.guard_low_size);
        created->cls = cls;

        // Another thread may have added an arena while we were mapping: prefer
        // its free slot and keep ours for later batches.
        for (StackArena* a : cls->arenas) {
            if (!a->free_slots.empty()) {
                arena = a;
                slot = a->free_slots.back();
                a->free_slots.pop_back();
                a->used_count++;
                break;
            }
        }

        cls->arenas.push_back(created);

        if (!arena) {
            arena = created;
            slot = arena->free_slots.back();
            arena->free_slots.pop_back();
            arena->used_count++;
        }

        s_arena_lock.unlock();
    }

    // Both guards of the slot must be inaccessible before the fiber can run.
    if (!arena_protect_guard(arena, slot) || !arena_protect_guard(arena, slot + 1)) {
        stack_arena_put_slot(arena, slot);
        return NULL;
    }

    FiberCtx* hdr = alloc_ctx_header(ctx_bytes, 0, kCtxArena);
    if (!hdr) {
        stack_arena_put_slot(arena, slot);
        return NULL;
    }

    void* ctx = ctx_area(hdr);
    uintptr_t stack_base = arena->base + (uintptr_t)slot * arena->stride + arena->guard_size;
    size_t reserved = arena->usable_size + 2 * arena->guard_size;

    hdr->mapping_base = arena->base;
    hdr->mapping_size = arena->total_size;
    hdr->arena = arena;
    hdr->arena_slot = slot;

    publish_mapped_stack(hdr, ctx, name, stack_base, arena->usable_size,
        arena->guard_size, arena->guard_size, reserved, desc);

    return ctx;
}

// ---- carved stack cache ------------------------------------------------
//
// A freed carved mapping keeps its guards and layout: parking it in a per-size
// pool lets a create/delete churn reuse the mapping without any mmap, mprotect
// or munmap.  Unlike an arena it never reserves slots for future stacks, so it
// adds no virtual address space overhead beyond the mappings already used.

struct CachedStack {
    uintptr_t mapping_base;
    size_t mapping_size;
    uintptr_t stack_base;
};

struct StackCacheClass {
    size_t usable_size = 0;
    size_t guard_low_size = 0;
    size_t guard_high_size = 0;
    size_t bytes_used = 0;
    std::vector<CachedStack> stacks;
};

static spinlock s_cache_lock;
static std::vector<StackCacheClass*> s_cache_classes;
static int s_cache_enabled = -1;
static long long s_cache_bytes = -1;

static bool stack_cache_enabled()
{
    if (s_cache_enabled < 0) {
        const char* v = ::getenv("EXLIB_STACK_CACHE");
        s_cache_enabled = env_is_false(v) ? 0 : 1;
    }
    return s_cache_enabled == 1;
}

static size_t stack_cache_budget()
{
    if (s_cache_bytes < 0) {
        const char* v = ::getenv("EXLIB_STACK_CACHE_BYTES");
        // 1 MiB keeps one 512 KiB stack (the fibjs JS worker size) or six
        // 128 KiB stacks hot for churn without leaving a large idle mapping
        // behind after a burst; override with EXLIB_STACK_CACHE_BYTES.
        long long n = (v && *v) ? atoll(v) : 1024LL * 1024;

        if (n < 0)
            n = 0;
        s_cache_bytes = n;
    }
    return (size_t)s_cache_bytes;
}

static StackCacheClass* stack_cache_find(size_t usable, size_t guard_low,
    size_t guard_high)
{
    for (StackCacheClass* c : s_cache_classes) {
        if (c->usable_size == usable && c->guard_low_size == guard_low
            && c->guard_high_size == guard_high)
            return c;
    }
    return NULL;
}

static bool stack_cache_put(uintptr_t mapping_base, size_t mapping_size,
    const StackDescriptor& desc)
{
    if (!mapping_base || !mapping_size || !stack_cache_enabled())
        return false;

    size_t budget = stack_cache_budget();
    if (mapping_size > budget)
        return false;

    s_cache_lock.lock();

    StackCacheClass* cls = stack_cache_find(desc.usable_size,
        desc.guard_low_size, desc.guard_high_size);

    if (cls && cls->bytes_used + mapping_size > budget) {
        s_cache_lock.unlock();
        return false;
    }

    if (!cls) {
        cls = new StackCacheClass();
        cls->usable_size = desc.usable_size;
        cls->guard_low_size = desc.guard_low_size;
        cls->guard_high_size = desc.guard_high_size;
        s_cache_classes.push_back(cls);
    }

    CachedStack entry;
    entry.mapping_base = mapping_base;
    entry.mapping_size = mapping_size;
    entry.stack_base = desc.stack_base;
    cls->stacks.push_back(entry);
    cls->bytes_used += mapping_size;

    s_cache_lock.unlock();
    return true;
}

static void* stack_cache_take(const StackLayout& layout, size_t ctx_bytes,
    const char* name, StackDescriptor& desc)
{
    if (!stack_cache_enabled())
        return NULL;

    CachedStack entry;

    s_cache_lock.lock();

    StackCacheClass* cls = stack_cache_find(layout.stack_size,
        layout.guard_low_size, layout.guard_high_size);

    if (!cls || cls->stacks.empty()) {
        s_cache_lock.unlock();
        return NULL;
    }

    entry = cls->stacks.back();
    cls->stacks.pop_back();
    cls->bytes_used -= entry.mapping_size;

    s_cache_lock.unlock();

    FiberCtx* hdr = alloc_ctx_header(ctx_bytes, 0, kCtxCarved);
    if (!hdr) {
        munmap((void*)entry.mapping_base, entry.mapping_size);
        return NULL;
    }

    void* ctx = ctx_area(hdr);
    hdr->mapping_base = entry.mapping_base;
    hdr->mapping_size = entry.mapping_size;
    publish_mapped_stack(hdr, ctx, name, entry.stack_base, layout.stack_size,
        layout.guard_low_size, layout.guard_high_size, entry.mapping_size, desc);

    return ctx;
}

void* stack_alloc_carved_stack(size_t stacksize, size_t ctx_bytes,
    const char* name, StackDescriptor& desc)
{
    StackLayout layout;

    if (!stack_layout_for(stacksize, layout))
        return NULL;

    if (stack_use_arena()) {
        void* ctx = stack_alloc_arena_slot(layout, ctx_bytes, name, desc);

        if (ctx)
            return ctx;
    }

    void* ctx = stack_cache_take(layout, ctx_bytes, name, desc);

    if (ctx)
        return ctx;

    return stack_reserve(layout, desc, ctx_bytes, name);
}

#endif

const StackDescriptor* stack_desc_of(void* ctx)
{
#ifndef _WIN32
    FiberCtx* hdr = ctx_header(ctx);

    if (hdr && (hdr->kind == kCtxCarved || hdr->kind == kCtxLegacy || hdr->kind == kCtxArena))
        return &hdr->desc;
#endif
    return NULL;
}

void* stack_carve_mapping(void* ctx)
{
#ifndef _WIN32
    FiberCtx* hdr = ctx_header(ctx);

    if (hdr && (hdr->kind == kCtxCarved || hdr->kind == kCtxArena) && hdr->mapping_base)
        return (void*)hdr->mapping_base;
#endif
    return NULL;
}

void stack_set_context_desc(void* ctx, const StackDescriptor& desc)
{
#ifndef _WIN32
    FiberCtx* hdr = ctx_header(ctx);

    if (hdr)
        hdr->desc = desc;
#else
    (void)ctx;
    (void)desc;
#endif
}

// ---- Darwin per-thread stack bounds ------------------------------------

#if defined(__APPLE__) && defined(__x86_64__)
// Darwin x86_64 keeps the current unit's stack bounds in the per-thread data
// block: %gs:-0x30 is the stack top and %gs:-0x28 the stack bottom.
// ___chkstk_darwin() checks a frame against this pair before deciding whether
// it has to probe page by page, and pthread_get_stackaddr_np() reads the top
// slot.  They describe the OS thread by default, so while a fiber runs they
// still point at the native thread stack: a frame larger than a page fails
// the check and the helper probes the frame, walking off a small fiber stack
// into its guard page.  Keep the pair in sync with the context being resumed.
static inline uintptr_t darwin_stack_high()
{
    uintptr_t v;

    __asm__ volatile("movq %%gs:-0x30, %0" : "=r"(v));
    return v;
}

static inline uintptr_t darwin_stack_low()
{
    uintptr_t v;

    __asm__ volatile("movq %%gs:-0x28, %0" : "=r"(v));
    return v;
}

static inline void darwin_set_stack_bounds(uintptr_t low, uintptr_t high)
{
    __asm__ volatile("movq %0, %%gs:-0x30" : : "r"(high) : "memory");
    __asm__ volatile("movq %0, %%gs:-0x28" : : "r"(low) : "memory");
}

// Validate once, on a native context before the first switch, that the slots
// really hold the stack bounds.  If a future system reuses them for something
// else the synchronization is simply skipped.
static bool darwin_stack_bounds_ok()
{
    static std::atomic<int> s_state(0);
    int state = s_state.load(std::memory_order_relaxed);

    if (state == 0) {
        pthread_t self = pthread_self();
        uintptr_t high = darwin_stack_high();
        uintptr_t low = darwin_stack_low();
        uintptr_t nhigh = (uintptr_t)pthread_get_stackaddr_np(self);
        size_t nsize = (size_t)pthread_get_stacksize_np(self);

        state = (high == nhigh && nsize != 0 && low == nhigh - nsize) ? 1 : -1;
        s_state.store(state, std::memory_order_relaxed);
    }

    return state > 0;
}
#endif

void stack_switch_thread_bounds(void* ctx)
{
#if defined(__APPLE__) && defined(__x86_64__)
    FiberCtx* hdr = ctx_header(ctx);

    if (!hdr || !hdr->desc.valid() || hdr->desc.stack_base >= hdr->desc.stack_start
        || !darwin_stack_bounds_ok())
        return;

    darwin_set_stack_bounds(hdr->desc.stack_base, hdr->desc.stack_start);
#else
    (void)ctx;
#endif
}

// ---- native stack query ------------------------------------------------

bool stack_query_native(StackDescriptor& desc)
{
#if defined(_WIN32)
    ULONG_PTR low = 0, high = 0;
#if _WIN32_WINNT >= 0x0602
    GetCurrentThreadStackLimits(&low, &high);
#endif
    if (low == 0 || high == 0)
        return false;

    desc.stack_base = (uintptr_t)low;
    desc.stack_limit = (uintptr_t)low;
    desc.stack_start = (uintptr_t)high;
    desc.usable_size = (size_t)(high - low);
    desc.reserved_size = desc.usable_size;
    desc.kind = StackDescriptor::Kind::kNativeThread;
#elif defined(__APPLE__)
    uintptr_t high = 0;
    uintptr_t low = 0;

#if defined(__x86_64__)
    // On a verified thread the per-thread slots describe the current unit
    // (native stack on the thread's main context, fiber stack once switched),
    // so the high/low pair is consistent even when queried from a fiber.
    if (darwin_stack_bounds_ok()) {
        high = darwin_stack_high();
        low = darwin_stack_low();
    }
#endif

    if (high == 0 || low >= high) {
        pthread_t self = pthread_self();

        high = (uintptr_t)pthread_get_stackaddr_np(self);
        low = high - (uintptr_t)pthread_get_stacksize_np(self);
    }

    desc.stack_base = low;
    desc.stack_limit = low;
    desc.stack_start = high;
    desc.usable_size = (size_t)(high - low);
    desc.reserved_size = desc.usable_size;
    desc.kind = StackDescriptor::Kind::kNativeThread;
#else
    pthread_attr_t attr;
    void* addr = NULL;
    size_t size = 0;

    if (pthread_getattr_np(pthread_self(), &attr) != 0)
        return false;

    int rc = pthread_attr_getstack(&attr, &addr, &size);
    pthread_attr_destroy(&attr);

    if (rc != 0 || !addr || size == 0)
        return false;

    desc.stack_base = (uintptr_t)addr;
    desc.stack_limit = desc.stack_base;
    desc.stack_start = desc.stack_base + size;
    desc.usable_size = size;
    desc.reserved_size = size;
    desc.kind = StackDescriptor::Kind::kNativeThread;
#endif

    desc.stack_id = stack_next_id();
    return true;
}

// ---- switch trace ------------------------------------------------------

static StackTraceEntry* s_trace_buf = NULL;
static size_t s_trace_cap = 0;
static atomic s_trace_seq;
static atomic s_trace_pos;

size_t stack_trace_capacity()
{
    if (s_trace_enabled < 0) {
        const char* v = ::getenv("EXLIB_STACK_TRACE");
        s_trace_enabled = (v && *v && *v != '0') ? 1 : 0;

        if (s_trace_enabled) {
            const char* n = ::getenv("EXLIB_STACK_TRACE_SIZE");
            size_t cap = (n && *n) ? (size_t)atoi(n) : 4096;

            if (cap < 64)
                cap = 64;

            s_trace_buf = (StackTraceEntry*)calloc(cap, sizeof(StackTraceEntry));
            s_trace_cap = s_trace_buf ? cap : 0;
        }
    }

    return s_trace_cap;
}

void stack_trace_record(uint64_t stack_id, uintptr_t sp, const char* name)
{
    if (!stack_trace_capacity())
        return;

    size_t slot = (size_t)(s_trace_pos.inc() - 1) % s_trace_cap;
    StackTraceEntry* e = &s_trace_buf[slot];

    e->seq = (uint64_t)s_trace_seq.inc();

    uint64_t ts;
#ifndef _WIN32
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    ts = (uint64_t)now.tv_sec * 1000000 + (uint64_t)now.tv_nsec / 1000;
#else
    ts = (uint64_t)GetTickCount64() * 1000;
#endif

    e->stack_id = stack_id;
    e->sp = sp;
    e->ts_us = ts;
    e->name = name;
}

size_t stack_trace_snapshot(StackTraceEntry* out, size_t max)
{
    if (!stack_trace_capacity() || !out)
        return 0;

    size_t n = 0;
    size_t pos = (size_t)s_trace_pos.value();

    if (pos > s_trace_cap)
        pos = s_trace_cap;

    for (size_t i = 0; i < pos && n < max; i++) {
        size_t slot = (pos - 1 - i) % s_trace_cap;
        out[n++] = s_trace_buf[slot];
    }

    return n;
}

// ---- guard hit report --------------------------------------------------

bool stack_guard_report_enabled()
{
    if (s_guard_report < 0) {
        const char* v = ::getenv("EXLIB_STACK_GUARD_REPORT");
        s_guard_report = (v && *v && *v != '0') ? 1 : 0;
    }

    return s_guard_report == 1;
}

#ifndef _WIN32
static void guard_report_handler(int sig, siginfo_t* si, void* uc)
{
    char buf[512];
    int len;
    uintptr_t addr = si ? (uintptr_t)si->si_addr : 0;

    len = snprintf(buf, sizeof buf, "\n[exlib] stack guard hit: signal %d addr=%p\n",
        sig, (void*)addr);
    if (len > 0)
        write(2, buf, len);

    // Signal handler: only touch state that needs no lock.  The unit that was
    // running when the guard was hit is the overflow victim in almost every
    // case, and its descriptor is reached through a fiber local.
    Thread_base* current = Thread_base::current();
    const StackDescriptor* desc = current ? &current->stack_desc() : NULL;

    if (desc && desc->valid()) {
        len = snprintf(buf, sizeof buf,
            "[exlib]   %s of stack %llu (name=%s) base=%p start=%p usable=%zuKB guard=%zuKB/%zuKB\n",
            desc->in_guard(addr) ? "GUARD" : (desc->contains(addr) ? "stack" : "other"),
            (unsigned long long)desc->stack_id, desc->debug_name ? desc->debug_name : "?",
            (void*)desc->stack_base, (void*)desc->stack_start,
            desc->usable_size / 1024, desc->guard_low_size / 1024, desc->guard_high_size / 1024);
        if (len > 0)
            write(2, buf, len);
    } else {
        len = snprintf(buf, sizeof buf, "[exlib]   no stack descriptor for the faulting unit\n");
        if (len > 0)
            write(2, buf, len);
    }

    signal(sig, SIG_DFL);

    // Last thing before dying: the faulting stack, so the crash site is known
    // even when no debugger is attached (debug facility, best effort).
    ex_print_stack_trace();

    raise(sig);
}
#endif

void stack_install_guard_reporter()
{
    if (!stack_guard_report_enabled())
        return;

#ifndef _WIN32
    struct sigaction sa;

    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = guard_report_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);

    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
#endif
}

} // namespace exlib
