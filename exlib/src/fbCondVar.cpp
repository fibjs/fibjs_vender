/*
 *  fbCondVar.cpp
 *  Created on: Mar 19, 2012
 *
 *  Copyright (c) 2012 by Leo Hoo
 *  lion@9465.net
 */

#include "service.h"
#include "limits.h"

namespace exlib {

bool CondVar::wait(Locker& mtxExternal, int32_t ms)
{
    bool result;
    int32_t nSignalsWasLeft;
    int32_t nWaitersWasGone = 0;

    m_semBlockLock.wait();
    m_nWaitersBlocked.fetch_add(1, std::memory_order_relaxed);
    m_semBlockLock.post();

    mtxExternal.unlock();
    result = m_semBlockQueue.wait(ms);

    m_mtxUnblockLock.lock();
    nSignalsWasLeft = m_nWaitersToUnblock.load(std::memory_order_relaxed);
    if (0 != nSignalsWasLeft) {
        if (!result) {
            if (0 != m_nWaitersBlocked.load(std::memory_order_relaxed))
                m_nWaitersBlocked.fetch_sub(1, std::memory_order_relaxed);
            else
                m_nWaitersGone.fetch_add(1, std::memory_order_relaxed);
        }

        if (0 == (m_nWaitersToUnblock.fetch_sub(1, std::memory_order_relaxed) - 1)) {
            if (0 != m_nWaitersBlocked.load(std::memory_order_relaxed)) {
                m_semBlockLock.post();
                nSignalsWasLeft = 0;
            } else if (0 != (nWaitersWasGone = m_nWaitersGone.load(
                                    std::memory_order_relaxed)))
                m_nWaitersGone.store(0, std::memory_order_relaxed);
        }
    } else if (INT_MAX / 2
        == m_nWaitersGone.fetch_add(1, std::memory_order_relaxed) + 1) {
        // The counter is about to overflow: fold the timed-out waiters into
        // nWaitersBlocked under the registration permit.
        m_semBlockLock.wait();
        m_nWaitersBlocked.fetch_sub(m_nWaitersGone.load(std::memory_order_relaxed),
            std::memory_order_relaxed);

        m_semBlockLock.post();
        m_nWaitersGone.store(0, std::memory_order_relaxed);
    }
    m_mtxUnblockLock.unlock();

    if (1 == nSignalsWasLeft) {
        while (nWaitersWasGone--)
            m_semBlockQueue.wait();

        m_semBlockLock.post();
    }

    // abort_waiters() wakes the waiters so they can unwind, not so they can
    // keep using the condition: the external lock may be held by a fiber that
    // will never unlock it again, and one lock acquisition here can deadlock a
    // teardown. The waiter returns with the mutex NOT held, which is the one
    // place where the wait() contract is intentionally broken.
    if (!m_abortReacquire.load(std::memory_order_acquire))
        mtxExternal.lock();

    return result;
}

void CondVar::notify(bool bAll)
{
    int32_t nSignalsToIssue;

    // No registered waiter: the bookkeeping below would only take and release
    // m_mtxUnblockLock.  A waiter registers before it releases the user mutex,
    // so a notifier that holds that mutex cannot miss a registration; the
    // atomic makes the unlocked read well defined.
    if (m_nWaitersBlocked.load(std::memory_order_acquire) == 0)
        return;

    m_mtxUnblockLock.lock();

    int32_t blocked = m_nWaitersBlocked.load(std::memory_order_relaxed);

    if (0 != m_nWaitersToUnblock.load(std::memory_order_relaxed)) {
        if (0 == blocked) {
            m_mtxUnblockLock.unlock();
            return;
        }
        if (bAll) {
            nSignalsToIssue = blocked;
            m_nWaitersToUnblock.fetch_add(nSignalsToIssue,
                std::memory_order_relaxed);
            m_nWaitersBlocked.store(0, std::memory_order_relaxed);
        } else {
            nSignalsToIssue = 1;
            m_nWaitersToUnblock.fetch_add(1, std::memory_order_relaxed);
            m_nWaitersBlocked.fetch_sub(1, std::memory_order_relaxed);
        }
    } else if (blocked > m_nWaitersGone.load(std::memory_order_relaxed)) {
        // Take the registration permit before deciding: it excludes waiters
        // that are about to register and lets the timed-out ones be folded in.
        m_semBlockLock.wait();

        int32_t gone = m_nWaitersGone.load(std::memory_order_relaxed);
        if (0 != gone) {
            m_nWaitersBlocked.fetch_sub(gone, std::memory_order_relaxed);
            m_nWaitersGone.store(0, std::memory_order_relaxed);
        }

        if (bAll) {
            nSignalsToIssue = m_nWaitersBlocked.load(std::memory_order_relaxed);
            m_nWaitersToUnblock.store(nSignalsToIssue,
                std::memory_order_relaxed);
            m_nWaitersBlocked.store(0, std::memory_order_relaxed);
        } else {
            nSignalsToIssue = 1;
            m_nWaitersToUnblock.store(1, std::memory_order_relaxed);
            m_nWaitersBlocked.fetch_sub(1, std::memory_order_relaxed);
        }
    } else {
        m_mtxUnblockLock.unlock();
        return;
    }

    m_mtxUnblockLock.unlock();
    m_semBlockQueue.post(nSignalsToIssue);
}
}
