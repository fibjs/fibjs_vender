#include "gtest/gtest.h"
#include "exlib/include/service.h"

#ifndef _MSC_VER

#include <cfenv>
#include <cstring>

#ifndef _WIN32
#include "ctx/ctx.h"
#endif

namespace {

// 20 independent doubles are enough to occupy every callee-saved floating
// point register defined by the ABIs we build for: 8 on arm/arm64/mips64/
// loong64, 12 on riscv64 and 18 on ppc64.  Keeping them live across a
// context switch makes the compiler allocate them to those registers; a ctx
// implementation that forgets to save/restore them then corrupts the values.
#define FP_VALUE_LIST(X) \
    X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) \
    X(10) X(11) X(12) X(13) X(14) X(15) X(16) X(17) X(18) X(19)

#define FP_FOR_EACH(M, p) \
    M(p, 0) M(p, 1) M(p, 2) M(p, 3) M(p, 4) M(p, 5) M(p, 6) M(p, 7) M(p, 8) M(p, 9) \
    M(p, 10) M(p, 11) M(p, 12) M(p, 13) M(p, 14) M(p, 15) M(p, 16) M(p, 17) M(p, 18) M(p, 19)

#define FP_DECL_ITEM(p, i) double p##i = in[i];
#define FP_ACC_ITEM(p, i) sum_ += p##i;

static double fill_fp_inputs(volatile double* in, double base)
{
    double sum_ = 0.0;

    for (int i = 0; i < 20; i++) {
        // Exact binary fractions keep the expected sum independent of the
        // evaluation order.
        double v = base + (double)i * 0.125;
        in[i] = v;
        sum_ += v;
    }

    return sum_;
}

static double rounding_probe()
{
    volatile double one = 1.0;
    volatile double tiny = 1e-20;

    return one + tiny;
}

// Some emulators (notably qemu 7.2 for mips64) do not implement rounded
// arithmetic and ignore writes to the rounding-mode field of FCSR, so
// fesetround() succeeds without changing fegetround().  Detect that before
// relying on the mode in assertions: the register preservation checks are
// still meaningful and must keep running on those emulators.
static bool fenv_rounding_usable()
{
    int old_mode = std::fegetround();
    bool ok = old_mode != -1 && std::fesetround(FE_UPWARD) == 0 &&
        std::fegetround() == FE_UPWARD && rounding_probe() > 1.0 &&
        std::fesetround(FE_DOWNWARD) == 0 && std::fegetround() == FE_DOWNWARD &&
        rounding_probe() == 1.0;

    std::fesetround(old_mode);
    return ok;
}

#ifndef _WIN32

alignas(16) unsigned char s_set_stack[256 * 1024];
ctx_ucontext_t s_set_main_ctx;
ctx_ucontext_t s_set_child_ctx;
volatile double s_set_in_main[20];
volatile double s_set_in_child[20];
volatile int s_set_stage;
double s_set_expected_main;
int s_set_child_initial_mode;
int s_set_child_set_mode;

static void ctx_setcontext_child()
{
    volatile double* in = s_set_in_child;
    FP_FOR_EACH(FP_DECL_ITEM, c)

    s_set_child_initial_mode = std::fegetround();
    std::fesetround(FE_DOWNWARD);
    s_set_child_set_mode = std::fegetround();

    // Swallow the child's registers with the help of the context switch: the
    // parent context must come back with its own FP registers and rounding
    // mode, not the child's.
    ctx_setcontext(&s_set_main_ctx);

    // Keep the loaded values live across ctx_setcontext().
    double sum_ = 0.0;
    FP_FOR_EACH(FP_ACC_ITEM, c)
    (void)sum_;
}

