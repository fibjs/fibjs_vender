/*
 *  utils.h
 *  Created on: Mar 19, 2012
 *
 *  Copyright (c) 2012 by Leo Hoo
 *  lion@9465.net
 */

#pragma once

#include <stdint.h>
#include "osconfig.h"
#include "ex_assert.h"
#include <atomic>
#include <thread>

#ifdef _MSC_VER
#include <intrin.h>
#endif

namespace exlib {

// A short, architecture specific hint that this thread is spinning on a lock it
// does not own.  It avoids the pipeline flush and the cache line hammering of a
// naked test_and_set loop without entering the kernel.
//
// Every architecture the build supports (BUILD_ARCH in
// vender/build_tools/cmake/config.cmake: x64, ia32, arm, arm64, mips64, ppc64,
// riscv64, loong64, loong64ow, s390x) is covered, plus a fallback for anything
// newer.  A target without a hint still compiles: the hint is only a hint, and
// spinlock::lock() falls back to std::this_thread::yield() after kSpinLimit
// spins anyway.
inline void cpu_pause()
{
#if defined(_MSC_VER)
    // MSVC compatible toolchains, clang-cl included.  These do not accept GNU
    // asm, the hint has to come from an intrinsic.
#if defined(_M_IX86) || defined(_M_X64)
    _mm_pause();
#elif defined(_M_ARM64) || defined(_M_ARM)
    __yield();
#else
    // Any other MSVC target (IA64): there is no hint intrinsic that can be named
    // portably, so the body stays empty and the loop relies on yield().
#endif
#elif defined(__i386__) || defined(__x86_64__)
    __asm__ __volatile__("pause" ::: "memory");
#elif defined(__aarch64__) || (defined(__arm__) && (!defined(__ARM_ARCH) || (__ARM_ARCH >= 7)))
    // ARMv7 and ARMv8 provide the yield hint; older ARM cores have no
    // equivalent, and "yield" would not even assemble for them.
    __asm__ __volatile__("yield" ::: "memory");
#elif defined(__mips__) && defined(__mips_isa_rev) && (__mips_isa_rev >= 2)
    // pause exists from MIPS32/64 release 2 on (the linux-mips64 builder targets
    // mips64el r2); an older ISA would not assemble it.
    __asm__ __volatile__("pause" ::: "memory");
#elif defined(__powerpc__) || defined(__powerpc64__) || defined(__ppc__) || defined(__ppc)
    // PowerPC spin loop hint (register numbers only, "%" is an asm escape).
    __asm__ __volatile__("or 27,27,27" ::: "memory");
#elif defined(__riscv)
    // Zihintpause is an extension, not part of the rv64gc the builder targets, so
    // the two byte nop acts as the pipeline hint instead of "pause".
    __asm__ __volatile__("nop" ::: "memory");
#elif defined(__loongarch__) || defined(__loongarch64)
    // Relaxed data barrier, the LoongArch spin loop hint.
    __asm__ __volatile__("dbar 0" ::: "memory");
#elif defined(__GNUC__) || defined(__clang__)
    // s390x, wasm and anything newer: keep the compiler from collapsing the loop
    // into one uninterruptible test_and_set.
    __asm__ __volatile__("" ::: "memory");
#else
    // Unknown compiler and architecture: nothing portable to emit.
#endif
}

class atomic {
public:
    atomic(intptr_t new_value = 0)
        : m_v(new_value)
    {
    }

    atomic(const atomic& new_value)
        : m_v((intptr_t)new_value.m_v)
    {
    }

public:
    intptr_t operator=(intptr_t new_value)
    {
        return m_v = new_value;
    }

    intptr_t operator=(const atomic& new_value)
    {
        return m_v = (intptr_t)new_value.m_v;
    }

    operator intptr_t() const
    {
        return m_v;
    }

    intptr_t value() const
    {
        return m_v;
    }

    intptr_t CompareAndSwap(intptr_t old_value, intptr_t new_value)
    {
        m_v.compare_exchange_strong(old_value, new_value);
        return old_value;
    }

    inline intptr_t xchg(intptr_t new_value)
    {
        return m_v.exchange(new_value);
    }

    inline intptr_t inc()
    {
        return ++m_v;
    }

