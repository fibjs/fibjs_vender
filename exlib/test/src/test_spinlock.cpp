/*
 * exlib::spinlock is the primitive the scheduler, every Locker and RWLocker are
 * built on.  lock() now spins with an architecture pause hint for a bounded
 * number of rounds and only then falls back to std::this_thread::yield(); the
 * old version went to the OS on the first failed attempt, so a holder that was
 * a few instructions away still cost a syscall.
 *
 * The properties that can break when that hint path is wrong are mutual
 * exclusion (the flag is still acquired) and progress (the fallback really
 * yields, so a long contention window still ends).
 */

#include "gtest/gtest.h"
#include "test_sync_util.h"

#include "exlib/include/utils.h"

#include <thread>

namespace {

static const int kThreads = 4;
static const int kRounds = 500;

struct SpinProbe {
    exlib::spinlock* lock;
    volatile int* counter;
    int rounds;
};

static SpinProbe s_probes[kThreads];

static void spin_counter(void* p)
{
    SpinProbe* probe = (SpinProbe*)p;

    for (int i = 0; i < probe->rounds; i++) {
        probe->lock->lock();

        int v = *probe->counter;
        // Give the OS thread away while the lock is held: the other contenders
        // spend the window in the pause/yield loop, which is the code under
        // test.  A lost update means the acquire released the flag too early.
        std::this_thread::yield();
        *probe->counter = v + 1;

        probe->lock->unlock();
    }
}

} // namespace

TEST(exlib_spinlock, mutual_exclusion_between_threads)
{
    exlib::spinlock lock;
    volatile int counter = 0;
    exlib::Thread_base* threads[kThreads];

    for (int i = 0; i < kThreads; i++) {
        s_probes[i].lock = &lock;
        s_probes[i].counter = &counter;
        s_probes[i].rounds = kRounds;
        threads[i] = NULL;

        exlib::OSThread::Create(spin_counter, &s_probes[i], &threads[i]);
    }

    for (int i = 0; i < kThreads; i++) {
        threads[i]->join();
        threads[i]->Unref();
    }

    EXPECT_EQ(counter, kThreads * kRounds);
}

// A fiber acquires the same primitive; the unlock has to hand the flag back.
TEST(exlib_spinlock, acquires_and_releases_repeatedly)
{
    exlib::spinlock lock;

    for (int i = 0; i < 1000; i++) {
        lock.lock();
        lock.unlock();
    }
}

// The fallback path has to make progress while the holder keeps the lock for a
// while: the waiter spins with pause hints, yields, and must still acquire once
// the lock is released.
namespace {

struct WaitProbe {
    exlib::spinlock* lock;
    exlib::atomic* acquired;
};

static WaitProbe s_wait;

static void acquire_thread(void* p)
{
    s_wait.lock->lock();
    s_wait.lock->unlock();
    s_wait.acquired->inc();
}

} // namespace

TEST(exlib_spinlock, waiter_progresses_while_the_lock_is_held)
{
    exlib::spinlock lock;
    exlib::atomic acquired;

    s_wait.lock = &lock;
    s_wait.acquired = &acquired;

    lock.lock();

    exlib::Thread_base* thread = NULL;
    exlib::OSThread::Create(acquire_thread, &s_wait, &thread);

    // Suspending the owning fiber does not release a spinlock: the waiter has
    // to keep retrying (pause + yield) until the unlock below.
    exlib::Fiber::sleep(20);
    EXPECT_EQ(acquired.value(), 0);

    lock.unlock();

    ASSERT_TRUE(sync_wait_until([&] { return acquired.value() == 1; }, 10000));

    thread->join();
    thread->Unref();
}
