/*
 *  fbTls.h
 *  Created on: Aug 5, 2021
 *
 *  lion@9465.net
 */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <type_traits>
#include <utility>

/* Keep this header self-contained: V8 includes it directly, without going
 * through osconfig.h, so the iOS device build must still select the same TLS
 * accessors as exlib itself. */
#if defined(__APPLE__)
#include <TargetConditionals.h>
#if defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
#ifndef iPhone
#define iPhone
#endif
#endif
#endif

namespace exlib {

// Storage for the scheduler pointers.  Writes happen on context switches and
// can use C++ thread_local directly; reads that may cross a suspension go
// through the out-of-line accessors below.
#if defined(_MSC_VER)
#define EXLIB_THREAD_LOCAL __declspec(thread)
#else
#define EXLIB_THREAD_LOCAL thread_local
#endif

// One pointer sized slot array per execution unit (fiber or OS thread).  The
// scheduler publishes the array in a thread local pointer.  Access is
// deliberately a call boundary (tls_current_slots(), noinline): a fiber can
// migrate between OS threads while suspended, and the compiler may cache a
// thread_local address across the switch, so the address has to be re-read
// after every suspension.
#define TLS_SIZE 64

#if defined(_MSC_VER)
#define EXLIB_NOINLINE __declspec(noinline)
#else
#define EXLIB_NOINLINE __attribute__((noinline))
#endif

// An inline slot stores the value words directly.  An object slot stores a
// pointer to a per-unit T that is constructed on first access; it is used for
// non-trivial or over-aligned types, where copying raw bytes would be UB.
enum tls_kind {
    TLS_KIND_INLINE = 0,
    TLS_KIND_OBJECT = 1
};

int tlsAlloc(void** init = 0, int size = 1, int kind = TLS_KIND_INLINE);
void tlsFree(int idx);

#ifdef iPhone
// The iOS targets this tree still supports do not use the scheduler TLS
// pointer; keep the original out-of-line path there.
void** tlsGetRef(int idx);
#else
// No inline fast path: see the migration note above TLS_SIZE.  The function
// re-reads the current thread's storage on every call.  A GUI host thread that
// calls in before attachCurrentThread() aborts with a clear message; define
// EXLIB_TLS_UNCHECKED to skip that null check in a fully bound build.
EXLIB_NOINLINE void** tls_current_slots();

[[noreturn]] void tls_abort_unbound();

inline void** tlsGetRef(int idx)
{
    return &tls_current_slots()[idx];
}
#endif

inline void* tlsGet(int idx)
{
    return *tlsGetRef(idx);
}

inline void tlsPut(int idx, void* v)
{
    *tlsGetRef(idx) = v;
}

struct tls_object_base {
    virtual ~tls_object_base() = default;
};

template <typename T>
struct tls_object final : tls_object_base {
    template <typename... Args>
    explicit tls_object(Args&&... args)
        : value(std::forward<Args>(args)...)
    {
    }

    T value;
};

// A value that follows the execution unit, not the OS thread: a fiber may
// migrate between service threads, so thread_local would not do.
template <typename T>
class fiber_local {
    static constexpr bool inline_storage = std::is_trivially_copyable_v<T>
        && std::is_trivially_destructible_v<T>
        && alignof(T) <= alignof(void*);

    static constexpr int slot_words()
    {
        return (int)((sizeof(T) + sizeof(void*) - 1) / sizeof(void*));
    }

    static constexpr size_t slot_bytes()
    {
        return (size_t)slot_words() * sizeof(void*);
    }

    static_assert(!inline_storage || sizeof(T) <= TLS_SIZE * sizeof(void*),
        "fiber_local<T> does not fit in the inline slot array");

public:
    fiber_local()
    {
        if constexpr (inline_storage)
            m_id = tlsAlloc(nullptr, slot_words());
        else
            m_id = tlsAlloc(nullptr, 1, TLS_KIND_OBJECT);
    }

    fiber_local(const T& v)
    {
        if constexpr (inline_storage) {
            // Copy exactly sizeof(T) bytes into a zeroed word buffer: copying
            // slot_words() words straight from &v reads past small types.
            // Only units created after this point see the default; a slot
            // allocated later reads as zero in existing units.
            alignas(void*) unsigned char buf[slot_bytes()] = {};
            memcpy(buf, &v, sizeof(T));
            m_id = tlsAlloc((void**)buf, slot_words());
        } else {
            // Object slots are created lazily per unit, so the default has to
            // outlive every unit: it is process lifetime, like the fiber_local
            // itself.  (V8 declares these at namespace scope.)
            m_default = new T(v);
            m_id = tlsAlloc(nullptr, 1, TLS_KIND_OBJECT);
        }
    }

    fiber_local(const fiber_local&) = delete;
    fiber_local& operator=(const fiber_local&) = delete;

public:
    T& get() const
    {
        if constexpr (inline_storage)
            return *reinterpret_cast<T*>(tlsGetRef(m_id));
        else {
            void** slot = tlsGetRef(m_id);
            tls_object<T>* obj = static_cast<tls_object<T>*>(*slot);

            if (obj == nullptr) {
                obj = m_default ? new tls_object<T>(*m_default)
                                : new tls_object<T>();
                *slot = obj;
            }

            return obj->value;
        }
    }

    fiber_local& operator=(const T& v)
    {
        get() = v;
        return *this;
    }

    operator T() const
    {
        return get();
    }

    operator T&()
    {
        return get();
    }

    bool operator!() const
    {
        return !get();
    }

    T* operator&() const
    {
        return &get();
    }

    T& operator*() const
    {
        return get();
    }

    using Arrow = std::conditional_t<std::is_pointer_v<T>, T, T*>;

    Arrow operator->() const
    {
        if constexpr (std::is_pointer_v<T>)
            return get();
        else
            return &get();
    }

    T operator++()
    {
        T& v = get();
        v += 1;
        return v;
    }

    T operator++(int)
    {
        T& v = get();
        T old = v;
        v += 1;
        return old;
    }

    T operator--()
    {
        T& v = get();
        v -= 1;
        return v;
    }

    T operator--(int)
    {
        T& v = get();
        T old = v;
        v -= 1;
        return old;
    }

private:
    int m_id = -1;
    // Only used by object slots: per-unit values are constructed from it.
    // Never freed: fiber_local objects are process lifetime (see the ctor).
    T* m_default = nullptr;
};

template <typename T>
bool operator==(const T& lhs, const exlib::fiber_local<T>& rhs)
{
    return lhs == rhs.get();
}

template <typename T>
bool operator==(const exlib::fiber_local<T>& lhs, const T& rhs)
{
    return lhs.get() == rhs;
}

}
