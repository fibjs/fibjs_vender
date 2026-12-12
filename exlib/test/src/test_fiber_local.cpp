/*
 * exlib::fiber_local keeps a value next to the execution unit, not the OS
 * thread: a fiber can migrate between service threads, so thread_local would
 * lose the value.
 *
 * The fast path stores pointer sized values in the unit's slot array; large,
 * over-aligned or non-trivial types live in a lazily constructed object that
 * the unit owns and destroys.
 */

#include "gtest/gtest.h"
#include "test_sync_util.h"

#include "exlib/include/service.h"

#include <atomic>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

exlib::fiber_local<intptr_t> g_value;
exlib::fiber_local<intptr_t> g_default { 42 };
exlib::fiber_local<void*> g_ptr;
exlib::fiber_local<std::string> g_text;
exlib::fiber_local<std::unordered_map<int, int>> g_map;

struct Point {
    int x = 3;
    int y = 4;
};

exlib::fiber_local<Point> g_point { Point { 3, 4 } };

Point g_point_target { 11, 12 };
exlib::fiber_local<Point*> g_point_ptr { &g_point_target };

// Three words: exercises a multi-word inline slot.
struct Triple {
    intptr_t a;
    intptr_t b;
    intptr_t c;
};

exlib::fiber_local<Triple> g_triple { Triple { 1, 2, 3 } };

// Alignment above void*: cannot live in the inline slot array.
struct alignas(16) Wide {
    intptr_t a;
    intptr_t b;
};

exlib::fiber_local<Wide> g_wide { Wide { 4, 5 } };

// Types smaller than a pointer used to overread the default buffer.
exlib::fiber_local<bool> g_flag { true };
exlib::fiber_local<char> g_char { 'x' };

// Non-trivial type with a default: existing units construct it lazily.
exlib::fiber_local<std::string> g_named { "default" };

struct Tracker {
    static std::atomic<int> live;

    Tracker()
    {
        live.fetch_add(1, std::memory_order_relaxed);
    }

    Tracker(const Tracker&)
    {
        live.fetch_add(1, std::memory_order_relaxed);
    }

    ~Tracker()
    {
        live.fetch_sub(1, std::memory_order_relaxed);
    }

    Tracker& operator=(const Tracker&) = default;
};

std::atomic<int> Tracker::live { 0 };

exlib::fiber_local<Tracker> g_tracker;

struct FiberProbe {
    intptr_t initial;
    intptr_t after_set;
};

static void fiber_value_probe(void* p)
{
    FiberProbe* probe = (FiberProbe*)p;

    probe->initial = g_value.get();
    g_value = 2;
    probe->after_set = g_value.get();
}

struct YieldProbe {
    intptr_t value;
    intptr_t before;
    intptr_t after;
    intptr_t seen;
    intptr_t unit_before;
    intptr_t unit_after;
    intptr_t fiber;
};

static void fiber_yield_probe(void* p)
{
    YieldProbe* probe = (YieldProbe*)p;

    g_value = probe->value;
    probe->unit_before = (intptr_t)exlib::Thread_base::current();
    probe->before = (intptr_t)&g_value;

    exlib::Fiber::sleep(0);

    probe->unit_after = (intptr_t)exlib::Thread_base::current();
    probe->after = (intptr_t)&g_value;
    probe->seen = g_value.get();
}

struct StringProbe {
    intptr_t empty;
    intptr_t size;
};

static void fiber_string_probe(void* p)
{
    StringProbe* probe = (StringProbe*)p;

    probe->empty = g_text.get().empty() ? 1 : 0;
    g_text.get() = "fiber";
    probe->size = (intptr_t)g_text.get().size();
}

struct NamedYieldProbe {
    intptr_t size;
    intptr_t match;
};

static void fiber_named_yield_probe(void* p)
{
    NamedYieldProbe* probe = (NamedYieldProbe*)p;

    g_named.get() = "fiber";

    for (int i = 0; i < 3; i++)
        exlib::Fiber::sleep(0);

    probe->size = (intptr_t)g_named.get().size();
    probe->match = (g_named.get() == "fiber") ? 1 : 0;
}

struct ThreadValueProbe {
    intptr_t seen;
};

static void thread_value_probe(void* p)
{
    g_value = 99;
    ((ThreadValueProbe*)p)->seen = g_value.get();
}

struct LateProbe {
    exlib::fiber_local<intptr_t>* late;
    exlib::Event started;
    exlib::Event go;
    intptr_t seen;
};

static void late_default_probe(void* p)
{
    LateProbe* probe = (LateProbe*)p;

    probe->started.set();
    probe->go.wait();
    probe->seen = probe->late->get();
}

static void late_default_read(void* p)
{
    LateProbe* probe = (LateProbe*)p;

    probe->seen = probe->late->get();
}

