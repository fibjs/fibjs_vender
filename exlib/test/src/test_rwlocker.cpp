/*
 * exlib::RWLocker is built from two pieces:
 *
 *   m_writer  a Locker held for the whole write section; readers also take it
 *             briefly, so a queued writer blocks new readers (writer
 *             preference, no writer starvation).
 *   m_reader  a spinlock protecting m_count, the number of active readers.
 *   m_ready   an Event reset by the first reader and set by the last one; a
 *             writer waits on it after taking m_writer.
 *
 * The interesting properties are the ones a single counter cannot give:
 * readers must really run concurrently, writers must exclude readers and other
 * writers, and the m_ready latch must not let a reader slip between "write lock
 * acquired" and "readers drained".
 */

#include "gtest/gtest.h"
#include "test_sync_util.h"

#include "exlib/include/service.h"

#include <thread>

namespace {

// ------------------------------------------------------------ reader overlap

static const int kReaders = 6;
static const int kReaderRounds = 60;

struct ReaderProbe {
    exlib::RWLocker* rw;
    exlib::atomic* active;
    exlib::atomic* max_active;
    exlib::atomic* arrived;
    exlib::atomic* missed;
    exlib::atomic* done;
    int rounds;
    int expect;
};

static ReaderProbe s_reader_probes[kReaders];

static void observe_max(exlib::atomic* max_value, int value)
{
    for (;;) {
        int prev = (int)max_value->value();

        if (prev >= value)
            return;

        if ((int)max_value->CompareAndSwap(prev, value) == prev)
            return;
    }
}

static void reader_fiber(void* p)
{
    ReaderProbe* probe = (ReaderProbe*)p;

    for (int i = 0; i < probe->rounds; i++) {
        probe->rw->rdlock();

        int now = (int)probe->active->inc();
        observe_max(probe->max_active, now);

        if (i == 0) {
            // Wait until every reader is inside the read section before anyone
            // leaves it.  Letting the scheduler decide (a yield is not a
            // guarantee that another reader runs while this one holds) made the
            // overlap depend on the machine; the barrier counter only grows, so
            // an arrival cannot be missed between waking up and the next check.
            probe->arrived->inc();

            if (!sync_wait_until([&] { return (int)probe->arrived->value() >= probe->expect; }, 5000))
                probe->missed->inc();
        }

        // Suspend while holding the read lock: another reader must be able to
        // enter (a plain mutex would serialize here and max_active stays 1).
        exlib::Fiber::sleep(0);

        probe->active->dec();
        probe->rw->rdunlock();
    }

    probe->done->inc();
}

} // namespace

TEST(exlib_rwlocker, readers_run_concurrently)
{
    exlib::RWLocker rw;
    exlib::atomic active;
    exlib::atomic max_active;
    exlib::atomic arrived;
    exlib::atomic missed;
    exlib::atomic done;

    for (int i = 0; i < kReaders; i++) {
        s_reader_probes[i].rw = &rw;
        s_reader_probes[i].active = &active;
        s_reader_probes[i].max_active = &max_active;
        s_reader_probes[i].arrived = &arrived;
        s_reader_probes[i].missed = &missed;
        s_reader_probes[i].done = &done;
        s_reader_probes[i].rounds = kReaderRounds;
        s_reader_probes[i].expect = kReaders;

        exlib::Service::CreateFiber(reader_fiber, &s_reader_probes[i],
            128 * 1024, "rwlock-reader");
    }

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == kReaders; }, 30000));

    EXPECT_EQ(missed.value(), 0)
        << "a reader could not enter while the others held the read lock";
    EXPECT_EQ(active.value(), 0);
    EXPECT_EQ((int)max_active.value(), kReaders);
}

namespace {

// -------------------------------------------------- exclusion and consistency

static const int kInvariantReaders = 4;
static const int kInvariantWriters = 2;
static const int kInvariantRounds = 100;

struct InvariantState {
    exlib::RWLocker rw;
    // a and b are updated together under the write lock; a reader that runs at
    // the same time sees a torn pair.
    volatile int a;
    volatile int b;
    exlib::atomic violations;
    exlib::atomic reads;
    exlib::atomic writes;
    exlib::atomic done;
};

static InvariantState s_invariant;

struct InvariantProbe {
    bool writer;
};

static InvariantProbe s_invariant_probes[kInvariantReaders + kInvariantWriters];

static void invariant_reader(void* p)
{
    for (int i = 0; i < kInvariantRounds; i++) {
        s_invariant.rw.rdlock();

        int x = s_invariant.a;
        // A writer must not be able to slip in between the two loads.
        exlib::Fiber::sleep(0);
        int y = s_invariant.b;

        if (x != y)
            s_invariant.violations.inc();
        s_invariant.reads.inc();

        s_invariant.rw.rdunlock();
    }

    s_invariant.done.inc();
}

static void invariant_writer(void* p)
{
    for (int i = 0; i < kInvariantRounds; i++) {
        // Every write publishes a fresh value, so any overlap with another
        // writer or a reader is visible as a mismatched pair.
        int value = (int)s_invariant.writes.inc();

        s_invariant.rw.wrlock();
        s_invariant.a = value;
        exlib::Fiber::sleep(0);
        s_invariant.b = value;
        s_invariant.rw.wrunlock();
    }

    s_invariant.done.inc();
}

} // namespace

