/*
 * Shared helpers for the synchronization primitive tests.
 *
 * Every wait in these tests is bounded: a primitive that loses a wakeup has to
 * fail the test instead of hanging the whole binary.  Waiting is done with
 * Fiber::sleep(1), which suspends the calling fiber and hands the service
 * thread back to the scheduler instead of spinning on it.
 */

#pragma once

#include "exlib/include/hrtime.h"
#include "exlib/include/service.h"

#include <stdint.h>

// Milliseconds from the monotonic clock the exlib timer thread uses.
static inline int64_t sync_now_ms()
{
    return (int64_t)(exlib::_hrtime() / 1000000ULL);
}

// Waits on the calling fiber until pred() holds or ms elapse.  Returns false on
// timeout so the test can assert instead of blocking forever.
template <class Pred>
static inline bool sync_wait_until(Pred pred, int32_t ms = 10000)
{
    int64_t deadline = sync_now_ms() + ms;

    for (;;) {
        if (pred())
            return true;

        if (sync_now_ms() >= deadline)
            return false;

        exlib::Fiber::sleep(1);
    }
}

// Runs fn(arg) on a fresh native thread and waits for it to exit.  The caller
// blocks on join(), so the probe must not wait for a lock the caller holds:
// this helper is for trylock style probes and for probes that only take locks
// nobody else holds.
static inline void sync_run_on_thread(void (*fn)(void*), void* arg)
{
    exlib::Thread_base* thread = NULL;

    exlib::OSThread::Create(fn, arg, &thread);
    thread->join();
    thread->Unref();
}