struct MultiSlotProbe {
    int index;
    void* first;
    void* second;
};

static void multi_slot_probe(void* p)
{
    MultiSlotProbe* probe = (MultiSlotProbe*)p;

    probe->first = exlib::tlsGet(probe->index);
    probe->second = exlib::tlsGet(probe->index + 1);
}

struct TrackerProbe {
    intptr_t before;
    intptr_t during;
};

static void fiber_tracker_probe(void* p)
{
    TrackerProbe* probe = (TrackerProbe*)p;

    probe->before = Tracker::live.load(std::memory_order_relaxed);
    g_tracker.get();
    probe->during = Tracker::live.load(std::memory_order_relaxed);
}

static void fiber_tracker_multi(void* p)
{
    g_tracker.get();
    *(intptr_t*)p = Tracker::live.load(std::memory_order_relaxed);
}

struct TripleProbe {
    intptr_t a;
    intptr_t b;
    intptr_t c;
    intptr_t after;
};

static void fiber_triple_probe(void* p)
{
    TripleProbe* probe = (TripleProbe*)p;

    probe->a = g_triple.get().a;
    probe->b = g_triple.get().b;
    probe->c = g_triple.get().c;

    g_triple.get().a = 9;
    probe->after = g_triple.get().a;
}

struct WideProbe {
    intptr_t a;
    intptr_t b;
    intptr_t after;
};

static void fiber_wide_probe(void* p)
{
    WideProbe* probe = (WideProbe*)p;

    probe->a = g_wide.get().a;
    probe->b = g_wide.get().b;

    g_wide.get().a = 7;
    probe->after = g_wide.get().a;
}

static void slot_alloc_probe(void* p)
{
    exlib::fiber_local<intptr_t> local;

    local = 123;
    *(intptr_t*)p = local.get();
}

static exlib::Thread_base* start_fiber(exlib::fiber_func func, void* data)
{
    exlib::Thread_base* fb = NULL;

    exlib::Service::CreateFiber(func, data, 128 * 1024, "tls-probe", &fb);
    return fb;
}

} // namespace

TEST(exlib_fiber_local, basics)
{
    // g_value is process wide and three tests in this file write it, so gtest's
    // order (--gtest_shuffle) decides what this unit's slot holds at entry.
    // Start from a known value; "a fresh unit reads zero" is covered on a real
    // new unit by value_follows_the_unit.
    g_value = 0;
    EXPECT_EQ(g_value.get(), 0);
    g_value = 5;
    EXPECT_EQ(g_value.get(), 5);
    EXPECT_EQ(g_value, 5);

    EXPECT_EQ(g_default.get(), 42);

    g_value = 10;
    EXPECT_EQ(++g_value, 11);
    EXPECT_EQ(g_value++, 11);
    EXPECT_EQ(g_value.get(), 12);
    EXPECT_EQ(--g_value, 11);
    EXPECT_EQ(g_value--, 11);
    EXPECT_EQ(g_value.get(), 10);

    EXPECT_EQ(10, g_value);

    const exlib::fiber_local<intptr_t>& cref = g_value;
    EXPECT_EQ(cref.get(), 10);
    EXPECT_EQ(cref, 10);
}

TEST(exlib_fiber_local, operators)
{
    EXPECT_TRUE(!g_ptr);

    g_ptr = (void*)0x1234;
    EXPECT_FALSE(!g_ptr);
    EXPECT_EQ(g_ptr.get(), (void*)0x1234);

    g_ptr = nullptr;
    EXPECT_TRUE(!g_ptr);

    EXPECT_EQ(g_point->x, 3);
    EXPECT_EQ((*g_point).y, 4);
    EXPECT_EQ(g_point.get().x, 3);

    Point* p = &g_point;
    EXPECT_EQ(p->x, 3);
    EXPECT_EQ(p->y, 4);
}

TEST(exlib_fiber_local, pointer_value_and_arrow)
{
    EXPECT_EQ(g_point_ptr.get(), &g_point_target);
    EXPECT_EQ(g_point_ptr->x, 11);
    EXPECT_EQ(g_point_ptr->y, 12);

    g_point_ptr->x = 111;
    EXPECT_EQ(g_point_target.x, 111);

    g_point_ptr = nullptr;
    EXPECT_TRUE(!g_point_ptr);

    g_point_target.x = 11;
}

