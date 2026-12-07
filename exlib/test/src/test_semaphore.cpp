/*
 * exlib::Semaphore is a permit counter with a waiter list:
 *
 *   post(n)     hands a permit to each queued waiter (FIFO) and stores what is
 *               left in m_count,
 *   wait(ms)    ms == 0 is trywait(), ms > 0 arms a Timer around the wait and
 *               returns false on expiry, any negative value blocks forever,
 *   trywait()   consumes a stored permit or reports false.
 *
 * The timed path is the delicate one: a waiting fiber is represented by a
 * Timer Task_base, so post() cannot resume it directly.  post() cancels the
 * timer through the timer thread, and the timer thread resumes the fiber from
 * its cancel path.  That makes "one wakeup per permit" the property to test:
 * an expired timer must not wake the fiber a second time, and a post that
 * races the deadline must leave the permit bookkeeping consistent.
 */

#include "gtest/gtest.h"
#include "test_sync_util.h"

#include "exlib/include/service.h"

namespace {

struct SemWaiter {
    exlib::Semaphore* sem;
    int32_t timeout;
    exlib::atomic* done;
    exlib::atomic* woken;    // wait() returned true
    exlib::atomic* timedout; // wait() returned false
    exlib::atomic* seq;      // optional wake order
    volatile int* order;
    int index;
};

static SemWaiter s_waiters[8];

static void sem_waiter(void* p)
{
    SemWaiter* waiter = (SemWaiter*)p;

    bool ret = waiter->sem->wait(waiter->timeout);

    if (ret)
        waiter->woken->inc();
    else
        waiter->timedout->inc();

    if (waiter->seq) {
        int slot = (int)waiter->seq->inc() - 1;
        waiter->order[slot] = waiter->index;
    }

    waiter->done->inc();
}

} // namespace

TEST(exlib_semaphore, initial_permits_are_consumed_by_trywait)
{
    exlib::Semaphore sem(2);

    EXPECT_EQ(sem.count(), 0); // no waiters
    EXPECT_TRUE(sem.trywait());
    EXPECT_TRUE(sem.trywait());
    EXPECT_FALSE(sem.trywait());
    EXPECT_FALSE(sem.trywait());
}

TEST(exlib_semaphore, post_stores_permits_while_idle)
{
    exlib::Semaphore sem;

    sem.post();
    sem.post(2);
    sem.post(0); // no-op, must not touch the counter

    EXPECT_EQ(sem.count(), 0);
    EXPECT_TRUE(sem.trywait());
    EXPECT_TRUE(sem.trywait());
    EXPECT_TRUE(sem.trywait());
    EXPECT_FALSE(sem.trywait());
}

// A negative count used to spin forever inside post() (cnt-- never reaches
// zero from a negative value) while holding the internal spinlock.
TEST(exlib_semaphore, negative_post_is_a_noop)
{
    exlib::Semaphore sem;

    sem.post(-1);
    sem.post(-100);
    EXPECT_EQ(sem.count(), 0);
    EXPECT_FALSE(sem.trywait());

    // The semaphore is still usable afterwards.
    sem.post();
    EXPECT_TRUE(sem.trywait());
    EXPECT_FALSE(sem.trywait());
}

// trywait() consumes a stored permit with a lock-free compare-exchange while
// post() adds permits under the waiter-list spinlock.  Some threads block in
// wait(ms) instead, so the slow path's re-check under the lock races the same
// consumers.  Four native threads draining one semaphore must never share a
// permit, and no permit may be lost between the two paths.
namespace {

struct TryConsumeProbe {
    exlib::Semaphore* sem;
    exlib::atomic* got;
    exlib::atomic* done;
    bool timed;
};

static void try_consume_all(void* p)
{
    TryConsumeProbe* probe = (TryConsumeProbe*)p;

    for (;;) {
        bool got = probe->timed ? probe->sem->wait(5) : probe->sem->trywait();

        if (got) {
            probe->got->inc();
            continue;
        }

        if (probe->done->value())
            return;
    }
}

} // namespace

