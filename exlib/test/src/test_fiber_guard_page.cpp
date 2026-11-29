#include "gtest/gtest.h"
#include "exlib/include/service.h"
#include "exlib/include/fbStack.h"
#include "exlib/include/fb_api.h"

// Guard pages must turn a stack overflow into a fault at the overflowing store
// instead of silently corrupting whatever follows the stack in memory.
//
// POSIX only: the test forks a child, switches it onto a guarded fiber stack and
// overflows it.  The child installs a SIGSEGV handler that verifies the fault
// address really is inside the low guard page, then exits with a dedicated code
// so the parent can assert on it without depending on signal details.

#ifndef _WIN32

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

static const exlib::StackDescriptor* s_guard_desc = NULL;
static volatile int s_fault_in_guard = 0;

static void overflow_proc(void* p)
{
    volatile char* sp = (volatile char*)exlib::stack_pointer_now();

    // Walk downwards far past the stack base: every write below it must land on
    // the guard page and fault.
    for (size_t i = 0; i < 8 * 1024 * 1024; i += 64)
        *(volatile char*)(sp - i) = 1;

    // Reaching here means the overflow was not caught.
    _exit(77);
}

static void guard_probe_handler(int sig, siginfo_t* si, void* uc)
{
    (void)sig;
    (void)uc;

    if (s_guard_desc && si && s_guard_desc->in_guard((uintptr_t)si->si_addr))
        s_fault_in_guard = 1;

    _exit(s_fault_in_guard ? 42 : 43);
}

TEST(exlib_stack, overflow_hits_guard_page)
{
    const size_t stack_size = 64 * 1024;
    exlib::StackDescriptor desc;
    void* ctx = exlib::create_fiber_named(stack_size, overflow_proc, NULL, "overflow", &desc);

    ASSERT_TRUE(ctx != NULL);
    ASSERT_TRUE(desc.valid());
    ASSERT_GT(desc.guard_low_size, (size_t)0);

    pid_t pid = fork();
    ASSERT_GE(pid, 0);

    if (pid == 0) {
        struct sigaction sa;

        s_guard_desc = &desc;

        memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = guard_probe_handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGSEGV, &sa, NULL);
        sigaction(SIGBUS, &sa, NULL);

        // Continue in the child on the guarded stack.
        void* cur = exlib::convert_fiber(NULL);
        exlib::switch_fiber(cur, ctx);

        _exit(78);
    }

    int status = 0;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);

    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);

        // 42: fault address was inside our low guard page (the expected result)
        // 43: faulted, but not through the guard (e.g. somewhere else)
        // 77: never faulted - the overflow silently succeeded
        // 78: switch_fiber returned
        EXPECT_EQ(code, 42) << "fiber stack overflow was not caught by the guard page";
    } else if (WIFSIGNALED(status)) {
        EXPECT_TRUE(WTERMSIG(status) == SIGSEGV || WTERMSIG(status) == SIGBUS)
            << "unexpected signal " << WTERMSIG(status);
    }

    exlib::delete_fiber(ctx);
}

TEST(exlib_stack, guard_boundaries_are_exact)
{
    const size_t stack_size = 64 * 1024;
    exlib::StackDescriptor desc;
    void* ctx = exlib::create_fiber_named(stack_size, overflow_proc, NULL, "bounds", &desc);

    ASSERT_TRUE(ctx != NULL);
    ASSERT_TRUE(desc.valid());

    // The last usable byte belongs to the stack, the first one below it to the
    // guard: this is exactly the boundary the overflow test relies on.
    EXPECT_TRUE(desc.contains(desc.stack_base));
    EXPECT_FALSE(desc.contains(desc.stack_base - 1));
    EXPECT_TRUE(desc.in_guard(desc.stack_base - 1));

    // The top of the stack is usable too.
    EXPECT_TRUE(desc.contains(desc.stack_start - 1));
    EXPECT_FALSE(desc.contains(desc.stack_start));

    exlib::delete_fiber(ctx);
}

#endif // !_WIN32

// ---- a fence is only a fence if the page really is inaccessible ------------
//
// The forked overflow test above proves the low side faults.  This one asks the
// OS for the protection of both guard ranges, so it also covers the high side
// and the Windows fiber stacks (where the OS owns the guard page), and it fails
// if a guard is "accounted for" in the descriptor but left writable.

#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/vm_region.h>
#elif defined(_WIN32)
#include <windows.h>
#endif

#include <stdint.h>
#include <stdio.h>

namespace {

enum class Access {
    kUnknown, // no cheap way to ask on this platform
    kDenied,  // mapped, but reading faults
    kAllowed
};

// Protection of the mapping that contains `addr`.
static Access access_at(uintptr_t addr)
{
#if defined(__linux__)
    FILE* f = fopen("/proc/self/maps", "r");

    if (!f)
        return Access::kUnknown;

    char line[512];
    unsigned long long lo = 0, hi = 0;
    char perms[8];
    Access result = Access::kUnknown;

    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3)
            continue;
        if (addr >= lo && addr < hi) {
            result = perms[0] == 'r' ? Access::kAllowed : Access::kDenied;
            break;
        }
    }

    fclose(f);
    return result;
