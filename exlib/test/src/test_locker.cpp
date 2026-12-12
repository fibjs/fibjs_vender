/*
 * exlib::Locker is the fiber aware mutex every other synchronization
 * primitive is built on:
 *
 *   lock()    -> spinlock protected state, and on contention the waiter is
 *                queued and suspended; unlock() hands ownership directly to
 *                the head of the queue and resumes it.
 *   unlock()  -> --count, then either m_locker = next waiter (count = 1) or
 *                clear the owner.
 *
 * The tests pin down the contract rather than the implementation:
 *   - basic / recursive / try / owned semantics for both locker flavours,
 *   - mutual exclusion with a suspend inside the critical section, so a second
 *     owner would lose an update immediately,
 *   - FIFO handoff, observable through count() (the number of blocked
 *     waiters),
 *   - both waiter kinds, fibers (cooperative) and native threads (real
 *     parallelism, one OS thread each).
 */

#include "gtest/gtest.h"
#include "test_sync_util.h"

#include "exlib/include/service.h"

// ------------------------------------------------------------ basic contract

TEST(exlib_locker, starts_unlocked)
{
    exlib::Locker lock;

    EXPECT_FALSE(lock.owned());
    EXPECT_EQ(lock.count(), 0);

    EXPECT_TRUE(lock.trylock());
    EXPECT_TRUE(lock.owned());
    lock.unlock();

    EXPECT_FALSE(lock.owned());
}

TEST(exlib_locker, uncontended_lock_succeeds_immediately)
{
    exlib::Locker lock;

    // true == "acquired without blocking"; the blocked path reports false.
    EXPECT_TRUE(lock.lock());
    lock.unlock();
    EXPECT_TRUE(lock.lock());
    lock.unlock();
}

TEST(exlib_locker, recursive_by_default)
{
    exlib::Locker lock;

    EXPECT_TRUE(lock.lock());
    EXPECT_TRUE(lock.lock());
    EXPECT_TRUE(lock.trylock());
    EXPECT_TRUE(lock.owned());

    lock.unlock();
    lock.unlock();
    lock.unlock();

    EXPECT_FALSE(lock.owned());

    // All nesting levels gone: another acquire takes the plain path again.
    EXPECT_TRUE(lock.trylock());
    lock.unlock();
}

TEST(exlib_locker, non_recursive_refuses_reentry)
{
    exlib::Locker lock(false);

    EXPECT_TRUE(lock.trylock());
    // canlock() rejects the owner when !m_recursive; trylock must report it
    // instead of blocking (a blocking second lock would deadlock by design).
    EXPECT_FALSE(lock.trylock());
    lock.unlock();

    EXPECT_TRUE(lock.trylock());
    lock.unlock();
}

TEST(exlib_locker, auto_locker_unlocks_at_scope_exit)
{
    exlib::Locker lock;

    {
        exlib::autoLocker guard(lock);
        EXPECT_TRUE(lock.owned());
    }

    EXPECT_FALSE(lock.owned());
}

// -------------------------------------------------- contention between fibers

static const int kContenders = 4;
static const int kFiberRounds = 200;
static const int kThreadRounds = 100;

struct CounterProbe {
    exlib::Locker* lock;
    volatile int* counter;
    exlib::atomic* done;
    int rounds;
};

static CounterProbe s_counter_probes[kContenders];

// Runs on a fiber and on a native thread: sleep(0) suspends a fiber (handing the
// service thread to the next contender) and yields a native thread, so both
// kinds give up the CPU while owning the lock.
static void counter_contender(void* p)
{
    CounterProbe* probe = (CounterProbe*)p;

    for (int i = 0; i < probe->rounds; i++) {
        probe->lock->lock();

        int v = *probe->counter;
        // Suspend while owning the lock: the scheduler runs the other
        // contenders here, so a second owner would read the same value and the
        // final count comes out short.
        exlib::Fiber::sleep(0);
        *probe->counter = v + 1;

        probe->lock->unlock();
    }

    probe->done->inc();
}