TEST(exlib_ctx, getcontext_setcontext_preserve_fp)
{
    bool fp_control_ok = fenv_rounding_usable();
    if (!fp_control_ok)
        RecordProperty("fenv_rounding", "unavailable");

    ASSERT_EQ(std::fesetround(FE_TONEAREST), 0);

    s_set_expected_main = fill_fp_inputs(s_set_in_main, 1.0);
    fill_fp_inputs(s_set_in_child, 100.0);
    s_set_child_initial_mode = -1;
    s_set_child_set_mode = -1;
    s_set_stage = 0;

    std::memset(&s_set_child_ctx, 0, sizeof(s_set_child_ctx));
    ASSERT_EQ(ctx_getcontext(&s_set_child_ctx), 0);
    s_set_child_ctx.uc_stack.ss_sp = s_set_stack;
    s_set_child_ctx.uc_stack.ss_size = sizeof(s_set_stack);
    s_set_child_ctx.uc_stack.ss_flags = 0;
    s_set_child_ctx.uc_link = nullptr;
    ctx_makecontext(&s_set_child_ctx, ctx_setcontext_child, 0);

    ASSERT_EQ(std::fesetround(FE_UPWARD), 0);

    volatile double* in = s_set_in_main;
    FP_FOR_EACH(FP_DECL_ITEM, a)

    ASSERT_EQ(ctx_getcontext(&s_set_main_ctx), 0);
    if (s_set_stage == 0) {
        s_set_stage = 1;
        ctx_setcontext(&s_set_child_ctx);
    }

    double sum_ = 0.0;
    FP_FOR_EACH(FP_ACC_ITEM, a)

    EXPECT_DOUBLE_EQ(sum_, s_set_expected_main);
    if (fp_control_ok) {
        EXPECT_EQ(std::fegetround(), FE_UPWARD);
        EXPECT_GT(rounding_probe(), 1.0);
        EXPECT_EQ(s_set_child_initial_mode, FE_TONEAREST);
        EXPECT_EQ(s_set_child_set_mode, FE_DOWNWARD);
    }

    std::fesetround(FE_TONEAREST);
}

alignas(16) unsigned char s_swap_stack[256 * 1024];
ctx_ucontext_t s_swap_main_ctx;
ctx_ucontext_t s_swap_child_ctx;
volatile double s_swap_in_main[20];
volatile double s_swap_in_child[20];
double s_swap_expected_main;
double s_swap_expected_child;
double s_swap_child_sum;
double s_swap_child_round;
int s_swap_child_initial_mode;
int s_swap_child_resumed_mode;

static void ctx_swapcontext_child()
{
    s_swap_child_initial_mode = std::fegetround();

    volatile double* in = s_swap_in_child;
    FP_FOR_EACH(FP_DECL_ITEM, c)

    std::fesetround(FE_DOWNWARD);

    // Park the child; its live values and rounding mode must come back when
    // the parent switches to this context again.
    ctx_swapcontext(&s_swap_child_ctx, &s_swap_main_ctx);

    double sum_ = 0.0;
    FP_FOR_EACH(FP_ACC_ITEM, c)

    s_swap_child_sum = sum_;
    s_swap_child_resumed_mode = std::fegetround();
    s_swap_child_round = rounding_probe();

    // Return to the parent's second switch.  The child never resumes again.
    ctx_swapcontext(&s_swap_child_ctx, &s_swap_main_ctx);
}

TEST(exlib_ctx, swapcontext_preserves_fp)
{
    bool fp_control_ok = fenv_rounding_usable();
    if (!fp_control_ok)
        RecordProperty("fenv_rounding", "unavailable");

    ASSERT_EQ(std::fesetround(FE_TONEAREST), 0);

    s_swap_expected_main = fill_fp_inputs(s_swap_in_main, 2.0);
    s_swap_expected_child = fill_fp_inputs(s_swap_in_child, 50.0);
    s_swap_child_sum = 0.0;
    s_swap_child_round = 0.0;
    s_swap_child_initial_mode = -1;
    s_swap_child_resumed_mode = -1;

    std::memset(&s_swap_child_ctx, 0, sizeof(s_swap_child_ctx));
    ASSERT_EQ(ctx_getcontext(&s_swap_child_ctx), 0);
    s_swap_child_ctx.uc_stack.ss_sp = s_swap_stack;
    s_swap_child_ctx.uc_stack.ss_size = sizeof(s_swap_stack);
    s_swap_child_ctx.uc_stack.ss_flags = 0;
    s_swap_child_ctx.uc_link = nullptr;
    ctx_makecontext(&s_swap_child_ctx, ctx_swapcontext_child, 0);

    ASSERT_EQ(std::fesetround(FE_UPWARD), 0);

    volatile double* in = s_swap_in_main;
    FP_FOR_EACH(FP_DECL_ITEM, a)

    EXPECT_EQ(ctx_swapcontext(&s_swap_main_ctx, &s_swap_child_ctx), 0);

    double sum_ = 0.0;
    FP_FOR_EACH(FP_ACC_ITEM, a)

    EXPECT_DOUBLE_EQ(sum_, s_swap_expected_main);
    if (fp_control_ok) {
        EXPECT_EQ(std::fegetround(), FE_UPWARD);
        EXPECT_GT(rounding_probe(), 1.0);
        EXPECT_EQ(s_swap_child_initial_mode, FE_TONEAREST);
    }

    // Resume the child: it must see its own callee-saved FP registers and its
    // downward rounding mode, then swap back.
    EXPECT_EQ(ctx_swapcontext(&s_swap_main_ctx, &s_swap_child_ctx), 0);

    EXPECT_DOUBLE_EQ(s_swap_child_sum, s_swap_expected_child);
    if (fp_control_ok) {
        EXPECT_EQ(s_swap_child_resumed_mode, FE_DOWNWARD);
        EXPECT_EQ(s_swap_child_round, 1.0);
    }

    std::fesetround(FE_TONEAREST);
}

