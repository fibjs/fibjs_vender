/*
 * Thread_base::current() used to derive the running unit with a dynamic_cast
 * on every call, which every uncontended lock operation paid for.  It is now a
 * thread local load kept in sync by the scheduler:
 *
 *   Service::run_fiber   -> the fiber that is about to run
 *   Service::before_next -> the service main fiber (the dispatcher context)
 *   OSThread::Entry      -> the native thread itself
 *   OSThread::bindCurrent -> the bound thread (master / guest host thread)
 *
 * These tests pin the contract the dynamic_cast version provided: a fiber
 * reports itself and keeps its identity across a yield, a native thread reports
 * the thread, and a thread exlib never bound reports nothing.
 */

#include "gtest/gtest.h"
#include "test_sync_util.h"

#include "exlib/include/service.h"

#include <thread>

namespace {

struct CurrentProbe {
    exlib::Thread_base* seen;
    // Optional handle of the unit that is supposed to be current (a fiber
    // created with a return handle); NULL means "not checked".
    exlib::Thread_base* expected;
    exlib::OSThread* os_seen;
    bool is_fiber;
    bool matches_expected;
    bool same_after_yield;
    exlib::atomic* done;
};

static void probe_current(void* p)
{
    CurrentProbe* probe = (CurrentProbe*)p;

    probe->seen = exlib::Thread_base::current();
    probe->os_seen = exlib::OSThread::current();
    probe->is_fiber = dynamic_cast<exlib::Fiber*>(probe->seen) != NULL;
    probe->matches_expected = probe->expected == NULL || probe->expected == probe->seen;

    // A yield must not change the identity of the running unit.
    exlib::Fiber::sleep(0);
    probe->same_after_yield = exlib::Thread_base::current() == probe->seen;

    probe->done->inc();
}

static CurrentProbe s_probe[2];

} // namespace

TEST(exlib_thread_current, fiber_reports_itself)
{
    exlib::Thread_base* before = exlib::Thread_base::current();

    ASSERT_NE(before, (exlib::Thread_base*)NULL);
    EXPECT_NE(dynamic_cast<exlib::Fiber*>(before), (exlib::Fiber*)NULL);

    exlib::Fiber::sleep(0);

    EXPECT_EQ(exlib::Thread_base::current(), before);
}

TEST(exlib_thread_current, native_thread_reports_the_thread)
{
    exlib::atomic done;

    s_probe[0].done = &done;
    s_probe[0].seen = NULL;
    s_probe[0].expected = NULL;
    s_probe[0].os_seen = NULL;
    s_probe[0].is_fiber = true;
    s_probe[0].matches_expected = false;
    s_probe[0].same_after_yield = false;

    sync_run_on_thread(probe_current, &s_probe[0]);

    EXPECT_NE(s_probe[0].seen, (exlib::Thread_base*)NULL);
    EXPECT_EQ(s_probe[0].seen, s_probe[0].os_seen);
    EXPECT_FALSE(s_probe[0].is_fiber);
}

// Two native threads must each see themselves, not a shared value.
TEST(exlib_thread_current, native_threads_do_not_share_the_value)
{
    exlib::atomic done;
    exlib::Thread_base* threads[2];

    for (int i = 0; i < 2; i++) {
        s_probe[i].done = &done;
        s_probe[i].seen = NULL;
        s_probe[i].expected = NULL;
        s_probe[i].os_seen = NULL;
        s_probe[i].is_fiber = true;
        s_probe[i].matches_expected = false;
        s_probe[i].same_after_yield = false;
        threads[i] = NULL;

        exlib::OSThread::Create(probe_current, &s_probe[i], &threads[i]);
    }

    for (int i = 0; i < 2; i++) {
        threads[i]->join();
        threads[i]->Unref();
    }

    EXPECT_NE(s_probe[0].seen, (exlib::Thread_base*)NULL);
    EXPECT_NE(s_probe[1].seen, (exlib::Thread_base*)NULL);
    EXPECT_NE(s_probe[0].seen, s_probe[1].seen);
}

// On a dedicated service the thread itself is the Service; the running unit is
// the fiber on top of it.
TEST(exlib_thread_current, dedicated_service_fiber_reports_the_fiber)
{
    exlib::Service* svc = exlib::Service::createDedicated();
    exlib::atomic done;

    s_probe[0].done = &done;
    s_probe[0].seen = NULL;
    s_probe[0].expected = NULL;
    s_probe[0].os_seen = NULL;
    s_probe[0].is_fiber = false;
    s_probe[0].matches_expected = false;
    s_probe[0].same_after_yield = false;

    exlib::Thread_base* fiber = NULL;
    exlib::Service::CreateFiber(svc, probe_current, &s_probe[0], 128 * 1024,
        "current-probe", &fiber);
    s_probe[0].expected = fiber;

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));

    // The probe fiber is gone by now, so only pointer values are inspected
    // here; Fiber-ness was recorded while the fiber was alive.
    EXPECT_EQ(s_probe[0].os_seen, (exlib::OSThread*)svc);
    EXPECT_TRUE(s_probe[0].is_fiber);
    EXPECT_TRUE(s_probe[0].matches_expected);
    EXPECT_EQ((exlib::Thread_base*)s_probe[0].seen, fiber);
    EXPECT_TRUE(s_probe[0].same_after_yield);

    fiber->Unref();

    svc->shutdown();
    svc->join();
    svc->Unref();
}

// A thread exlib never bound (plain std::thread) has no current unit.
TEST(exlib_thread_current, foreign_thread_has_no_current_task)
{
    exlib::Thread_base* seen = (exlib::Thread_base*)1;

    std::thread thread([&] {
        seen = exlib::Thread_base::current();
    });

    thread.join();

    EXPECT_EQ(seen, (exlib::Thread_base*)NULL);
}