TEST(exlib_locker, mutual_exclusion_between_fibers)
{
    exlib::Locker lock;
    volatile int counter = 0;
    exlib::atomic done;

    for (int i = 0; i < kContenders; i++) {
        s_counter_probes[i].lock = &lock;
        s_counter_probes[i].counter = &counter;
        s_counter_probes[i].done = &done;
        s_counter_probes[i].rounds = kFiberRounds;

        exlib::Service::CreateFiber(counter_contender, &s_counter_probes[i],
            128 * 1024, "locker-counter");
    }

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == kContenders; }, 30000));

    EXPECT_EQ(counter, kContenders * kFiberRounds);
    EXPECT_EQ(lock.count(), 0);
    EXPECT_FALSE(lock.owned());
}

TEST(exlib_locker, mutual_exclusion_between_threads)
{
    exlib::Locker lock;
    volatile int counter = 0;
    exlib::atomic done;
    exlib::Thread_base* threads[kContenders];

    for (int i = 0; i < kContenders; i++) {
        s_counter_probes[i].lock = &lock;
        s_counter_probes[i].counter = &counter;
        s_counter_probes[i].done = &done;
        s_counter_probes[i].rounds = kThreadRounds;
        threads[i] = NULL;

        exlib::OSThread::Create(counter_contender, &s_counter_probes[i], &threads[i]);
    }

    for (int i = 0; i < kContenders; i++) {
        threads[i]->join();
        threads[i]->Unref();
    }

    EXPECT_EQ(counter, kContenders * kThreadRounds);
    EXPECT_EQ(lock.count(), 0);
}

// ------------------------------------------------------------- handoff order

static const int kFifoWaiters = 4;

struct FifoState {
    exlib::Locker lock;
    exlib::atomic seq;
    volatile int order[kFifoWaiters];
    exlib::atomic done;
};

static FifoState s_fifo;

struct FifoWaiter {
    int index;
};

static FifoWaiter s_fifo_waiters[kFifoWaiters];

static void fifo_waiter(void* p)
{
    FifoWaiter* waiter = (FifoWaiter*)p;

    s_fifo.lock.lock(); // blocks behind the test fiber

    int slot = (int)s_fifo.seq.inc() - 1;
    s_fifo.order[slot] = waiter->index;

    // Keep the critical section open across a suspend so the next owner would
    // overlap if the handoff were broken.
    exlib::Fiber::sleep(0);

    s_fifo.lock.unlock();
    s_fifo.done.inc();
}

TEST(exlib_locker, waiters_are_handed_the_lock_in_fifo_order)
{
    s_fifo.seq = 0;
    s_fifo.done = 0;
    for (int i = 0; i < kFifoWaiters; i++)
        s_fifo.order[i] = -1;

    s_fifo.lock.lock();

    for (int i = 0; i < kFifoWaiters; i++) {
        s_fifo_waiters[i].index = i;
        exlib::Service::CreateFiber(fifo_waiter, &s_fifo_waiters[i],
            128 * 1024, "locker-fifo");

        // count() is the number of blocked waiters: once it grew, this fiber is
        // parked behind the previous ones and the queue order is fixed.
        ASSERT_TRUE(sync_wait_until([&] { return s_fifo.lock.count() == i + 1; }, 5000));
    }

    s_fifo.lock.unlock();

    ASSERT_TRUE(sync_wait_until([&] { return s_fifo.done.value() == kFifoWaiters; }, 30000));

    for (int i = 0; i < kFifoWaiters; i++)
        EXPECT_EQ(s_fifo.order[i], i);

    EXPECT_EQ(s_fifo.lock.count(), 0);
}

// ------------------------------------------------------- blocked lock result

struct WakeProbe {
    exlib::Locker* lock;
    exlib::atomic ret; // 1: acquired on the spot, 0: had to wait
    exlib::atomic owned;
    exlib::atomic done;
};

static WakeProbe s_wake_probe;