#endif // !_WIN32

struct FiberFpProbe {
    exlib::Service* svc;
    exlib::Event b_ready;
    exlib::Event b_park;
    exlib::Event b_done;
    exlib::Event done;
    volatile double a_in[20];
    volatile double b_in[20];
    double expected_a;
    double expected_b;
    double a_sum;
    double b_sum;
    double a_round;
    double b_round;
    int a_mode;
    int b_mode;
    int b_initial_mode;
};

static void fiber_fp_b(void* p)
{
    FiberFpProbe* pr = (FiberFpProbe*)p;

    pr->b_initial_mode = std::fegetround();

    volatile double* in = pr->b_in;
    FP_FOR_EACH(FP_DECL_ITEM, b)

    std::fesetround(FE_DOWNWARD);
    pr->b_ready.set();
    pr->b_park.wait();

    double sum_ = 0.0;
    FP_FOR_EACH(FP_ACC_ITEM, b)

    pr->b_sum = sum_;
    pr->b_mode = std::fegetround();
    pr->b_round = rounding_probe();
    pr->b_done.set();
}

static void fiber_fp_a(void* p)
{
    FiberFpProbe* pr = (FiberFpProbe*)p;

    std::fesetround(FE_TONEAREST);
    exlib::Service::CreateFiber(pr->svc, fiber_fp_b, pr, 128 * 1024, "fp-b");

    std::fesetround(FE_UPWARD);

    volatile double* in = pr->a_in;
    FP_FOR_EACH(FP_DECL_ITEM, a)

    pr->b_ready.wait();

    double sum_ = 0.0;
    FP_FOR_EACH(FP_ACC_ITEM, a)

    pr->a_sum = sum_;
    pr->a_mode = std::fegetround();
    pr->a_round = rounding_probe();
    pr->b_park.set();
    pr->b_done.wait();
    pr->done.set();
}

TEST(exlib_fiber_fp, callee_saved_registers_and_rounding_survive_switch)
{
    bool fp_control_ok = fenv_rounding_usable();
    if (!fp_control_ok)
        RecordProperty("fenv_rounding", "unavailable");

    ASSERT_EQ(std::fesetround(FE_TONEAREST), 0);

    FiberFpProbe pr;
    pr.svc = nullptr;
    pr.a_sum = 0.0;
    pr.b_sum = 0.0;
    pr.a_round = 0.0;
    pr.b_round = 0.0;
    pr.a_mode = -1;
    pr.b_mode = -1;
    pr.b_initial_mode = -1;
    pr.expected_a = fill_fp_inputs(pr.a_in, 3.0);
    pr.expected_b = fill_fp_inputs(pr.b_in, 70.0);

    exlib::Service* svc = exlib::Service::createDedicated();
    pr.svc = svc;

    exlib::Service::CreateFiber(svc, fiber_fp_a, &pr, 128 * 1024, "fp-a");
    pr.done.wait();

    svc->shutdown();
    svc->join();
    svc->Unref();

    EXPECT_DOUBLE_EQ(pr.a_sum, pr.expected_a);
    EXPECT_DOUBLE_EQ(pr.b_sum, pr.expected_b);
    if (fp_control_ok) {
        EXPECT_EQ(pr.a_mode, FE_UPWARD);
        EXPECT_GT(pr.a_round, 1.0);
        EXPECT_EQ(pr.b_initial_mode, FE_TONEAREST);
        EXPECT_EQ(pr.b_mode, FE_DOWNWARD);
        EXPECT_EQ(pr.b_round, 1.0);
    }

    std::fesetround(FE_TONEAREST);
}

#undef FP_VALUE_LIST
#undef FP_FOR_EACH
#undef FP_DECL_ITEM
#undef FP_ACC_ITEM
} // namespace

#endif // !_MSC_VER
