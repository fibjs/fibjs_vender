/*
 * exlib's sleep implementation:
 *
 *   sleep(0)  on a fiber is a plain yield: the fiber is re-queued at the tail of
 *             its service, so it runs again after every other runnable fiber.
 *   sleep(ms) on a fiber parks it and hands a Sleeping token to the timer
 *             thread through a switch context callback; the timer thread keeps
 *             the deadlines in a sorted multimap and resumes them in order.
 *   sleep(ms) on an OSThread posts the same token and blocks on the thread
 *             semaphore, so no fiber is involved.
 *
 * The tests cover the observable parts: the yield order, the "never early"
 * guarantee, deadline ordering, and that both waiter kinds (fibers and native
 * threads) are resumed by the timer thread.
 */

#include "gtest/gtest.h"
#include "test_sync_util.h"

#include "exlib/include/service.h"

namespace {

// --------------------------------------------------------------- yield order

struct YieldProbe {
    exlib::Event* go;
    exlib::atomic* ready;
    exlib::atomic* armed;
    exlib::atomic* missed;
    exlib::atomic* done;
    char* trace;
    int* trace_len;
    char tag;
};

static void trace_append(char* trace, int* len, char c)
{
    trace[(*len)++] = c;
}

static void yield_fiber(void* p)
{
    YieldProbe* probe = (YieldProbe*)p;

    probe->ready->inc();
    probe->go->wait(); // gate: both fibers are queued before either runs

    // Both fibers must be runnable before either one yields: an Event releases
    // its waiters one at a time, so without the barrier the first one can yield
    // with nothing else to run and come straight back, which says nothing about
    // sleep(0).  The wait yields instead of sleeping, so the sibling stays on the
    // run queue - parking it on a timer would recreate the same problem.
    probe->armed->inc();

    int64_t deadline = sync_now_ms() + 5000;

    while (probe->armed->value() != 2) {
        if (sync_now_ms() >= deadline) {
            probe->missed->inc();
            return;
        }

        exlib::Fiber::sleep(0);
    }

    trace_append(probe->trace, probe->trace_len, probe->tag);

    // sleep(0) must give the other fiber the service thread, and it has to come
    // back afterwards: the trace alternates only if the yield re-queues at the
    // tail instead of spinning.
    exlib::Fiber::sleep(0);

    trace_append(probe->trace, probe->trace_len,
        (char)(probe->tag - 'A' + 'a'));

    probe->done->inc();
}

} // namespace

TEST(exlib_sleep, zero_sleep_yields_to_the_next_fiber)
{
    // One OS thread is what makes the interleaving deterministic: a shared
    // service could run both fibers in parallel on two threads.
    exlib::Service* svc = exlib::Service::createDedicated();

    exlib::Event go;
    exlib::atomic ready;
    exlib::atomic armed;
    exlib::atomic missed;
    exlib::atomic done;
    char trace[8] = { 0 };
    int trace_len = 0;

    YieldProbe probes[2];
    const char tags[2] = { 'A', 'B' };

    for (int i = 0; i < 2; i++) {
        probes[i].go = &go;
        probes[i].ready = &ready;
        probes[i].armed = &armed;
        probes[i].missed = &missed;
        probes[i].done = &done;
        probes[i].trace = trace;
        probes[i].trace_len = &trace_len;
        probes[i].tag = tags[i];

        exlib::Service::CreateFiber(svc, yield_fiber, &probes[i], 128 * 1024, "sleep-yield");
    }

    ASSERT_TRUE(sync_wait_until([&] { return ready.value() == 2; }, 5000));
    ASSERT_TRUE(sync_wait_until([&] { return go.count() == 2; }, 5000));

    go.set();

    ASSERT_TRUE(sync_wait_until([&] { return done.value() + missed.value() == 2; }, 10000));

    ASSERT_EQ(missed.value(), 0) << "a fiber yielded before the other one was runnable";

    trace[trace_len] = '\0';

    // Which of the two gated fibers runs first is up to the release order, not
    // part of the contract.  The yield order is: whoever ran first has to see
    // the other one run before it comes back, so the trace is XYxy.
    ASSERT_EQ(trace_len, 4) << trace;
    EXPECT_TRUE(trace[0] == 'A' || trace[0] == 'B') << trace;
    EXPECT_TRUE(trace[1] == 'A' || trace[1] == 'B') << trace;
    EXPECT_NE(trace[0], trace[1]) << trace;
    EXPECT_EQ(trace[2], (char)(trace[0] - 'A' + 'a')) << trace;
    EXPECT_EQ(trace[3], (char)(trace[1] - 'A' + 'a')) << trace;

    svc->shutdown();
    svc->join();
    svc->Unref();
}

