#include "gtest/gtest.h"
#include "exlib/include/service.h"
#include "exlib/include/fbStack.h"
#include "exlib/include/fb_api.h"

#include <stdint.h>
#include <vector>

#ifndef _WIN32
#include "ctx/ctx.h"
#else
#include <windows.h>
#endif

#if defined(__APPLE__) && defined(__x86_64__)
#include <pthread.h>
#endif

// Every fiber stack exlib hands out must contain at least the usable stack
// requested when the fiber was created.  Platform allocators round
// differently (or hand out the OS's own fiber stack), the legacy malloc
// fallback keeps control data in the same allocation, and the stack probe /
// stack bound helpers some platforms consult while a fiber runs must describe
// that same region.  These tests pin that guarantee for every creation path
// and for a large frame sized close to the requested usable stack.

namespace {

#if defined(_MSC_VER)
#define STACK_SIZE_NOINLINE __declspec(noinline)
#else
#define STACK_SIZE_NOINLINE __attribute__((noinline))
#endif

static ::testing::AssertionResult covers_request(
    const exlib::StackDescriptor& desc, size_t requested)
{
    if (!desc.valid())
        return ::testing::AssertionFailure()
            << "invalid stack descriptor (requested=" << requested << ")";

    if (desc.usable_size < requested)
        return ::testing::AssertionFailure()
            << "usable_size=" << desc.usable_size
            << " is smaller than requested=" << requested;

    if (desc.stack_start != desc.stack_base + desc.usable_size)
        return ::testing::AssertionFailure()
            << "stack_start=" << desc.stack_start
            << " base=" << desc.stack_base
            << " usable_size=" << desc.usable_size;

    if (desc.stack_limit != desc.stack_base)
        return ::testing::AssertionFailure()
            << "stack_limit=" << desc.stack_limit
            << " base=" << desc.stack_base;

    return ::testing::AssertionSuccess();
}

static std::vector<size_t> requested_sizes()
{
    const size_t page = exlib::stack_page_size();
    std::vector<size_t> sizes;

    sizes.push_back(page * 2);
    sizes.push_back(page * 2 + 123);
    sizes.push_back(64 * 1024);
    sizes.push_back(100 * 1024 + 123);
    sizes.push_back(128 * 1024);
    sizes.push_back(256 * 1024);
    sizes.push_back(512 * 1024 + 333);

    return sizes;
}

// ---- fibers scheduled on the shared pool and on dedicated services ------

struct SizeProbe {
    exlib::Event done;
    exlib::StackDescriptor desc;
    uintptr_t sp = 0;
    bool ok = false;
};

static void size_probe_proc(void* p)
{
    SizeProbe* probe = (SizeProbe*)p;
    exlib::Thread_base* fb = exlib::Thread_base::current();

    probe->desc = fb->stack_desc();
    probe->sp = exlib::stack_pointer_now();
    probe->ok = true;
    probe->done.set();
}

static void expect_fiber_covers(SizeProbe& probe, size_t requested,
    const char* label)
{
    ASSERT_TRUE(probe.ok) << label << " requested=" << requested;
    EXPECT_TRUE(covers_request(probe.desc, requested))
        << label << " requested=" << requested;
    EXPECT_TRUE(probe.desc.contains(probe.sp))
        << label << " requested=" << requested
        << " sp=" << probe.sp
        << " base=" << probe.desc.stack_base
        << " start=" << probe.desc.stack_start;

    if (probe.sp >= probe.desc.stack_base && probe.sp <= probe.desc.stack_start)
        EXPECT_LE(probe.desc.stack_start - probe.sp, probe.desc.usable_size)
            << label << " requested=" << requested;
}

TEST(exlib_stack_size, scheduled_fiber_covers_requested_stack)
{
    for (size_t requested : requested_sizes()) {
        // Two rounds exercise both a fresh allocation and the stack cache
        // path where a deleted mapping is handed out again.
        for (int round = 0; round < 2; round++) {
            SizeProbe probe;
            exlib::Thread_base* fb = NULL;

            exlib::Service::CreateFiber(size_probe_proc, &probe,
                (int32_t)requested, "size", &fb);
            probe.done.wait();

            expect_fiber_covers(probe, requested, "scheduled");

            if (fb) {
                fb->join();
                fb->Unref();
            }
        }
    }
}

TEST(exlib_stack_size, dedicated_service_fiber_covers_requested_stack)
{
    exlib::Service* svc = exlib::Service::createDedicated();
    ASSERT_NE(svc, nullptr);

    const size_t sizes[] = {
        exlib::stack_page_size() * 2,
        64 * 1024,
        100 * 1024 + 123,
        128 * 1024,
    };

    for (size_t requested : sizes) {
        SizeProbe probe;

        exlib::Service::CreateFiber(svc, size_probe_proc, &probe,
            (int32_t)requested, "dedicated");
        probe.done.wait();

        expect_fiber_covers(probe, requested, "dedicated");
    }

    svc->shutdown();
    svc->join();
    svc->Unref();
}

// ---- guest service attached to a native host thread ----------------------

class GuestSizeThread : public exlib::OSThread {
public:
    GuestSizeThread(SizeProbe* probe, size_t requested)
        : m_probe(probe)
        , m_requested(requested)
    {
    }

