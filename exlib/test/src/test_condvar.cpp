/*
 * exlib::CondVar is the classic "two semaphores plus a waiter counter"
 * condition variable (the algorithm pthread-win32 and boost use on Windows):
 *
 *   m_semBlockLock          binary semaphore guarding m_nWaitersBlocked
 *   m_semBlockQueue         the queue waiters block on; notify() posts N permits
 *   m_mtxUnblockLock        serializes the wakeup decision with the bookkeeping
 *   m_nWaitersBlocked       waiters that entered wait()
 *   m_nWaitersToUnblock     permits issued but not yet consumed
 *   m_nWaitersGone          waiters that timed out; adjusted lazily
 *
 * wait() registers the waiter *before* releasing the user mutex, which is what
 * makes a notify that arrives between "release" and "park" impossible to lose.
 * The bookkeeping exists to keep "permits issued" and "waiters woken" equal
 * when a timeout races a notify; a mismatch shows up as a hung waiter, so the
 * tests below use predicate loops with a bounded timeout and count a lost
 * signal explicitly.
 */

#include "gtest/gtest.h"
#include "test_sync_util.h"

#include "exlib/include/service.h"

namespace {

struct CvState {
    exlib::Locker lock;
    exlib::CondVar cv;
};

struct CvWaiter {
    exlib::Locker* lock;
    exlib::CondVar* cv;
    int32_t timeout;
    int locks; // nesting levels taken before wait()
    exlib::atomic* done;
    exlib::atomic* signaled;
    exlib::atomic* timedout;
    exlib::atomic* owned; // wait() returned with the mutex held
    exlib::atomic* seq;
    volatile int* order;
    int index;
};

static CvWaiter s_waiters[8];

static void cv_waiter(void* p)
{
    CvWaiter* waiter = (CvWaiter*)p;

    for (int i = 0; i < waiter->locks; i++)
        waiter->lock->lock();

    bool ret = waiter->cv->wait(*waiter->lock, waiter->timeout);

    if (waiter->lock->owned())
        waiter->owned->inc();

    for (int i = 0; i < waiter->locks; i++)
        waiter->lock->unlock();

    if (ret)
        waiter->signaled->inc();
    else
        waiter->timedout->inc();

    if (waiter->seq) {
        int slot = (int)waiter->seq->inc() - 1;
        waiter->order[slot] = waiter->index;
    }

    waiter->done->inc();
}

static void reset_waiter(CvWaiter* waiter, CvState* state, int32_t timeout)
{
    waiter->lock = &state->lock;
    waiter->cv = &state->cv;
    waiter->timeout = timeout;
    waiter->locks = 1;
    waiter->seq = NULL;
    waiter->order = NULL;
}

} // namespace

TEST(exlib_condvar, wait_releases_and_reacquires_the_mutex)
{
    CvState state;
    exlib::atomic done;
    exlib::atomic signaled;
    exlib::atomic timedout;
    exlib::atomic owned;

    reset_waiter(&s_waiters[0], &state, -1);
    s_waiters[0].done = &done;
    s_waiters[0].signaled = &signaled;
    s_waiters[0].timedout = &timedout;
    s_waiters[0].owned = &owned;

    exlib::Service::CreateFiber(cv_waiter, &s_waiters[0], 128 * 1024, "cv-wait");

    ASSERT_TRUE(sync_wait_until([&] { return state.cv.count() == 1; }, 5000));

    // The waiter is parked inside wait(): the mutex must be free.
    EXPECT_FALSE(state.lock.owned());
    ASSERT_TRUE(state.lock.trylock());
    state.lock.unlock();

    state.lock.lock();
    state.cv.notify_one();
    state.lock.unlock();

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));
    EXPECT_EQ(signaled.value(), 1);
    EXPECT_EQ(timedout.value(), 0);
    EXPECT_EQ(owned.value(), 1);
    EXPECT_EQ(state.cv.count(), 0);
}

