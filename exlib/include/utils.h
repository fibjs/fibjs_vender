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

class spinlock {
public:
    void lock()
    {
        // A holder keeps the flag for a few instructions only, so pausing for
        // a short while almost always wins.  sched_yield() is the fallback for
        // a real contention window, not the first reaction: it is a syscall and
        // it gives up the whole time slice.
        int32_t spins = 0;

        while (locked.test_and_set(std::memory_order_acquire)) {
            if (spins < kSpinLimit) {
                spins++;
                cpu_pause();
            } else {
                std::this_thread::yield();
                spins = 0;
            }
        }
    }

    void unlock()
    {
        locked.clear(std::memory_order_release);
    }

private:
    static const int32_t kSpinLimit = 100;

    std::atomic_flag locked = ATOMIC_FLAG_INIT;
};
}

#ifndef ARRAYSIZE
#define ARRAYSIZE(a) \
    ((sizeof(a) / sizeof(*(a))) / static_cast<size_t>(!(sizeof(a) % sizeof(*(a)))))
#endif