TEST(exlib_rwlocker, writers_exclude_readers_and_each_other)
{
    s_invariant.a = 0;
    s_invariant.b = 0;
    s_invariant.violations = 0;
    s_invariant.reads = 0;
    s_invariant.writes = 0;
    s_invariant.done = 0;

    for (int i = 0; i < kInvariantReaders; i++) {
        s_invariant_probes[i].writer = false;
        exlib::Service::CreateFiber(invariant_reader, &s_invariant_probes[i],
            128 * 1024, "rwlock-inv-reader");
    }

    for (int i = 0; i < kInvariantWriters; i++) {
        s_invariant_probes[kInvariantReaders + i].writer = true;
        exlib::Service::CreateFiber(invariant_writer,
            &s_invariant_probes[kInvariantReaders + i], 128 * 1024, "rwlock-inv-writer");
    }

    ASSERT_TRUE(sync_wait_until([&] {
        return s_invariant.done.value() == kInvariantReaders + kInvariantWriters;
    },
        30000));

    EXPECT_EQ(s_invariant.violations.value(), 0);
    EXPECT_EQ(s_invariant.reads.value(), kInvariantReaders * kInvariantRounds);
    EXPECT_EQ(s_invariant.writes.value(), kInvariantWriters * kInvariantRounds);
    EXPECT_EQ(s_invariant.a, s_invariant.b);
}

namespace {

// ------------------------------------------------------- blocking transitions

static const int kHoldMs = 20;

struct EnterProbe {
    exlib::RWLocker* rw;
    bool writer;
    exlib::atomic entered;
    exlib::atomic done;
};

static EnterProbe s_enter_writer;
static EnterProbe s_enter_reader;

static void enter_fiber(void* p)
{
    EnterProbe* probe = (EnterProbe*)p;

    if (probe->writer)
        probe->rw->wrlock();
    else
        probe->rw->rdlock();

    probe->entered.inc();

    // Hold the lock long enough for the other side to try to enter.
    exlib::Fiber::sleep(kHoldMs);

    if (probe->writer)
        probe->rw->wrunlock();
    else
        probe->rw->rdunlock();

    probe->done.inc();
}

static void reset_enter(EnterProbe* probe, exlib::RWLocker* rw, bool writer)
{
    probe->rw = rw;
    probe->writer = writer;
    probe->entered = 0;
    probe->done = 0;
}

} // namespace

// A writer has to wait for the last reader, then run before anything else.
TEST(exlib_rwlocker, writer_waits_for_the_last_reader)
{
    exlib::RWLocker rw;
    reset_enter(&s_enter_writer, &rw, true);

    rw.rdlock();
    exlib::Service::CreateFiber(enter_fiber, &s_enter_writer, 128 * 1024, "rwlock-wr");

    // The writer takes m_writer and parks on m_ready while the read lock is
    // held.  Nothing observable happens until the reader leaves.
    exlib::Fiber::sleep(kHoldMs);
    EXPECT_EQ(s_enter_writer.entered.value(), 0);

    rw.rdunlock();

    ASSERT_TRUE(sync_wait_until([&] { return s_enter_writer.entered.value() == 1; }, 10000));
    EXPECT_TRUE(sync_wait_until([&] { return s_enter_writer.done.value() == 1; }, 10000));
}

// While a writer is queued, new readers queue behind it: writer preference is
// what keeps a read-heavy workload from starving the writer forever.
TEST(exlib_rwlocker, queued_writer_blocks_new_readers)
{
    exlib::RWLocker rw;
    reset_enter(&s_enter_writer, &rw, true);
    reset_enter(&s_enter_reader, &rw, false);

    rw.rdlock();

    exlib::Service::CreateFiber(enter_fiber, &s_enter_writer, 128 * 1024, "rwlock-wr");
    exlib::Fiber::sleep(kHoldMs);
    ASSERT_EQ(s_enter_writer.entered.value(), 0);

    // The writer now owns m_writer and waits for this reader; a new reader has
    // to queue behind it instead of joining the read side.
    exlib::Service::CreateFiber(enter_fiber, &s_enter_reader, 128 * 1024, "rwlock-rd");
    exlib::Fiber::sleep(kHoldMs);
    EXPECT_EQ(s_enter_reader.entered.value(), 0);

    rw.rdunlock();

    // The writer goes first, and the reader only enters after it left.
    ASSERT_TRUE(sync_wait_until([&] { return s_enter_writer.entered.value() == 1; }, 10000));
    EXPECT_EQ(s_enter_reader.entered.value(), 0);

    ASSERT_TRUE(sync_wait_until([&] { return s_enter_reader.entered.value() == 1; }, 10000));
    EXPECT_EQ(s_enter_writer.done.value(), 1);

    EXPECT_TRUE(sync_wait_until([&] { return s_enter_reader.done.value() == 1; }, 10000));
}