TEST(exlib_semaphore, racing_trywait_consumes_each_permit_once)
{
    const int kPermits = 2000;
    const int kThreads = 4;

    exlib::Semaphore sem;
    exlib::atomic got;
    exlib::atomic done;
    static TryConsumeProbe probes[kThreads];
    exlib::Thread_base* threads[kThreads] = { NULL };

    for (int i = 0; i < kThreads; i++) {
        probes[i].sem = &sem;
        probes[i].got = &got;
        probes[i].done = &done;
        probes[i].timed = (i % 2) != 0;

        exlib::OSThread::Create(try_consume_all, &probes[i], &threads[i]);
    }

    // One permit at a time: every post() races the lock-free consumers.
    for (int i = 0; i < kPermits; i++)
        sem.post();

    done = 1;

    for (int i = 0; i < kThreads; i++) {
        threads[i]->join();
        threads[i]->Unref();
    }

    EXPECT_EQ(got.value(), kPermits);
    EXPECT_EQ(sem.count(), 0);
    EXPECT_FALSE(sem.trywait());
}

TEST(exlib_semaphore, wait_zero_is_trywait)
{
    exlib::Semaphore sem;

    EXPECT_FALSE(sem.wait(0));

    sem.post();
    EXPECT_TRUE(sem.wait(0));
    EXPECT_FALSE(sem.wait(0));
}

TEST(exlib_semaphore, post_wakes_a_blocked_fiber)
{
    exlib::Semaphore sem;
    exlib::atomic done;
    exlib::atomic woken;
    exlib::atomic timedout;

    s_waiters[0].sem = &sem;
    s_waiters[0].timeout = -1;
    s_waiters[0].done = &done;
    s_waiters[0].woken = &woken;
    s_waiters[0].timedout = &timedout;
    s_waiters[0].seq = NULL;
    s_waiters[0].order = NULL;
    s_waiters[0].index = 0;

    exlib::Service::CreateFiber(sem_waiter, &s_waiters[0], 128 * 1024, "sem-wait");

    ASSERT_TRUE(sync_wait_until([&] { return sem.count() == 1; }, 5000));
    EXPECT_EQ(done.value(), 0);

    sem.post();

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));
    EXPECT_EQ(woken.value(), 1);
    EXPECT_EQ(timedout.value(), 0);
    EXPECT_EQ(sem.count(), 0);
    // The permit went to the waiter, not into the counter.
    EXPECT_FALSE(sem.trywait());
}

TEST(exlib_semaphore, wait_with_timeout_reports_expiry)
{
    exlib::Semaphore sem;

    int64_t start = sync_now_ms();
    bool ret = sem.wait(20);
    int64_t elapsed = sync_now_ms() - start;

    EXPECT_FALSE(ret);
    EXPECT_GE(elapsed, 20);
    EXPECT_LT(elapsed, 2000);
    // The timer handler removed the waiter; it must not leak into the list.
    EXPECT_EQ(sem.count(), 0);
}

// A post that wins the race against the deadline cancels the timer and wakes
// the fiber through the timer thread's cancel path.
TEST(exlib_semaphore, post_cancels_a_pending_timeout)
{
    exlib::Semaphore sem;
    exlib::atomic done;
    exlib::atomic woken;
    exlib::atomic timedout;

    s_waiters[0].sem = &sem;
    s_waiters[0].timeout = 3000;
    s_waiters[0].done = &done;
    s_waiters[0].woken = &woken;
    s_waiters[0].timedout = &timedout;
    s_waiters[0].seq = NULL;
    s_waiters[0].order = NULL;
    s_waiters[0].index = 0;

    exlib::Service::CreateFiber(sem_waiter, &s_waiters[0], 128 * 1024, "sem-timed");

    ASSERT_TRUE(sync_wait_until([&] { return sem.count() == 1; }, 5000));

    int64_t start = sync_now_ms();
    sem.post();

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));
    int64_t elapsed = sync_now_ms() - start;

    EXPECT_EQ(woken.value(), 1);
    EXPECT_EQ(timedout.value(), 0);
    EXPECT_LT(elapsed, 1000); // woken by the post, not by the 3 s timeout
    EXPECT_EQ(sem.count(), 0);
    EXPECT_FALSE(sem.trywait()); // the permit was consumed by the waiter
}

