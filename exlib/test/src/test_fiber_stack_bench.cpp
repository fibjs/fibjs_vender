#include "gtest/gtest.h"
#include "exlib/include/service.h"
#include "exlib/include/fbStack.h"
#include "exlib/include/fb_api.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <chrono>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#else
#include <windows.h>
#endif

#if defined(_MSC_VER)
#define BENCH_NOINLINE __declspec(noinline)
#else
#define BENCH_NOINLINE __attribute__((noinline))
#endif

#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/task_info.h>
#endif

// Measurement harness for the fiber stack allocation strategies.  It runs on
// every platform (metrics are skipped where the OS does not expose them) and
// prints machine-readable numbers instead of asserting on absolute values, so
// the same source can be built before and after an allocator change and the
// outputs compared directly.
//
// Run alone for clean numbers:
//   ./bin/<dist>/exlib_test --gtest_filter=exlib_stack_bench.*

namespace {

struct ProcMem {
    size_t page_size = 0;
    size_t virt = 0;
    size_t rss = 0;
    size_t footprint = 0;
    size_t regions = 0;
    size_t pte = 0;
};

#if defined(__APPLE__)

static ProcMem proc_mem()
{
    ProcMem m;
    m.page_size = (size_t)getpagesize();

    task_vm_info_data_t ti;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&ti, &count) == KERN_SUCCESS) {
        m.virt = (size_t)ti.virtual_size;
        m.rss = (size_t)ti.resident_size;
        m.footprint = (size_t)ti.phys_footprint;
        m.regions = (size_t)ti.region_count;
    }
    return m;
}

#elif defined(__linux__)

static size_t linux_status_kb(const char* key)
{
    FILE* f = fopen("/proc/self/status", "r");
    if (!f)
        return 0;

    char line[256];
    size_t len = strlen(key);
    size_t value = 0;

    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, key, len)) {
            value = (size_t)strtoull(line + len, NULL, 10);
            break;
        }
    }

    fclose(f);
    return value * 1024;
}

static ProcMem proc_mem()
{
    ProcMem m;
    m.page_size = (size_t)sysconf(_SC_PAGESIZE);

    FILE* f = fopen("/proc/self/statm", "r");
    if (f) {
        unsigned long size = 0, resident = 0;
        if (fscanf(f, "%lu %lu", &size, &resident) == 2) {
            m.virt = (size_t)size * m.page_size;
            m.rss = (size_t)resident * m.page_size;
        }
        fclose(f);
    }

    m.footprint = m.rss;
    m.pte = linux_status_kb("VmPTE:");

    f = fopen("/proc/self/maps", "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof line, f))
            m.regions++;
        fclose(f);
    }

    return m;
}

#else

static ProcMem proc_mem()
{
    ProcMem m;
    return m;
}

#endif