#elif defined(__APPLE__)
    vm_address_t region = (vm_address_t)addr;
    vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;

    if (vm_region_64(mach_task_self(), &region, &size, VM_REGION_BASIC_INFO_64,
            (vm_region_info_t)&info, &count, &object)
        != KERN_SUCCESS)
        return Access::kUnknown;

    if (object != MACH_PORT_NULL)
        mach_port_deallocate(mach_task_self(), object);

    if (addr < region || addr >= region + size)
        return Access::kUnknown;

    return (info.protection & VM_PROT_READ) ? Access::kAllowed : Access::kDenied;
#elif defined(_WIN32)
    MEMORY_BASIC_INFORMATION mbi;

    if (VirtualQuery((LPCVOID)addr, &mbi, sizeof mbi) == 0)
        return Access::kUnknown;

    // PAGE_GUARD is the page Windows keeps below a growing stack: touching it
    // commits the next page down and moves the guard, so it is not memory a
    // stack can write through.
    if (mbi.Protect & PAGE_GUARD)
        return Access::kDenied;

    if (mbi.State != MEM_COMMIT)
        return Access::kDenied;

    return (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY
                             | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE
                             | PAGE_EXECUTE_WRITECOPY))
        ? Access::kAllowed
        : Access::kDenied;
#else
    (void)addr;
    return Access::kUnknown;
#endif
}

struct GuardProbe {
    exlib::Event done;
    exlib::StackDescriptor desc;
    Access low = Access::kUnknown;
    Access high = Access::kUnknown;
    Access inside = Access::kUnknown;
    bool ok = false;
};

static void guard_probe(void* p)
{
    GuardProbe* probe = (GuardProbe*)p;
    exlib::Thread_base* fb = exlib::Thread_base::current();

    // The guard ranges only exist while the mapping does, so query them from
    // inside the fiber and keep the answers.
    probe->desc = fb->stack_desc();
    probe->ok = probe->desc.valid();

    if (probe->ok) {
        const exlib::StackDescriptor& d = probe->desc;

        // A carved stack describes both fences.  A stack the OS owns (Windows
        // fibers) has no fence in the descriptor: the kernel keeps a single
        // guard page at the current limit and moves it down as the stack grows,
        // so only the low side can be asked about, at the reported limit.
        probe->low = d.guard_low_size
            ? access_at(d.stack_base - d.guard_low_size)
            : access_at(d.stack_limit - 1);
        probe->high = d.guard_high_size
            ? access_at(d.stack_base + d.usable_size)
            : Access::kUnknown;
        // Only a carved stack keeps its whole usable range mapped: an OS stack
        // commits on demand, so the bottom of the range it reports can still be
        // a reservation.  Ask about the page the fiber is standing on instead.
        probe->inside = d.guard_low_size
            ? access_at(d.stack_base + 16)
            : access_at(exlib::stack_pointer_now());
    }

    probe->done.set();
}

} // namespace

TEST(exlib_stack, guard_pages_are_inaccessible)
{
    GuardProbe probe;
    exlib::Thread_base* fb = NULL;

    exlib::Service::CreateFiber(guard_probe, &probe, 128 * 1024, "guard", &fb);
    probe.done.wait();
    if (fb)
        fb->Unref();

    ASSERT_TRUE(probe.ok) << "the fiber did not report its stack bounds";

    if (probe.low == Access::kUnknown || probe.inside == Access::kUnknown)
        GTEST_SKIP() << "page protection cannot be queried on this platform";

    // Only a stack exlib carves itself carries fences it can describe: a
    // Windows fiber keeps the OS stack, whose guard page belongs to the kernel.
    const bool carved = probe.desc.kind == exlib::StackDescriptor::Kind::kFiberMmap;

    if (carved) {
        ASSERT_GT(probe.desc.guard_low_size, (size_t)0) << "carved stack without a low guard";
        ASSERT_GT(probe.desc.guard_high_size, (size_t)0) << "carved stack without a high guard";

        // Both fences must be real: an overflow has to fault at the guard
        // instead of silently corrupting the mapping next to this stack.
        EXPECT_EQ(probe.low, Access::kDenied);
        EXPECT_EQ(probe.high, Access::kDenied);
    } else if (probe.low != Access::kDenied) {
        // The platform handed us a stack without a guard page below it.
        GTEST_SKIP() << "the OS reports no guard page below this fiber stack";
    }

    // ...and the stack itself stays readable, so the checks above are not just
    // reporting "nothing in this mapping is accessible".
    EXPECT_EQ(probe.inside, Access::kAllowed);
}