// Run past the original deadline after the post: a stale timer must not revive
// the already woken fiber (that would resume a finished fiber).
TEST(exlib_semaphore, a_cancelled_timer_does_not_fire_late)
{
    exlib::Semaphore sem;
    exlib::atomic done;
    exlib::atomic woken;
    exlib::atomic timedout;

    s_waiters[0].sem = &sem;
    s_waiters[0].timeout = 30;
    s_waiters[0].done = &done;
    s_waiters[0].woken = &woken;
    s_waiters[0].timedout = &timedout;
    s_waiters[0].seq = NULL;
    s_waiters[0].order = NULL;
    s_waiters[0].index = 0;

    exlib::Service::CreateFiber(sem_waiter, &s_waiters[0], 128 * 1024, "sem-cancel");

    ASSERT_TRUE(sync_wait_until([&] { return sem.count() == 1; }, 5000));

    sem.post();
    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));

    // Outlive the original 30 ms deadline; the process has to stay sane.
    exlib::Fiber::sleep(80);

    EXPECT_EQ(done.value(), 1);
    EXPECT_EQ(woken.value(), 1);
    EXPECT_EQ(timedout.value(), 0);
    EXPECT_EQ(sem.count(), 0);
    EXPECT_FALSE(sem.trywait());
}

TEST(exlib_semaphore, a_late_post_after_expiry_keeps_the_permit)
{
    exlib::Semaphore sem;
    exlib::atomic done;
    exlib::atomic woken;
    exlib::atomic timedout;

    s_waiters[0].sem = &sem;
    s_waiters[0].timeout = 10;
    s_waiters[0].done = &done;
    s_waiters[0].woken = &woken;
    s_waiters[0].timedout = &timedout;
    s_waiters[0].seq = NULL;
    s_waiters[0].order = NULL;
    s_waiters[0].index = 0;

    exlib::Service::CreateFiber(sem_waiter, &s_waiters[0], 128 * 1024, "sem-expire");

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));
    EXPECT_EQ(timedout.value(), 1);
    EXPECT_EQ(woken.value(), 0);
    EXPECT_EQ(sem.count(), 0);

    // Nobody is waiting any more, so the permit is stored for the next wait.
    sem.post();
    EXPECT_TRUE(sem.trywait());
}

TEST(exlib_semaphore, post_wakes_waiters_in_fifo_order)
{
    exlib::Semaphore sem;
    exlib::atomic done;
    exlib::atomic woken;
    exlib::atomic timedout;
    exlib::atomic seq;
    static volatile int order[4];

    for (int i = 0; i < 4; i++)
        order[i] = -1;

    for (int i = 0; i < 4; i++) {
        s_waiters[i].sem = &sem;
        s_waiters[i].timeout = -1;
        s_waiters[i].done = &done;
        s_waiters[i].woken = &woken;
        s_waiters[i].timedout = &timedout;
        s_waiters[i].seq = &seq;
        s_waiters[i].order = order;
        s_waiters[i].index = i;

        exlib::Service::CreateFiber(sem_waiter, &s_waiters[i], 128 * 1024, "sem-fifo");

        // Each waiter is parked before the next one is created, so the queue
        // order is the creation order.
        ASSERT_TRUE(sync_wait_until([&] { return sem.count() == i + 1; }, 5000));
    }

    for (int i = 0; i < 4; i++) {
        sem.post();
        ASSERT_TRUE(sync_wait_until([&] { return done.value() == i + 1; }, 10000));
    }

    for (int i = 0; i < 4; i++)
        EXPECT_EQ(order[i], i);

    EXPECT_EQ(woken.value(), 4);
    EXPECT_EQ(sem.count(), 0);
}

