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

#include <atomic>
#include <new>

#if defined(__linux__) && defined(__LP64__)
#include <signal.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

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

namespace {

// A Task_base test double.  Event::wait(task) queues the task and calls its
// virtual suspend() hook; unlocking the spinlock and returning from suspend()
// leaves the task queued, so the test can inspect and wake the waiter list
// without creating fibers or native threads.
struct QueuedTask : exlib::Task_base {
    exlib::Event* ev = NULL;
    int id = 0;
    int resume_count = 0;
    bool set_at_resume = false;
    int32_t count_at_resume = -1;
    int* order = NULL;
    int* order_pos = NULL;

    virtual void suspend(exlib::spinlock& lock) override
    {
        lock.unlock();
    }

    virtual void resume() override
    {
        resume_count++;
        set_at_resume = ev != NULL && ev->isSet();
        count_at_resume = ev != NULL ? ev->count() : -1;

        if (order != NULL && order_pos != NULL)
            order[(*order_pos)++] = id;
    }
};

struct EventActionProbe {
    exlib::Event* ev;
    bool pulse;
};

static void event_action_from_thread(void* p)
{
    EventActionProbe* probe = (EventActionProbe*)p;

    if (probe->pulse)
        probe->ev->pulse();
    else
        probe->ev->set();
}

struct EventToggleProbe {
    exlib::Event* ev;
    int rounds;
};

static void toggle_event_from_thread(void* p)
{
    EventToggleProbe* probe = (EventToggleProbe*)p;

    for (int i = 0; i < probe->rounds; i++) {
        probe->ev->reset();
        probe->ev->set();
    }
}

struct EventCycleWaiter {
    exlib::Event* ev;
    exlib::atomic* done;
    exlib::atomic* blocked;
    int rounds;
};

static void cycle_event_waiter(void* p)
{
    EventCycleWaiter* waiter = (EventCycleWaiter*)p;

    for (int i = 0; i < waiter->rounds; i++) {
        if (!waiter->ev->wait())
            waiter->blocked->inc();

        waiter->done->inc();

        // Hold the next wait until the driver clears the latch: this makes
        // every round exercise reset -> wait -> set on the same Event.
        while (waiter->ev->isSet())
            exlib::Fiber::sleep(1);
    }
}

} // namespace

TEST(exlib_event, wait_queues_a_task_and_set_resumes_it_once)
{
    exlib::Event ev;
    QueuedTask task;

    task.ev = &ev;

    EXPECT_FALSE(ev.wait(&task));
    EXPECT_EQ(ev.count(), 1);

    ev.set();

    EXPECT_EQ(task.resume_count, 1);
    EXPECT_TRUE(task.set_at_resume);
    EXPECT_EQ(task.count_at_resume, 0);
    EXPECT_TRUE(ev.isSet());
    EXPECT_EQ(ev.count(), 0);

    // A second set() is idempotent and must not resume the drained task again.
    ev.set();
    EXPECT_EQ(task.resume_count, 1);
}

TEST(exlib_event, wait_fast_path_does_not_queue_a_late_waiter)
{
    exlib::Event ev;
    QueuedTask task;

    task.ev = &ev;
    ev.set();

    EXPECT_TRUE(ev.wait(&task));
    EXPECT_EQ(ev.count(), 0);
    EXPECT_EQ(task.resume_count, 0);

    // pulse() on a latched event has nobody to wake and leaves the latch set.
    ev.pulse();
    EXPECT_EQ(task.resume_count, 0);
    EXPECT_TRUE(ev.isSet());
}

