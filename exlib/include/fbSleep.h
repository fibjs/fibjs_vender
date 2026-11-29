/*
 *  fbSleep.h
 *
 *      Created on: Nov 29, 2026
 *          Author: lion
 *
 *  Timer entry shared by the fiber scheduler and the timed wait of the other
 *  synchronization primitives.
 *
 *  A SleepToken is both one entry of the timer thread's deadline map and the
 *  unit that moves through its token queue.  Fiber::sleep(ms) allocates one per
 *  sleep; a caller that already owns the waiting object can embed one instead
 *  (Semaphore's Timer does) and save an allocation, because nothing about the
 *  token is fiber specific.
 *
 *  Ownership: the timer thread is the only consumer.  A token with m_owned set
 *  is freed by it; an embedded token belongs to its owner, which has to keep it
 *  alive until the timer thread consumed it (the waiting object is only
 *  released from Timer::resume, i.e. after the token is gone).
 */

#pragma once

#include "fiber.h"
#include "hrtime.h"

#include <map>

namespace exlib {

class SleepToken;

typedef std::multimap<int64_t, SleepToken*> sleep_map;

class SleepToken : public linkitem {
public:
    // ms < 0 marks a cancellation request; it never arms a deadline.  `owned`
    // says whether the timer thread frees the token (see the ownership note
    // above).
    SleepToken(Task_base* now, int32_t ms, bool owned = true)
        : m_now(now)
        , m_tm(ms < 0 ? -1 : (int64_t)ms * NANOS_PER_MICRO)
        , m_owned(owned)
    {
    }

    // The timer thread deletes owned tokens through this base; a fiber sleep
    // token derives from it too (with the switch context callback as a second
    // base), so the destructor has to be virtual.
    virtual ~SleepToken()
    {
    }

public:
    Task_base* m_now;
    int64_t m_tm; // delay in nanoseconds, or -1 for a cancellation request
    bool m_owned;
    // Position in the timer thread's deadline map while the deadline is armed.
    sleep_map::iterator m_entry;
};
}
