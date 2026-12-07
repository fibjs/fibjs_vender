/*
 * exlib::Event is a one-way latch with a waiter list:
 *
 *   wait()   returns true immediately when m_set, otherwise queues the waiter
 *            and suspends it (a pulse can wake it later),
 *   set()    latches m_set and resumes every queued waiter,
 *   pulse()  resumes every queued waiter without latching,
 *   reset()  clears the latch.
 *
 * Waiters are resumed from a local list after the spinlock is dropped, so a
 * woken native thread can never preempt a resume while the event lock is held.
 */

#include "gtest/gtest.h"
#include "test_sync_util.h"

#include "exlib/include/service.h"

namespace {

struct EventWaiter {
    exlib::Event* ev;
    exlib::atomic* done;
    exlib::atomic* blocked; // 1 when wait() had to suspend
};

// Four slots: every test resets the two counters it uses.
static EventWaiter s_waiters[4];

static void event_waiter(void* p)
{
    EventWaiter* waiter = (EventWaiter*)p;

    if (!waiter->ev->wait())
        waiter->blocked->inc();

    waiter->done->inc();
}

} // namespace

TEST(exlib_event, starts_reset)
{
    exlib::Event ev;

    EXPECT_FALSE(ev.isSet());
    EXPECT_EQ(ev.count(), 0);
}

TEST(exlib_event, set_latches_until_reset)
{
    exlib::Event ev;

    ev.set();
    EXPECT_TRUE(ev.isSet());
    // A set event never blocks a late waiter.
    EXPECT_TRUE(ev.wait());
    EXPECT_TRUE(ev.wait());

    ev.reset();
    EXPECT_FALSE(ev.isSet());
}

TEST(exlib_event, wait_blocks_until_set)
{
    exlib::Event ev;
    exlib::atomic done;
    exlib::atomic blocked;

    s_waiters[0].ev = &ev;
    s_waiters[0].done = &done;
    s_waiters[0].blocked = &blocked;

    exlib::Service::CreateFiber(event_waiter, &s_waiters[0], 128 * 1024, "event-wait");

    ASSERT_TRUE(sync_wait_until([&] { return ev.count() == 1; }, 5000));
    EXPECT_EQ(done.value(), 0);

    ev.set();

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));
    EXPECT_EQ(blocked.value(), 1); // the waiter really suspended
    EXPECT_TRUE(ev.isSet());
    EXPECT_EQ(ev.count(), 0);
}

TEST(exlib_event, set_wakes_every_waiter)
{
    exlib::Event ev;
    exlib::atomic done;
    exlib::atomic blocked;

    const int kWaiters = 4;

    for (int i = 0; i < kWaiters; i++) {
        s_waiters[i].ev = &ev;
        s_waiters[i].done = &done;
        s_waiters[i].blocked = &blocked;

        exlib::Service::CreateFiber(event_waiter, &s_waiters[i], 128 * 1024, "event-wait");
    }

    ASSERT_TRUE(sync_wait_until([&] { return ev.count() == kWaiters; }, 5000));

    ev.set();

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == kWaiters; }, 30000));
    EXPECT_EQ(blocked.value(), kWaiters);
    EXPECT_TRUE(ev.isSet());
}

// pulse() is a broadcast without the latch: current waiters are released, the
// next waiter blocks again.
TEST(exlib_event, pulse_releases_waiters_without_latching)
{
    exlib::Event ev;
    exlib::atomic done;
    exlib::atomic blocked;

    s_waiters[0].ev = &ev;
    s_waiters[0].done = &done;
    s_waiters[0].blocked = &blocked;
    s_waiters[1].ev = &ev;
    s_waiters[1].done = &done;
    s_waiters[1].blocked = &blocked;

    exlib::Service::CreateFiber(event_waiter, &s_waiters[0], 128 * 1024, "event-wait");
    exlib::Service::CreateFiber(event_waiter, &s_waiters[1], 128 * 1024, "event-wait");

    ASSERT_TRUE(sync_wait_until([&] { return ev.count() == 2; }, 5000));

    ev.pulse();

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 2; }, 10000));
    EXPECT_EQ(blocked.value(), 2);
    EXPECT_FALSE(ev.isSet());

    // The latch is still clear, so a later waiter parks again.
    exlib::atomic done3;
    exlib::atomic blocked3;

    s_waiters[2].ev = &ev;
    s_waiters[2].done = &done3;
    s_waiters[2].blocked = &blocked3;

    exlib::Service::CreateFiber(event_waiter, &s_waiters[2], 128 * 1024, "event-wait");
    ASSERT_TRUE(sync_wait_until([&] { return ev.count() == 1; }, 5000));
    EXPECT_EQ(done3.value(), 0);

    ev.set();
    EXPECT_TRUE(sync_wait_until([&] { return done3.value() == 1; }, 10000));
    EXPECT_EQ(blocked3.value(), 1);
}