// -------------------------------------------------------------- sleep timing

TEST(exlib_sleep, never_wakes_before_the_requested_time)
{
    exlib::Fiber::sleep(0);

    int64_t start = sync_now_ms();
    exlib::Fiber::sleep(20);
    int64_t elapsed = sync_now_ms() - start;

    EXPECT_GE(elapsed, 20);
    EXPECT_LT(elapsed, 2000);
}

// The timer wait is rounded up to the next millisecond so the timer thread does
// not spin on a sub-millisecond remainder.  The price is at most one extra
// millisecond, never a sleep that turns into something much longer.
TEST(exlib_sleep, short_sleeps_stay_close_to_the_requested_time)
{
    const int kRounds = 20;
    int64_t start = sync_now_ms();
    int64_t worst = 0;

    for (int i = 0; i < kRounds; i++) {
        int64_t t0 = sync_now_ms();
        exlib::Fiber::sleep(1);
        int64_t dt = sync_now_ms() - t0;

        EXPECT_GE(dt, 1);
        if (dt > worst)
            worst = dt;
    }

    EXPECT_LT(sync_now_ms() - start, 1000);

    // Generous on purpose: one descheduled wakeup can overshoot any bound, and
    // this check only has to catch a timer that turned 1 ms into something far
    // longer (the sub-millisecond remainder that used to make the timer thread
    // spin).
    EXPECT_LT(worst, 500);
}

namespace {

// ----------------------------------------------------------- deadline order

static const int kOrderSleepers = 3;
static const int32_t kDelays[kOrderSleepers] = { 90, 30, 60 };

struct OrderProbe {
    exlib::atomic* seq;
    volatile int* order;
    exlib::atomic* done;
    int32_t ms;
    int index;
};

static OrderProbe s_order_probes[kOrderSleepers];

static void order_sleeper(void* p)
{
    OrderProbe* probe = (OrderProbe*)p;

    exlib::Fiber::sleep(probe->ms);

    int slot = (int)probe->seq->inc() - 1;
    probe->order[slot] = probe->index;

    probe->done->inc();
}

} // namespace

TEST(exlib_sleep, sleepers_wake_in_deadline_order)
{
    exlib::atomic seq;
    exlib::atomic done;
    volatile int order[kOrderSleepers];

    for (int i = 0; i < kOrderSleepers; i++)
        order[i] = -1;

    for (int i = 0; i < kOrderSleepers; i++) {
        s_order_probes[i].seq = &seq;
        s_order_probes[i].order = order;
        s_order_probes[i].done = &done;
        s_order_probes[i].ms = kDelays[i];
        s_order_probes[i].index = i;

        exlib::Service::CreateFiber(order_sleeper, &s_order_probes[i], 128 * 1024, "sleep-order");
    }

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == kOrderSleepers; }, 10000));

    // 30 ms, 60 ms, 90 ms: the sorted deadline map has to fire them in order.
    EXPECT_EQ(order[0], 1);
    EXPECT_EQ(order[1], 2);
    EXPECT_EQ(order[2], 0);
}

namespace {

// --------------------------------------------------- native thread sleepers

struct ThreadSleepProbe {
    int32_t ms;
    int64_t elapsed;
};

static void thread_sleeper(void* p)
{
    ThreadSleepProbe* probe = (ThreadSleepProbe*)p;

    int64_t start = sync_now_ms();
    exlib::Fiber::sleep(probe->ms);
    probe->elapsed = sync_now_ms() - start;
}

} // namespace

