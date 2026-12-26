#include "gtest/gtest.h"
#include "test_sync_util.h"
#include "exlib/include/service.h"
#include "exlib/include/fb_api.h"
#include "exlib/include/fbStack.h"

#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/vm_region.h>
#include <sys/mman.h>
#endif

// Correctness coverage for the stack pooling/caching and reclaim paths added
// on top of the carved stack layout.

namespace {

static void noop_fiber(void*)
{
}

static size_t current_phys_bytes()
{
#ifdef __APPLE__
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;

    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count)
        == KERN_SUCCESS)
        return (size_t)info.phys_footprint;
#elif defined(__linux__)
    FILE* f = fopen("/proc/self/statm", "r");

    if (f) {
        unsigned long size = 0, resident = 0;

        if (fscanf(f, "%lu %lu", &size, &resident) == 2) {
            fclose(f);
            return (size_t)resident * exlib::stack_page_size();
        }
        fclose(f);
    }
#endif
    return 0;
}

#if defined(__linux__)
// Rss of the mapping that contains `addr`, read from smaps so the check sees
// the pages MADV_DONTNEED released immediately.  /proc/self/statm reports the
// mm-wide RSS through per-CPU counters that can lag behind madvise, which
// makes the mm-wide check depend on which CPU ran the reclaim.
static size_t stack_rss_bytes(uintptr_t addr)
{
    FILE* f = fopen("/proc/self/smaps", "r");

    if (!f)
        return 0;

    char line[256];
    bool in_mapping = false;
    size_t rss = 0;

    while (fgets(line, sizeof line, f)) {
        unsigned long long lo = 0, hi = 0;

        if (sscanf(line, "%llx-%llx", &lo, &hi) == 2) {
            if (in_mapping)
                break;
            in_mapping = addr >= (uintptr_t)lo && addr < (uintptr_t)hi;
            continue;
        }

        if (in_mapping && !strncmp(line, "Rss:", 4)) {
            unsigned long kb = 0;

            if (sscanf(line + 4, "%lu", &kb) == 1)
                rss = (size_t)kb * 1024;
            break;
        }
    }

    fclose(f);
    return rss;
}
#endif

static bool reclaim_disabled_by_env()
{
    const char* v = getenv("EXLIB_STACK_RECLAIM");

    return v && (!strcmp(v, "0") || !strcmp(v, "off") || !strcmp(v, "false")
        || !strcmp(v, "no"));
}

#if defined(__APPLE__) && defined(MADV_FREE_REUSABLE)
// A translated x86_64 process (Rosetta on an Apple Silicon runner) accepts
// MADV_FREE_REUSABLE but leaves phys_footprint unchanged, so the footprint
// check below cannot observe the release there.  Probe a throwaway mapping
// instead of hardcoding the host so a native Intel host still gets checked.
static bool reclaim_visible_in_footprint()
{
    const size_t len = 256 * 1024;
    size_t ps = exlib::stack_page_size();
    void* p = mmap(NULL, len, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (p == MAP_FAILED)
        return true;

    for (size_t i = 0; i < len; i += ps)
        ((volatile char*)p)[i] = 1;

    size_t before = current_phys_bytes();
    bool visible = true;

    if (before && madvise(p, len, MADV_FREE_REUSABLE) == 0) {
        size_t after = current_phys_bytes();

        visible = after == 0 || after + 64 * 1024 < before;
        madvise(p, len, MADV_FREE_REUSE);
    }

    munmap(p, len);
    return visible;
}
#endif

enum Access {
    kUnknown,
    kAllowed,
    kDenied
};

static Access access_at(uintptr_t addr)
{
#if defined(__APPLE__)
    // vm_region_64 works on every Darwin target; mach/mach_vm.h is rejected by
    // the iOS SDK, so the test cannot use mach_vm_region here.
    vm_address_t region = (vm_address_t)addr;
    vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;

    if (vm_region_64(mach_task_self(), &region, &size,
            VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count,
            &object)
        != KERN_SUCCESS)
        return kUnknown;

    if (object != MACH_PORT_NULL)
        mach_port_deallocate(mach_task_self(), object);

    if (addr < region || addr >= region + size)
        return kUnknown;

    return (info.protection & VM_PROT_READ) ? kAllowed : kDenied;
#else
    (void)addr;
    return kUnknown;
#endif
}

struct StackPairProbe {
    exlib::Event ready;
    exlib::Event release;
    exlib::Event done;
    exlib::StackDescriptor desc;
    Access low = kUnknown;
    Access high = kUnknown;
    Access inside = kUnknown;
};

static void stack_pair_probe(void* p)
{
    StackPairProbe* probe = (StackPairProbe*)p;
    exlib::Thread_base* fb = exlib::Thread_base::current();

    probe->desc = fb->stack_desc();
    if (probe->desc.valid()) {
        const exlib::StackDescriptor& d = probe->desc;

        probe->low = access_at(d.stack_base - d.guard_low_size);
        probe->high = access_at(d.stack_start);
        probe->inside = access_at(d.stack_base + 16);
    }
    probe->ready.set();
    probe->release.wait();
    probe->done.set();
}

} // namespace