    inline intptr_t dec()
    {
        return --m_v;
    }

private:
    std::atomic_intptr_t m_v;
};

template <class T>
class atomic_ptr {
public:
    atomic_ptr(T* new_value = 0)
        : m_v(new_value)
    {
    }

    atomic_ptr(const atomic_ptr& new_value)
        : m_v((T*)new_value.m_v)
    {
    }

public:
    T* operator=(T* new_value)
    {
        return m_v = new_value;
    }

    T* operator=(const atomic_ptr& new_value)
    {
        return m_v = (T*)new_value.m_v;
    }

    operator T*() const
    {
        return m_v;
    }

    T* value() const
    {
        return m_v;
    }

    T* operator->()
    {
        return m_v;
    }

    T* CompareAndSwap(T* old_value, T* new_value)
    {
        m_v.compare_exchange_strong(old_value, new_value);
        return old_value;
    }

    inline T* xchg(T* new_value)
    {
        return m_v.exchange(new_value);
    }

private:
    std::atomic<T*> m_v;
};

// The optimistic lock the scheduler and every fiber synchronization primitive
// are built on.  Every use in the tree protects a handful of memory
// reads/writes and is never held across a suspension, so spinning is cheaper
// than a kernel assisted mutex.
//
// The loop is test-and-test-and-set: an uncontended acquisition is a single
// exchange, and a contended waiter polls the flag with a relaxed load and only
// retries the read-modify-write after the lock was seen free.  A plain
// test_and_set loop makes every waiter bounce the cache line, which delays the
// release it is waiting for.  After kSpinLimit pause hints the waiter yields,
// so a holder that was descheduled still makes progress.
//
// lock() must not allocate or take a hidden lock: it is used by the hand-off
// protocol in Locker/Event/Semaphore, where the waiter can only be resumed if
// the service thread is not blocked anywhere else.  std::atomic<bool> keeps the
// fast path to a single instruction sequence; the static_assert documents the
// lock-free requirement instead of relying on the platform.
class spinlock {
    static_assert(ATOMIC_BOOL_LOCK_FREE == 2,
        "exlib::spinlock requires a lock-free std::atomic<bool>");

public:
    spinlock() = default;

    spinlock(const spinlock&) = delete;
    spinlock& operator=(const spinlock&) = delete;

    void lock() noexcept
    {
        int32_t spins = 0;

        for (;;) {
            if (!locked.exchange(true, std::memory_order_acquire)) {
#if EXLIB_DEBUG
                m_debug_locked.store(true, std::memory_order_relaxed);
#endif
                return;
            }

            // Somebody else holds the flag.  Poll it until it looks free and
            // only then retry the exchange: a failed exchange every iteration
            // would bounce the cache line between all waiters and delay the
            // release they are waiting for.
            while (locked.load(std::memory_order_relaxed))
                backoff(spins);
        }
    }

    bool try_lock() noexcept
    {
        if (locked.exchange(true, std::memory_order_acquire))
            return false;

#if EXLIB_DEBUG
        m_debug_locked.store(true, std::memory_order_relaxed);
#endif
        return true;
    }

    void unlock() noexcept
    {
#if EXLIB_DEBUG
        // Unlocking an unlocked flag silently breaks mutual exclusion.  A
        // cross-thread unlock is legal (an OSThread constructor can acquire
        // the flag and its Run() release it), so only the flag state is
        // checked here, not the identity of the releasing thread.
        ex_assert(m_debug_locked.exchange(false, std::memory_order_relaxed));
#endif
        locked.store(false, std::memory_order_release);
    }

private:
    static void backoff(int32_t& spins) noexcept
    {
        if (spins < kSpinLimit) {
            ++spins;
            cpu_pause();
        } else {
            spins = 0;
            std::this_thread::yield();
        }
    }

private:
    static const int32_t kSpinLimit = 100;

    std::atomic<bool> locked { false };

#if EXLIB_DEBUG
    std::atomic<bool> m_debug_locked { false };
#endif
};
}

#ifndef ARRAYSIZE
#define ARRAYSIZE(a) \
    ((sizeof(a) / sizeof(*(a))) / static_cast<size_t>(!(sizeof(a) % sizeof(*(a)))))
#endif