TEST(exlib_semaphore, post_with_count_wakes_that_many_waiters)
{
    exlib::Semaphore sem;
    exlib::atomic done;
    exlib::atomic woken;
    exlib::atomic timedout;

    const int kWaiters = 8;

    for (int i = 0; i < kWaiters; i++) {
        s_waiters[i].sem = &sem;
        s_waiters[i].timeout = -1;
        s_waiters[i].done = &done;
        s_waiters[i].woken = &woken;
        s_waiters[i].timedout = &timedout;
        s_waiters[i].seq = NULL;
        s_waiters[i].order = NULL;
        s_waiters[i].index = i;

        exlib::Service::CreateFiber(sem_waiter, &s_waiters[i], 128 * 1024, "sem-batch");
    }

    ASSERT_TRUE(sync_wait_until([&] { return sem.count() == kWaiters; }, 5000));

    sem.post(kWaiters);

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == kWaiters; }, 30000));
    EXPECT_EQ(woken.value(), kWaiters);
    EXPECT_EQ(timedout.value(), 0);
    EXPECT_EQ(sem.count(), 0);
}

// Mix cancellations and expiries: short deadlines racing posts on four waiters.
namespace {

struct RaceProbe {
    exlib::Semaphore* sem;
    exlib::atomic* done;
    exlib::atomic* woken;
    exlib::atomic* timedout;
    exlib::atomic* premature;
    exlib::atomic rounds;
    int rounds_target;
};

static const int kRaceWaiters = 4;
static const int kRaceRounds = 20;

static RaceProbe s_race_probes[kRaceWaiters];

static void race_waiter(void* p)
{
    RaceProbe* probe = (RaceProbe*)p;

    for (int i = 0; i < probe->rounds_target; i++) {
        uint64_t start = exlib::_hrtime();
        bool ret = probe->sem->wait(1);
        uint64_t elapsed = exlib::_hrtime() - start;

        if (ret)
            probe->woken->inc();
        else {
            probe->timedout->inc();

            // A real deadline is armed at or after the request, so a timed out
            // wait can never return early.  A stray cancel token (or a timer
            // identified by a recycled address) shows up exactly here.
            if (elapsed + 10000 < 1000000ULL)
                probe->premature->inc();
        }

        probe->rounds.inc();
    }

    probe->done->inc();
}

} // namespace

TEST(exlib_semaphore, timed_waits_race_posts)
{
    exlib::Semaphore sem;
    exlib::atomic done;
    exlib::atomic woken;
    exlib::atomic timedout;
    exlib::atomic premature;

    for (int i = 0; i < kRaceWaiters; i++) {
        s_race_probes[i].sem = &sem;
        s_race_probes[i].done = &done;
        s_race_probes[i].woken = &woken;
        s_race_probes[i].timedout = &timedout;
        s_race_probes[i].premature = &premature;
        s_race_probes[i].rounds = 0;
        s_race_probes[i].rounds_target = kRaceRounds;

        exlib::Service::CreateFiber(race_waiter, &s_race_probes[i], 128 * 1024, "sem-race");
    }

    // Race a poster against the expiries until every round finished.
    int64_t deadline = sync_now_ms() + 30000;
    while (done.value() < kRaceWaiters && sync_now_ms() < deadline) {
        sem.post();
        exlib::Fiber::sleep(1);
    }

    ASSERT_EQ(done.value(), kRaceWaiters);

    int total = 0;
    for (int i = 0; i < kRaceWaiters; i++)
        total += (int)s_race_probes[i].rounds.value();

    EXPECT_EQ(total, kRaceWaiters * kRaceRounds);
    EXPECT_EQ(woken.value() + timedout.value(), kRaceWaiters * kRaceRounds);
    EXPECT_EQ(premature.value(), 0);
    EXPECT_EQ(sem.count(), 0);
}