TEST(exlib_fiber_local, multi_word_and_small_types)
{
    EXPECT_EQ(g_triple.get().a, 1);
    EXPECT_EQ(g_triple.get().b, 2);
    EXPECT_EQ(g_triple.get().c, 3);

    EXPECT_TRUE(g_flag.get());
    EXPECT_EQ(g_char.get(), 'x');

    g_flag = false;
    g_char = 'y';
    EXPECT_FALSE(g_flag.get());
    EXPECT_EQ(g_char.get(), 'y');

    TripleProbe probe = {};
    exlib::Thread_base* fb = start_fiber(fiber_triple_probe, &probe);

    fb->join();
    fb->Unref();

    // The new unit starts from the fiber_local default, not from a
    // neighboring unit's words.
    EXPECT_EQ(probe.a, 1);
    EXPECT_EQ(probe.b, 2);
    EXPECT_EQ(probe.c, 3);
    EXPECT_EQ(probe.after, 9);
}

TEST(exlib_fiber_local, over_aligned_type_uses_object_slot)
{
    EXPECT_EQ(g_wide.get().a, 4);
    EXPECT_EQ(g_wide.get().b, 5);

    g_wide.get().a = 40;

    WideProbe probe = {};
    exlib::Thread_base* fb = start_fiber(fiber_wide_probe, &probe);

    fb->join();
    fb->Unref();

    EXPECT_EQ(probe.a, 4);
    EXPECT_EQ(probe.b, 5);
    EXPECT_EQ(probe.after, 7);
    EXPECT_EQ(g_wide.get().a, 40);
}

TEST(exlib_fiber_local, value_follows_the_unit)
{
    g_value = 1;

    FiberProbe probe = {};
    exlib::Thread_base* fb = start_fiber(fiber_value_probe, &probe);

    fb->join();
    fb->Unref();

    EXPECT_EQ(probe.initial, 0);
    EXPECT_EQ(probe.after_set, 2);
    EXPECT_EQ(g_value.get(), 1);
}

TEST(exlib_fiber_local, value_survives_yield)
{
    const int kFibers = 8;
    YieldProbe probes[kFibers] = {};
    exlib::Thread_base* fibers[kFibers] = { NULL };

    for (int i = 0; i < kFibers; i++) {
        probes[i].value = i + 1;
        fibers[i] = start_fiber(fiber_yield_probe, &probes[i]);
        probes[i].fiber = (intptr_t)fibers[i];
    }

    for (int i = 0; i < kFibers; i++) {
        fibers[i]->join();
        fibers[i]->Unref();

        EXPECT_EQ(probes[i].unit_before, probes[i].fiber);
        EXPECT_EQ(probes[i].unit_after, probes[i].fiber);
        EXPECT_EQ(probes[i].before, probes[i].after);
        EXPECT_EQ(probes[i].seen, probes[i].value);
    }
}

TEST(exlib_fiber_local, non_trivial_values_are_per_unit)
{
    g_text = "main";
    EXPECT_TRUE(g_map.get().empty());

    StringProbe probe = {};
    exlib::Thread_base* fb = start_fiber(fiber_string_probe, &probe);

    fb->join();
    fb->Unref();

    // The fiber got a freshly constructed empty string, not a copy of "main".
    EXPECT_EQ(probe.empty, 1);
    EXPECT_EQ(probe.size, 5);
    EXPECT_EQ(g_text.get(), "main");
}

TEST(exlib_fiber_local, object_default_is_per_unit)
{
    EXPECT_EQ(g_named.get(), "default");

    g_named.get() = "main";

    NamedYieldProbe probe = {};
    exlib::Thread_base* fb = start_fiber(fiber_named_yield_probe, &probe);

    fb->join();
    fb->Unref();

    // The fiber starts from the fiber_local default and keeps its own value
    // across yields; the creating unit is untouched.
    EXPECT_EQ(probe.match, 1);
    EXPECT_EQ(probe.size, 5);
    EXPECT_EQ(g_named.get(), "main");
}

TEST(exlib_fiber_local, object_slots_are_destroyed_with_the_unit)
{
    intptr_t live_before = Tracker::live.load(std::memory_order_relaxed);

    TrackerProbe probe = {};
    exlib::Thread_base* fb = start_fiber(fiber_tracker_probe, &probe);

    fb->join();
    fb->Unref();

    EXPECT_EQ(probe.during, probe.before + 1);
    EXPECT_TRUE(sync_wait_until([&] {
        return Tracker::live.load(std::memory_order_relaxed) == live_before;
    }));
}

TEST(exlib_fiber_local, object_slots_are_live_for_each_unit)
{
    const int kFibers = 8;
    intptr_t live_before = Tracker::live.load(std::memory_order_relaxed);
    intptr_t during[kFibers] = {};
    exlib::Thread_base* fibers[kFibers] = { NULL };

    for (int i = 0; i < kFibers; i++)
        fibers[i] = start_fiber(fiber_tracker_multi, &during[i]);

    for (int i = 0; i < kFibers; i++) {
        fibers[i]->join();
        fibers[i]->Unref();

        // Reading inside the unit sees at least its own live object.
        EXPECT_GT(during[i], live_before);
    }

    EXPECT_TRUE(sync_wait_until([&] {
        return Tracker::live.load(std::memory_order_relaxed) == live_before;
    }));
}