TEST(exlib_event, set_resumes_queued_tasks_in_fifo_order)
{
    exlib::Event ev;
    const int kTasks = 4;
    QueuedTask tasks[kTasks];
    int order[kTasks] = { 0, 0, 0, 0 };
    int order_pos = 0;

    for (int i = 0; i < kTasks; i++) {
        tasks[i].ev = &ev;
        tasks[i].id = i;
        tasks[i].order = order;
        tasks[i].order_pos = &order_pos;

        EXPECT_FALSE(ev.wait(&tasks[i]));
    }

    EXPECT_EQ(ev.count(), kTasks);

    ev.set();

    EXPECT_EQ(order_pos, kTasks);
    for (int i = 0; i < kTasks; i++) {
        EXPECT_EQ(order[i], i);
        EXPECT_EQ(tasks[i].resume_count, 1);
        EXPECT_TRUE(tasks[i].set_at_resume);
        EXPECT_EQ(tasks[i].count_at_resume, 0);
    }
    EXPECT_EQ(ev.count(), 0);
}

TEST(exlib_event, pulse_resumes_queued_tasks_without_latching)
{
    exlib::Event ev;
    const int kTasks = 2;
    QueuedTask tasks[kTasks];

    for (int i = 0; i < kTasks; i++) {
        tasks[i].ev = &ev;
        EXPECT_FALSE(ev.wait(&tasks[i]));
    }

    EXPECT_EQ(ev.count(), kTasks);

    ev.pulse();

    for (int i = 0; i < kTasks; i++) {
        EXPECT_EQ(tasks[i].resume_count, 1);
        EXPECT_FALSE(tasks[i].set_at_resume);
        EXPECT_EQ(tasks[i].count_at_resume, 0);
    }
    EXPECT_FALSE(ev.isSet());
    EXPECT_EQ(ev.count(), 0);
}

TEST(exlib_event, reset_after_set_queues_the_next_waiter)
{
    exlib::Event ev;
    QueuedTask task;

    task.ev = &ev;

    ev.set();
    EXPECT_TRUE(ev.wait());

    ev.reset();
    EXPECT_FALSE(ev.isSet());
    EXPECT_FALSE(ev.wait(&task));
    EXPECT_EQ(ev.count(), 1);

    ev.set();
    EXPECT_EQ(task.resume_count, 1);
    EXPECT_TRUE(task.set_at_resume);
    EXPECT_EQ(task.count_at_resume, 0);
    EXPECT_EQ(ev.count(), 0);
}

TEST(exlib_event, many_queued_tasks_drain_completely)
{
    exlib::Event ev;
    const int kTasks = 128;
    QueuedTask tasks[kTasks];
    int order[kTasks];
    int order_pos = 0;

    for (int i = 0; i < kTasks; i++) {
        tasks[i].ev = &ev;
        tasks[i].id = i;
        tasks[i].order = order;
        tasks[i].order_pos = &order_pos;

        EXPECT_FALSE(ev.wait(&tasks[i]));
    }

    EXPECT_EQ(ev.count(), kTasks);

    ev.set();

    EXPECT_EQ(order_pos, kTasks);
    for (int i = 0; i < kTasks; i++) {
        EXPECT_EQ(order[i], i);
        EXPECT_EQ(tasks[i].resume_count, 1);
        EXPECT_EQ(tasks[i].count_at_resume, 0);
    }
    EXPECT_EQ(ev.count(), 0);
    EXPECT_TRUE(ev.isSet());
}

TEST(exlib_event, tasks_can_be_requeued_after_resume)
{
    exlib::Event ev;
    QueuedTask task;

    task.ev = &ev;

    EXPECT_FALSE(ev.wait(&task));
    ev.pulse();
    EXPECT_EQ(task.resume_count, 1);
    EXPECT_FALSE(ev.isSet());

    // The list links must be clean after pulse() removed the task.
    EXPECT_FALSE(ev.wait(&task));
    EXPECT_EQ(ev.count(), 1);

    ev.set();
    EXPECT_EQ(task.resume_count, 2);
    EXPECT_TRUE(task.set_at_resume);
    EXPECT_EQ(task.count_at_resume, 0);
    EXPECT_EQ(ev.count(), 0);
}