static void wake_waiter(void* p)
{
    WakeProbe* probe = (WakeProbe*)p;

    bool ret = probe->lock->lock();
    probe->ret = ret ? 1 : 0;
    probe->owned = probe->lock->owned() ? 1 : 0;
    probe->lock->unlock();

    probe->done.inc();
}

TEST(exlib_locker, blocking_lock_returns_false_and_hands_ownership_over)
{
    exlib::Locker lock;

    s_wake_probe.lock = &lock;
    s_wake_probe.ret = 2;
    s_wake_probe.owned = 2;
    s_wake_probe.done = 0;

    lock.lock();
    exlib::Service::CreateFiber(wake_waiter, &s_wake_probe, 128 * 1024, "locker-wake");

    ASSERT_TRUE(sync_wait_until([&] { return lock.count() == 1; }, 5000));
    EXPECT_EQ(s_wake_probe.done.value(), 0);

    lock.unlock();

    ASSERT_TRUE(sync_wait_until([&] { return s_wake_probe.done.value() == 1; }, 10000));
    // The woken fiber is the new owner: lock() reported "waited", and the
    // ownership was transferred, not re-acquired.
    EXPECT_EQ(s_wake_probe.ret.value(), 0);
    EXPECT_EQ(s_wake_probe.owned.value(), 1);
    EXPECT_FALSE(lock.owned());
}

// ------------------------------------------------------ trylock from a thread

struct TryProbe {
    exlib::Locker* lock;
    bool acquired;
    bool owned_seen;
};

static void trylock_once(void* p)
{
    TryProbe* probe = (TryProbe*)p;

    probe->owned_seen = probe->lock->owned();
    probe->acquired = probe->lock->trylock();
    if (probe->acquired)
        probe->lock->unlock();
}

TEST(exlib_locker, trylock_reports_an_owner_from_another_thread)
{
    exlib::Locker lock;
    TryProbe probe;

    probe.lock = &lock;
    probe.acquired = true;
    probe.owned_seen = true;

    lock.lock();

    sync_run_on_thread(trylock_once, &probe);
    EXPECT_FALSE(probe.acquired);
    // owned() is per waiter: a fiber owner is not "owned" for a thread.
    EXPECT_FALSE(probe.owned_seen);

    lock.unlock();

    probe.acquired = false;
    sync_run_on_thread(trylock_once, &probe);
    EXPECT_TRUE(probe.acquired);
    EXPECT_FALSE(probe.owned_seen);
}

TEST(exlib_locker, recursive_nesting_excludes_every_other_waiter)
{
    exlib::Locker lock;
    TryProbe probe;

    probe.lock = &lock;

    lock.lock();
    lock.lock();
    lock.lock();

    probe.acquired = true;
    sync_run_on_thread(trylock_once, &probe);
    EXPECT_FALSE(probe.acquired);

    lock.unlock();
    lock.unlock();

    probe.acquired = true;
    sync_run_on_thread(trylock_once, &probe);
    EXPECT_FALSE(probe.acquired);

    lock.unlock();

    probe.acquired = false;
    sync_run_on_thread(trylock_once, &probe);
    EXPECT_TRUE(probe.acquired);
}

// ---------------------------------------------------------- mixed unit kinds

// A Locker has one waiter queue regardless of the kind of its waiters.  A fiber
// that suspends while owning it and a native thread that is descheduled must
// exclude each other exactly like two fibers or two threads do.
static const int kMixedFibers = 2;
static const int kMixedThreads = 2;
static const int kMixedRounds = 100;

