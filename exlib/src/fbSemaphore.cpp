/*
 *  fbSemaphore.cpp
 *  Created on: Mar 19, 2012
 *
 *  Copyright (c) 2012 by Leo Hoo
 *  lion@9465.net
 */

#include "service.h"
#include "fbSleep.h"

namespace exlib {

class Timer : public Task_base {
public:
    Timer(Semaphore* sem, Task_base* task, int32_t ms, bool& posted)
        : m_sem(sem)
        , m_posted(posted)
        , m_sleep(this, ms)
    {
        m_task = task;
        m_task->m_task = this;

        // The timer entry is embedded: a timed wait allocates only the Timer.
        Fiber::sleep_with_token(ms, this, &m_sleep);
    }

public:
    virtual void resume()
    {
        m_sem->remove(m_task);

        m_task->m_task = NULL;
        m_task->resume();

        delete this;
    }

    void post()
    {
        m_posted = true;
        Fiber::cancel_sleep(this);
    }

private:
    Semaphore* m_sem;
    bool& m_posted;
    SleepToken m_sleep;
};

bool Semaphore::wait(int32_t ms)
{
    bool posted = true;

    // A stored permit is the common case for a queue that is not empty and for
    // the CondVar's binary semaphores: take it with one compare-exchange
    // instead of entering the waiter-list spinlock.  trywait() is exactly that
    // loop, so a plain wait() costs the same as probing first.
    if (trywait())
        return true;

    if (ms == 0)
        return false;

    m_lock.lock();

    // Re-check under the lock: a lock-free consumer may have taken the permit
    // between the check above and the lock.  Consuming it with the same
    // compare-exchange keeps a blind decrement from racing that consumer into a
    // negative count.
    if (trywait()) {
        m_lock.unlock();
        return true;
    }

    Task_base* current = Thread_base::current();
    ex_assert(current != 0);

    if (ms > 0) {
        posted = false;
        new Timer(this, current, ms, posted);
    }

    m_blocks.putTail(current);
    current->suspend(m_lock);

    return posted;
}

void Semaphore::post(int32_t cnt)
{
    List<Task_base> blocks;
    Task_base* fb;

    // A zero count is a no-op, and a negative one used to spin forever in the
    // loop below: cnt-- never reaches zero from -1.  Reject both before taking
    // the lock.
    if (cnt <= 0)
        return;

    m_lock.lock();
    while (cnt--) {
        fb = m_blocks.getHead();
        if (fb == 0)
            // Release so a consumer that takes the permit with an acquire
            // compare-exchange sees everything the producer wrote before
            // post(); a plain relaxed increment would publish the permit but
            // not the data behind it.
            m_count.fetch_add(1, std::memory_order_release);
        else {
            if (fb->m_task)
                ((Timer*)fb->m_task)->post();
            else
                blocks.putTail(fb);
        }
    }
    m_lock.unlock();

    while ((fb = blocks.getHead()) != 0)
        fb->resume();
}

bool Semaphore::trywait()
{
    for (;;) {
        int32_t count = m_count.load(std::memory_order_relaxed);

        if (count <= 0)
            return false;

        if (m_count.compare_exchange_weak(count, count - 1,
                std::memory_order_acquire, std::memory_order_relaxed))
            return true;
    }
}
}