TEST(exlib_condvar, notify_one_wakes_exactly_one_waiter)
{
    CvState state;
    exlib::atomic done;
    exlib::atomic signaled;
    exlib::atomic timedout;
    exlib::atomic owned;

    const int kWaiters = 3;

    for (int i = 0; i < kWaiters; i++) {
        reset_waiter(&s_waiters[i], &state, -1);
        s_waiters[i].done = &done;
        s_waiters[i].signaled = &signaled;
        s_waiters[i].timedout = &timedout;
        s_waiters[i].owned = &owned;
        s_waiters[i].index = i;

        exlib::Service::CreateFiber(cv_waiter, &s_waiters[i], 128 * 1024, "cv-wait");
    }

    ASSERT_TRUE(sync_wait_until([&] { return state.cv.count() == kWaiters; }, 5000));

    state.cv.notify_one();
    // One permit was issued, so exactly one waiter left the queue.
    EXPECT_EQ(state.cv.count(), kWaiters - 1);

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));

    exlib::Fiber::sleep(20);
    EXPECT_EQ(done.value(), 1); // ... and the others stayed parked

    state.cv.notify_all();
    ASSERT_TRUE(sync_wait_until([&] { return done.value() == kWaiters; }, 10000));

    EXPECT_EQ(signaled.value(), kWaiters);
    EXPECT_EQ(timedout.value(), 0);
    EXPECT_EQ(owned.value(), kWaiters);
    EXPECT_EQ(state.cv.count(), 0);
}

// A condition variable is not an event: a notify with nobody waiting is gone.
TEST(exlib_condvar, notify_without_waiters_is_not_stored)
{
    CvState state;

    state.cv.notify_one();
    state.cv.notify_all();

    exlib::atomic done;
    exlib::atomic signaled;
    exlib::atomic timedout;
    exlib::atomic owned;

    reset_waiter(&s_waiters[0], &state, 20);
    s_waiters[0].done = &done;
    s_waiters[0].signaled = &signaled;
    s_waiters[0].timedout = &timedout;
    s_waiters[0].owned = &owned;

    exlib::Service::CreateFiber(cv_waiter, &s_waiters[0], 128 * 1024, "cv-wait");

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));
    EXPECT_EQ(signaled.value(), 0);
    EXPECT_EQ(timedout.value(), 1);
    EXPECT_EQ(owned.value(), 1); // the mutex is held again after the timeout
    EXPECT_EQ(state.cv.count(), 0);
}

TEST(exlib_condvar, zero_timeout_is_an_immediate_expiry)
{
    CvState state;

    state.lock.lock();

    int64_t start = sync_now_ms();
    EXPECT_FALSE(state.cv.wait(state.lock, 0));
    EXPECT_LT(sync_now_ms() - start, 2000);
    EXPECT_TRUE(state.lock.owned());

    state.lock.unlock();

    // The "waiter gone" bookkeeping recorded by the zero timeout must not
    // swallow the next real signal.
    exlib::atomic done;
    exlib::atomic signaled;
    exlib::atomic timedout;
    exlib::atomic owned;

    reset_waiter(&s_waiters[0], &state, -1);
    s_waiters[0].done = &done;
    s_waiters[0].signaled = &signaled;
    s_waiters[0].timedout = &timedout;
    s_waiters[0].owned = &owned;

    exlib::Service::CreateFiber(cv_waiter, &s_waiters[0], 128 * 1024, "cv-wait");
    ASSERT_TRUE(sync_wait_until([&] { return state.cv.count() == 1; }, 5000));

    state.cv.notify_one();

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));
    EXPECT_EQ(signaled.value(), 1);
    EXPECT_EQ(timedout.value(), 0);
}