TEST(exlib_stack, control_block_lives_outside_the_stack_mapping)
{
#ifdef _WIN32
    GTEST_SKIP() << "Windows fibers keep the OS stack; there is no carved "
                    "mapping or out-of-stack control block to inspect";
#endif
    void* ctx = exlib::create_fiber_named(128 * 1024, noop_fiber, NULL,
        "control-outside", NULL);
    ASSERT_NE(ctx, nullptr);

    const exlib::StackDescriptor* desc = exlib::stack_desc_of(ctx);
    ASSERT_NE(desc, nullptr);
    EXPECT_TRUE(desc->valid());
    EXPECT_EQ(desc->control_block, ctx);
    EXPECT_EQ(desc->stack_start, desc->stack_base + desc->usable_size);
    EXPECT_EQ(desc->stack_limit, desc->stack_base);
    EXPECT_GT(desc->guard_low_size, (size_t)0);
    EXPECT_GT(desc->guard_high_size, (size_t)0);

    uintptr_t ctx_addr = (uintptr_t)ctx;
    EXPECT_FALSE(desc->contains(ctx_addr));
    EXPECT_FALSE(desc->in_guard(ctx_addr));
    // The mapping itself holds only the guards and the stack, not the
    // context/control block.
    uintptr_t map_base = (uintptr_t)exlib::stack_carve_mapping(ctx);
    EXPECT_NE(map_base, 0u);
    EXPECT_FALSE(ctx_addr >= desc->stack_base - desc->guard_low_size
        && ctx_addr < desc->stack_start + desc->guard_high_size);

    exlib::delete_fiber(ctx);
}

TEST(exlib_stack, carved_stack_cache_reuses_the_mapping)
{
#ifdef _WIN32
    GTEST_SKIP() << "Windows fibers keep the OS stack; exlib does not pool "
                    "or reuse carved stack mappings there";
#endif
    const char* v = getenv("EXLIB_STACK_CACHE");
    if (v && (!strcmp(v, "0") || !strcmp(v, "off")))
        GTEST_SKIP() << "EXLIB_STACK_CACHE disabled";

    void* ctx1 = exlib::create_fiber_named(128 * 1024, noop_fiber, NULL,
        "cache-1", NULL);
    ASSERT_NE(ctx1, nullptr);
    void* map1 = exlib::stack_carve_mapping(ctx1);
    ASSERT_NE(map1, nullptr);
    const exlib::StackDescriptor d1 = *exlib::stack_desc_of(ctx1);

    exlib::delete_fiber(ctx1);

    void* ctx2 = exlib::create_fiber_named(128 * 1024, noop_fiber, NULL,
        "cache-2", NULL);
    ASSERT_NE(ctx2, nullptr);
    const exlib::StackDescriptor* d2 = exlib::stack_desc_of(ctx2);
    ASSERT_NE(d2, nullptr);

    EXPECT_EQ(exlib::stack_carve_mapping(ctx2), map1);
    EXPECT_EQ(d2->stack_base, d1.stack_base);
    EXPECT_EQ(d2->stack_start, d1.stack_start);
    EXPECT_EQ(d2->usable_size, d1.usable_size);
    EXPECT_EQ(d2->guard_low_size, d1.guard_low_size);
    EXPECT_EQ(d2->guard_high_size, d1.guard_high_size);
    EXPECT_NE(d2->stack_id, d1.stack_id);
    EXPECT_EQ(d2->control_block, ctx2);

    exlib::delete_fiber(ctx2);
}