    virtual void Run()
    {
        exlib::Service* svc = exlib::Service::createDedicatedUnstarted();
        svc->attachCurrentThread();

        exlib::Service::CreateFiber(svc, size_probe_proc, m_probe,
            (int32_t)m_requested, "guest");

        while (svc->runPending(16))
            ;
    }

private:
    SizeProbe* m_probe;
    size_t m_requested;
};

TEST(exlib_stack_size, guest_service_fiber_covers_requested_stack)
{
    const size_t requested = 128 * 1024 + 321;
    SizeProbe probe;
    GuestSizeThread* thread = new GuestSizeThread(&probe, requested);

    thread->Ref();
    thread->start();
    thread->join();
    thread->Unref();

    expect_fiber_covers(probe, requested, "guest");
}

// ---- concurrently live fibers must have distinct stacks --------------------

struct LiveProbe {
    exlib::Event ready;
    exlib::Event release;
    exlib::StackDescriptor desc;
    uintptr_t sp = 0;
    bool ok = false;
};

static void live_probe_proc(void* p)
{
    LiveProbe* probe = (LiveProbe*)p;
    exlib::Thread_base* fb = exlib::Thread_base::current();

    probe->desc = fb->stack_desc();
    probe->sp = exlib::stack_pointer_now();
    probe->ok = true;
    probe->ready.set();
    probe->release.wait();
}

TEST(exlib_stack_size, concurrently_live_fibers_cover_requested_stack)
{
    const int N = 6;
    const size_t requested[N] = {
        64 * 1024,
        64 * 1024,
        128 * 1024,
        128 * 1024,
        100 * 1024 + 123,
        256 * 1024,
    };
    LiveProbe probes[N];
    exlib::Thread_base* fibers[N] = {};

    for (int i = 0; i < N; i++)
        exlib::Service::CreateFiber(live_probe_proc, &probes[i],
            (int32_t)requested[i], "live", &fibers[i]);

    for (int i = 0; i < N; i++) {
        probes[i].ready.wait();
        ASSERT_TRUE(probes[i].ok) << i;
        EXPECT_TRUE(covers_request(probes[i].desc, requested[i])) << i;
        EXPECT_TRUE(probes[i].desc.contains(probes[i].sp)) << i;
    }

    for (int i = 0; i < N; i++) {
        for (int j = i + 1; j < N; j++) {
            const exlib::StackDescriptor& a = probes[i].desc;
            const exlib::StackDescriptor& b = probes[j].desc;
            const bool disjoint = a.stack_start <= b.stack_base
                || b.stack_start <= a.stack_base;

            EXPECT_TRUE(disjoint)
                << "live fiber stacks overlap: " << i << " and " << j;
        }
    }

    for (int i = 0; i < N; i++)
        probes[i].release.set();

    for (int i = 0; i < N; i++) {
        if (fibers[i]) {
            fibers[i]->join();
            fibers[i]->Unref();
        }
    }
}

// ---- low-level fiber creation without a service scheduler ----------------

struct DirectProbe {
    void* self = NULL;
    void* home = NULL;
    exlib::StackDescriptor desc;
    uintptr_t sp = 0;
    bool ok = false;
};

static void direct_probe_proc(void* p)
{
    DirectProbe* probe = (DirectProbe*)p;
    const exlib::StackDescriptor* desc = exlib::stack_desc_of(probe->self);

    if (desc && desc->valid())
        probe->desc = *desc;
    else
        probe->ok = exlib::stack_query_native(probe->desc);

    probe->sp = exlib::stack_pointer_now();
    if (probe->desc.valid())
        probe->ok = true;

    exlib::switch_fiber(probe->self, probe->home);
}

TEST(exlib_stack_size, direct_fiber_covers_requested_stack)
{
    const size_t page = exlib::stack_page_size();
    const size_t sizes[] = {
        page * 2,
        64 * 1024,
        100 * 1024 + 123,
        256 * 1024,
    };

    exlib::Thread_base* current = exlib::Thread_base::current();
    exlib::StackDescriptor home_desc;

    if (current)
        home_desc = current->stack_desc();

#ifndef _WIN32
    void* home = exlib::convert_fiber(NULL);

    // The raw switch pair must leave the platform's stack bounds at the stack
    // the test itself runs on when the child switches back.
    if (home && home_desc.valid())
        exlib::stack_set_context_desc(home, home_desc);
#else
    void* home = GetCurrentFiber();
#endif
    ASSERT_NE(home, nullptr);

    for (size_t requested : sizes) {
        for (int named = 1; named >= 0; named--) {
            DirectProbe probe;
            probe.home = home;
            exlib::StackDescriptor created;

            if (named)
                probe.self = exlib::create_fiber_named(requested,
                    direct_probe_proc, &probe, "direct", &created);
            else
                probe.self = exlib::create_fiber(requested, direct_probe_proc,
                    &probe);

            ASSERT_NE(probe.self, nullptr)
                << "requested=" << requested << " named=" << named;

            // POSIX creation fills the descriptor immediately; Windows fills
            // the bounds when the fiber runs.
            if (created.valid())
                EXPECT_TRUE(covers_request(created, requested))
                    << "requested=" << requested << " named=" << named;

            exlib::switch_fiber(home, probe.self);

            ASSERT_TRUE(probe.ok)
                << "requested=" << requested << " named=" << named;
            EXPECT_TRUE(covers_request(probe.desc, requested))
                << "requested=" << requested << " named=" << named;
            EXPECT_TRUE(probe.desc.contains(probe.sp))
                << "requested=" << requested << " named=" << named;

            exlib::delete_fiber(probe.self);
        }
    }

#ifndef _WIN32
    exlib::delete_fiber(home);
#endif
}

// ---- platform allocators ---------------------------------------------------

#ifndef _WIN32
TEST(exlib_stack_size, legacy_malloc_allocation_covers_requested_stack)
{
    const size_t sizes[] = {
        exlib::stack_page_size() * 2,
        64 * 1024,
        100 * 1024 + 123,
        256 * 1024,
    };

    for (size_t requested : sizes) {
        exlib::StackDescriptor desc;
        void* ctx = exlib::stack_alloc_legacy_stack(requested,
            sizeof(ctx_ucontext_t), "legacy-size", desc);

        ASSERT_NE(ctx, nullptr) << "requested=" << requested;
        EXPECT_TRUE(covers_request(desc, requested)) << "requested=" << requested;

        // The context handle shares this malloc block but must stay outside
        // the usable stack range.
        EXPECT_FALSE(desc.contains((uintptr_t)ctx)) << "requested=" << requested;
        EXPECT_LE((uintptr_t)ctx + sizeof(ctx_ucontext_t), desc.stack_base)
            << "requested=" << requested;

        exlib::delete_fiber(ctx);
    }
}
#endif

// ---- a large native frame must fit inside the requested usable stack -------

struct FrameProbe {
    exlib::Event done;
    exlib::StackDescriptor desc;
    uintptr_t frame_lo = 0;
    uintptr_t frame_hi = 0;
    size_t frame_size = 0;
    int sum = 0;
    bool ok = false;
};

static STACK_SIZE_NOINLINE int use_large_frame(uintptr_t* lo, uintptr_t* hi,
    size_t* size, volatile int seed)
{
    volatile char buf[96 * 1024];
    size_t off = ((size_t)seed * 40503u) % sizeof(buf);

    *lo = (uintptr_t)&buf[0];
    *hi = (uintptr_t)&buf[sizeof(buf) - 1];
    *size = sizeof(buf);

    for (size_t i = 0; i < sizeof(buf); i += 1024)
        buf[(i + off) % sizeof(buf)] = (char)(seed + (int)(i >> 10));

    int sum = 0;
    for (size_t i = 0; i < sizeof(buf); i += 1024)
        sum += buf[(i + off) % sizeof(buf)];

    return sum;
}

static void frame_probe_proc(void* p)
{
    FrameProbe* probe = (FrameProbe*)p;
    exlib::Thread_base* fb = exlib::Thread_base::current();

    probe->desc = fb->stack_desc();
    volatile int seed = 7;
    probe->sum = use_large_frame(&probe->frame_lo, &probe->frame_hi,
        &probe->frame_size, seed);
    probe->ok = true;
    probe->done.set();
}

TEST(exlib_stack_size, large_native_frame_stays_inside_requested_stack)
{
    const size_t requested = 128 * 1024;
    FrameProbe probe;
    exlib::Thread_base* fb = NULL;

    exlib::Service::CreateFiber(frame_probe_proc, &probe, (int32_t)requested,
        "frame", &fb);
    probe.done.wait();

    ASSERT_TRUE(probe.ok);
    EXPECT_TRUE(covers_request(probe.desc, requested))
        << "requested=" << requested;
    EXPECT_EQ(probe.frame_size, (size_t)96 * 1024);

    // The whole frame must sit inside the fiber's usable stack.  This also
    // exercises platform stack probes with a frame much larger than a page:
    // on Darwin x86_64 a probe that uses the worker thread's bounds instead of
    // the fiber's probes the entire frame first and hits the guard page.
    EXPECT_LT(probe.frame_lo, probe.frame_hi);
    EXPECT_EQ(probe.frame_hi - probe.frame_lo, probe.frame_size - 1);
    EXPECT_GE(probe.frame_lo, probe.desc.stack_base) << "frame below stack base";
    EXPECT_LT(probe.frame_hi, probe.desc.stack_start) << "frame above stack top";

    if (fb) {
        fb->join();
        fb->Unref();
    }
}

// ---- Darwin x86_64: platform-visible stack top tracks the fiber stack ------

#if defined(__APPLE__) && defined(__x86_64__)
struct DarwinStackProbe {
    exlib::Event done;
    exlib::StackDescriptor desc;
    uintptr_t platform_high = 0;
    bool ok = false;
};

static void darwin_probe_proc(void* p)
{
    DarwinStackProbe* probe = (DarwinStackProbe*)p;
    exlib::Thread_base* fb = exlib::Thread_base::current();

    probe->desc = fb->stack_desc();
    probe->platform_high = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
    probe->ok = true;
    probe->done.set();
}

TEST(exlib_stack_size, darwin_x64_platform_stack_top_tracks_fiber_stack)
{
    const size_t requested = 128 * 1024;
    DarwinStackProbe probe;
    exlib::Thread_base* fb = NULL;

    exlib::Service::CreateFiber(darwin_probe_proc, &probe, (int32_t)requested,
        "darwin", &fb);
    probe.done.wait();

    ASSERT_TRUE(probe.ok);
    EXPECT_TRUE(covers_request(probe.desc, requested))
        << "requested=" << requested;

    // ___chkstk_darwin() and pthread_get_stackaddr_np() read the stack top from
    // the per-thread data block.  While a fiber runs it must be the fiber's
    // stack top, not the service thread's, or frames sized within the
    // requested stack fail the bounds check and probe past the stack.
    EXPECT_EQ(probe.platform_high, probe.desc.stack_start);
    EXPECT_GE(probe.platform_high - probe.desc.stack_base, requested);

    if (fb) {
        fb->join();
        fb->Unref();
    }
}
#endif

} // namespace