TEST(exlib_condvar, waiter_blocks_reacquiring_after_a_timeout)
{
    CvState state;
    exlib::atomic done;
    exlib::atomic signaled;
    exlib::atomic timedout;
    exlib::atomic owned;

    reset_waiter(&s_waiters[0], &state, 30);
    s_waiters[0].done = &done;
    s_waiters[0].signaled = &signaled;
    s_waiters[0].timedout = &timedout;
    s_waiters[0].owned = &owned;

    state.lock.lock();
    exlib::Service::CreateFiber(cv_waiter, &s_waiters[0], 128 * 1024, "cv-wait");
    // Let the waiter run, take the mutex and park on the condition.
    state.lock.unlock();

    ASSERT_TRUE(sync_wait_until([&] { return state.cv.count() == 1; }, 5000));

    // Grab the mutex again before the deadline expires: the waiter can time out
    // but must not return before it owns the mutex again.
    ASSERT_TRUE(state.lock.trylock());
    exlib::Fiber::sleep(80);
    EXPECT_EQ(done.value(), 0);

    state.lock.unlock();

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));
    EXPECT_EQ(timedout.value(), 1);
    EXPECT_EQ(signaled.value(), 0);
    EXPECT_EQ(owned.value(), 1);
}

// pthread style: notify while holding the mutex.  The woken waiter must block
// on reacquisition until the notifier releases it.
TEST(exlib_condvar, notify_while_holding_the_mutex)
{
    CvState state;
    exlib::atomic done;
    exlib::atomic signaled;
    exlib::atomic timedout;
    exlib::atomic owned;

    reset_waiter(&s_waiters[0], &state, -1);
    s_waiters[0].done = &done;
    s_waiters[0].signaled = &signaled;
    s_waiters[0].timedout = &timedout;
    s_waiters[0].owned = &owned;

    state.lock.lock();
    exlib::Service::CreateFiber(cv_waiter, &s_waiters[0], 128 * 1024, "cv-wait");
    state.lock.unlock();

    ASSERT_TRUE(sync_wait_until([&] { return state.cv.count() == 1; }, 5000));

    state.lock.lock();
    state.cv.notify_one();

    exlib::Fiber::sleep(20);
    EXPECT_EQ(done.value(), 0); // still waiting for the mutex

    state.lock.unlock();

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));
    EXPECT_EQ(signaled.value(), 1);
    EXPECT_EQ(owned.value(), 1);
}

// wait() releases exactly one Locker nesting level: with a recursive locker
// held twice, another waiter still cannot enter while the waiter is parked.
TEST(exlib_condvar, wait_releases_one_nesting_level_only)
{
    CvState state;
    exlib::atomic done;
    exlib::atomic owned;

    // A dedicated probe takes the lock twice and then waits with a timeout.
    struct NestedProbe {
        CvState* state;
        exlib::atomic* done;
        exlib::atomic* owned;
    };
    static NestedProbe nested;

    static auto nested_waiter = [](void* p) {
        NestedProbe* probe = (NestedProbe*)p;

        probe->state->lock.lock();
        probe->state->lock.lock();

        probe->state->cv.wait(probe->state->lock, 30);

        if (probe->state->lock.owned())
            probe->owned->inc();

        probe->state->lock.unlock();
        probe->state->lock.unlock();

        probe->done->inc();
    };

    nested.state = &state;
    nested.done = &done;
    nested.owned = &owned;

    exlib::Service::CreateFiber(nested_waiter, &nested, 128 * 1024, "cv-nested");

    ASSERT_TRUE(sync_wait_until([&] { return state.cv.count() == 1; }, 5000));

    // One level is still held by the waiter: nobody else can take the mutex.
    EXPECT_FALSE(state.lock.trylock());

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));
    EXPECT_EQ(owned.value(), 1);

    // Both levels are gone now.
    ASSERT_TRUE(state.lock.trylock());
    state.lock.unlock();
}

