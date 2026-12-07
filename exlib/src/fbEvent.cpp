/*
 *  fbEvent.cpp
 *  Created on: Mar 19, 2012
 *
 *  Copyright (c) 2012 by Leo Hoo
 *  lion@9465.net
 */

#include "service.h"

namespace exlib {

bool Event::wait(Task_base* current)
{
    // A latched event never blocks, so the common path does not touch the
    // waiter-list lock at all.
    if (m_set.load(std::memory_order_acquire))
        return true;

    m_lock.lock();
    if (!m_set.load(std::memory_order_relaxed)) {
        if (!current)
            current = Thread_base::current();
        ex_assert(current != 0);

        m_blocks.putTail(current);
        current->suspend(m_lock);

        return false;
    }

    m_lock.unlock();
    return true;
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
    // m_set is true only while the waiter list is empty (set() drains it under
    // the lock), so re-latching is just a store.
    if (m_set.load(std::memory_order_relaxed))
        return;

    List<Task_base> blocks;

    m_lock.lock();
    m_set.store(true, std::memory_order_release);
    m_blocks.getList(blocks);
    m_lock.unlock();

    Task_base* fb;
    while ((fb = blocks.getHead()) != 0)
        fb->resume();
}

void Event::reset()
{
    m_set.store(false, std::memory_order_release);
}

bool Event::isSet()
{
    return m_set.load(std::memory_order_acquire);
}
}