TEST(exlib_fiber_local, slots_are_allocated_from_many_units)
{
    const int kThreads = 8;
    exlib::Thread_base* threads[kThreads] = { NULL };
    intptr_t results[kThreads] = {};

    for (int i = 0; i < kThreads; i++)
        exlib::OSThread::Create(slot_alloc_probe, &results[i], &threads[i]);

    for (int i = 0; i < kThreads; i++) {
        threads[i]->join();
        threads[i]->Unref();
        EXPECT_EQ(results[i], 123);
    }
}

TEST(exlib_fiber_local, os_thread_units_have_their_own_slots)
{
    g_value = 7;

    ThreadValueProbe probe = {};
    sync_run_on_thread(thread_value_probe, &probe);

    EXPECT_EQ(probe.seen, 99);
    EXPECT_EQ(g_value.get(), 7);
}

// A fiber_local constructed after a unit exists only binds the units created
// afterwards; older units keep the zero value of the slot array.
TEST(exlib_fiber_local, late_default_binds_only_new_units)
{
    LateProbe existing = {};
    exlib::Thread_base* thread = NULL;

    exlib::OSThread::Create(late_default_probe, &existing, &thread);
    existing.started.wait();

    exlib::fiber_local<intptr_t> late { 11 };

    existing.late = std::addressof(late);
    existing.go.set();

    thread->join();
    thread->Unref();

    EXPECT_EQ(existing.seen, 0);
    EXPECT_EQ(late.get(), 0);

    LateProbe fresh = {};
    fresh.late = std::addressof(late);
    sync_run_on_thread(late_default_read, &fresh);

    EXPECT_EQ(fresh.seen, 11);
}

TEST(exlib_fiber_local, tls_slot_api)
{
    int a = exlib::tlsAlloc();
    int b = exlib::tlsAlloc();

    EXPECT_GE(a, 0);
    EXPECT_GE(b, 0);
    EXPECT_NE(a, b);

    exlib::tlsPut(a, (void*)0x1234);
    EXPECT_EQ(exlib::tlsGet(a), (void*)0x1234);
    EXPECT_EQ(*exlib::tlsGetRef(a), (void*)0x1234);

    void* init[2] = { (void*)0x11, (void*)0x22 };
    int m = exlib::tlsAlloc(init, 2);

    EXPECT_GE(m, 0);

    // Defaults seed the units created after the allocation, not the unit that
    // allocated the slots.
    EXPECT_EQ(exlib::tlsGet(m), (void*)NULL);
    EXPECT_EQ(exlib::tlsGet(m + 1), (void*)NULL);

    MultiSlotProbe probe = { m, NULL, NULL };
    sync_run_on_thread(multi_slot_probe, &probe);

    EXPECT_EQ(probe.first, (void*)0x11);
    EXPECT_EQ(probe.second, (void*)0x22);

    // Freeing does not reach the per-unit slot arrays, so put the values back
    // before handing the indices over: the next owner is cleared in tlsAlloc
    // for its own unit only (see recycled_slot_starts_from_zero).
    exlib::tlsPut(a, nullptr);
    exlib::tlsFree(a);
    exlib::tlsFree(b);
    exlib::tlsFree(m);

    // Out of range indices are ignored instead of corrupting the slot table.
    exlib::tlsFree(-1);
    exlib::tlsFree(TLS_SIZE);
}

// A freed index is handed out again, and the new owner has to start from zero in
// the unit that allocates it: the free/alloc bookkeeping is a process-wide table
// that cannot reach the per-unit slot arrays, so a recycled index would
// otherwise carry the previous owner's value.
TEST(exlib_fiber_local, recycled_slot_starts_from_zero)
{
    int idx = exlib::tlsAlloc();
    EXPECT_GE(idx, 0);

    exlib::tlsPut(idx, (void*)0x5678);
    EXPECT_EQ(exlib::tlsGet(idx), (void*)0x5678);
    exlib::tlsFree(idx);

    int again = exlib::tlsAlloc();
    EXPECT_EQ(again, idx);
    EXPECT_EQ(exlib::tlsGet(again), (void*)NULL);

    exlib::tlsFree(again);
}

// Every fiber_local consumes a slot for the life of the process, so exhaustion
// has to be a loud failure instead of a negative slot index.
TEST(exlib_fiber_local, slot_exhaustion_is_reported)
{
    EXPECT_DEATH_IF_SUPPORTED(
        {
            std::vector<exlib::fiber_local<intptr_t>*> slots;

            for (int i = 0; i < TLS_SIZE + 1; i++)
                slots.push_back(new exlib::fiber_local<intptr_t>());
        },
        "slots exhausted");
}