namespace {

// ------------------------------------------------- producer / consumer stress
//
// A bounded queue: producers park when it is full, consumers when it is empty,
// so every item really flows through notify_one -> wake -> reacquire.  A tight
// producer loop would keep the queue non-empty and never exercise the wait
// path at all.

static const int kProducers = 3;
static const int kConsumers = 3;
static const int kItemsPerWorker = 150;
static const int kQueueCapacity = 4;

struct PcState {
    exlib::Locker lock;
    exlib::CondVar not_empty;
    exlib::CondVar not_full;
    int items;
    volatile int consumed;
    exlib::atomic stuck;
    exlib::atomic done;
};

static PcState s_pc;

static void pc_producer(void* p)
{
    for (int i = 0; i < kItemsPerWorker; i++) {
        s_pc.lock.lock();

        while (s_pc.items >= kQueueCapacity) {
            if (!s_pc.not_full.wait(s_pc.lock, 5000)) {
                s_pc.stuck.inc();
                s_pc.lock.unlock();
                s_pc.done.inc();
                return;
            }
        }

        s_pc.items++;
        s_pc.not_empty.notify_one();
        s_pc.lock.unlock();
    }

    s_pc.done.inc();
}

static void pc_consumer(void* p)
{
    for (int i = 0; i < kItemsPerWorker; i++) {
        s_pc.lock.lock();

        while (s_pc.items == 0) {
            // Bounded: a lost wakeup is reported as a timeout instead of
            // hanging the suite.
            if (!s_pc.not_empty.wait(s_pc.lock, 5000)) {
                s_pc.stuck.inc();
                s_pc.lock.unlock();
                s_pc.done.inc();
                return;
            }
        }

        s_pc.items--;
        // Plain read/store: C++20 deprecates ++ on a volatile counter.
        s_pc.consumed = s_pc.consumed + 1;
        s_pc.not_full.notify_one();
        s_pc.lock.unlock();
    }

    s_pc.done.inc();
}

} // namespace

TEST(exlib_condvar, producer_consumer_predicate_loop)
{
    s_pc.items = 0;
    s_pc.consumed = 0;
    s_pc.stuck = 0;
    s_pc.done = 0;

    // Consumers first: wait until all of them are parked on the empty queue,
    // so the run starts with the wait path and not with a full queue.
    for (int i = 0; i < kConsumers; i++)
        exlib::Service::CreateFiber(pc_consumer, NULL, 128 * 1024, "cv-consumer");

    ASSERT_TRUE(sync_wait_until([&] { return s_pc.not_empty.count() == kConsumers; }, 5000));

    for (int i = 0; i < kProducers; i++)
        exlib::Service::CreateFiber(pc_producer, NULL, 128 * 1024, "cv-producer");

    ASSERT_TRUE(sync_wait_until(
        [&] { return s_pc.done.value() == kProducers + kConsumers; }, 30000));

    EXPECT_EQ(s_pc.stuck.value(), 0);
    EXPECT_EQ(s_pc.consumed, kConsumers * kItemsPerWorker);
    EXPECT_EQ(s_pc.items, 0);
}

namespace {

// ---------------------------------------------- timed wait / notify race

static const int kRaceWaiters = 4;
static const int kRaceRounds = 25;
static const int kNotifyRounds = 100;

struct RaceCvProbe {
    exlib::Locker* lock;
    exlib::CondVar* cv;
    exlib::atomic* signaled;
    exlib::atomic* timedout;
    exlib::atomic* done;
};

static RaceCvProbe s_race_cv[kRaceWaiters];

static void race_cv_waiter(void* p)
{
    RaceCvProbe* probe = (RaceCvProbe*)p;

    for (int i = 0; i < kRaceRounds; i++) {
        probe->lock->lock();
        bool ret = probe->cv->wait(*probe->lock, 1);
        probe->lock->unlock();

        if (ret)
            probe->signaled->inc();
        else
            probe->timedout->inc();
    }

    probe->done->inc();
}

static void race_notifier(void* p)
{
    RaceCvProbe* probe = (RaceCvProbe*)p;

    for (int i = 0; i < kNotifyRounds; i++) {
        probe->cv->notify_one();
        probe->signaled->inc(); // counted as "issued", see the check below
        exlib::Fiber::sleep(0);
    }

    probe->done->inc();
}

} // namespace