TEST(exlib_event, concurrent_set_and_pulse_wake_a_waiter_once)
{
    exlib::Event ev;
    exlib::atomic done;
    exlib::atomic blocked;
    exlib::Thread_base* threads[4] = { NULL, NULL, NULL, NULL };
    EventActionProbe probes[4] = { { &ev, false }, { &ev, true }, { &ev, false }, { &ev, true } };

    s_waiters[0].ev = &ev;
    s_waiters[0].done = &done;
    s_waiters[0].blocked = &blocked;

    exlib::Service::CreateFiber(event_waiter, &s_waiters[0], 128 * 1024,
        "event-set-pulse-race");

    ASSERT_TRUE(sync_wait_until([&] { return ev.count() == 1; }, 5000));

    for (int i = 0; i < 4; i++)
        exlib::OSThread::Create(event_action_from_thread, &probes[i], &threads[i]);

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

TEST(exlib_event, concurrent_setters_drain_all_waiters)
{
    exlib::Event ev;
    exlib::atomic done;
    exlib::atomic blocked;
    exlib::Thread_base* threads[6] = { NULL, NULL, NULL, NULL, NULL, NULL };
    const int kWaiters = 4;

    for (int i = 0; i < kWaiters; i++) {
        s_waiters[i].ev = &ev;
        s_waiters[i].done = &done;
        s_waiters[i].blocked = &blocked;

        exlib::Service::CreateFiber(event_waiter, &s_waiters[i], 128 * 1024,
            "event-many-setters");
    }

    ASSERT_TRUE(sync_wait_until([&] { return ev.count() == kWaiters; }, 5000));

    EventSetProbe probe = { &ev };

    for (int i = 0; i < 6; i++)
        exlib::OSThread::Create(set_event_from_thread, &probe, &threads[i]);

    for (int i = 0; i < 6; i++) {
        threads[i]->join();
        threads[i]->Unref();
    }

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == kWaiters; }, 10000));

    EXPECT_EQ(blocked.value(), kWaiters);
    EXPECT_TRUE(ev.isSet());
    EXPECT_EQ(ev.count(), 0);
}

TEST(exlib_event, set_and_reset_cycles_wake_repeated_waiters)
{
    exlib::Event ev;
    exlib::atomic done;
    exlib::atomic blocked;
    const int kRounds = 20;
    EventCycleWaiter waiter = { &ev, &done, &blocked, kRounds };

    exlib::Service::CreateFiber(cycle_event_waiter, &waiter, 128 * 1024,
        "event-reset-cycle");

    for (int i = 0; i < kRounds; i++) {
        ASSERT_TRUE(sync_wait_until([&] { return ev.count() == 1; }, 5000))
            << "round " << i;

        ev.set();

        ASSERT_TRUE(sync_wait_until([&] { return done.value() == i + 1; }, 10000))
            << "round " << i;
        EXPECT_EQ(blocked.value(), i + 1);

        ev.reset();
    }

    exlib::Fiber::sleep(10);
    EXPECT_EQ(done.value(), kRounds);
    EXPECT_FALSE(ev.isSet());
    EXPECT_EQ(ev.count(), 0);
}

TEST(exlib_event, concurrent_reset_set_cycles_wake_a_waiter_and_finish_set)
{
    exlib::Event ev;
    exlib::atomic done;
    exlib::atomic blocked;
    exlib::Thread_base* threads[4] = { NULL, NULL, NULL, NULL };
    EventToggleProbe probe = { &ev, 500 };

    s_waiters[0].ev = &ev;
    s_waiters[0].done = &done;
    s_waiters[0].blocked = &blocked;

    exlib::Service::CreateFiber(event_waiter, &s_waiters[0], 128 * 1024,
        "event-toggle-waiter");

    ASSERT_TRUE(sync_wait_until([&] { return ev.count() == 1; }, 5000));

    for (int i = 0; i < 4; i++)
        exlib::OSThread::Create(toggle_event_from_thread, &probe, &threads[i]);

    for (int i = 0; i < 4; i++) {
        threads[i]->join();
        threads[i]->Unref();
    }

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));

    // Every toggler's sequence ends with set(), so the final latch must be set.
    EXPECT_EQ(blocked.value(), 1);
    EXPECT_TRUE(ev.isSet());
    EXPECT_EQ(ev.count(), 0);
}