// A native thread has no fiber to switch to: the same call posts a timer token
// and blocks on the thread semaphore until the timer thread resumes it.
TEST(exlib_sleep, sleeps_a_native_thread)
{
    ThreadSleepProbe probe;

    probe.ms = 20;
    probe.elapsed = -1;

    sync_run_on_thread(thread_sleeper, &probe);

    EXPECT_GE(probe.elapsed, 20);
    EXPECT_LT(probe.elapsed, 2000);
}

TEST(exlib_sleep, zero_sleep_releases_a_native_thread)
{
    ThreadSleepProbe probe;

    probe.ms = 0;
    probe.elapsed = -1;

    sync_run_on_thread(thread_sleeper, &probe);

    EXPECT_GE(probe.elapsed, 0);
    EXPECT_LT(probe.elapsed, 2000);
}

namespace {

static void many_sleeper(void* p)
{
    exlib::Fiber::sleep(5);
    ((exlib::atomic*)p)->inc();
}

} // namespace

TEST(exlib_sleep, many_sleepers_all_wake)
{
    exlib::atomic done;

    const int kSleepers = 64;
    int64_t start = sync_now_ms();

    for (int i = 0; i < kSleepers; i++)
        exlib::Service::CreateFiber(many_sleeper, &done, 128 * 1024, "sleep-many");

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == kSleepers; }, 30000));

    int64_t elapsed = sync_now_ms() - start;

    EXPECT_EQ(done.value(), kSleepers);
    EXPECT_LT(elapsed, 3000);
}

namespace {

static void idle_unit(void* p)
{
    ((exlib::atomic*)p)->inc();
}

} // namespace

// A cancellation request names its target with a raw Task_base*, and the timer
// thread resolves it through the armed index.  A request for a unit that has
// nothing armed is a no-op: it may neither free another unit's deadline nor
// disturb the order in which the armed ones fire.
TEST(exlib_sleep, cancelling_an_idle_target_does_not_disturb_armed_deadlines)
{
    exlib::atomic seq;
    exlib::atomic done;
    exlib::atomic idle;
    volatile int order[kOrderSleepers];

    const int32_t delays[kOrderSleepers] = { 60, 20, 40 };

    for (int i = 0; i < kOrderSleepers; i++)
        order[i] = -1;

    // One fiber and one native thread that never sleep.
    exlib::Thread_base* idle_fiber_task = NULL;
    exlib::Service::CreateFiber(idle_unit, &idle, 128 * 1024, "idle-fiber",
        &idle_fiber_task);

    exlib::Thread_base* idle_thread_task = NULL;
    exlib::OSThread::Create(idle_unit, &idle, &idle_thread_task);

    ASSERT_TRUE(sync_wait_until([&] { return idle.value() == 2; }, 5000));

    for (int i = 0; i < kOrderSleepers; i++) {
        s_order_probes[i].seq = &seq;
        s_order_probes[i].order = order;
        s_order_probes[i].done = &done;
        s_order_probes[i].ms = delays[i];
        s_order_probes[i].index = i;

        exlib::Service::CreateFiber(order_sleeper, &s_order_probes[i], 128 * 1024,
            "sleep-cancel");
    }

    // Cancel both idle units; the fiber twice, so a duplicate request stays a
    // no-op instead of touching the index a second time.
    exlib::Fiber::cancel_sleep(idle_fiber_task);
    exlib::Fiber::cancel_sleep(idle_fiber_task);
    exlib::Fiber::cancel_sleep(idle_thread_task);

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == kOrderSleepers; }, 10000));

    EXPECT_EQ(order[0], 1); // 20 ms
    EXPECT_EQ(order[1], 2); // 40 ms
    EXPECT_EQ(order[2], 0); // 60 ms

    idle_thread_task->join();
    idle_thread_task->Unref();
    idle_fiber_task->Unref();
}
