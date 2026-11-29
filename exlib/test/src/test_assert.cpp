/*
 * The assertion policy has two severities:
 *
 *   ex_assert(cond)         broken invariant, fatal by default.  A debug build
 *                           of a long lived application can install a hook and
 *                           return from it, so the process survives.
 *   ex_report(cond, what)   unexpected but recoverable; reported once per call
 *                           site and never fatal.  Service::on_post_after_shutdown
 *                           uses it: a fiber that will never run is a stranded
 *                           object, not a reason to kill the application.
 *
 * Both are compiled out when EXLIB_DEBUG is 0.  The tests install hooks so they
 * observe the events without printing, and verify that the process keeps
 * running.  EXLIB_DEBUG is now derived from NDEBUG (a single switch), so the
 * behaviour is checkable in both build types.
 */

#include "gtest/gtest.h"
#include "exlib/include/ex_assert.h"
#include "exlib/include/service.h"

namespace {

struct Capture {
    int count;
    const char* what;
    const char* file;
    int line;
};

static Capture s_report;
static Capture s_asserted;

static void capture_report(const char* what, const char* file, int line, const char* func)
{
    s_report.count++;
    s_report.what = what;
    s_report.file = file;
    s_report.line = line;
}

static void capture_assert(const char* expr, const char* file, int line, const char* func)
{
    s_asserted.count++;
    s_asserted.what = expr;
    s_asserted.file = file;
    s_asserted.line = line;
}

// One call site, so the once-per-site dedup can be observed.
static void report_from_one_site()
{
    ex_report(false, "test report");
}

static void noop_fiber(void* p)
{
}

} // namespace

// The switch itself has to follow the build: assertions are only compiled in
// when NDEBUG is absent.
TEST(exlib_assert, debug_switch_matches_the_build)
{
#ifdef NDEBUG
    EXPECT_EQ(EXLIB_DEBUG, 0);
#else
    EXPECT_EQ(EXLIB_DEBUG, 1);
#endif
}

TEST(exlib_assert, report_is_not_fatal_and_fires_once_per_site)
{
#if !EXLIB_DEBUG
    GTEST_SKIP() << "exlib assertions are compiled out in this build";
#else
    s_report.count = 0;
    s_report.what = NULL;
    s_report.file = NULL;
    s_report.line = 0;

    // Reports are deduped per call site for the whole process: start from an
    // empty table so the result does not depend on test order.
    ex_reset_report_sites();
    ex_set_report_hook(capture_report);

    for (int i = 0; i < 100; i++)
        report_from_one_site();

    ex_set_report_hook(NULL);

    // Reaching this point is the point: reporting never aborts.
    EXPECT_EQ(s_report.count, 1);
    EXPECT_STREQ(s_report.what, "test report");
    EXPECT_NE(s_report.file, (const char*)NULL);
    EXPECT_GT(s_report.line, 0);
#endif
}

TEST(exlib_assert, assert_hook_keeps_the_caller_running)
{
#if !EXLIB_DEBUG
    GTEST_SKIP() << "exlib assertions are compiled out in this build";
#else
    s_asserted.count = 0;
    s_asserted.what = NULL;
    s_asserted.file = NULL;
    s_asserted.line = 0;

    volatile int zero = 0;
    bool continued = false;

    ex_set_assert_hook(capture_assert);

    // Normally fatal; the hook decides what happens instead.
    ex_assert(zero == 1);
    continued = true;

    ex_set_assert_hook(NULL);

    EXPECT_TRUE(continued);
    EXPECT_EQ(s_asserted.count, 1);
    EXPECT_STREQ(s_asserted.what, "zero == 1");
    EXPECT_NE(s_asserted.file, (const char*)NULL);
    EXPECT_GT(s_asserted.line, 0);
#endif
}

// A fiber posted to a service that already returned from its dispatch loop can
// never run.  A debug build used to abort here; it now reports and keeps the
// application alive.
TEST(exlib_service, post_after_shutdown_reports_instead_of_aborting)
{
    s_report.count = 0;
    s_report.what = NULL;

    // Deduped per call site across the whole process, and another test reports
    // from this same site: clear the table so the first hit is observed here.
    ex_reset_report_sites();
    ex_set_report_hook(capture_report);

    exlib::Service* svc = exlib::Service::createDedicated();
    svc->shutdown();
    svc->join();

    exlib::Service::CreateFiber(svc, noop_fiber, NULL, 128 * 1024, "stranded");

    ex_set_report_hook(NULL);

#if EXLIB_DEBUG
    EXPECT_EQ(s_report.count, 1);
    EXPECT_STREQ(s_report.what, "fiber posted to a service that already shut down");
#else
    // Release builds do not pay for the detection at all.
    EXPECT_EQ(s_report.count, 0);
#endif

    svc->Unref();
}

// A report with no hook installed must still return; the default action writes
// to stderr.  Run it on a site that is only used here so the dedup does not hide
// the call, and keep the output small by calling it once.
TEST(exlib_assert, default_report_path_continues)
{
#if !EXLIB_DEBUG
    GTEST_SKIP() << "exlib assertions are compiled out in this build";
#else
    ex_reset_report_sites();
    ex_set_report_hook(NULL);

    // stderr output here is expected; the assertion is that control returns.
    ex_report(false, "default path test");

    SUCCEED();
#endif
}