#if defined(__linux__) && defined(__LP64__)
namespace {

// ---------------------------------------------------------------------------
// Deterministic publication-order regression.
//
// Event keeps its state/lock in the first 8 bytes and its waiter list from
// offset 8 on.  Placing the Event so the first 8 bytes are at the end of one
// page and the waiter list is on a PROT_NONE page turns the setter's first
// waiter-list access into a synchronously observed point.  While the setter is
// stopped in the SIGSEGV handler, a probe thread calls isSet()/wait().  The
// fixed code has only published kStateSetting, so the probe must stay blocked;
// the old code had already published m_set == true, so the probe returned
// early while the setter still owed waiter-list and unlock writes.
// ---------------------------------------------------------------------------
static std::atomic<int> g_pub_active { 0 };
static std::atomic<int> g_pub_faulted { 0 };
static std::atomic<int> g_pub_probe_ready { 0 };
static std::atomic<int> g_pub_probe_go { 0 };
static std::atomic<int> g_pub_probe_done { 0 };
static std::atomic<int> g_pub_release { 0 };
static void* g_pub_guard_page = NULL;
static size_t g_pub_page_size = 0;

static void publication_guard_handler(int sig, siginfo_t* si, void* uctx)
{
    (void)sig;
    (void)uctx;

    uintptr_t addr = (uintptr_t)si->si_addr;
    uintptr_t guard = (uintptr_t)g_pub_guard_page;

    if (!g_pub_active.load(std::memory_order_acquire) || addr < guard
        || addr >= guard + g_pub_page_size)
        _exit(139);

    g_pub_faulted.store(1, std::memory_order_release);

    while (!g_pub_release.load(std::memory_order_acquire))
        syscall(SYS_sched_yield);

    (void)mprotect(g_pub_guard_page, g_pub_page_size,
        PROT_READ | PROT_WRITE);
    g_pub_active.store(0, std::memory_order_release);
}

struct GuardedEventArg {
    exlib::Event* ev;
};

struct GuardedProbeState {
    exlib::Event* ev;
    bool use_wait;
    int result;
};

static void guarded_setter_thread(void* p)
{
    ((GuardedEventArg*)p)->ev->set();
}

static void guarded_probe_thread(void* p)
{
    GuardedProbeState* probe = (GuardedProbeState*)p;

    g_pub_probe_ready.store(1, std::memory_order_release);

    while (!g_pub_probe_go.load(std::memory_order_acquire))
        syscall(SYS_sched_yield);

    if (probe->use_wait)
        probe->result = probe->ev->wait() ? 1 : 0;
    else
        probe->result = probe->ev->isSet() ? 1 : 0;

    g_pub_probe_done.store(1, std::memory_order_release);
}

struct GuardedPublicationOutcome {
    bool ok;
    bool faulted;
    bool early;
    int probe_result;
};

static GuardedPublicationOutcome guarded_publication_probe(bool use_wait)
{
    GuardedPublicationOutcome out = { false, false, false, 0 };
    long page_size = sysconf(_SC_PAGESIZE);

    if (page_size < 64 || (size_t)page_size < 8 + sizeof(exlib::Event))
        return out;

    size_t page = (size_t)page_size;
    void* base = mmap(NULL, page * 2, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (base == MAP_FAILED)
        return out;

    char* ev_mem = (char*)base + page - 8;
    if (((uintptr_t)ev_mem & (alignof(exlib::Event) - 1)) != 0) {
        munmap(base, page * 2);
        return out;
    }

    exlib::Event* ev = new (ev_mem) exlib::Event();
    void* guard = (char*)base + page;

    if (mprotect(guard, page, PROT_NONE) != 0) {
        ev->~Event();
        munmap(base, page * 2);
        return out;
    }

    g_pub_guard_page = guard;
    g_pub_page_size = page;
    g_pub_active.store(0, std::memory_order_release);
    g_pub_faulted.store(0, std::memory_order_release);
    g_pub_probe_ready.store(0, std::memory_order_release);
    g_pub_probe_go.store(0, std::memory_order_release);
    g_pub_probe_done.store(0, std::memory_order_release);
    g_pub_release.store(0, std::memory_order_release);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = publication_guard_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO;

    struct sigaction old;
    if (sigaction(SIGSEGV, &sa, &old) != 0) {
        ev->~Event();
        munmap(base, page * 2);
        return out;
    }

    g_pub_active.store(1, std::memory_order_release);

    GuardedEventArg setter = { ev };
    GuardedProbeState probe = { ev, use_wait, 0 };
    exlib::Thread_base* setter_thread = NULL;
    exlib::Thread_base* probe_thread = NULL;

    // Start the probe first and let it reach its spin loop, so its reaction
    // to the publication state does not depend on thread creation latency.
    exlib::OSThread::Create(guarded_probe_thread, &probe, &probe_thread);
    sync_wait_until([&] {
        return g_pub_probe_ready.load(std::memory_order_acquire) != 0;
    },
        5000);
    exlib::OSThread::Create(guarded_setter_thread, &setter, &setter_thread);

    bool faulted = sync_wait_until([&] {
        return g_pub_faulted.load(std::memory_order_acquire) != 0;
    },
        5000);

    out.ok = true;
    out.faulted = faulted;

    g_pub_probe_go.store(1, std::memory_order_release);
    if (faulted) {
        // If the probe can observe the latched state while the setter is still
        // stopped on the guard page, it returns during this window.
        out.early = sync_wait_until([&] {
            return g_pub_probe_done.load(std::memory_order_acquire) != 0;
        },
            100);
    }

    g_pub_release.store(1, std::memory_order_release);

    if (setter_thread != NULL) {
        setter_thread->join();
        setter_thread->Unref();
    }

    sync_wait_until([&] {
        return g_pub_probe_done.load(std::memory_order_acquire) != 0;
    },
        5000);

    if (probe_thread != NULL) {
        probe_thread->join();
        probe_thread->Unref();
    }

    out.probe_result = probe.result;

    g_pub_active.store(0, std::memory_order_release);
    sigaction(SIGSEGV, &old, NULL);
    ev->~Event();
    munmap(base, page * 2);

    return out;
}

} // namespace

TEST(exlib_event, is_set_does_not_publish_before_set_finishes)
{
    GuardedPublicationOutcome out = guarded_publication_probe(false);

    ASSERT_TRUE(out.ok) << "failed to arm the guard-page probe";
    ASSERT_TRUE(out.faulted) << "set() did not touch the guarded waiter list";
    EXPECT_FALSE(out.early)
        << "isSet() returned true before set() finished draining the event";
    EXPECT_TRUE(out.probe_result);
}

TEST(exlib_event, wait_does_not_publish_before_set_finishes)
{
    GuardedPublicationOutcome out = guarded_publication_probe(true);

    ASSERT_TRUE(out.ok) << "failed to arm the guard-page probe";
    ASSERT_TRUE(out.faulted) << "set() did not touch the guarded waiter list";
    EXPECT_FALSE(out.early)
        << "wait() returned true before set() finished draining the event";
    EXPECT_TRUE(out.probe_result);
}

#else

TEST(exlib_event, is_set_does_not_publish_before_set_finishes)
{
    GTEST_SKIP() << "requires 64-bit Linux mmap/mprotect fault injection";
}

TEST(exlib_event, wait_does_not_publish_before_set_finishes)
{
    GTEST_SKIP() << "requires 64-bit Linux mmap/mprotect fault injection";
}

#endif