TEST(exlib_event, set_is_idempotent)
{
    exlib::Event ev;

    ev.set();
    ev.set();
    EXPECT_TRUE(ev.isSet());
    EXPECT_TRUE(ev.wait());

    ev.reset();
    ev.reset();
    EXPECT_FALSE(ev.isSet());
}

namespace {

struct ThreadEventProbe {
    exlib::Event* ev;
    exlib::atomic* done;
    bool result;
};

static void thread_event_waiter(void* p)
{
    ThreadEventProbe* probe = (ThreadEventProbe*)p;

    probe->result = probe->ev->wait();
    probe->done->inc();
}

} // namespace

// A native thread parks on the event semaphore; the latched resume path has to
// work for Thread_base waiters too, not only for fibers.
TEST(exlib_event, wakes_a_native_thread)
{
    exlib::Event ev;
    ThreadEventProbe probe;
    exlib::atomic done;

    probe.ev = &ev;
    probe.done = &done;
    probe.result = false;

    exlib::Thread_base* thread = NULL;
    exlib::OSThread::Create(thread_event_waiter, &probe, &thread);

    ASSERT_TRUE(sync_wait_until([&] { return ev.count() == 1; }, 5000));

    ev.set();

    // Event::wait() has no timeout, so only join after the probe reported the
    // wakeup: a lost wakeup fails the test instead of hanging the binary.
    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));

    thread->join();
    thread->Unref();

    EXPECT_FALSE(probe.result); // it did block
    EXPECT_TRUE(ev.isSet());
    EXPECT_EQ(ev.count(), 0);
}

namespace {

struct EventSetProbe {
    exlib::Event* ev;
};

static void set_event_from_thread(void* p)
{
    ((EventSetProbe*)p)->ev->set();
}

} // namespace

// set() from a native thread while a fiber is parked on the event: the resume
// has to cross the service boundary (the fiber is posted, not run inline on the
// setting thread).
TEST(exlib_event, set_from_a_native_thread_wakes_a_fiber)
{
    exlib::Event ev;
    exlib::atomic done;
    exlib::atomic blocked;

    s_waiters[0].ev = &ev;
    s_waiters[0].done = &done;
    s_waiters[0].blocked = &blocked;

    exlib::Service::CreateFiber(event_waiter, &s_waiters[0], 128 * 1024,
        "event-thread-set");

    ASSERT_TRUE(sync_wait_until([&] { return ev.count() == 1; }, 5000));
    EXPECT_EQ(done.value(), 0);

    EventSetProbe probe = { &ev };
    sync_run_on_thread(set_event_from_thread, &probe);

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));
    EXPECT_EQ(blocked.value(), 1);
    EXPECT_TRUE(ev.isSet());
    EXPECT_EQ(ev.count(), 0);
}

// The latch is a plain atomic store on the already-set fast path, so several
// threads calling set() concurrently must still wake the waiter exactly once.
TEST(exlib_event, concurrent_setters_wake_a_waiter_once)
{
    exlib::Event ev;
    exlib::atomic done;
    exlib::atomic blocked;
    exlib::Thread_base* threads[4] = { NULL, NULL, NULL, NULL };

    s_waiters[0].ev = &ev;
    s_waiters[0].done = &done;
    s_waiters[0].blocked = &blocked;

    exlib::Service::CreateFiber(event_waiter, &s_waiters[0], 128 * 1024,
        "event-set-race");

    ASSERT_TRUE(sync_wait_until([&] { return ev.count() == 1; }, 5000));

    EventSetProbe probe = { &ev };

    for (int i = 0; i < 4; i++)
        exlib::OSThread::Create(set_event_from_thread, &probe, &threads[i]);

    for (int i = 0; i < 4; i++) {
        threads[i]->join();
        threads[i]->Unref();
    }

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));

    exlib::Fiber::sleep(20);
    EXPECT_EQ(done.value(), 1);
    EXPECT_EQ(blocked.value(), 1);
    EXPECT_TRUE(ev.isSet());
    EXPECT_EQ(ev.count(), 0);
}