TEST(exlib_stack, cache_and_churn_survive_multiple_threads)
{
#ifdef _WIN32
    GTEST_SKIP() << "Windows fibers keep the OS stack; exlib does not pool "
                    "carved stack mappings there";
#endif
    struct Worker {
        static void run(void*)
        {
            for (int i = 0; i < 300; i++) {
                size_t sz = (i & 1) ? 128 : 256;
                void* ctx = exlib::create_fiber_named(sz * 1024, noop_fiber,
                    NULL, "mt-churn", NULL);

                if (!ctx)
                    return;

                const exlib::StackDescriptor* d = exlib::stack_desc_of(ctx);
                if (!d || !d->valid() || d->kind != exlib::StackDescriptor::Kind::kFiberMmap) {
                    exlib::delete_fiber(ctx);
                    return;
                }
                exlib::delete_fiber(ctx);
            }
        }
    };

    exlib::Thread_base* threads[4];
    for (int i = 0; i < 4; i++) {
        threads[i] = NULL;
        exlib::OSThread::Create(Worker::run, NULL, &threads[i]);
    }
    for (int i = 0; i < 4; i++) {
        if (threads[i]) {
            ((exlib::OSThread*)threads[i])->join();
            threads[i]->Unref();
        }
    }
}

struct ReclaimProbe {
    exlib::Event ready;
    exlib::Event release;
    exlib::StackDescriptor desc;
    volatile int depth_reached = 0;
    volatile int deep_ok = 0;
    volatile int resumed_ok = 0;
    size_t deep_phys = 0;
    size_t deep_stack_rss = 0;
};

#if defined(_MSC_VER)
#define TEST_NOINLINE __declspec(noinline)
#else
#define TEST_NOINLINE __attribute__((noinline))
#endif

static TEST_NOINLINE void reclaim_recurse(int depth, ReclaimProbe* probe)
{
    volatile char pad[4096];

    for (size_t i = 0; i < sizeof pad; i += 512)
        pad[i] = (char)(depth + (int)i);
#if defined(__GNUC__) || defined(__clang__)
    uintptr_t addr = (uintptr_t)&pad[0];
    asm volatile("" : : "r"(addr) : "memory");
#endif
    if (depth > 0)
        reclaim_recurse(depth - 1, probe);
    else {
        probe->depth_reached = 1;
        probe->deep_phys = current_phys_bytes();
    }

    for (size_t i = 0; i < sizeof pad; i += 512)
        if (pad[i] != (char)(depth + (int)i))
            probe->deep_ok = 0;
}

static void reclaim_proc(void* p)
{
    ReclaimProbe* probe = (ReclaimProbe*)p;

    probe->desc = exlib::Thread_base::current()->stack_desc();
    probe->deep_ok = 1;
    reclaim_recurse(60, probe);
#if defined(__linux__)
    probe->deep_stack_rss = stack_rss_bytes(probe->desc.stack_base);
#endif
    probe->ready.set();
    probe->release.wait();

    // Pages below the parked SP were dropped; the same range must still work.
    probe->deep_ok = 1;
    reclaim_recurse(60, probe);
    probe->resumed_ok = 1;
}