namespace {

// ------------------------------------------------------------- try variants

struct RwTryProbe {
    exlib::RWLocker* rw;
    bool rd;
    bool wr;
};

static void rw_try_once(void* p)
{
    RwTryProbe* probe = (RwTryProbe*)p;

    probe->rd = probe->rw->tryrdlock();
    if (probe->rd)
        probe->rw->rdunlock();

    probe->wr = probe->rw->trywrlock();
    if (probe->wr)
        probe->rw->wrunlock();
}

static void show_state(RwTryProbe* probe, bool rd, bool wr)
{
    probe->rd = false;
    probe->wr = false;
    sync_run_on_thread(rw_try_once, probe);

    EXPECT_EQ(probe->rd, rd);
    EXPECT_EQ(probe->wr, wr);
}

} // namespace

TEST(exlib_rwlocker, try_variants_report_the_lock_state)
{
    exlib::RWLocker rw;
    RwTryProbe probe;

    probe.rw = &rw;

    // Idle: both succeed.
    show_state(&probe, true, true);

    // A reader is active: another reader is allowed, a writer is not
    // (m_writer is free, m_ready is reset).
    rw.rdlock();
    show_state(&probe, true, false);
    rw.rdunlock();

    // A writer is active: neither side can enter (m_writer is taken).
    rw.wrlock();
    show_state(&probe, false, false);
    rw.wrunlock();
}

TEST(exlib_rwlocker, nested_read_locks_keep_the_writer_out)
{
    exlib::RWLocker rw;
    RwTryProbe probe;

    probe.rw = &rw;

    rw.rdlock();
    rw.rdlock();

    // Two levels held: a writer must still see the readers.
    show_state(&probe, true, false);

    rw.rdunlock();
    show_state(&probe, true, false);

    rw.rdunlock();
    show_state(&probe, true, true);
}

// m_writer is a (recursive) Locker, so a nested wrlock from the owner is
// reentrant and only the matching wrunlock releases the write side.
TEST(exlib_rwlocker, nested_write_locks_are_reentrant)
{
    exlib::RWLocker rw;
    RwTryProbe probe;

    probe.rw = &rw;

    rw.wrlock();
    rw.wrlock();

    show_state(&probe, false, false);

    rw.wrunlock();
    show_state(&probe, false, false);

    rw.wrunlock();
    show_state(&probe, true, true);
}

namespace {

struct RwReaderThread {
    exlib::RWLocker* rw;
    exlib::atomic* holding;
    exlib::atomic* done;
    int32_t hold_ms;
};

static void rw_reader_thread(void* p)
{
    RwReaderThread* probe = (RwReaderThread*)p;

    probe->rw->rdlock();
    probe->holding->inc();

    exlib::Fiber::sleep(probe->hold_ms);

    probe->rw->rdunlock();
    probe->done->inc();
}

} // namespace

// A queued writer owns m_writer while it waits for the last reader, so both try
// variants have to report "locked" even though no write section is running yet.
TEST(exlib_rwlocker, try_variants_see_the_queued_writer)
{
    exlib::RWLocker rw;
    RwTryProbe probe;
    EnterProbe writer;

    probe.rw = &rw;
    reset_enter(&writer, &rw, true);

    rw.rdlock();

    exlib::Service::CreateFiber(enter_fiber, &writer, 128 * 1024,
        "rwlock-queued-try");

    // The writer takes m_writer and parks on m_ready behind this reader.
    exlib::Fiber::sleep(kHoldMs);
    show_state(&probe, false, false);

    rw.rdunlock();

    ASSERT_TRUE(sync_wait_until([&] { return writer.entered.value() == 1; }, 10000));

    // Inside the write section neither side may enter.
    show_state(&probe, false, false);

    ASSERT_TRUE(sync_wait_until([&] { return writer.done.value() == 1; }, 10000));

    // The write side is free again.
    show_state(&probe, true, true);
}

