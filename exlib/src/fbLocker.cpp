/*
 *  fbLocker.cpp
 *  Created on: Mar 19, 2012
 *
 *  Copyright (c) 2012 by Leo Hoo
 *  lion@9465.net
 */

#include "service.h"
#include <map>

#ifndef WIN32
#include <unistd.h>
#endif

namespace exlib {

// The uncontended path is a single compare-exchange on m_state; the spinlock is
// only taken when the lock is already owned.  Handoff stays exact: unlock()
// either releases the state word or transfers the owner to the head of the
// queue, so a waiter can never be resumed without owning the lock.
//
// The waiter bit is the piece that makes the fast path safe.  A waiter
// publishes kHasWaiters with a compare-exchange before it queues, so an unlock
// that races the publication either sees the bit (and takes the slow path) or
// wins the compare-exchange first, in which case the waiter's own
// compare-exchange fails and it retries as an immediate acquirer.
bool Locker::lock(Task_base* current)
{
    if (current == 0)
        current = Thread_base::current();

    ex_assert(current != 0);

    intptr_t state = m_state.load(std::memory_order_acquire);

    if (owner_of(state) == current) {
        // Recursive acquisition.  A non-recursive Locker keeps the historical
        // behaviour: a blocking second lock queues behind its own ownership and
        // deadlocks, which is what trylock() exists to avoid.
        if (m_recursive) {
            m_count.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    } else if (state == 0
        && m_state.compare_exchange_strong(state, (intptr_t)current,
            std::memory_order_acquire, std::memory_order_relaxed)) {
        m_count.store(1, std::memory_order_relaxed);
        return true;
    }

    return lock_slow(current);
}

bool Locker::lock_slow(Task_base* current)
{
    m_lock.lock();

    for (;;) {
        intptr_t state = m_state.load(std::memory_order_relaxed);

        if (state == 0) {
            // Claim the free lock first: kHasWaiters with no owner tells every
            // fast path that a waiter is about to take it, so a newcomer cannot
            // barge in between the release and this acquisition.  Only the
            // claimant can move the word from kHasWaiters to an owner, and the
            // claim happens while m_lock is held, so the plain store below has
            // no competitor.
            intptr_t expected = 0;

            if (!m_state.compare_exchange_strong(expected, kHasWaiters,
                    std::memory_order_acquire, std::memory_order_relaxed))
                continue;

            m_state.store((intptr_t)current, std::memory_order_relaxed);
            m_count.store(1, std::memory_order_relaxed);
            m_lock.unlock();
            return true;
        }

        // kHasWaiters without an owner is only visible to a thread that holds
        // m_lock, and the claimant above sets the owner before it releases it,
        // so any state seen here has an owner.  A fast path can observe the
        // claim, but it only uses that to take this slow path.
        ex_assert(owner_of(state) != 0);

        // About to queue: publish the waiter bit before touching the list.
        // unlock() backs off into its slow path as soon as it sees the bit, so
        // the handoff cannot be lost between the owner's release and the queue
        // insertion below.
        if (!(state & kHasWaiters)) {
            intptr_t expected = state;

            if (!m_state.compare_exchange_strong(expected, state | kHasWaiters,
                    std::memory_order_relaxed, std::memory_order_relaxed))
                continue;
        }

        m_blocks.putTail(current);

        // A sole waiter is handed the lock directly by the current owner, so
        // the wakeup is imminent: let a blocking unit poll for it before
        // parking.  Deeper in the queue the wait is at least one more handoff
        // away, and spinning there only burns CPU.
        current->suspend(m_lock, m_blocks.count() == 1);
        return false;
    }
}

bool Locker::trylock(Task_base* current)
{
    if (current == 0)
        current = Thread_base::current();

    ex_assert(current != 0);

    intptr_t state = m_state.load(std::memory_order_acquire);

    if (owner_of(state) == current) {
        if (!m_recursive)
            return false;

        m_count.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (state != 0)
        return false;

    if (!m_state.compare_exchange_strong(state, (intptr_t)current,
            std::memory_order_acquire, std::memory_order_relaxed))
        return false;

    m_count.store(1, std::memory_order_relaxed);
    return true;
}

void Locker::unlock(Task_base* current)
{
#if EXLIB_DEBUG
    if (current == 0)
        current = Thread_base::current();
#endif

    int32_t count = m_count.load(std::memory_order_relaxed);

    ex_assert(current != 0);
    ex_assert(owner_of(m_state.load(std::memory_order_relaxed)) == current);
    ex_assert(m_recursive || count == 1);
    ex_assert(count >= 1);

    if (count > 1) {
        m_count.store(count - 1, std::memory_order_relaxed);
        return;
    }

    // Last nesting level: zero the depth first.  The owner word is the
    // authority, and a task that acquires it right after the compare-exchange
    // below publishes its own depth of 1.
    m_count.store(0, std::memory_order_relaxed);

    // Release with one compare-exchange while nobody is queued.  `current` is
    // only resolved in a debug build (the release asserts are compiled out), so
    // the fast path looks for "an owner is set and no waiter is queued" instead
    // of comparing against the caller.
    //
    // The waiter bit is the handshake: a waiter publishes it with a
    // compare-exchange before it queues, so either this release wins and the
    // waiter's publication fails (it then retries as an immediate acquirer), or
    // the bit is already there and the lock has to be handed over below.
    intptr_t state = m_state.load(std::memory_order_relaxed);

    if (owner_of(state) != 0 && !(state & kHasWaiters)
        && m_state.compare_exchange_strong(state, 0, std::memory_order_release,
            std::memory_order_relaxed))
        return;

    // A waiter published kHasWaiters, so the lock has to be handed over
    // instead of released.
    m_lock.lock();

    Task_base* next = m_blocks.getHead();

    if (next) {
        // Keep the waiter bit when more waiters are still queued: the next
        // owner must take the handoff path on unlock as well.
        m_state.store((intptr_t)next | (m_blocks.empty() ? 0 : kHasWaiters),
            std::memory_order_relaxed);
        m_count.store(1, std::memory_order_relaxed);
    } else {
        // Unreachable: kHasWaiters is only published while holding this
        // spinlock, and the waiter queues before it releases it.  Release the
        // lock instead of leaving it consistently locked.
        ex_assert(next != 0);
        m_state.store(0, std::memory_order_relaxed);
    }

    m_lock.unlock();

    if (next)
        next->resume();
}

bool Locker::owned(Task_base* current)
{
    if (current == 0)
        current = Thread_base::current();

    ex_assert(current != 0);

    return owner_of(m_state.load(std::memory_order_relaxed)) == current;
}

bool Locker::abort(Task_base* current)
{
    if (current == 0)
        current = Thread_base::current();

    ex_assert(current != 0);

    bool found;

    // Serialized against both the queueing path in lock_slow() (it queues while
    // holding this spinlock) and unlock()'s handoff, so the waiter is either
    // still in the queue here or already owns the lock.
    m_lock.lock();

    found = m_blocks.has(current);

    if (found) {
        m_blocks.remove(current);

        // The waiter bit promises "someone is queued". The last waiter has to
        // retract it, otherwise the next unlock() takes the handoff path with an
        // empty queue (cheap, but it also trips the "a waiter published the bit,
        // so one must be queued" assert in a debug build). The owner, if any,
        // stays in the word.
        if (m_blocks.empty()) {
            intptr_t state = m_state.load(std::memory_order_relaxed);
            Task_base* owner = owner_of(state);

            if (owner != 0)
                m_state.store((intptr_t)owner, std::memory_order_relaxed);
        }
    }

    m_lock.unlock();

    // Outside the spinlock: resume() may run the waiter immediately on this
    // thread, and it must not find the lock held here.
    if (found)
        current->resume();

    return found;
}
}