TEST(exlib_locker, mixed_fiber_and_thread_contenders_are_excluded)
{
    exlib::Locker lock;
    volatile int counter = 0;
    exlib::atomic done;

    exlib::Thread_base* threads[kMixedThreads];

    for (int i = 0; i < kMixedFibers + kMixedThreads; i++) {
        s_counter_probes[i].lock = &lock;
        s_counter_probes[i].counter = &counter;
        s_counter_probes[i].done = &done;
        s_counter_probes[i].rounds = kMixedRounds;
    }

    for (int i = 0; i < kMixedFibers; i++)
        exlib::Service::CreateFiber(counter_contender, &s_counter_probes[i],
            128 * 1024, "locker-mixed-f");

    for (int i = kMixedFibers; i < kMixedFibers + kMixedThreads; i++) {
        threads[i - kMixedFibers] = NULL;
        exlib::OSThread::Create(counter_contender, &s_counter_probes[i],
            &threads[i - kMixedFibers]);
    }

    ASSERT_TRUE(sync_wait_until(
        [&] { return done.value() == kMixedFibers + kMixedThreads; }, 30000));

    for (int i = 0; i < kMixedThreads; i++) {
        threads[i]->join();
        threads[i]->Unref();
    }

    EXPECT_EQ(counter, (kMixedFibers + kMixedThreads) * kMixedRounds);
    EXPECT_EQ(lock.count(), 0);
    EXPECT_FALSE(lock.owned());
}

namespace {

struct CrossWaiter {
    exlib::Locker* lock;
    exlib::atomic* seq;
    volatile int* order;
    exlib::atomic* done;
    int index;
};

static CrossWaiter s_cross[3];

static void cross_waiter(void* p)
{
    CrossWaiter* waiter = (CrossWaiter*)p;

    waiter->lock->lock();

    int slot = (int)waiter->seq->inc() - 1;
    waiter->order[slot] = waiter->index;

    // Keep the critical section open across a suspend so an overlapping owner
    // would show up as two waiters in the same slot.
    exlib::Fiber::sleep(0);

    waiter->lock->unlock();
    waiter->done->inc();
}

} // namespace

// unlock() hands ownership to the head of the queue and resumes it through the
// path that fits that unit (a service post for a fiber, a semaphore post for a
// native thread).  The FIFO order has to hold across both kinds.
TEST(exlib_locker, handoff_order_crosses_unit_kinds)
{
    exlib::Locker lock;
    exlib::atomic seq;
    exlib::atomic done;
    volatile int order[3] = { -1, -1, -1 };
    exlib::Thread_base* threads[2] = { NULL, NULL };

    lock.lock();

    for (int i = 0; i < 3; i++) {
        s_cross[i].lock = &lock;
        s_cross[i].seq = &seq;
        s_cross[i].order = order;
        s_cross[i].done = &done;
        s_cross[i].index = i;
    }

    // thread, fiber, thread
    exlib::OSThread::Create(cross_waiter, &s_cross[0], &threads[0]);
    ASSERT_TRUE(sync_wait_until([&] { return lock.count() == 1; }, 5000));

    exlib::Service::CreateFiber(cross_waiter, &s_cross[1], 128 * 1024, "locker-cross-f");
    ASSERT_TRUE(sync_wait_until([&] { return lock.count() == 2; }, 5000));

    exlib::OSThread::Create(cross_waiter, &s_cross[2], &threads[1]);
    ASSERT_TRUE(sync_wait_until([&] { return lock.count() == 3; }, 5000));

    lock.unlock();

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 3; }, 20000));

    for (int i = 0; i < 3; i++)
        EXPECT_EQ(order[i], i);

    for (int i = 0; i < 2; i++) {
        threads[i]->join();
        threads[i]->Unref();
    }

    EXPECT_EQ(lock.count(), 0);
    EXPECT_FALSE(lock.owned());
}

// ------------------------------------------------- lock-free fast path

namespace {

// A Task_base that is neither a fiber nor an OS thread: fibjs queues an
// asynchronous socket operation on a Locker with exactly this kind of token
// (AsyncIO's {recv,send} locks).  The primitive may only queue it and call
// resume() once, when the ownership is transferred.
struct TokenWaiter : exlib::Task_base {
    exlib::atomic resumes;

    virtual void resume()
    {
        resumes.inc();
    }
};

} // namespace

