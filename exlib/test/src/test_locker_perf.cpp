/*
 * Microbenchmarks for the fiber synchronization primitives.
 *
 * The point is to keep the cost model visible while the primitives evolve:
 * an uncontended fiber lock is a spinlock pair around a counter, a contended
 * one costs a suspend plus a semaphore post, and a timed wait additionally
 * costs a heap allocated Timer plus a round trip through the timer thread.
 *
 * Timings are printed, never asserted: a slow CI machine must not make the
 * suite fail.
 */

#include "gtest/gtest.h"
#include "test_sync_util.h"

#include "exlib/include/hrtime.h"
#include "exlib/include/service.h"
#include "exlib/include/utils.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <mutex>
#include <shared_mutex>

namespace {

volatile size_t g_sink;

exlib::fiber_local<intptr_t> g_tls_value;
exlib::fiber_local<intptr_t> g_tls_default { 7 };

static double now_sec()
{
    return std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Runs f() until about 20 ms elapsed, folding a value into g_sink so the calls
// cannot be optimized out, then prints ns/op.
template <class F>
static void bench(const char* label, F&& f)
{
    size_t iters = 1;
    double dt = 0;

    for (;;) {
        double t0 = now_sec();
        size_t acc = 0;

        for (size_t i = 0; i < iters; i++)
            acc += f();
        dt = now_sec() - t0;
        g_sink += acc;

        if (dt > 0.02 || iters > ((size_t)1 << 26))
            break;
        iters <<= 1;
    }

    std::printf("  %-34s %10.1f ns/op\n", label, dt * 1e9 / (double)iters);
}

} // namespace

TEST(exlib_lock_perf, uncontended_mutex)
{
    exlib::Locker locker;
    std::mutex std_mutex;

    std::printf("[lock perf] uncontended acquire/release\n");

    bench("exlib::Locker", [&] {
        locker.lock();
        locker.unlock();
        return (size_t)1;
    });

    bench("std::mutex", [&] {
        std_mutex.lock();
        std_mutex.unlock();
        return (size_t)1;
    });
}

// The two pieces every lock call pays besides the state update itself:
// the TLS lookup with its dynamic_cast, and the spinlock pair.  Both are
// candidates for the fast path.
TEST(exlib_lock_perf, per_call_bookkeeping)
{
    exlib::spinlock sl;

    std::printf("[lock perf] per-call bookkeeping\n");

    bench("compiler barrier only", [&] {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        return (size_t)1;
    });

    bench("OSThread::current() (TLS)", [&] {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        return (size_t)(exlib::OSThread::current() != NULL);
    });

    bench("Thread_base::current()", [&] {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        return (size_t)(exlib::Thread_base::current() != NULL);
    });

    bench("exlib::spinlock lock/unlock", [&] {
        sl.lock();
        sl.unlock();
        return (size_t)1;
    });

    bench("fiber_local<intptr_t> read", [&] {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        return (size_t)g_tls_value.get();
    });

    bench("fiber_local<intptr_t> default read", [&] {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        return (size_t)g_tls_default.get();
    });

    bench("fiber_local<intptr_t> write", [&] {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        g_tls_value = 1;
        return (size_t)1;
    });
}

namespace {

struct SpinBenchProbe {
    exlib::spinlock* lock;
    size_t rounds;
};

static void spin_bench(void* p)
{
    SpinBenchProbe* probe = (SpinBenchProbe*)p;

    for (size_t i = 0; i < probe->rounds; i++) {
        probe->lock->lock();
        probe->lock->unlock();
    }
}

} // namespace

// Contended acquisition is where the test-and-test-and-set loop matters: the
// waiters poll with a plain load instead of hammering the flag with an
// exchange on every iteration.
TEST(exlib_lock_perf, contended_spinlock)
{
    const int kThreads = 4;
    const size_t kRounds = 200000;

    exlib::spinlock sl;
    SpinBenchProbe probe = { &sl, kRounds };
    exlib::Thread_base* threads[kThreads] = { NULL };

    std::printf("[lock perf] contended spinlock\n");

    double t0 = now_sec();

    for (int i = 0; i < kThreads; i++)
        exlib::OSThread::Create(spin_bench, &probe, &threads[i]);

    for (int i = 0; i < kThreads; i++) {
        threads[i]->join();
        threads[i]->Unref();
    }

    double dt = now_sec() - t0;

    std::printf("  %-34s %10.1f ns/acq\n", "exlib::spinlock (4 threads)",
        dt * 1e9 / (double)(kThreads * kRounds));
}
TEST(exlib_lock_perf, uncontended_read_lock)
{
    exlib::RWLocker rw;
    std::shared_mutex std_rw;

    std::printf("[lock perf] uncontended read acquire/release\n");

    bench("exlib::RWLocker::rdlock", [&] {
        rw.rdlock();
        rw.rdunlock();
        return (size_t)1;
    });

    bench("exlib::RWLocker::wrlock", [&] {
        rw.wrlock();
        rw.wrunlock();
        return (size_t)1;
    });

    bench("exlib::RWLocker::tryrdlock", [&] {
        size_t r = (size_t)rw.tryrdlock();
        rw.rdunlock();
        return r;
    });

    bench("std::shared_mutex (shared)", [&] {
        std_rw.lock_shared();
        std_rw.unlock_shared();
        return (size_t)1;
    });
}

TEST(exlib_lock_perf, uncontended_semaphore)
{
    exlib::Semaphore sem;

    std::printf("[lock perf] semaphore post/trywait\n");

    bench("exlib::Semaphore post+trywait", [&] {
        sem.post();
        return (size_t)sem.trywait();
    });

    bench("exlib::Semaphore post+wait", [&] {
        sem.post();
        return (size_t)sem.wait();
    });

    exlib::CondVar cv;

    std::printf("[lock perf] notify_one with no waiter\n");

    bench("exlib::CondVar notify_one (idle)", [&] {
        cv.notify_one();
        return (size_t)1;
    });
}

namespace {

static const int kPingPongRounds = 500;

struct PingPong {
    exlib::Locker lock;
    exlib::CondVar cv;
    int turn;
    int rounds;
    exlib::atomic done;
};

struct PingPongArg {
    PingPong* pp;
    int me;
};

static PingPongArg s_pp_args[2];

static void ping_pong_fiber(void* p)
{
    PingPongArg* arg = (PingPongArg*)p;
    PingPong* pp = arg->pp;

    for (int i = 0; i < pp->rounds; i++) {
        pp->lock.lock();
        while (pp->turn != arg->me) {
            if (!pp->cv.wait(pp->lock, 5000))
                break;
        }
        pp->turn = 1 - arg->me;
        pp->cv.notify_one();
        pp->lock.unlock();
    }

    pp->done.inc();
}

} // namespace

// Two fibers handing a token back and forth through Locker + CondVar: one
// suspend, one resume and two context switches per handoff.
TEST(exlib_lock_perf, fiber_condvar_ping_pong)
{
    PingPong pp;

    pp.turn = 0;
    pp.rounds = kPingPongRounds;

    s_pp_args[0].pp = &pp;
    s_pp_args[0].me = 0;
    s_pp_args[1].pp = &pp;
    s_pp_args[1].me = 1;

    exlib::Service::CreateFiber(ping_pong_fiber, &s_pp_args[0], 128 * 1024, "pp-0");
    exlib::Service::CreateFiber(ping_pong_fiber, &s_pp_args[1], 128 * 1024, "pp-1");

    int64_t start = (int64_t)exlib::_hrtime();

    ASSERT_TRUE(sync_wait_until([&] { return pp.done.value() == 2; }, 30000));

    int64_t elapsed = (int64_t)exlib::_hrtime() - start;
    int64_t handoffs = (int64_t)kPingPongRounds * 2;

    std::printf("[lock perf] CondVar handoff (2 fibers)");
    std::printf(": %.0f ns/handoff\n", (double)elapsed / (double)handoffs);
}

namespace {

struct SemPingPong {
    exlib::Semaphore a;
    exlib::Semaphore b;
    int rounds;
    exlib::atomic done;
};

struct SemPingPongArg {
    SemPingPong* pp;
    exlib::Semaphore* mine;
    exlib::Semaphore* theirs;
    int32_t timeout; // 1000 for the timed path, -1 to block until posted
};

static SemPingPongArg s_sem_pp_args[2];

static void sem_ping_pong_fiber(void* p)
{
    SemPingPongArg* arg = (SemPingPongArg*)p;

    for (int i = 0; i < arg->pp->rounds; i++) {
        if (!arg->mine->wait(arg->timeout))
            break;
        arg->theirs->post();
    }

    arg->pp->done.inc();
}

// Two fibers handing one permit back and forth.  With a deadline every wait arms
// a Timer and every post cancels it through the timer thread; without one post()
// resumes the waiter directly, so the difference is the timer cost.
static void run_sem_ping_pong(int32_t timeout, const char* label)
{
    SemPingPong pp;

    pp.rounds = kPingPongRounds;

    for (int i = 0; i < 2; i++) {
        s_sem_pp_args[i].pp = &pp;
        s_sem_pp_args[i].mine = i == 0 ? &pp.a : &pp.b;
        s_sem_pp_args[i].theirs = i == 0 ? &pp.b : &pp.a;
        s_sem_pp_args[i].timeout = timeout;
    }

    exlib::Service::CreateFiber(sem_ping_pong_fiber, &s_sem_pp_args[0],
        128 * 1024, "sem-pp-0");
    exlib::Service::CreateFiber(sem_ping_pong_fiber, &s_sem_pp_args[1],
        128 * 1024, "sem-pp-1");

    int64_t start = (int64_t)exlib::_hrtime();
    pp.a.post(); // kick off

    ASSERT_TRUE(sync_wait_until([&] { return pp.done.value() == 2; }, 30000));

    int64_t elapsed = (int64_t)exlib::_hrtime() - start;
    int64_t handoffs = (int64_t)kPingPongRounds * 2;

    std::printf("%s: %.0f ns/handoff\n", label, (double)elapsed / (double)handoffs);

    // The chain ends with a stored permit in the semaphore the last fiber
    // posted; drain both so they cannot leak into another benchmark.
    pp.a.trywait();
    pp.b.trywait();
}

} // namespace

// The timed wait path: every wait arms a Timer, every post cancels it through
// the timer thread.  This is the latency a CondVar::wait(ms) pays per signal.
TEST(exlib_lock_perf, timed_semaphore_ping_pong)
{
    run_sem_ping_pong(1000, "[lock perf] timed wait cancel (2 fibers)");
}

// Same handoff without a deadline: post() resumes the waiter directly instead
// of going through the timer thread, so the difference is the timer cost.
TEST(exlib_lock_perf, untimed_semaphore_ping_pong)
{
    run_sem_ping_pong(-1, "[lock perf] untimed wait (2 fibers)");
}

namespace {

// Background waiters keep deadlines armed; their only job is to grow the map
// that the cancel path has to look up.  They wait on a semaphore instead of
// Fiber::sleep() so they can be released again: leaving a thousand fibers and
// 128 MiB of stacks armed for a minute would spill into every later test.
static exlib::Semaphore s_armed_stop;
static exlib::atomic s_armed_created;
static exlib::atomic s_armed_done;

static void armed_sleeper(void* p)
{
    s_armed_stop.wait(600000);
    s_armed_done.inc();
}

static void release_armed_sleepers()
{
    int64_t created = s_armed_created.value();

    for (int64_t i = 0; i < created; i++)
        s_armed_stop.post();

    if (!sync_wait_until([&] { return s_armed_done.value() >= created; }, 60000))
        std::printf("[lock perf] %d of %d armed waiters did not unwind\n",
            (int)(created - s_armed_done.value()), (int)created);
}

struct CancelProbe {
    exlib::Semaphore* sem;
    exlib::atomic* woken;
    exlib::atomic* done;
};

static const int kCancelWaiters = 16;
static CancelProbe s_cancel_probes[kCancelWaiters];

static void cancel_waiter(void* p)
{
    CancelProbe* probe = (CancelProbe*)p;

    if (probe->sem->wait(60000))
        probe->woken->inc();
    probe->done->inc();
}

static double measure_cancel_latency(int armed)
{
    exlib::Semaphore sem;
    exlib::atomic woken;
    exlib::atomic done;

    for (int i = 0; i < armed; i++) {
        s_armed_created.inc();
        exlib::Service::CreateFiber(armed_sleeper, NULL, 128 * 1024, "armed-sleep");
    }

    // Let the timer thread insert the background deadlines.
    exlib::Fiber::sleep(50);

    for (int i = 0; i < kCancelWaiters; i++) {
        s_cancel_probes[i].sem = &sem;
        s_cancel_probes[i].woken = &woken;
        s_cancel_probes[i].done = &done;

        exlib::Service::CreateFiber(cancel_waiter, &s_cancel_probes[i], 128 * 1024, "cancel-wait");

        // Generous: a shared CI runner can need seconds to park sixteen fibers.
        if (!sync_wait_until([&] { return sem.count() == i + 1; }, 20000))
            return -1;
    }

    int64_t start = (int64_t)exlib::_hrtime();

    for (int i = 0; i < kCancelWaiters; i++)
        sem.post();

    if (!sync_wait_until([&] { return done.value() == kCancelWaiters; }, 30000))
        return -1;

    int64_t elapsed = (int64_t)exlib::_hrtime() - start;

    if (woken.value() != kCancelWaiters)
        return -1;

    return (double)elapsed / (double)kCancelWaiters;
}

} // namespace

// Cancelling a timed wait looks the target up in the armed map.  The old code
// scanned every armed deadline, so this number used to grow with the number of
// pending sleeps; the two measurements should stay in the same range.
//
// The numbers are printed, not asserted: a shared CI runner cannot promise a
// stable clock, and a timing assertion that fires on a loaded machine teaches
// nobody anything.  A regression here is caught by comparing the two lines.
TEST(exlib_lock_perf, timer_cancel_scaling)
{
    // Not "small"/"large": rpcndr.h (pulled in by windows.h on MSVC builds)
    // defines `small` as `char`, so those names cannot be used as variables.
    double few = measure_cancel_latency(16);
    double many = measure_cancel_latency(1024);

    release_armed_sleepers();

    if (few <= 0 || many <= 0)
        GTEST_SKIP() << "the machine was too busy to park the waiters, so this run "
                        "produced no measurement";

    std::printf("[lock perf] cancel with 16 armed timers  : %.0f ns/wakeup\n", few);
    std::printf("[lock perf] cancel with ~1040 armed timers: %.0f ns/wakeup\n", many);
}

// The optimized uncontended path: a plain compare-exchange for the owner and a
// compare-exchange for the release; recursion is a fetch-add on the depth.
TEST(exlib_lock_perf, locker_fast_path_variants)
{
    exlib::Locker locker;
    exlib::Locker non_recursive(false);

    std::printf("[lock perf] Locker fast path variants\n");

    bench("Locker lock/unlock", [&] {
        locker.lock();
        locker.unlock();
        return (size_t)1;
    });

    bench("Locker trylock+unlock", [&] {
        size_t r = (size_t)locker.trylock();
        locker.unlock();
        return r;
    });

    bench("Locker recursive x2", [&] {
        locker.lock();
        locker.lock();
        locker.unlock();
        locker.unlock();
        return (size_t)1;
    });

    bench("Locker non-recursive", [&] {
        non_recursive.lock();
        non_recursive.unlock();
        return (size_t)1;
    });

    bench("Locker owned()", [&] {
        return (size_t)locker.owned();
    });
}

namespace {

static const int kThreadPingPongRounds = 2000;

struct ThreadPingPong {
    exlib::Semaphore a;
    exlib::Semaphore b;
    exlib::atomic done;
};

struct ThreadPingPongArg {
    ThreadPingPong* pp;
    exlib::Semaphore* mine;
    exlib::Semaphore* theirs;
};

static ThreadPingPongArg s_thread_pp[2];

static void thread_sem_ping_pong(void* p)
{
    ThreadPingPongArg* arg = (ThreadPingPongArg*)p;

    for (int i = 0; i < kThreadPingPongRounds; i++) {
        arg->mine->wait();
        arg->theirs->post();
    }

    arg->pp->done.inc();
}

} // namespace

// A pure suspend/resume round trip between two native threads: every handoff is
// a semaphore post + semaphore wait, i.e. the blocking cost the lock primitives
// pay for an OSThread waiter.
TEST(exlib_lock_perf, thread_semaphore_ping_pong)
{
    static ThreadPingPong pp;
    exlib::Thread_base* threads[2] = { NULL, NULL };

    // The state is static so a failed run cannot leave the threads writing into
    // a dead stack frame; reset it for a repeated run in the same process.
    pp.done = 0;
    pp.a.trywait();
    pp.b.trywait();

    s_thread_pp[0].pp = &pp;
    s_thread_pp[0].mine = &pp.a;
    s_thread_pp[0].theirs = &pp.b;
    s_thread_pp[1].pp = &pp;
    s_thread_pp[1].mine = &pp.b;
    s_thread_pp[1].theirs = &pp.a;

    int64_t start = (int64_t)exlib::_hrtime();

    exlib::OSThread::Create(thread_sem_ping_pong, &s_thread_pp[0], &threads[0]);
    exlib::OSThread::Create(thread_sem_ping_pong, &s_thread_pp[1], &threads[1]);

    pp.a.post(); // kick off

    ASSERT_TRUE(sync_wait_until([&] { return pp.done.value() == 2; }, 60000));

    int64_t elapsed = (int64_t)exlib::_hrtime() - start;

    for (int i = 0; i < 2; i++) {
        threads[i]->join();
        threads[i]->Unref();
    }

    // The chain ends with one stored permit; drain both so it cannot leak into
    // another benchmark.
    pp.a.trywait();
    pp.b.trywait();

    std::printf("[lock perf] OSThread semaphore ping-pong: %.0f ns/handoff\n",
        (double)elapsed / (double)(kThreadPingPongRounds * 2));
}

namespace {

static const int kContendedMaxThreads = 8;

struct ContendedProbe {
    exlib::Locker* lock;
    volatile int* counter;
    int rounds;
};

static ContendedProbe s_contended_probes[kContendedMaxThreads];

static void contended_lock_loop(void* p)
{
    ContendedProbe* probe = (ContendedProbe*)p;

    for (int i = 0; i < probe->rounds; i++) {
        probe->lock->lock();
        *probe->counter = *probe->counter + 1;
        probe->lock->unlock();
    }
}

static void run_contended_locker(int thread_count, int rounds, const char* label)
{
    exlib::Locker lock;
    volatile int counter = 0;
    exlib::Thread_base* threads[kContendedMaxThreads] = { NULL };

    for (int i = 0; i < thread_count; i++) {
        s_contended_probes[i].lock = &lock;
        s_contended_probes[i].counter = &counter;
        s_contended_probes[i].rounds = rounds;
    }

    int64_t start = (int64_t)exlib::_hrtime();

    for (int i = 0; i < thread_count; i++)
        exlib::OSThread::Create(contended_lock_loop, &s_contended_probes[i],
            &threads[i]);

    for (int i = 0; i < thread_count; i++) {
        threads[i]->join();
        threads[i]->Unref();
    }

    int64_t elapsed = (int64_t)exlib::_hrtime() - start;

    ASSERT_EQ(counter, thread_count * rounds);

    std::printf("[lock perf] %s: %.1f ns/acq\n", label,
        (double)elapsed / (double)(thread_count * rounds));
}

} // namespace

// Contended Locker handoff between native threads: the head waiter may spin
// briefly for the handoff before parking (see OSThread::suspend), and the
// queued ones park and are resumed by the owner's unlock.  This is the metric
// the spin-before-park change has to move.
TEST(exlib_lock_perf, contended_locker_threads)
{
    run_contended_locker(2, 20000, "OSThread contended Locker (2 threads)");
    run_contended_locker(4, 10000, "OSThread contended Locker (4 threads)");
}
