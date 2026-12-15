/*
 *  thread.cpp
 *  Created on: Mar 19, 2012
 *
 *  Copyright (c) 2012 by Leo Hoo
 *  lion@9465.net
 */

#include <stdio.h>
#include <stdlib.h>
#include <stack>

#include "thread.h"
#include "fiber.h"

#ifndef _WIN32
#include <cxxabi.h>
#include <dlfcn.h>
#else
#include <process.h>
#endif

namespace exlib {

// How long suspend(spinlock&) spins for the handoff before parking when the
// caller marked the wakeup as imminent.  The loop body is one pause hint plus
// an acquire load; a few thousand iterations cover the short critical sections
// these primitives guard without burning meaningful CPU when the holder was
// descheduled.
static const int32_t kParkSpin = 2000;

#ifdef iPhone
class OSTls {
public:
    OSTls()
    {
        pthread_key_create(&m_index, NULL);
    }

    void* operator=(void* new_value)
    {
        pthread_setspecific(m_index, new_value);
        return new_value;
    }

    operator void*() const
    {
        return pthread_getspecific(m_index);
    }

    template <class T>
    operator T*() const
    {
        return (T*)pthread_getspecific(m_index);
    }

private:
    pthread_key_t m_index;
};

static OSTls th_current;
static OSTls th_current_task;

void set_current_task(Thread_base* task)
{
    th_current_task = task;
}

Thread_base* get_current_task()
{
    return (Thread_base*)th_current_task;
}
#else
static EXLIB_THREAD_LOCAL void* th_current;
static EXLIB_THREAD_LOCAL Thread_base* t_current_task = nullptr;
static EXLIB_THREAD_LOCAL void** t_current_tls = nullptr;

void set_current_task(Thread_base* task)
{
    t_current_task = task;
    t_current_tls = task ? task->m_tls : nullptr;
}

Thread_base* get_current_task()
{
    return t_current_task;
}

// Noinline: callers must not cache the TLS address across a suspension, a
// migrated fiber runs on a different OS thread afterwards.
EXLIB_NOINLINE void** tls_current_slots()
{
    void** slots = t_current_tls;

#ifndef EXLIB_TLS_UNCHECKED
    if (slots == nullptr)
        tls_abort_unbound();
#endif

    return slots;
}
#endif

Thread_base* Thread_base::current()
{
    return get_current_task();
}

void* OSThread::Entry(void* arg)
{
    OSThread* thread = reinterpret_cast<OSThread*>(arg);
    thread->save_stack_start();

    th_current = thread;
    set_current_task(thread);
    thread->Run();
    thread->Unref();

#ifdef _WIN32
    _endthreadex(0);
#endif

    return 0;
}

void OSThread::suspend()
{
    m_sem.Wait();
    m_wakeup.store(0, std::memory_order_relaxed);
}

// The owner's unlock posts the semaphore from another thread.  Parking
// immediately enters the kernel and deschedules this thread, which costs
// microseconds even when the handoff is only a few hundred nanoseconds away.
//
// When the caller says this unit is the next one to run, poll the wakeup flag
// first.  resume() publishes the flag before it posts the permit, so a flag
// that is seen can be observed a few instructions before the permit lands: the
// semaphore wait below then parks once and the in-flight post wakes it.  The
// flag is only an optimisation; a missed one just falls through to the normal
// blocking wait.
void OSThread::suspend(spinlock& lock, bool spin)
{
    lock.unlock();

    if (spin) {
        for (int32_t i = 0; i < kParkSpin; i++) {
            if (m_wakeup.load(std::memory_order_acquire))
                break;

            cpu_pause();
        }
    }

    m_sem.Wait();
    m_wakeup.store(0, std::memory_order_relaxed);
}

void OSThread::suspend(spinlock& lock)
{
    suspend(lock, false);
}

void OSThread::resume()
{
    // Publish the wakeup flag before releasing the semaphore.  Once the permit
    // is posted the woken unit can run to completion and destroy itself (a
    // pool worker retiring on timeout does exactly that), so touching
    // `m_wakeup` after the post is a store into a freed block: the x64 CI heap
    // corruption was this store landing on a glibc chunk that had already been
    // recycled into a V8 marking worklist segment.  With the flag written
    // first the target is still parked when the flag is touched.
    m_wakeup.store(1, std::memory_order_release);
    m_sem.Post();
}

void OSThread::yield()
{
    sleep(0);
}

OSThread* OSThread::current()
{
    return (OSThread*)th_current;
}

void OSThread::bindCurrent()
{
    save_stack_start();

    ex_assert(thread_ == 0);

    Ref();
    th_current = this;
    set_current_task(this);

#ifdef _WIN32
    thread_ = GetCurrentThread();
    thread_id = GetCurrentThreadId();
#else
    thread_ = pthread_self();
#endif
}

void OSThread::destroy()
{
    Thread_base::destroy();
    delete this;
}

#ifdef _WIN32

OSThread::OSThread()
    : thread_(0)
{
}

void OSThread::start()
{
    ex_assert(thread_ == 0);
    Ref();
    thread_ = (HANDLE)_beginthreadex(NULL, 0, (unsigned(__stdcall*)(void*))Entry,
        this, 0, &thread_id);
}

void OSThread::join()
{
    ex_assert(thread_ != 0);

    WaitForSingleObject(thread_, INFINITE);
}

OSThread::~OSThread()
{
    if (thread_) {
        CloseHandle(thread_);
        thread_ = NULL;
    }
}

#else

OSThread::OSThread()
    : thread_(0)
{
}

void OSThread::start()
{
    ex_assert(thread_ == 0);
    Ref();
    pthread_create(&thread_, NULL, Entry, this);
}

void OSThread::join()
{
    ex_assert(thread_ != 0);

    pthread_join(thread_, NULL);

    // pthread_join() reaps the thread: its id is not usable any more, and the
    // control block behind it may already be gone (musl and bionic release it,
    // glibc only keeps it alive by accident). Detaching a reaped thread in the
    // destructor faults there, so forget the id here instead of handing it to
    // pthread_detach() later.
    thread_ = (pthread_t)NULL;
}

OSThread::~OSThread()
{
    if (thread_) {
        // Never joined: let the thread release its own resources when it ends.
        pthread_detach(thread_);
        thread_ = (pthread_t)NULL;
    }
}

#endif
}
