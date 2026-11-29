/*
 *  fbService.cpp
 *  Created on: Mar 19, 2012
 *
 *  Copyright (c) 2012 by Leo Hoo
 *  lion@9465.net
 */

#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>

#include "osconfig.h"
#include "service.h"
#include "thread.h"
#include "hrtime.h"
#include "fbSleep.h"

#include <map>

#ifndef WIN32
#include <cxxabi.h>
#include <dlfcn.h>
#endif

namespace exlib {

// A fiber sleep needs the switch context callback in addition to the plain
// token: the callback hands the token to the timer thread after the fiber has
// switched out.
class Sleeping : public SleepToken,
                 public Service::switchConextCallback {
public:
    Sleeping(Task_base* now, int32_t ms)
        : SleepToken(now, ms, true)
    {
    }

    virtual void invoke();
};

void Fiber::destroy()
{
    Thread_base::destroy();

    delete_fiber(m_ctx);
    delete this;
}

void Fiber::join()
{
    m_joins.wait();
}

void Fiber::suspend()
{
    m_pService->switchConext();
}

void Fiber::suspend(spinlock& lock)
{
    class cb : public Service::switchConextCallback {
    public:
        cb(spinlock& lock)
            : m_lock(lock)
        {
        }

    public:
        virtual void invoke()
        {
            m_lock.unlock();
        }

    private:
        spinlock& m_lock;
    } _cb(lock);

    m_pService->switchConext(&_cb);
}

void Fiber::resume()
{
    m_pService->post(this);
}

void Fiber::yield()
{
    class cb : public Service::switchConextCallback {
    public:
        cb(Fiber* fb)
            : m_fb(fb)
        {
        }

    public:
        virtual void invoke()
        {
            m_fb->m_pService->post(m_fb);
        }

    private:
        Fiber* m_fb;
    } _cb(this);

    m_pService->switchConext(&_cb);
}

class _timerThread : public OSThread {
public:
    void wait()
    {
        sleep_map::iterator e = m_tms.begin();

        if (e != m_tms.end())
            // Rounded up on purpose: a truncated millisecond leaves a
            // sub-millisecond remainder that TimedWait answers immediately,
            // which turns the timer thread into a spinner right before a
            // deadline.
            m_sem.TimedWait((int32_t)((e->first - m_tm + NANOS_PER_MICRO - 1) / NANOS_PER_MICRO));
        else
            m_sem.Wait();
    }

    virtual void Run()
    {
        while (1) {
            SleepToken* p;
            List<SleepToken> _acSleep;

            wait();

            m_tm = _hrtime();
            m_acSleep.getList(_acSleep);

            while ((p = _acSleep.getHead()) != NULL)
                if (p->m_tm >= 0) {
                    // One armed deadline per waiting unit: post() cancels
                    // through this index, so a second arm for the same target
                    // would orphan the older entry (it can no longer be
                    // cancelled) and its later fire would erase the index of
                    // the newer one.  Only reachable by misuse of
                    // Fiber::sleep(ms, unit) on a unit that is already parked.
                    ex_assert(m_armed.find(p->m_now) == m_armed.end());

                    p->m_entry = m_tms.insert(std::make_pair(m_tm + p->m_tm, p));
                    m_armed[p->m_now] = p;
                } else {
                    // Cancellation: the token names its target, so the armed
                    // entry is found through the index instead of scanning every
                    // deadline.
                    auto i = m_armed.find(p->m_now);

                    if (i != m_armed.end())
                        fire(i->second);

                    if (p->m_owned)
                        delete p;
                }

            while (true) {
                sleep_map::iterator e = m_tms.begin();

                if (e == m_tms.end() || e->first > m_tm)
                    break;

                fire(e->second);
            }
        }
    }

    void post(Task_base* now, int32_t ms)
    {
        post_token(new SleepToken(now, ms));
    }

    void cancel(Task_base* now)
    {
        post_token(new SleepToken(now, -1));
    }

    void post_token(SleepToken* token)
    {
        m_acSleep.putTail(token);
        m_sem.Post();
    }

private:
    // Unlinks an armed deadline and resumes its owner.  The entry leaves both
    // maps before resume(): nothing may reference a token whose owner runs, and
    // the index must never point at an in-flight timer.  An embedded token dies
    // with its owner (Semaphore's Timer deletes itself in resume()), so only an
    // owned one is freed here.
    void fire(SleepToken* s)
    {
        Task_base* target = s->m_now;
        bool owned = s->m_owned;

        m_armed.erase(target);
        m_tms.erase(s->m_entry);

        target->resume();

        if (owned)
            delete s;
    }

    OSSemaphore m_sem;
    int64_t m_tm;
    LockedList<SleepToken> m_acSleep;
    sleep_map m_tms;
    // Target -> armed sleep.  Looked up by the cancel token so a cancel costs a
    // map lookup instead of a scan over every armed timer; kept in step with
    // m_tms by the timer thread.
    std::map<Task_base*, SleepToken*> m_armed;
};
static _timerThread* s_timer;

void Sleeping::invoke()
{
    s_timer->post_token(this);
}

void init_timer()
{
    s_timer = new _timerThread();
    s_timer->start();
}

void Fiber::sleep(int32_t ms, Task_base* now)
{
    if (now == 0)
        now = current();

    ex_assert(now != 0);

    if (dynamic_cast<Fiber*>(now)) {
        if (ms <= 0)
            ((Fiber*)now)->yield();
        else
            ((Fiber*)now)->m_pService->switchConext(new Sleeping(now, ms));
        return;
    }

    // The timer thread owns the wakeup from here on: a ms <= 0 deadline fires
    // immediately, and a resume() is allowed to destroy the unit `now` points
    // at (coroutine.sleep()'s task deletes itself in resume()).  Decide whether
    // this unit has to block *before* the hand-over; touching `now` afterwards
    // is a use-after-free (measured: sync coroutine.sleep(0) in a loop crashed
    // in the dynamic_cast below once the timer won the race).
    bool bWait = dynamic_cast<OSThread*>(now) != NULL;

    // Without a fiber to switch to, sleep(0) and a negative value both mean
    // "re-arm immediately"; a negative value must not reach SleepToken, where it
    // would mean cancel.
    s_timer->post(now, ms <= 0 ? 0 : ms);

    if (bWait)
        now->suspend();
}

void Fiber::sleep_with_token(int32_t ms, Task_base* now, SleepToken* token)
{
    ex_assert(now != 0);
    ex_assert(token != NULL);
    // A fiber needs the switch context callback carried by its own token.
    ex_assert(dynamic_cast<Fiber*>(now) == NULL);

    // Same hand-over rule as sleep(): post_token() releases the token to the
    // timer thread, which may fire it (and run a resume() that destroys the
    // unit) before this function returns.
    bool bWait = dynamic_cast<OSThread*>(now) != NULL;

    token->m_now = now;
    token->m_tm = (ms <= 0 ? 0 : ms) * NANOS_PER_MICRO;
    token->m_owned = false;

    s_timer->post_token(token);

    if (bWait)
        now->suspend();
}

void Fiber::cancel_sleep(Task_base* now)
{
    s_timer->cancel(now);
}
}