static uint64_t now_ns()
{
    using namespace std::chrono;
    return (uint64_t)duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

static void print_mem(const char* tag, const ProcMem& m)
{
    printf("[stack-bench] %s virt=%zu rss=%zu footprint=%zu regions=%zu pte=%zu page=%zu\n",
        tag, m.virt, m.rss, m.footprint, m.regions, m.pte, m.page_size);
    fflush(stdout);
}

static void print_delta(const char* tag, const ProcMem& base, const ProcMem& m, int count)
{
    long long dv = (long long)(m.virt - base.virt);
    long long dr = (long long)(m.rss - base.rss);
    long long df = (long long)(m.footprint - base.footprint);
    long long dreg = (long long)(m.regions - base.regions);
    long long dpte = (long long)(m.pte - base.pte);

    printf("[stack-bench] %s n=%d dvirt=%lld drss=%lld dfoot=%lld dregions=%lld dpte=%lld "
           "per_virt=%lld per_rss=%lld per_regions=%.2f\n",
        tag, count, dv, dr, df, dreg, dpte,
        count ? dv / count : 0, count ? dr / count : 0,
        count ? (double)dreg / count : 0.0);
    fflush(stdout);
}

// ---- direct allocation (no scheduler) -----------------------------------

static void bench_noop(void*)
{
}

static void measure_reservation(const char* tag, size_t stack_size, int count)
{
    ProcMem before = proc_mem();

    uint64_t t0 = now_ns();
    std::vector<void*> ctxs;
    ctxs.reserve(count);

    size_t desc_total = 0;
    size_t guard_total = 0;
    for (int i = 0; i < count; i++) {
        exlib::StackDescriptor desc;
        void* ctx = exlib::create_fiber_named(stack_size, bench_noop, NULL, tag, &desc);
        ASSERT_NE(ctx, nullptr);
        ctxs.push_back(ctx);
        desc_total += desc.reserved_size;
        guard_total += desc.guard_low_size + desc.guard_high_size;
    }
    uint64_t t1 = now_ns();

    ProcMem mid = proc_mem();
    print_delta(tag, before, mid, count);
    printf("[stack-bench] %s n=%d desc_reserved_per=%zu desc_guards_per=%zu create_ns_per=%llu\n",
        tag, count, desc_total / count, guard_total / count,
        (unsigned long long)((t1 - t0) / count));
    fflush(stdout);

    uint64_t t2 = now_ns();
    for (void* ctx : ctxs)
        exlib::delete_fiber(ctx);
    uint64_t t3 = now_ns();

    ProcMem after = proc_mem();
    print_delta(tag, before, after, count);
    printf("[stack-bench] %s n=%d delete_ns_per=%llu\n", tag, count,
        (unsigned long long)((t3 - t2) / count));
    fflush(stdout);
}

static void measure_churn(const char* tag, size_t stack_size, int count)
{
    uint64_t t0 = now_ns();
    for (int i = 0; i < count; i++) {
        void* ctx = exlib::create_fiber_named(stack_size, bench_noop, NULL, tag, NULL);
        ASSERT_NE(ctx, nullptr);
        exlib::delete_fiber(ctx);
    }
    uint64_t t1 = now_ns();
    printf("[stack-bench] %s n=%d create_delete_ns_per=%.1f\n", tag, count,
        (double)(t1 - t0) / count);
    fflush(stdout);
}

// ---- fibers scheduled on the shared service and parked ----------------

struct ParkProbe {
    exlib::Event ready;
    exlib::Event release;
};

static void park_proc(void* p)
{
    ParkProbe* probe = (ParkProbe*)p;
    probe->ready.set();
    probe->release.wait();
}

static void measure_parked(const char* tag, size_t stack_size, int count)
{
    std::vector<ParkProbe> probes(count);
    std::vector<exlib::Thread_base*> fibers(count, nullptr);

    ProcMem before = proc_mem();

    uint64_t t0 = now_ns();
    for (int i = 0; i < count; i++)
        exlib::Service::CreateFiber(park_proc, &probes[i], stack_size, tag, &fibers[i]);

    for (int i = 0; i < count; i++)
        probes[i].ready.wait();

    // Let every fiber finish parking on release.wait().
    for (int i = 0; i < 4; i++)
        exlib::Fiber::sleep(0);

    uint64_t t1 = now_ns();

    ProcMem mid = proc_mem();
    print_delta(tag, before, mid, count);
    printf("[stack-bench] %s n=%d create_park_ns_per=%.1f\n", tag, count,
        (double)(t1 - t0) / count);
    fflush(stdout);

    for (int i = 0; i < count; i++)
        probes[i].release.set();
    for (int i = 0; i < count; i++) {
        fibers[i]->join();
        fibers[i]->Unref();
    }
    for (int i = 0; i < 4; i++)
        exlib::Fiber::sleep(0);

    ProcMem after = proc_mem();
    print_delta(tag, before, after, count);
}

// ---- deep stack touch and RSS reclaim ----------------------------------

struct DeepProbe {
    exlib::Event ready;
    exlib::Event release;
    volatile int depth_reached;
    volatile int deep_ok;
    volatile int resumed_ok;
};

BENCH_NOINLINE static void deep_recurse(int depth, DeepProbe* probe)
{
    volatile char pad[4096];

    // Touch the whole frame (and keep its address live) so the compiler cannot
    // scalarize the array into two bytes and shrink the recursion frame.
    for (size_t i = 0; i < sizeof(pad); i += 512)
        pad[i] = (char)(depth + (int)i);
    uintptr_t addr = (uintptr_t)&pad[0];
#if defined(__GNUC__) || defined(__clang__)
    asm volatile("" : : "r"(addr) : "memory");
#endif

    if (depth > 0)
        deep_recurse(depth - 1, probe);
    else
        probe->depth_reached = 1;

    // Keep the frame live across the recursive call so it is not optimized
    // into a tail call and the pages stay resident.
    for (size_t i = 0; i < sizeof(pad); i += 512)
        if (pad[i] != (char)(depth + (int)i))
            probe->deep_ok = 0;
}

static void deep_proc(void* p)
{
    DeepProbe* probe = (DeepProbe*)p;
    probe->deep_ok = 1;

    deep_recurse(60, probe);

    // Back at shallow depth: everything below the current SP is dead stack.
    probe->ready.set();
    probe->release.wait();

    // Resume and touch the same range again: it must still be usable.
    probe->deep_ok = 1;
    deep_recurse(60, probe);
    probe->resumed_ok = 1;
}

static void measure_deep_park(const char* tag, size_t stack_size)
{
    DeepProbe probe;
    exlib::Thread_base* fb = nullptr;

    ProcMem before = proc_mem();
    print_mem(tag, before);

    exlib::Service::CreateFiber(deep_proc, &probe, stack_size, tag, &fb);
    probe.ready.wait();
    // Wait until the fiber actually parked on release.wait().
    for (int i = 0; i < 4; i++)
        exlib::Fiber::sleep(0);

    ProcMem parked = proc_mem();
    print_delta(tag, before, parked, 1);
    printf("[stack-bench] %s parked depth_reached=%d deep_ok=%d\n",
        tag, (int)probe.depth_reached, (int)probe.deep_ok);
    fflush(stdout);

    probe.release.set();
    fb->join();
    fb->Unref();

    printf("[stack-bench] %s resumed_ok=%d\n", tag, (int)probe.resumed_ok);
    fflush(stdout);

    ProcMem after = proc_mem();
    print_delta(tag, before, after, 1);
}

// ---- raw context switch latency ----------------------------------------

static void* s_pp_main = nullptr;
static void* s_pp_child = nullptr;
static int s_pp_count = 0;

static void pingpong_proc(void*)
{
    for (int i = 0; i < s_pp_count; i++)
        exlib::switch_fiber(s_pp_child, s_pp_main);

    // Never return from a fiber procedure: uc_link is NULL for raw fibers.
    for (;;)
        exlib::switch_fiber(s_pp_child, s_pp_main);
}

static void measure_switch(int switches)
{
    s_pp_count = switches;
#if defined(_WIN32)
    // The test cases run on a service fiber, and its thread is already a
    // fiber: ConvertThreadToFiber() fails with ERROR_ALREADY_FIBER there, so
    // exlib::convert_fiber() returns NULL and SwitchToFiber(NULL) faults.
    // The current fiber is the real ping-pong partner; the service owns it
    // and DeleteFiber() on the running fiber would terminate the process.
    s_pp_main = GetCurrentFiber();
#else
    s_pp_main = exlib::convert_fiber(NULL);
#endif
    s_pp_child = exlib::create_fiber(128 * 1024, pingpong_proc, NULL);

    ASSERT_NE(s_pp_main, nullptr);
    ASSERT_NE(s_pp_child, nullptr);

    uint64_t t0 = now_ns();
    for (int i = 0; i <= switches; i++)
        exlib::switch_fiber(s_pp_main, s_pp_child);
    uint64_t t1 = now_ns();

    exlib::delete_fiber(s_pp_child);
#if !defined(_WIN32)
    exlib::delete_fiber(s_pp_main);
#endif

    printf("[stack-bench] switch n=%d ns_per_switch=%.1f\n", switches,
        (double)(t1 - t0) / (2.0 * switches));
    fflush(stdout);
}

} // namespace

TEST(exlib_stack_bench, reservation_128k)
{
    measure_reservation("res_128k", 128 * 1024, 64);
}

TEST(exlib_stack_bench, reservation_512k)
{
    measure_reservation("res_512k", 512 * 1024, 64);
}

TEST(exlib_stack_bench, churn_128k)
{
    measure_churn("churn_128k", 128 * 1024, 1000);
}

TEST(exlib_stack_bench, churn_512k)
{
    measure_churn("churn_512k", 512 * 1024, 500);
}

TEST(exlib_stack_bench, parked_128k)
{
    measure_parked("parked_128k", 128 * 1024, 32);
}

TEST(exlib_stack_bench, parked_512k)
{
    measure_parked("parked_512k", 512 * 1024, 16);
}

TEST(exlib_stack_bench, deep_park_rss)
{
    measure_deep_park("deep_park_512k", 512 * 1024);
}

TEST(exlib_stack_bench, switch_latency)
{
    measure_switch(200000);
}
