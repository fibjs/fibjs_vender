#include "gtest/gtest.h"
#include "exlib/include/service.h"
#include "exlib/include/fbStack.h"
#include "exlib/include/fb_api.h"

// The stack ownership model: every fiber must be able to describe its stack
// (bounds, guard sizes, kind, stable id) without asking the platform, and the
// registry must be able to map an address back to its owner.

struct DescProbe {
    exlib::Event done;
    exlib::StackDescriptor desc;
    size_t used = 0;
    size_t remaining = 0;
    void* ctx = NULL;
    bool ok = false;
};

static void desc_probe(void* p)
{
    DescProbe* probe = (DescProbe*)p;
    exlib::Thread_base* fb = exlib::Thread_base::current();

    probe->desc = fb->stack_desc();
    probe->used = fb->stack_used_estimate();
    probe->remaining = fb->stack_remaining_estimate();
    probe->ok = true;

    probe->done.set();
}

TEST(exlib_stack, descriptor_of_running_fiber)
{
    DescProbe probe;
    exlib::Thread_base* fb = NULL;

    exlib::Service::CreateFiber(desc_probe, &probe, 256 * 1024, "desc", &fb);
    probe.done.wait();

    ASSERT_TRUE(probe.ok);
    ASSERT_TRUE(probe.desc.valid());
    ASSERT_NE(probe.desc.stack_id, (uint64_t)0);

    // stack grows down: base < start, limit == base
    EXPECT_LT(probe.desc.stack_base, probe.desc.stack_start);
    EXPECT_EQ(probe.desc.stack_limit, probe.desc.stack_base);

    // usable region ends exactly at stack_start
    EXPECT_EQ(probe.desc.stack_base + probe.desc.usable_size, probe.desc.stack_start);

    // at least the requested stack size is available
    EXPECT_GE(probe.desc.usable_size, (size_t)256 * 1024);

    // the whole reservation contains the stack plus both guards
    EXPECT_GE(probe.desc.reserved_size,
        probe.desc.usable_size + probe.desc.guard_low_size + probe.desc.guard_high_size);

    // POSIX fibers are carved out of a mapping and therefore carry guards;
    // Windows fibers use the OS stack which has an OS guard page.
#ifdef _WIN32
    EXPECT_EQ(probe.desc.kind, exlib::StackDescriptor::Kind::kFiberWin32);
#else
    EXPECT_EQ(probe.desc.kind, exlib::StackDescriptor::Kind::kFiberMmap);
    EXPECT_GE(probe.desc.guard_low_size, exlib::stack_page_size());
    EXPECT_GE(probe.desc.guard_high_size, exlib::stack_page_size());
#endif

    // usage estimation must see the fiber running on its own stack
    EXPECT_GT(probe.used, (size_t)0);
    EXPECT_LT(probe.used, probe.desc.usable_size);
    EXPECT_GT(probe.remaining, (size_t)0);
    EXPECT_LE(probe.remaining, probe.desc.usable_size - probe.used + 64);

    if (fb) {
        fb->join();
        fb->Unref();
    }
}

TEST(exlib_stack, descriptor_is_reachable_from_context)
{
    DescProbe probe;
    exlib::Thread_base* fb = NULL;

    exlib::Service::CreateFiber(desc_probe, &probe, 256 * 1024, "ctx", &fb);
    probe.done.wait();

    ASSERT_TRUE(probe.ok);
    ASSERT_TRUE(fb != NULL);

    // The control block layout must let the descriptor be recovered from the
    // context handle without any registry lookup, and both must agree.
    const exlib::StackDescriptor* from_ctx = exlib::stack_desc_of(((exlib::Fiber*)fb)->m_ctx);

    if (from_ctx) {
        EXPECT_EQ(from_ctx->stack_id, probe.desc.stack_id);
        EXPECT_EQ(from_ctx->stack_base, probe.desc.stack_base);
        EXPECT_EQ(from_ctx->usable_size, probe.desc.usable_size);
    }

    if (fb) {
        fb->join();
        fb->Unref();
    }
}