// The cancel path keeps an index from the waiting task to its armed deadline.
// Re-arming the same task right after being woken has to replace that entry
// (and its position in the deadline map) without leaking or double firing.
namespace {

struct RearmProbe {
    exlib::Semaphore* sem;
    int32_t timeout;
    int rounds;
    exlib::atomic* woken;
    exlib::atomic* timedout;
    exlib::atomic* done;
};

static RearmProbe s_rearm;

static void rearm_waiter(void* p)
{
    RearmProbe* probe = (RearmProbe*)p;

    for (int i = 0; i < probe->rounds; i++) {
        if (probe->sem->wait(probe->timeout))
            probe->woken->inc();
        else
            probe->timedout->inc();
    }

    probe->done->inc();
}

} // namespace

TEST(exlib_semaphore, repeated_cancel_and_rearm)
{
    exlib::Semaphore sem;
    exlib::atomic woken;
    exlib::atomic timedout;
    exlib::atomic done;

    const int kRounds = 100;

    s_rearm.sem = &sem;
    s_rearm.timeout = 5000;
    s_rearm.rounds = kRounds;
    s_rearm.woken = &woken;
    s_rearm.timedout = &timedout;
    s_rearm.done = &done;

    exlib::Service::CreateFiber(rearm_waiter, &s_rearm, 128 * 1024, "sem-rearm");

    for (int i = 0; i < kRounds; i++) {
        // The waiter parks with a fresh timer every round; the allocator will
        // hand the same Timer address back over and over.
        ASSERT_TRUE(sync_wait_until([&] { return sem.count() == 1; }, 10000));

        sem.post();

        ASSERT_TRUE(sync_wait_until([&] { return woken.value() == i + 1; }, 10000));
    }

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));
    EXPECT_EQ(woken.value(), kRounds);
    EXPECT_EQ(timedout.value(), 0);
    EXPECT_EQ(sem.count(), 0);
}

namespace {

// Native thread counterpart of post_cancels_a_pending_timeout: the deadline is
// the one that wins, and the waiter has to be usable again right afterwards.
struct ThreadExpiryProbe {
    exlib::Semaphore* sem;
    bool expired;
    bool after;
    int64_t elapsed;
};

static void thread_expiry_waiter(void* p)
{
    ThreadExpiryProbe* probe = (ThreadExpiryProbe*)p;

    int64_t start = sync_now_ms();
    probe->expired = !probe->sem->wait(20);
    probe->elapsed = sync_now_ms() - start;

    probe->sem->post();
    probe->after = probe->sem->wait(1);
}

} // namespace

TEST(exlib_semaphore, wakes_a_native_thread)
{
    exlib::Semaphore sem;
    exlib::atomic done;
    exlib::atomic woken;
    exlib::atomic timedout;

    // The same probe a fiber runs; the timeout keeps a lost permit from
    // blocking join().
    SemWaiter* waiter = &s_waiters[4];

    waiter->sem = &sem;
    waiter->timeout = 5000;
    waiter->done = &done;
    waiter->woken = &woken;
    waiter->timedout = &timedout;
    waiter->seq = NULL;
    waiter->order = NULL;
    waiter->index = 4;

    exlib::Thread_base* thread = NULL;
    exlib::OSThread::Create(sem_waiter, waiter, &thread);

    ASSERT_TRUE(sync_wait_until([&] { return sem.count() == 1; }, 5000));

    sem.post();

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));

    thread->join();
    thread->Unref();

    EXPECT_EQ(woken.value(), 1);
    EXPECT_EQ(timedout.value(), 0);
    EXPECT_EQ(sem.count(), 0);
    EXPECT_FALSE(sem.trywait());
}

// A native thread that times out goes through the same embedded timer token as
// a fiber, but resumes through OSThread::resume() instead of the scheduler.
TEST(exlib_semaphore, timed_wait_expires_on_a_native_thread)
{
    exlib::Semaphore sem;
    ThreadExpiryProbe probe;

    probe.sem = &sem;
    probe.expired = false;
    probe.after = false;
    probe.elapsed = -1;

    sync_run_on_thread(thread_expiry_waiter, &probe);

    EXPECT_TRUE(probe.expired);
    EXPECT_GE(probe.elapsed, 20);
    EXPECT_LT(probe.elapsed, 2000);
    // The timer entry is embedded in the waiting object, so the semaphore has to
    // be usable again right after the expiry released it.
    EXPECT_TRUE(probe.after);
    EXPECT_EQ(sem.count(), 0);
    EXPECT_FALSE(sem.trywait());
}

