/*
 *  fiber.h
 *  Created on: Mar 19, 2012
 *
 *  Copyright (c) 2012 by Leo Hoo
 *  lion@9465.net
 */

#pragma once

#include "osconfig.h"
#include <stdint.h>
#include <string.h>
#include <string>
#include "ex_assert.h"
#include "list.h"
#include "fbTls.h"
#include "fbStack.h"

namespace exlib {

class Locker;

class Task_base : public linkitem {
public:
    virtual ~Task_base()
    {
    }

public:
    virtual void suspend()
    {
    }

    virtual void suspend(spinlock& lock)
    {
        lock.unlock();
    }

    virtual void resume() = 0;

public:
    Task_base* m_task = NULL;
};

class Thread_base : public Task_base {
public:
    Thread_base();
    virtual ~Thread_base();

public:
    virtual void join()
    {
    }

    void save_stack_start()
    {
        ex_assert(m_stack_start == 0);

        intptr_t stack_value;
        m_stack_start = (intptr_t)&stack_value + sizeof(stack_value) * 6;

        // Keep the ownership model in sync: a unit that starts running without
        // a descriptor (borrowed native stack) still gets a usable top address.
        if (m_stack_desc.stack_start == 0)
            m_stack_desc.stack_start = (uintptr_t)m_stack_start;
    }

    intptr_t stack_start()
    {
        ex_assert(m_stack_start != 0);
        return m_stack_start;
    }

    static Thread_base* current();

    // ---- stack ownership model -----------------------------------------
    const StackDescriptor& stack_desc() const
    {
        return m_stack_desc;
    }

    void set_stack_desc(const StackDescriptor& desc)
    {
        m_stack_desc = desc;
        if (m_stack_start != 0 && m_stack_desc.stack_start == 0)
            m_stack_desc.stack_start = (uintptr_t)m_stack_start;
    }

    uint64_t stack_id() const
    {
        return m_stack_desc.stack_id;
    }

    const char* stack_name() const
    {
        return m_stack_desc.debug_name;
    }

    // Bytes of this unit's stack currently in use; 0 when the bounds or the
    // current stack pointer are outside the known stack (e.g. never captured).
    size_t stack_used_estimate() const
    {
        if (!m_stack_desc.valid() || m_stack_start == 0)
            return 0;

        uintptr_t sp = stack_pointer_now();

        if (!m_stack_desc.contains(sp))
            return 0;

        uintptr_t start = (uintptr_t)m_stack_start;

        if (sp >= start)
            return 0;

        return (size_t)(start - sp);
    }

    size_t stack_remaining_estimate() const
    {
        size_t used;

        if (!m_stack_desc.valid())
            return 0;

        used = stack_used_estimate();
        if (used >= m_stack_desc.usable_size)
            return 0;

        return m_stack_desc.usable_size - used;
    }

public:
    void Ref()
    {
        refs_.inc();
    }

    void Unref()
    {
        if (refs_.dec() == 0)
            destroy();
    }

protected:
    virtual void destroy()
    {
    }

public:
    void* m_tls[TLS_SIZE];

private:
    intptr_t m_stack_start;
    StackDescriptor m_stack_desc;
    atomic refs_;
};

class Locker {
public:
    Locker(bool recursive = true)
        : m_recursive(recursive)
        , m_count(0)
        , m_locker(0)
    {
    }

public:
    bool lock(Task_base* current = NULL);
    void unlock(Task_base* current = NULL);
    bool trylock(Task_base* current = NULL);
    bool owned(Task_base* current = NULL);

    int32_t count()
    {
        int32_t cnt;

        m_lock.lock();
        cnt = m_blocks.count();
        m_lock.unlock();

        return cnt;
    }

private:
    bool canlock(Task_base* current = NULL)
    {
        return !(m_locker && (!m_recursive || current != m_locker));
    }

private:
    bool m_recursive;
    int32_t m_count;
    spinlock m_lock;
    List<Task_base> m_blocks;
    Task_base* m_locker;
};

class autoLocker {
public:
    autoLocker(Locker& l)
        : m_l(l)
    {
        m_l.lock();
    }

    ~autoLocker()
    {
        m_l.unlock();
    }

private:
    Locker& m_l;
};

class Event {
public:
    Event()
    {
        m_set = false;
    }

public:
    bool wait(Task_base* current = NULL);
    void pulse();
    void set();
    void reset();
    bool isSet();