// unlock() hands the lock to a queued token exactly like it does for a fiber or
// an OS thread: the token becomes the owner (owned(token) is true) and the
// recursion count starts at one for it.
TEST(exlib_locker, external_tokens_are_handed_ownership)
{
    exlib::Locker lock;
    TokenWaiter first;
    TokenWaiter second;

    lock.lock();

    EXPECT_FALSE(lock.lock(&first));
    EXPECT_EQ(lock.count(), 1);
    EXPECT_FALSE(lock.owned(&first));
    EXPECT_EQ(first.resumes.value(), 0);

    EXPECT_FALSE(lock.lock(&second));
    EXPECT_EQ(lock.count(), 2);

    lock.unlock(); // handoff to the first token

    EXPECT_EQ(first.resumes.value(), 1);
    EXPECT_EQ(second.resumes.value(), 0);
    EXPECT_TRUE(lock.owned(&first));
    EXPECT_FALSE(lock.owned());
    EXPECT_EQ(lock.count(), 1);

    // The token owns the lock now: a recursive acquisition takes the fast path
    // and the extra level is released before the handoff below.
    EXPECT_TRUE(lock.lock(&first));
    lock.unlock(&first);
    EXPECT_TRUE(lock.owned(&first));
    EXPECT_EQ(lock.count(), 1);

    lock.unlock(&first); // handoff to the second token

    EXPECT_EQ(second.resumes.value(), 1);
    EXPECT_TRUE(lock.owned(&second));
    EXPECT_EQ(lock.count(), 0);

    lock.unlock(&second);
    EXPECT_FALSE(lock.owned(&second));
    EXPECT_FALSE(lock.owned());
    EXPECT_EQ(lock.count(), 0);
}

// The handoff must not happen while the recursive owner still holds a nesting
// level: the queued fiber stays parked until the last unlock().
namespace {

// A waiter that takes the lock once and reports both the section entry and the
// completion.  The tests below keep it static: a failed expectation must not
// leave a parked unit writing into a dead stack frame.
struct LockOnceProbe {
    exlib::Locker* lock;
    exlib::atomic entered;
    exlib::atomic done;
};

static void lock_once_waiter(void* p)
{
    LockOnceProbe* probe = (LockOnceProbe*)p;

    probe->lock->lock();
    probe->entered.inc();
    probe->lock->unlock();
    probe->done.inc();
}

} // namespace

TEST(exlib_locker, recursive_owner_defers_handoff_until_the_last_unlock)
{
    exlib::Locker lock;
    // Static: a failed expectation leaves the fiber parked on a locker whose
    // storage is gone, and it must not write into a dead stack frame if it
    // somehow runs later.
    static LockOnceProbe probe;

    probe.lock = &lock;
    probe.entered = 0;
    probe.done = 0;

    lock.lock();
    lock.lock();

    exlib::Service::CreateFiber(lock_once_waiter, &probe, 128 * 1024,
        "locker-deep");
    ASSERT_TRUE(sync_wait_until([&] { return lock.count() == 1; }, 5000));

    lock.unlock();
    exlib::Fiber::sleep(5);

    EXPECT_TRUE(lock.owned());
    EXPECT_EQ(probe.entered.value(), 0);

    lock.unlock();

    ASSERT_TRUE(sync_wait_until([&] { return probe.done.value() == 1; }, 10000));
    EXPECT_EQ(lock.count(), 0);
}

// Hammer the state word from several native threads at once: the fast path
// compares-and-swaps the owner, so a lost handoff or a double owner shows up as
// a short count over a million acquisitions.
namespace {

static const int kFastThreads = 4;
static const int kFastRounds = 5000;

struct FastHammerProbe {
    exlib::Locker* lock;
    volatile int* counter;
};

static void fast_hammer(void* p)
{
    FastHammerProbe* probe = (FastHammerProbe*)p;

    for (int i = 0; i < kFastRounds; i++) {
        probe->lock->lock();

        int v = *probe->counter;
        *probe->counter = v + 1;

        probe->lock->unlock();
    }
}

} // namespace

