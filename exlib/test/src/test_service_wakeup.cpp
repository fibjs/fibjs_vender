/*
 * A post has to survive two windows where the target service is not parked in
 * the scheduler semaphore:
 *
 *   1. a post that lands while the service thread is busy running a fiber:
 *      nobody consumes the permit, so the dispatcher's queue re-check has to
 *      pick the fiber up when the current one yields or exits;
 *   2. a post that lands exactly while the dispatcher moves from "queue empty"
 *      to "blocked in the semaphore": the poster has to make the wait return.
 *
 * Both are driven here on a dedicated service (the shape fibjs uses to pin an
 * isolate to one thread), with the posters racing the sleep/wake transition.
 */

#include "gtest/gtest.h"
#include "test_sync_util.h"

#include "exlib/include/ex_assert.h"
#include "exlib/include/service.h"

namespace {

struct WakeProbe {
    exlib::atomic* runs;
};

static void wake_probe(void* p)
{
    ((WakeProbe*)p)->runs->inc();
}

static void busy_fiber(void* p)
{
    // Keep the service thread running (no sleeper) while the master posts more
    // work; a lost wakeup leaves those probes queued forever.
    for (int i = 0; i < 400; i++)
        exlib::Fiber::sleep(0);

    ((WakeProbe*)p)->runs->inc();
}

struct PosterArg {
    // NULL posts to the shared pool instead of one service.
    exlib::Service* svc;
    WakeProbe* probe;
    int count;
};

static void poster_thread(void* p)
{
    PosterArg* arg = (PosterArg*)p;

    for (int i = 0; i < arg->count; i++) {
        if (arg->svc)
            exlib::Service::CreateFiber(arg->svc, wake_probe, arg->probe,
                128 * 1024, "wake-probe");
        else
            exlib::Service::CreateFiber(wake_probe, arg->probe, 128 * 1024,
                "pool-probe");
    }
}

} // namespace

TEST(exlib_service_wakeup, posts_are_not_lost_while_the_thread_is_busy)
{
    exlib::Service* svc = exlib::Service::createDedicated();
    exlib::atomic runs;
    static WakeProbe probe;

    probe.runs = &runs;

    exlib::Service::CreateFiber(svc, busy_fiber, &probe, 128 * 1024, "busy");

    // Some posts land while the busy fiber runs (no sleeper), the others while
    // the thread is back in next() waiting (sleeper published).
    const int kProbes = 64;

    for (int i = 0; i < kProbes; i++) {
        exlib::Service::CreateFiber(svc, wake_probe, &probe, 128 * 1024, "probe");

        if ((i % 8) == 0)
            exlib::Fiber::sleep(1);
    }

    ASSERT_TRUE(sync_wait_until([&] { return runs.value() == kProbes + 1; }, 30000));

    svc->shutdown();
    svc->join();
    svc->Unref();
}

// Two native threads racing the same service with the thread alternating
// between running a probe and going back to sleep.
TEST(exlib_service_wakeup, concurrent_posts_never_lose_a_wakeup)
{
    exlib::Service* svc = exlib::Service::createDedicated();
    exlib::atomic runs;
    static WakeProbe probe;
    static PosterArg args[2];

    probe.runs = &runs;

    const int kPerPoster = 200;

    exlib::Thread_base* threads[2];

    for (int i = 0; i < 2; i++) {
        args[i].svc = svc;
        args[i].probe = &probe;
        args[i].count = kPerPoster;
        threads[i] = NULL;

        exlib::OSThread::Create(poster_thread, &args[i], &threads[i]);
    }

    for (int i = 0; i < 2; i++) {
        threads[i]->join();
        threads[i]->Unref();
    }

    ASSERT_TRUE(sync_wait_until([&] { return runs.value() == kPerPoster * 2; }, 60000));

    svc->shutdown();
    svc->join();
    svc->Unref();
}

// Posts to the shared pool, where several workers compete for the same run
// queue.  A worker that wakes up, finds the queue empty (another worker took the
// fiber) and treats that as "shut down" stops its thread for good, which shows
// up here as a fiber that never runs.
TEST(exlib_service_wakeup, pool_workers_never_stop_on_an_empty_queue)
{
    exlib::atomic runs;
    static WakeProbe probe;
    static PosterArg args[2];

    probe.runs = &runs;

    const int kPerPoster = 200;

    exlib::Thread_base* threads[2];

    for (int i = 0; i < 2; i++) {
        args[i].svc = NULL;
        args[i].probe = &probe;
        args[i].count = kPerPoster;
        threads[i] = NULL;

        exlib::OSThread::Create(poster_thread, &args[i], &threads[i]);
    }

    for (int i = 0; i < 2; i++) {
        threads[i]->join();
        threads[i]->Unref();
    }

    ASSERT_TRUE(sync_wait_until([&] { return runs.value() == kPerPoster * 2; }, 60000));
    EXPECT_EQ(runs.value(), kPerPoster * 2);
}

namespace {

struct ReportCapture {
    exlib::atomic count;
    const char* what;
};

static ReportCapture s_shutdown_report;

static void capture_shutdown_report(const char* what, const char* file, int line,
    const char* func)
{
    s_shutdown_report.count.inc();
    s_shutdown_report.what = what;
}

static void armed_sleeper(void* p)
{
    ((exlib::atomic*)p)->inc();

    // The deadline outlives the service: the timer thread fires it after the
    // dispatch loop already returned.
    exlib::Fiber::sleep(100);
}

} // namespace

// A dedicated service can be shut down while a fiber is parked on a timer.  The
// deadline fires later, its resume reaches a service that will never dispatch
// again, and the fiber is stranded.  That is reported (debug builds) and the
// process has to stay healthy: the timer thread must not touch a freed timer and
// the report must not abort.
TEST(exlib_service_wakeup, timer_firing_after_shutdown_is_reported_not_fatal)
{
    exlib::atomic started;
    s_shutdown_report.count = 0;
    s_shutdown_report.what = NULL;

    // Reports are deduped per call site for the whole process; another test
    // reports from the same site (a manual post after shutdown), so clear the
    // table to observe this one's report deterministically.
    ex_reset_report_sites();
    ex_set_report_hook(capture_shutdown_report);

    exlib::Service* svc = exlib::Service::createDedicated();
    exlib::Service::CreateFiber(svc, armed_sleeper, &started, 128 * 1024, "armed-sleeper");

    ASSERT_TRUE(sync_wait_until([&] { return started.value() == 1; }, 5000));

    svc->shutdown();
    svc->join();

    // Wait past the deadline: the timer thread has to survive its own wakeup.
    exlib::Fiber::sleep(250);

    ex_set_report_hook(NULL);

#if EXLIB_DEBUG
    EXPECT_EQ(s_shutdown_report.count.value(), 1);
    if (s_shutdown_report.what != NULL)
        EXPECT_STREQ(s_shutdown_report.what,
            "fiber posted to a service that already shut down");
#else
    // Release builds do not pay for the detection at all.
    EXPECT_EQ(s_shutdown_report.count.value(), 0);
#endif

    // The timer thread is still able to serve the rest of the process.
    int64_t start = sync_now_ms();
    exlib::Fiber::sleep(10);
    EXPECT_GE(sync_now_ms() - start, 10);

    svc->Unref();
}