    int32_t count()
    {
        int32_t cnt;

        m_lock.lock();
        cnt = m_blocks.count();
        m_lock.unlock();

        return cnt;
    }

private:
    bool m_set;
    spinlock m_lock;
    List<Task_base> m_blocks;
};

class RWLocker {
public:
    RWLocker()
        : m_count(0)
    {
        m_ready.set();
    }

public:
    void rdlock();
    void wrlock();
    void rdunlock();
    void wrunlock();
    bool tryrdlock();
    bool trywrlock();

private:
    int32_t m_count;
    spinlock m_reader;
    Locker m_writer;
    Event m_ready;
};

class Semaphore {
public:
    Semaphore(int32_t count = 0)
        : m_count(count)
    {
    }

public:
    bool wait(int32_t ms = -1);
    bool trywait();
    void post(int32_t cnt = 1);

    int32_t count()
    {
        int32_t cnt;

        m_lock.lock();
        cnt = m_blocks.count();
        m_lock.unlock();

        return cnt;
    }

    bool remove(Task_base* task)
    {
        bool found;
        m_lock.lock();
        found = m_blocks.has(task);
        if (found)
            m_blocks.remove(task);
        m_lock.unlock();

        return found;
    }

private:
    int32_t m_count;
    spinlock m_lock;
    List<Task_base> m_blocks;
};

class CondVar {
public:
    CondVar()
        : m_semBlockLock(1)
        , m_nWaitersBlocked(0)
    {
    }

public:
    bool wait(Locker& mtxExternal, int32_t ms = -1);
    void notify(bool bAll);

    void notify_one()
    {
        notify(false);
    }

    void notify_all()
    {
        notify(true);
    }

    int32_t count()
    {
        return m_semBlockQueue.count();
    }

private:
    // m_semBlockLock is not a plain mutex but a permit transfer: notify() leaves
    // it held and the last woken waiter releases it, and a waiter may run
    // m_semBlockQueue.wait() while holding it.  It has to stay a semaphore; a
    // spinlock here would deadlock against a waiter that suspends on the same
    // service thread.
    Semaphore m_semBlockLock;
    Semaphore m_semBlockQueue;
    // Must stay a (fiber aware) Locker: notify() takes it before waiting on
    // m_semBlockLock, so a fiber may be suspended while holding this.  A
    // spinlock would block the whole service thread until the suspended holder
    // runs again.
    Locker m_mtxUnblockLock;
    int32_t m_nWaitersGone = 0;
    int32_t m_nWaitersBlocked = 0;
    int32_t m_nWaitersToUnblock = 0;
};

template <class T>
class Queue {
public:
    void put(T* pNew)
    {
        m_list.putTail(pNew);
        m_sem.post();
    }

    T* get()
    {
        m_sem.wait();
        return m_list.getHead();
    }

    T* tryget()
    {
        if (!m_sem.trywait())
            return 0;
        return m_list.getHead();
    }

    bool empty()
    {
        return m_list.empty();
    }

    int32_t count()
    {
        return m_list.count();
    }

public:
    LockedList<T> m_list;
    Semaphore m_sem;
};

#define FIBER_STACK_SIZE (65536 * 2)
typedef void (*fiber_func)(void*);

class Service;

class SleepToken;

class Fiber : public Thread_base {
public:
    Fiber(Service* pService, fiber_func func, void* data)
        : m_pService(pService)
        , m_func(func)
        , m_data(data)
    {
        m_ctx = NULL;
        memset(&name_, 0, sizeof(name_));
    }

public:
    virtual void suspend();
    virtual void suspend(spinlock& lock);
    virtual void resume();

    virtual void join();
    void yield();

private:
    virtual void destroy();

public:
    void set_name(const char* name)
    {
        strncpy(name_, name, sizeof(name_));
        name_[sizeof(name_) - 1] = '\0';
    }

    const char* name()
    {
        return name_;
    }

public:
    static void sleep(int32_t ms, Task_base* now = 0);
    static void cancel_sleep(Task_base* now);

    // Internal: pause `now` using a token the caller owns (it must stay alive
    // until the timer thread consumed it).  Only for non fiber units; a fiber
    // needs the switch context callback its own token carries.
    static void sleep_with_token(int32_t ms, Task_base* now, SleepToken* token);

public:
    void* m_ctx;
    Event m_joins;
    Service* m_pService;
    fiber_func m_func;
    void* m_data;
    char name_[16];

#if EXLIB_DEBUG
    linkitem m_link;
#endif
};
}