TEST(exlib_locker, fast_path_contention_keeps_the_counter_exact)
{
    static FastHammerProbe probes[kFastThreads];

    exlib::Locker lock;
    volatile int counter = 0;
    exlib::Thread_base* threads[kFastThreads] = { NULL };

    for (int i = 0; i < kFastThreads; i++) {
        probes[i].lock = &lock;
        probes[i].counter = &counter;

        exlib::OSThread::Create(fast_hammer, &probes[i], &threads[i]);
    }

    for (int i = 0; i < kFastThreads; i++) {
        threads[i]->join();
        threads[i]->Unref();
    }

    EXPECT_EQ(counter, kFastThreads * kFastRounds);
    EXPECT_EQ(lock.count(), 0);
    EXPECT_FALSE(lock.owned());
}

// A thread that acquires and releases in a tight loop must not starve a queued
// waiter: once a waiter claims the free lock, the fast path refuses newcomers
// and the handoff goes to the head of the queue.
namespace {

struct HotLoopProbe {
    exlib::Locker* lock;
    exlib::atomic stop;
    exlib::atomic done;
};

static void hot_lock_loop(void* p)
{
    HotLoopProbe* probe = (HotLoopProbe*)p;

    while (!probe->stop.value()) {
        probe->lock->lock();
        probe->lock->unlock();
    }

    probe->done.inc();
}

} // namespace

TEST(exlib_locker, a_waiter_is_not_starved_by_a_hot_fast_path_loop)
{
    exlib::Locker lock;
    static HotLoopProbe hot;
    static LockOnceProbe waiter;
    exlib::Thread_base* thread = NULL;

    hot.lock = &lock;
    hot.stop = 0;
    hot.done = 0;
    waiter.lock = &lock;
    waiter.entered = 0;
    waiter.done = 0;

    exlib::OSThread::Create(hot_lock_loop, &hot, &thread);

    // Let the hammer own the fast path before the fiber queues.
    exlib::Fiber::sleep(5);

    lock.lock();

    // The hammer keeps trying while the test fiber owns the lock, so it parks
    // behind the owner.  The fresh fiber queues after it: count two waiters
    // before releasing, otherwise the predicate below could be satisfied by the
    // hammer alone before the fiber even started.
    exlib::Service::CreateFiber(lock_once_waiter, &waiter, 128 * 1024,
        "locker-starved");

    bool queued = sync_wait_until([&] { return lock.count() == 2; }, 5000);

    lock.unlock();

    // The handoff is immediate and the hammer cannot barge back in front of it.
    bool woken = sync_wait_until([&] { return waiter.done.value() == 1; }, 5000);

    // Stop the hammer before asserting: a failed expectation must not leave a
    // thread spinning on a locker whose storage is about to die.
    hot.stop = 1;
    thread->join();
    thread->Unref();

    ASSERT_TRUE(queued) << "the hammer and the fiber never queued behind the owner";
    EXPECT_TRUE(woken) << "the hot fast-path loop starved the queued waiter";
    EXPECT_EQ(hot.done.value(), 1);
    EXPECT_EQ(lock.count(), 0);
    EXPECT_FALSE(lock.owned());
}

// ------------------------------------------------- OSThread parking

// A handoff that arrives after the bounded spin window must still work: the
// waiter parks on the semaphore and the handoff post wakes it.
TEST(exlib_locker, a_delayed_handoff_parks_and_wakes)
{
    exlib::Locker lock;
    static LockOnceProbe probe;
    exlib::Thread_base* thread = NULL;

    probe.lock = &lock;
    probe.entered = 0;
    probe.done = 0;

    lock.lock();

    exlib::OSThread::Create(lock_once_waiter, &probe, &thread);
    ASSERT_TRUE(sync_wait_until([&] { return lock.count() == 1; }, 5000));

    // Let the spin window expire: the waiter must be parked when unlocked.
    exlib::Fiber::sleep(20);
    EXPECT_EQ(probe.entered.value(), 0);

    lock.unlock();

    ASSERT_TRUE(sync_wait_until([&] { return probe.done.value() == 1; }, 10000));

    thread->join();
    thread->Unref();

    EXPECT_EQ(lock.count(), 0);
    EXPECT_FALSE(lock.owned());
}