// Fibers and native threads can wait on the same semaphore.  Every waiter is a
// Timer (all four are timed), so post() has to cancel four deadlines and let
// the timer thread resume two fibers and two OS threads.
TEST(exlib_semaphore, mixed_fiber_and_thread_waiters_each_get_a_permit)
{
    exlib::Semaphore sem;
    exlib::atomic done;
    exlib::atomic woken;
    exlib::atomic timedout;

    const int kFibers = 2;
    const int kThreads = 2;

    for (int i = 0; i < kFibers; i++) {
        s_waiters[i].sem = &sem;
        s_waiters[i].timeout = 5000; // timed: a lost permit fails, never hangs
        s_waiters[i].done = &done;
        s_waiters[i].woken = &woken;
        s_waiters[i].timedout = &timedout;
        s_waiters[i].seq = NULL;
        s_waiters[i].order = NULL;
        s_waiters[i].index = i;

        exlib::Service::CreateFiber(sem_waiter, &s_waiters[i], 128 * 1024, "sem-mix-f");

        ASSERT_TRUE(sync_wait_until([&] { return sem.count() == i + 1; }, 5000));
    }

    exlib::Thread_base* threads[kThreads];

    for (int i = 0; i < kThreads; i++) {
        // sem_waiter() only touches the semaphore and the counters, so a native
        // thread runs the same probe a fiber does.
        SemWaiter* waiter = &s_waiters[kFibers + i];

        waiter->sem = &sem;
        waiter->timeout = 5000;
        waiter->done = &done;
        waiter->woken = &woken;
        waiter->timedout = &timedout;
        waiter->seq = NULL;
        waiter->order = NULL;
        waiter->index = kFibers + i;
        threads[i] = NULL;

        exlib::OSThread::Create(sem_waiter, waiter, &threads[i]);

        ASSERT_TRUE(sync_wait_until([&] { return sem.count() == kFibers + i + 1; }, 5000));
    }

    for (int i = 0; i < kFibers + kThreads; i++)
        sem.post();

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == kFibers + kThreads; }, 20000));

    for (int i = 0; i < kThreads; i++) {
        threads[i]->join();
        threads[i]->Unref();
    }

    EXPECT_EQ(woken.value(), kFibers + kThreads);
    EXPECT_EQ(timedout.value(), 0);
    EXPECT_EQ(sem.count(), 0);
}

// post(n) hands one permit to every queued waiter and stores what is left, even
// when the waiters own a timer.
TEST(exlib_semaphore, post_with_count_stores_the_remainder)
{
    exlib::Semaphore sem;
    exlib::atomic done;
    exlib::atomic woken;
    exlib::atomic timedout;

    s_waiters[0].sem = &sem;
    s_waiters[0].timeout = 5000;
    s_waiters[0].done = &done;
    s_waiters[0].woken = &woken;
    s_waiters[0].timedout = &timedout;
    s_waiters[0].seq = NULL;
    s_waiters[0].order = NULL;
    s_waiters[0].index = 0;

    exlib::Service::CreateFiber(sem_waiter, &s_waiters[0], 128 * 1024, "sem-remainder");

    ASSERT_TRUE(sync_wait_until([&] { return sem.count() == 1; }, 5000));

    sem.post(3);

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));

    EXPECT_EQ(woken.value(), 1);
    EXPECT_EQ(timedout.value(), 0);
    EXPECT_TRUE(sem.trywait());
    EXPECT_TRUE(sem.trywait());
    EXPECT_FALSE(sem.trywait());
    EXPECT_EQ(sem.count(), 0);
}