// Timeouts racing notify_one must never fabricate a signal: a waiter may
// consume a permit that was issued for it, but the number of wakeups cannot
// exceed the number of signals.
TEST(exlib_condvar, timed_wait_does_not_invent_signals)
{
    CvState state;
    exlib::atomic signaled;
    exlib::atomic timedout;
    exlib::atomic done;

    exlib::atomic notified; // kept separate from signaled
    exlib::atomic notifier_done;

    for (int i = 0; i < kRaceWaiters; i++) {
        s_race_cv[i].lock = &state.lock;
        s_race_cv[i].cv = &state.cv;
        s_race_cv[i].signaled = &signaled;
        s_race_cv[i].timedout = &timedout;
        s_race_cv[i].done = &done;

        exlib::Service::CreateFiber(race_cv_waiter, &s_race_cv[i], 128 * 1024, "cv-race");
    }

    static RaceCvProbe notifier;
    notifier.lock = &state.lock;
    notifier.cv = &state.cv;
    notifier.signaled = &notified;
    notifier.timedout = NULL;
    notifier.done = &notifier_done;

    exlib::Service::CreateFiber(race_notifier, &notifier, 128 * 1024, "cv-notifier");

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == kRaceWaiters; }, 30000));
    ASSERT_TRUE(sync_wait_until([&] { return notifier_done.value() == 1; }, 30000));

    EXPECT_EQ(signaled.value() + timedout.value(), kRaceWaiters * kRaceRounds);
    EXPECT_LE(signaled.value(), notified.value());

    // The condition variable is still functional after the race: a fresh
    // waiter has to be woken by the next signal.
    exlib::atomic done2;
    exlib::atomic signaled2;
    exlib::atomic timedout2;
    exlib::atomic owned2;

    reset_waiter(&s_waiters[7], &state, 2000);
    s_waiters[7].done = &done2;
    s_waiters[7].signaled = &signaled2;
    s_waiters[7].timedout = &timedout2;
    s_waiters[7].owned = &owned2;

    exlib::Service::CreateFiber(cv_waiter, &s_waiters[7], 128 * 1024, "cv-after-race");
    ASSERT_TRUE(sync_wait_until([&] { return state.cv.count() == 1; }, 5000));

    state.cv.notify_one();

    ASSERT_TRUE(sync_wait_until([&] { return done2.value() == 1; }, 10000));
    EXPECT_EQ(signaled2.value(), 1);
    EXPECT_EQ(timedout2.value(), 0);
    EXPECT_EQ(owned2.value(), 1);
}

namespace {

struct ThreadCvProbe {
    exlib::Locker* lock;
    exlib::CondVar* cv;
    exlib::atomic* done; // NULL when the caller joins instead of polling
    int32_t timeout;
    bool signaled;
    bool owned_after; // wait() handed the mutex back
    int64_t elapsed;  // -1 when the caller does not measure
};

static void thread_cv_waiter(void* p)
{
    ThreadCvProbe* probe = (ThreadCvProbe*)p;

    probe->lock->lock();

    int64_t start = sync_now_ms();
    probe->signaled = probe->cv->wait(*probe->lock, probe->timeout);
    probe->elapsed = sync_now_ms() - start;

    // wait() has to hand the mutex back before it returns, on the timeout path
    // just like on the signaled one.
    probe->owned_after = probe->lock->owned();

    probe->lock->unlock();

    if (probe->done)
        probe->done->inc();
}

} // namespace