namespace {

// A thread that first takes part in a lock handoff and then parks on an Event.
// If the handoff left an extra permit behind, the Event wait would return
// immediately instead of blocking.
struct ReParkProbe {
    exlib::Locker* lock;
    exlib::Event* ev;
    exlib::atomic stage;
};

static void re_park_helper(void* p)
{
    ReParkProbe* probe = (ReParkProbe*)p;

    probe->lock->lock();
    probe->lock->unlock();
    probe->stage = 1;

    probe->ev->wait();
    probe->stage = 2;
}

} // namespace

TEST(exlib_locker, a_handoff_does_not_leave_a_permit_behind)
{
    exlib::Locker lock;
    exlib::Event ev;
    static ReParkProbe probe;
    exlib::Thread_base* thread = NULL;

    probe.lock = &lock;
    probe.ev = &ev;
    probe.stage = 0;

    lock.lock();

    exlib::OSThread::Create(re_park_helper, &probe, &thread);
    ASSERT_TRUE(sync_wait_until([&] { return lock.count() == 1; }, 5000));

    lock.unlock();

    bool acquired = sync_wait_until([&] { return probe.stage.value() == 1; }, 5000);

    // The thread is now parked on the event.  A leaked wakeup would make its
    // wait() return on the spot and set stage to 2.
    exlib::Fiber::sleep(30);
    bool parked = probe.stage.value() == 1;

    // Wake and join before asserting: a failed expectation must not leave the
    // thread parked on an event that is about to go out of scope.
    ev.set();
    bool woke = sync_wait_until([&] { return probe.stage.value() == 2; }, 5000);

    if (acquired)
        thread->join();
    thread->Unref();

    ASSERT_TRUE(acquired);
    EXPECT_TRUE(parked)
        << "Event::wait() consumed a wakeup left over from the lock handoff";
    EXPECT_TRUE(woke);
}

// A lock that was handed to a waiter is owned by it immediately: a newcomer
// that tries the fast path while the waiter holds it must not get in, and it
// must not steal the handoff either.
namespace {

struct BargingProbe {
    exlib::Locker* lock;
    exlib::atomic entered;
    exlib::atomic release;
    exlib::atomic done;
};

static void barging_holder(void* p)
{
    BargingProbe* probe = (BargingProbe*)p;

    probe->lock->lock();
    probe->entered.inc();

    sync_wait_until([&] { return probe->release.value() == 1; }, 5000);

    probe->lock->unlock();
    probe->done.inc();
}

struct BargingTryProbe {
    exlib::Locker* lock;
    bool acquired;
};

static void barging_try_once(void* p)
{
    BargingTryProbe* probe = (BargingTryProbe*)p;

    probe->acquired = probe->lock->trylock();
    if (probe->acquired)
        probe->lock->unlock();
}

} // namespace

TEST(exlib_locker, a_handed_off_lock_is_owned_before_the_waiter_runs)
{
    exlib::Locker lock;
    static BargingProbe probe;
    BargingTryProbe try_probe;

    probe.lock = &lock;
    probe.entered = 0;
    probe.release = 0;
    probe.done = 0;
    try_probe.lock = &lock;

    exlib::Thread_base* fiber = NULL;

    lock.lock();

    exlib::Service::CreateFiber(barging_holder, &probe, 128 * 1024,
        "locker-barge", &fiber);
    ASSERT_TRUE(sync_wait_until([&] { return lock.count() == 1; }, 5000));

    lock.unlock();

    // The waiter owns the lock even before its fiber got scheduled.
    EXPECT_TRUE(lock.owned(fiber));

    for (int i = 0; i < 3; i++) {
        try_probe.acquired = true;
        sync_run_on_thread(barging_try_once, &try_probe);
        EXPECT_FALSE(try_probe.acquired);
    }

    probe.release = 1;

    ASSERT_TRUE(sync_wait_until([&] { return probe.done.value() == 1; }, 10000));

    try_probe.acquired = false;
    sync_run_on_thread(barging_try_once, &try_probe);
    EXPECT_TRUE(try_probe.acquired);

    fiber->join();
    fiber->Unref();

    EXPECT_EQ(lock.count(), 0);
}