TEST(exlib_stack, reclaim_drops_deep_parked_pages_and_resumes_safely)
{
    ReclaimProbe probe;
    exlib::Thread_base* fb = NULL;

    exlib::Service::CreateFiber(reclaim_proc, &probe, 512 * 1024, "reclaim", &fb);
    probe.ready.wait();

    EXPECT_EQ((int)probe.depth_reached, 1);
    EXPECT_EQ((int)probe.deep_ok, 1);
    if (!reclaim_disabled_by_env()) {
#if defined(__linux__)
        if (probe.deep_stack_rss && probe.desc.valid()) {
            // ready is set before release.wait() suspends the fiber: the
            // pages are only dropped when it switches out, so wait for the
            // stack mapping's resident size to fall instead of assuming a
            // fixed number of yields was enough for the fiber to reach the
            // wait.
            bool reclaimed = sync_wait_until([&] {
                return stack_rss_bytes(probe.desc.stack_base) + 64 * 1024
                    < probe.deep_stack_rss;
            }, 5000);
            size_t parked = stack_rss_bytes(probe.desc.stack_base);

            EXPECT_TRUE(reclaimed)
                << "reclaim did not release the deep stack pages (deep="
                << probe.deep_stack_rss << " parked=" << parked << ")";
        }
#elif defined(__APPLE__) && defined(MADV_FREE_REUSABLE)
        // The footprint drop is not reported when the binary runs translated
        // (Rosetta); resume safety is still verified below on that host.
        if (probe.deep_phys && reclaim_visible_in_footprint()) {
            bool reclaimed = sync_wait_until([&] {
                return current_phys_bytes() + 64 * 1024 < probe.deep_phys;
            }, 5000);
            size_t parked = current_phys_bytes();

            EXPECT_TRUE(reclaimed)
                << "reclaim did not release the deep stack pages (deep="
                << probe.deep_phys << " parked=" << parked << ")";
        }
#else
        // No reliable way to observe reclaimed pages on this platform.
#endif
    }

    probe.release.set();
    fb->join();
    fb->Unref();

    EXPECT_EQ((int)probe.resumed_ok, 1);
    EXPECT_EQ((int)probe.deep_ok, 1);
}

TEST(exlib_stack, adjacent_stacks_in_arena_keep_their_shared_guard_denied)
{
    const char* v = getenv("EXLIB_STACK_ARENA");
    if (!v || !strcmp(v, "0") || !strcmp(v, "off"))
        GTEST_SKIP() << "arena mode not enabled";

    const int N = 8;
    StackPairProbe probes[N];

    for (int i = 0; i < N; i++)
        exlib::Service::CreateFiber(stack_pair_probe, &probes[i], 256 * 1024,
            "arena-pair");

    for (int i = 0; i < N; i++)
        probes[i].ready.wait();

    bool found_adjacent = false;
    for (int i = 0; i < N; i++) {
        ASSERT_TRUE(probes[i].desc.valid()) << i;
        if (probes[i].inside != kUnknown) {
            EXPECT_EQ(probes[i].inside, kAllowed) << i;
            EXPECT_EQ(probes[i].low, kDenied) << i;
            EXPECT_EQ(probes[i].high, kDenied) << i;
        }

        for (int j = 0; j < N; j++) {
            if (i == j)
                continue;
            const exlib::StackDescriptor& a = probes[i].desc;
            const exlib::StackDescriptor& b = probes[j].desc;

            if (a.stack_start == b.stack_base - b.guard_low_size)
                found_adjacent = true;
        }
    }
    EXPECT_TRUE(found_adjacent);

    for (int i = 0; i < N; i++)
        probes[i].release.set();
    for (int i = 0; i < N; i++)
        probes[i].done.wait();
}