TEST(exlib_condvar, wakes_native_threads)
{
    CvState state;
    ThreadCvProbe probes[2];

    exlib::atomic done;
    exlib::Thread_base* threads[2];

    for (int i = 0; i < 2; i++) {
        probes[i].lock = &state.lock;
        probes[i].cv = &state.cv;
        probes[i].done = &done;
        probes[i].timeout = 5000; // a lost signal fails instead of hanging join()
        probes[i].signaled = false;
        probes[i].owned_after = false;
        probes[i].elapsed = -1;
        threads[i] = NULL;

        exlib::OSThread::Create(thread_cv_waiter, &probes[i], &threads[i]);
    }

    ASSERT_TRUE(sync_wait_until([&] { return state.cv.count() == 2; }, 5000));

    state.cv.notify_all();

    // Joining is only safe once both probes left the wait: on a lost signal
    // they time out on their own instead of hanging the suite.
    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 2; }, 15000));

    for (int i = 0; i < 2; i++) {
        threads[i]->join();
        threads[i]->Unref();
    }

    // CondVar::wait() reports true for "signaled": both threads were woken by
    // notify_all(), not by a timeout.
    EXPECT_TRUE(probes[0].signaled);
    EXPECT_TRUE(probes[1].signaled);
    EXPECT_TRUE(probes[0].owned_after);
    EXPECT_TRUE(probes[1].owned_after);
    EXPECT_EQ(state.cv.count(), 0);
}

// The timeout path of a native thread waiter: the embedded timer releases the
// waiter counter bookkeeping so the condition variable stays usable, and the
// mutex is re-acquired before wait() returns.
TEST(exlib_condvar, timed_wait_expires_on_a_native_thread)
{
    CvState state;
    ThreadCvProbe probe;

    probe.lock = &state.lock;
    probe.cv = &state.cv;
    probe.done = NULL;
    probe.timeout = 20;
    probe.signaled = true;
    probe.owned_after = false;
    probe.elapsed = -1;

    sync_run_on_thread(thread_cv_waiter, &probe);

    EXPECT_FALSE(probe.signaled);
    EXPECT_GE(probe.elapsed, 20);
    EXPECT_LT(probe.elapsed, 2000);
    EXPECT_TRUE(probe.owned_after);
    EXPECT_FALSE(state.lock.owned());
    EXPECT_EQ(state.cv.count(), 0);

    // A waiter that expired must not consume a later notify.
    ASSERT_TRUE(state.lock.trylock());
    state.cv.notify_one();
    state.lock.unlock();
    EXPECT_EQ(state.cv.count(), 0);
}

namespace {

// notify_all() is the other branch of the bookkeeping: it adds every blocked
// waiter to m_nWaitersToUnblock at once.  Timed-out waiters have to be
// reconciled exactly like they are for notify_one().
struct NotifyAllProbe {
    exlib::CondVar* cv;
    exlib::atomic* issued;
    exlib::atomic* done;
    int rounds;
};

static void notify_all_racer(void* p)
{
    NotifyAllProbe* probe = (NotifyAllProbe*)p;

    for (int i = 0; i < probe->rounds; i++) {
        probe->cv->notify_all();
        probe->issued->inc();
        exlib::Fiber::sleep(0);
    }

    probe->done->inc();
}

} // namespace