// ------------------------------------------------------ aborting a queued wait

// abort() is the only way to give up a blocked lock() from another thread: the
// ownership transfer happens in unlock(), so a waiter that is merely resumed
// would run believing it owns the lock. The contract is "queued and removed ->
// true, no ownership", "handoff already won -> false, the waiter owns it".

struct AbortProbe {
    exlib::Locker* lock;
    exlib::atomic owned; // owned() right after the (possibly aborted) lock()
    exlib::atomic done;
};

static AbortProbe s_abort_probe;

static void abort_waiter(void* p)
{
    AbortProbe* probe = (AbortProbe*)p;

    bool owned;

    probe->lock->lock();
    owned = probe->lock->owned();
    probe->owned = owned ? 1 : 0;

    // An aborted wait never got the lock; unlocking it anyway would be a
    // contract violation (and trips the release assert in a debug build).
    if (owned)
        probe->lock->unlock();

    probe->done.inc();
}

TEST(exlib_locker, abort_takes_a_queued_waiter_out_without_handing_the_lock_over)
{
    exlib::Locker lock;
    exlib::Thread_base* waiter = NULL;

    s_abort_probe.lock = &lock;
    s_abort_probe.owned = 2;
    s_abort_probe.done = 0;

    lock.lock();
    exlib::Service::CreateFiber(abort_waiter, &s_abort_probe, 128 * 1024,
        "locker-abort", &waiter);

    ASSERT_TRUE(sync_wait_until([&] { return lock.count() == 1; }, 5000));

    EXPECT_TRUE(lock.abort(waiter));

    ASSERT_TRUE(sync_wait_until([&] { return s_abort_probe.done.value() == 1; }, 10000));
    EXPECT_EQ(s_abort_probe.owned.value(), 0);
    EXPECT_EQ(lock.count(), 0);

    // The lock was never handed over: its owner still has it, and releasing it
    // here must leave a consistently unlocked locker (the retracted waiter bit
    // is what keeps unlock() on the fast path).
    EXPECT_TRUE(lock.owned());
    lock.unlock();
    EXPECT_FALSE(lock.owned());

    // The queue accepts a new waiter afterwards.
    EXPECT_TRUE(lock.trylock());
    lock.unlock();
}

TEST(exlib_locker, abort_reports_false_once_the_handoff_won)
{
    exlib::Locker lock;
    exlib::Thread_base* waiter = NULL;

    s_abort_probe.lock = &lock;
    s_abort_probe.owned = 2;
    s_abort_probe.done = 0;

    lock.lock();
    exlib::Service::CreateFiber(abort_waiter, &s_abort_probe, 128 * 1024,
        "locker-abort-won", &waiter);

    ASSERT_TRUE(sync_wait_until([&] { return lock.count() == 1; }, 5000));

    lock.unlock(); // transfers ownership to the queued waiter

    EXPECT_FALSE(lock.abort(waiter));

    ASSERT_TRUE(sync_wait_until([&] { return s_abort_probe.done.value() == 1; }, 10000));
    EXPECT_EQ(s_abort_probe.owned.value(), 1);
    EXPECT_EQ(lock.count(), 0);
}

TEST(exlib_locker, abort_of_a_unit_that_is_not_queued_reports_false)
{
    exlib::Locker lock;

    // Nothing queued at all.
    EXPECT_FALSE(lock.abort());

    // An owner is not a waiter.
    lock.lock();
    EXPECT_FALSE(lock.abort());
    lock.unlock();
}