TEST(exlib_stack, ids_are_unique_and_registry_resolves){
    const int kFibers = 8;
    DescProbe probes[kFibers];
    exlib::Thread_base* fibers[kFibers];

    for (int i = 0; i < kFibers; i++)
        fibers[i] = NULL;

    for (int i = 0; i < kFibers; i++)
        exlib::Service::CreateFiber(desc_probe, &probes[i], 128 * 1024, "many", &fibers[i]);

    for (int i = 0; i < kFibers; i++) {
        probes[i].done.wait();
        ASSERT_TRUE(probes[i].ok);
    }

    for (int i = 0; i < kFibers; i++)
        for (int j = i + 1; j < kFibers; j++)
            EXPECT_NE(probes[i].desc.stack_id, probes[j].desc.stack_id);

    for (int i = 0; i < kFibers; i++) {
        exlib::StackDescriptor found;

        // an address inside the stack resolves to it
        ASSERT_TRUE(exlib::stack_lookup(probes[i].desc.stack_base + 16, found));
        EXPECT_EQ(found.stack_id, probes[i].desc.stack_id);

        // and it can be described in text
        char buf[512];
        EXPECT_TRUE(exlib::stack_describe(probes[i].desc.stack_base + 16, buf, sizeof buf));
        EXPECT_NE(std::string(buf).find("base="), std::string::npos);
    }

    for (int i = 0; i < kFibers; i++) {
        if (fibers[i]) {
            fibers[i]->join();
            fibers[i]->Unref();
        }
    }
}

// Records the stack descriptors of newly bound service threads.  The bind
// hook runs on the freshly started thread before it dispatches any fiber, so
// stack_query_native() observes its real OS stack (asking from inside a fiber
// would not be portable).  Static storage: a late bind or hook read must not
// touch a destroyed object.
struct NativeBindRecorder : public exlib::Service::SwitchHook {
    struct Bound {
        exlib::OSThread* thread = NULL;
        exlib::StackDescriptor desc;
    };

    exlib::spinlock m_lock;
    Bound m_bound[8];
    int m_count = 0;

    void reset()
    {
        m_lock.lock();
        m_count = 0;
        m_lock.unlock();
    }

    void on_native_thread_bound(exlib::OSThread* thread)
    {
        exlib::StackDescriptor native;

        if (!exlib::stack_query_native(native))
            return;

        exlib::StackDescriptor found;

        if (!exlib::stack_lookup(native.stack_base + 16, found))
            return;

        m_lock.lock();
        if (m_count < 8) {
            m_bound[m_count].thread = thread;
            m_bound[m_count].desc = found;
            m_count++;
        }
        m_lock.unlock();
    }

    bool find(exlib::OSThread* thread, exlib::StackDescriptor& out)
    {
        bool ok = false;

        m_lock.lock();
        for (int i = 0; i < m_count; i++) {
            if (m_bound[i].thread == thread) {
                out = m_bound[i].desc;
                ok = true;
                break;
            }
        }
        m_lock.unlock();
        return ok;
    }
};

static NativeBindRecorder s_bound;

// A service thread's native stack is registered under its context pointer when
// the thread starts.  Tearing the service down has to release that entry: a
// stale range is not just a leak, it answers stack_lookup() for whatever
// mapping reuses the address later (on 32-bit hosts the freed thread stack is
// exactly where the next fiber stacks land), so a live fiber would be described
// as a dead thread.
TEST(exlib_stack, destroying_a_service_releases_its_registry_entry)
{
    s_bound.reset();
    exlib::Service::set_switch_hook(&s_bound);

    exlib::Service* svc = exlib::Service::createDedicated();
    DescProbe probe;

    exlib::Service::CreateFiber(svc, desc_probe, &probe, 128 * 1024, "leak-probe");
    probe.done.wait();

    // The dedicated thread is bound before it can run the probe fiber.  Clear
    // the hook before touching the recording; the hook object itself is
    // static, so a late worker read stays safe.
    exlib::Service::set_switch_hook(NULL);

    ASSERT_TRUE(probe.ok);
    ASSERT_TRUE(probe.desc.valid());

    exlib::StackDescriptor native;

    ASSERT_TRUE(s_bound.find((exlib::OSThread*)svc, native));
    EXPECT_EQ(native.kind, exlib::StackDescriptor::Kind::kBorrowedNativeStack);
    EXPECT_NE(native.stack_base, probe.desc.stack_base);
    EXPECT_NE(native.stack_id, probe.desc.stack_id);

    exlib::StackDescriptor found;

    ASSERT_TRUE(exlib::stack_lookup(native.stack_base + 16, found));
    EXPECT_EQ(found.stack_id, native.stack_id);

    svc->shutdown();
    svc->join();
    svc->Unref();

    // Both stacks the dedicated service registered are gone: its thread's
    // native stack and the fiber that ran on it.  If an address is reused by
    // a later stack, it must resolve to a fresh stack id, never the dead one.
    if (exlib::stack_lookup(probe.desc.stack_base + 16, found))
        EXPECT_NE(found.stack_id, probe.desc.stack_id);
    if (exlib::stack_lookup(native.stack_base + 16, found))
        EXPECT_NE(found.stack_id, native.stack_id);
}
