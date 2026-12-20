/*
 *  fbEvent.cpp
 *  Created on: Mar 19, 2012
 *
 *  Copyright (c) 2012 by Leo Hoo
 *  lion@9465.net
 */

#include "service.h"
#include "utils.h"

namespace exlib {

namespace {

inline void event_backoff(int32_t& spins)
{
    if (++spins < 100)
        cpu_pause();
    else {
        spins = 0;
        std::this_thread::yield();
    }
}

} // namespace

bool Event::wait(Task_base* current)
{
    int32_t spins = 0;

    for (;;) {
        int32_t state = m_state.load(std::memory_order_acquire);

        if (state == kStateSet)
            return true;

        if (state == kStateSetting) {
            event_backoff(spins);
            continue;
        }

        m_lock.lock();
        state = m_state.load(std::memory_order_acquire);

        if (state == kStateSet) {
            m_lock.unlock();
            return true;
        }

        if (state == kStateSetting) {
            m_lock.unlock();
            event_backoff(spins);
            continue;
        }

        if (!current)
            current = Thread_base::current();
        ex_assert(current != 0);

        m_blocks.putTail(current);
        current->suspend(m_lock);

        return false;
    }
}

void Event::pulse()
{
    List<Task_base> blocks;

    m_lock.lock();
    m_blocks.getList(blocks);
    m_lock.unlock();

    Task_base* fb;
    while ((fb = blocks.getHead()) != 0)
        fb->resume();
}

void Event::set()
{
    int32_t spins = 0;

    for (;;) {
        int32_t state = m_state.load(std::memory_order_acquire);

        if (state == kStateSet)
            return;

        if (state == kStateSetting) {
            event_backoff(spins);
            continue;
        }

        if (m_state.compare_exchange_weak(state, kStateSetting,
                std::memory_order_acq_rel, std::memory_order_acquire))
            break;
    }

    List<Task_base> blocks;

    m_lock.lock();
    m_blocks.getList(blocks);
    m_lock.unlock();

    // Publish only after the waiter list and the lock have been left behind.
    // A waiter observing kStateSet may return and release/reuse this object
    // immediately, so nothing below may touch the Event again.
    m_state.store(kStateSet, std::memory_order_release);

    Task_base* fb;
    while ((fb = blocks.getHead()) != 0)
        fb->resume();
}

void Event::reset()
{
    int32_t spins = 0;

    for (;;) {
        int32_t state = m_state.load(std::memory_order_acquire);

        if (state == kStateReset)
            return;

        if (state == kStateSetting) {
            event_backoff(spins);
            continue;
        }

        if (m_state.compare_exchange_weak(state, kStateReset,
                std::memory_order_acq_rel, std::memory_order_acquire))
            return;
    }
}

bool Event::isSet()
{
    int32_t spins = 0;

    for (;;) {
        int32_t state = m_state.load(std::memory_order_acquire);

        if (state == kStateSet)
            return true;

        if (state == kStateReset)
            return false;

        event_backoff(spins);
    }
}
}