TEST(exlib_condvar, notify_all_races_expiring_waiters)
{
    CvState state;
    exlib::atomic signaled;
    exlib::atomic timedout;
    exlib::atomic done;

    exlib::atomic issued;
    exlib::atomic notifier_done;

    const int kWaiters = 4;

    // race_cv_waiter() times out after 1 ms on every round, so the notifier
    // races the deadline on all kRaceRounds rounds of every waiter.
    for (int i = 0; i < kWaiters; i++) {
        s_race_cv[i].lock = &state.lock;
        s_race_cv[i].cv = &state.cv;
        s_race_cv[i].signaled = &signaled;
        s_race_cv[i].timedout = &timedout;
        s_race_cv[i].done = &done;

        exlib::Service::CreateFiber(race_cv_waiter, &s_race_cv[i], 128 * 1024,
            "cv-all-waiter");
    }

    NotifyAllProbe notifier = { &state.cv, &issued, &notifier_done, 60 };
    exlib::Service::CreateFiber(notify_all_racer, &notifier, 128 * 1024,
        "cv-all-notifier");

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == kWaiters; }, 30000));
    ASSERT_TRUE(sync_wait_until([&] { return notifier_done.value() == 1; }, 30000));

    EXPECT_EQ(signaled.value() + timedout.value(), kWaiters * kRaceRounds);
    // Every wakeup has to be accounted for by a notify_all() that crossed a
    // waiter: no waiter may invent a signal.
    EXPECT_LE(signaled.value(), issued.value() * kWaiters);
    EXPECT_EQ(state.cv.count(), 0);

    // No stale permits: a fresh wait with nobody signalling must expire.
    state.lock.lock();
    EXPECT_FALSE(state.cv.wait(state.lock, 20));
    EXPECT_TRUE(state.lock.owned());
    state.lock.unlock();
}

// notify() short-circuits to a plain atomic load when no waiter is registered.
// A burst of such calls must not leave a signal behind for a later waiter.
TEST(exlib_condvar, idle_notify_burst_leaves_no_signal)
{
    CvState state;

    for (int i = 0; i < 1000; i++) {
        state.cv.notify_one();
        state.cv.notify_all();
    }

    exlib::atomic done;
    exlib::atomic signaled;
    exlib::atomic timedout;
    exlib::atomic owned;

    reset_waiter(&s_waiters[0], &state, 20);
    s_waiters[0].done = &done;
    s_waiters[0].signaled = &signaled;
    s_waiters[0].timedout = &timedout;
    s_waiters[0].owned = &owned;

    exlib::Service::CreateFiber(cv_waiter, &s_waiters[0], 128 * 1024,
        "cv-idle-burst");

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));

    EXPECT_EQ(signaled.value(), 0);
    EXPECT_EQ(timedout.value(), 1);
    EXPECT_EQ(owned.value(), 1);
    EXPECT_EQ(state.cv.count(), 0);
}

namespace {

// abort_waiters() hands the waiter back without the external lock, so this
// waiter must not unlock (it never acquired it on the way out).
void aborted_waiter(void* p)
{
    CvWaiter* waiter = (CvWaiter*)p;

    waiter->lock->lock();
    bool ret = waiter->cv->wait(*waiter->lock, waiter->timeout);

    if (waiter->lock->owned())
        waiter->owned->inc();

    if (ret)
        waiter->signaled->inc();
    else
        waiter->timedout->inc();

    waiter->done->inc();
}

} // namespace

// A teardown wakes condition waiters even when the external lock is owned by a
// fiber that will never unlock it again (it is being terminated). The re-acquire
// is skipped: the waiter must come back with owned() false and the mutex still
// held by the other owner, instead of parking forever.
TEST(exlib_condvar, abort_waiters_skips_the_reacquire)
{
    CvState state;
    exlib::atomic done;
    exlib::atomic signaled;
    exlib::atomic timedout;
    exlib::atomic owned;

    reset_waiter(&s_waiters[0], &state, -1);
    s_waiters[0].done = &done;
    s_waiters[0].signaled = &signaled;
    s_waiters[0].timedout = &timedout;
    s_waiters[0].owned = &owned;

    exlib::Service::CreateFiber(aborted_waiter, &s_waiters[0], 128 * 1024,
        "cv-abort");

    ASSERT_TRUE(sync_wait_until([&] { return state.cv.count() == 1; }, 5000));

    // Another unit owns the external lock: the normal re-acquire would park.
    ASSERT_TRUE(state.lock.trylock());

    state.cv.abort_waiters();

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));
    EXPECT_EQ(signaled.value(), 1);
    EXPECT_EQ(timedout.value(), 0);
    EXPECT_EQ(owned.value(), 0);
    EXPECT_EQ(state.cv.count(), 0);

    state.lock.unlock();
}