// Readers are counted, not owned, so a native thread and a fiber can read at the
// same time; the writer side is a Locker and has to wait for both.
TEST(exlib_rwlocker, reader_on_a_native_thread_blocks_a_fiber_writer)
{
    exlib::RWLocker rw;
    exlib::atomic holding;
    exlib::atomic done;
    RwReaderThread probe;
    exlib::Thread_base* thread = NULL;

    probe.rw = &rw;
    probe.holding = &holding;
    probe.done = &done;
    probe.hold_ms = 30;

    exlib::OSThread::Create(rw_reader_thread, &probe, &thread);

    ASSERT_TRUE(sync_wait_until([&] { return holding.value() == 1; }, 5000));

    // A second reader is compatible with a reader on another thread.
    EXPECT_TRUE(rw.tryrdlock());
    rw.rdunlock();

    // The writer has to wait for the native reader.
    EXPECT_FALSE(rw.trywrlock());
    EXPECT_FALSE(rw.trywrlock());

    ASSERT_TRUE(sync_wait_until([&] { return done.value() == 1; }, 10000));
    thread->join();
    thread->Unref();

    // Once the native reader is gone the write side is free again.
    EXPECT_TRUE(rw.trywrlock());
    rw.wrunlock();

    EXPECT_TRUE(rw.tryrdlock());
    rw.rdunlock();
}

namespace {

// Readers are cooperative on fibers and parallel on native threads; a writer
// has to exclude both kinds at once.  a/b are only consistent under the write
// lock, so any overlap is a violation.
struct MixedRwState {
    exlib::RWLocker rw;
    volatile int a;
    volatile int b;
    exlib::atomic writes;
    exlib::atomic violations;
    exlib::atomic done;
};

static MixedRwState s_mixed_rw;

static const int kMixedRwRounds = 60;
// Thread-backed workers; the matching fiber worker is created next to each of
// them, so the expected worker count is twice this.
static const int kMixedRwReaders = 1;
static const int kMixedRwWriters = 1;
static const int kMixedRwUnits = 2 * (kMixedRwReaders + kMixedRwWriters);

static void mixed_rw_yield()
{
    // OSThread::current() is the service thread for a fiber, so compare it
    // with the execution unit instead of testing it for NULL.
    exlib::Thread_base* unit = exlib::Thread_base::current();

    if (unit != NULL && exlib::OSThread::current() == unit)
        std::this_thread::yield();
    else
        exlib::Fiber::sleep(0);
}

static void mixed_rw_reader(void* p)
{
    for (int i = 0; i < kMixedRwRounds; i++) {
        s_mixed_rw.rw.rdlock();

        int x = s_mixed_rw.a;
        mixed_rw_yield();
        int y = s_mixed_rw.b;

        if (x != y)
            s_mixed_rw.violations.inc();

        s_mixed_rw.rw.rdunlock();
    }

    s_mixed_rw.done.inc();
}

static void mixed_rw_writer(void* p)
{
    for (int i = 0; i < kMixedRwRounds; i++) {
        int value = (int)s_mixed_rw.writes.inc();

        s_mixed_rw.rw.wrlock();
        s_mixed_rw.a = value;
        mixed_rw_yield();
        s_mixed_rw.b = value;
        s_mixed_rw.rw.wrunlock();
    }

    s_mixed_rw.done.inc();
}

} // namespace

TEST(exlib_rwlocker, mixed_units_keep_the_writer_invariant)
{
    exlib::Thread_base* readers[kMixedRwReaders] = { NULL };
    exlib::Thread_base* writers[kMixedRwWriters] = { NULL };

    s_mixed_rw.a = 0;
    s_mixed_rw.b = 0;
    s_mixed_rw.writes = 0;
    s_mixed_rw.violations = 0;
    s_mixed_rw.done = 0;

    // One reader and the writer run on native threads, the other reader and
    // writer run on fibers: both unit kinds have to take part in the same
    // reader counter and writer handoff.
    exlib::OSThread::Create(mixed_rw_reader, NULL, &readers[0]);
    exlib::Service::CreateFiber(mixed_rw_reader, NULL, 128 * 1024, "rw-mixed-f");

    exlib::OSThread::Create(mixed_rw_writer, NULL, &writers[0]);
    exlib::Service::CreateFiber(mixed_rw_writer, NULL, 128 * 1024, "rw-mixed-w");

    ASSERT_TRUE(sync_wait_until([&] {
        return s_mixed_rw.done.value() == kMixedRwUnits;
    },
        30000))
        << "a reader or writer made no progress (writer starvation or a lost "
           "handoff)";

    for (int i = 0; i < kMixedRwReaders; i++) {
        readers[i]->join();
        readers[i]->Unref();
    }

    for (int i = 0; i < kMixedRwWriters; i++) {
        writers[i]->join();
        writers[i]->Unref();
    }

    EXPECT_EQ(s_mixed_rw.violations.value(), 0);
    EXPECT_EQ(s_mixed_rw.a, s_mixed_rw.b);

    EXPECT_TRUE(s_mixed_rw.rw.trywrlock());
    s_mixed_rw.rw.wrunlock();
}
