/*
 * Microbenchmark for the CPU-specific primitives in exlib/include/qstring.h.
 *
 * The *_scalar / old_* helpers reproduce what the header did before the SIMD
 * and Two-Way changes, so the test prints a before/after throughput for the
 * exact same buffers:
 *
 *   qmemchr / qmemcmp / qmemmem on char16_t   scalar loop -> NEON / SSE2
 *   qmemmem on char                           libc memmem (POSIX) or the old
 *                                             memcmp-per-offset loop (Windows)
 *                                             -> memchr candidates + Two-Way
 *
 * Only the sign of qmemcmp is part of its contract, so the checks compare
 * signs.  Timings are indicative and deliberately not asserted: running the
 * number on another machine must not make the suite fail.
 */

#include "gtest/gtest.h"
#include "exlib/include/qstring.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

// C++20 deprecates ++/-- and compound assignment on volatile objects.  Both
// counters have to stay volatile so the measured loops cannot be optimized away,
// so they are updated with plain reads and stores instead.
volatile size_t g_sink;

struct phase_counter {
    volatile size_t value = 0;

    // Post-increment returning the previous value, so `g_phase++ & 1` keeps
    // alternating the buffer offset between two alignments.
    size_t operator++(int)
    {
        size_t current = value;
        value = current + 1;
        return current;
    }
};

static phase_counter g_phase;

static void sink_add(size_t value)
{
    g_sink = g_sink + value;
}

static double now_sec()
{
    return std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch())
               .count();
}

// Runs f() until ~10 ms have elapsed, folds the result into g_sink so the
// call cannot be optimized out, and prints ns/op plus GB/s.
template <class F>
static void bench(const char* label, size_t bytes_per_call, F&& f)
{
    size_t iters = 1;
    double dt = 0;

    for (;;) {
        double t0 = now_sec();
        size_t acc = 0;
        for (size_t i = 0; i < iters; i++)
            acc += f();
        dt = now_sec() - t0;
        sink_add(acc);

        if (dt > 0.01 || iters > ((size_t)1 << 24))
            break;
        iters <<= 1;
    }

    double ns = dt * 1e9 / (double)iters;
    double gbs = bytes_per_call ? (double)bytes_per_call * (double)iters / dt / 1e9 : 0;
    std::printf("  %-30s %10.1f ns %8.2f GB/s\n", label, ns, gbs);
}

// ---------------------------------------------------------------- references

template <typename T>
static const T* ref_memchr(const T* s, T c, size_t n)
{
    while (n--) {
        if (*s == c)
            return s;
        s++;
    }
    return NULL;
}

template <typename T>
static int32_t ref_memcmp(const T* a, const T* b, size_t n)
{
    if (a == b)
        return 0;

    while (n--) {
        if (*a < *b)
            return -1;
        if (*a > *b)
            return 1;
        a++;
        b++;
    }
    return 0;
}

// The old portable qmemmem: one memcmp per offset.  This is what wide strings
// still used, and what Windows used for char.
template <typename T>
static const T* old_memmem(const T* h, size_t hn, const T* n, size_t nn)
{
    while (hn >= nn) {
        if (memcmp(h, n, nn * sizeof(T)) == 0)
            return h;
        h++;
        hn--;
    }
    return NULL;
}

static const char* old_char_memmem(const char* h, size_t hn, const char* n, size_t nn)
{
#if defined(_WIN32)
    return old_memmem(h, hn, n, nn);
#else
    if (nn == 0)
        return h;
    if (hn < nn)
        return NULL;
    return (const char*)memmem(h, hn, n, nn);
#endif
}

static size_t as_index(const void* p, const void* base)
{
    return p ? (size_t)((const char*)p - (const char*)base) : exlib::basic_string<char>::npos;
}

} // namespace

TEST(exlib_qstring_perf, memchr_wide)
{
    const size_t N = 16 * 1024; // elements
    std::vector<char16_t> v(N, 'a');
    char16_t needle = 0x1234;

    ASSERT_EQ(exlib::qmemchr(v.data(), needle, N), nullptr);

    std::printf("[qstring perf] qmemchr<char16_t>, %zu KiB, needle absent\n", N * sizeof(char16_t) / 1024);
    bench("scalar loop", N * sizeof(char16_t), [&] {
        return as_index(ref_memchr(v.data() + (g_phase++ & 1), needle, N - 1), v.data());
    });
    bench("qmemchr (NEON/SSE2)", N * sizeof(char16_t), [&] {
        return as_index(exlib::qmemchr(v.data() + (g_phase++ & 1), needle, N - 1), v.data());
    });

    v[N - 1] = needle;
    ASSERT_EQ(exlib::qmemchr(v.data(), needle, N), v.data() + N - 1);

    std::printf("[qstring perf] qmemchr<char16_t>, %zu KiB, needle at end\n", N * sizeof(char16_t) / 1024);
    bench("scalar loop", N * sizeof(char16_t), [&] {
        return as_index(ref_memchr(v.data() + (g_phase++ & 1), needle, N - 1), v.data());
    });
    bench("qmemchr (NEON/SSE2)", N * sizeof(char16_t), [&] {
        return as_index(exlib::qmemchr(v.data() + (g_phase++ & 1), needle, N - 1), v.data());
    });
}

TEST(exlib_qstring_perf, memcmp_wide)
{
    const size_t N = 16 * 1024; // elements
    std::vector<char16_t> a(N, 'a');
    std::vector<char16_t> b(a);

    ASSERT_EQ(exlib::qmemcmp(a.data(), b.data(), N), 0);

    std::printf("[qstring perf] qmemcmp<char16_t>, %zu KiB x2, equal\n", N * sizeof(char16_t) / 1024);
    bench("scalar loop", N * sizeof(char16_t) * 2, [&] {
        return (size_t)(ref_memcmp(a.data() + (g_phase++ & 1), b.data(), N - 1) + 1);
    });
    bench("qmemcmp (NEON/SSE2)", N * sizeof(char16_t) * 2, [&] {
        return (size_t)(exlib::qmemcmp(a.data() + (g_phase++ & 1), b.data(), N - 1) + 1);
    });

    // The last element differs: both paths must scan the whole buffer and
    // return the same sign.
    b[N - 1] = 'b';
    ASSERT_LT(exlib::qmemcmp(a.data(), b.data(), N), 0);
    ASSERT_LT(ref_memcmp(a.data(), b.data(), N), 0);

    std::printf("[qstring perf] qmemcmp<char16_t>, %zu KiB x2, last differs\n", N * sizeof(char16_t) / 1024);
    bench("scalar loop", N * sizeof(char16_t) * 2, [&] {
        return (size_t)(ref_memcmp(a.data() + (g_phase++ & 1), b.data(), N - 1) + 1);
    });
    bench("qmemcmp (NEON/SSE2)", N * sizeof(char16_t) * 2, [&] {
        return (size_t)(exlib::qmemcmp(a.data() + (g_phase++ & 1), b.data(), N - 1) + 1);
    });
}

TEST(exlib_qstring_perf, memmem_wide)
{
    const size_t N = 16 * 1024;
    const char16_t needle[] = u"needleNeedle";
    const size_t nn = sizeof(needle) / sizeof(needle[0]) - 1;

    std::vector<char16_t> v(N, 'x');

    ASSERT_EQ(exlib::qmemmem(v.data(), N, needle, nn), nullptr);

    std::printf("[qstring perf] qmemmem<char16_t>, %zu KiB, needle absent\n", N * sizeof(char16_t) / 1024);
    bench("memcmp per offset", N * sizeof(char16_t), [&] {
        return as_index(old_memmem(v.data() + (g_phase++ & 1), N - 1, needle, nn), v.data());
    });
    bench("qmemmem (NEON/SSE2)", N * sizeof(char16_t), [&] {
        return as_index(exlib::qmemmem(v.data() + (g_phase++ & 1), N - 1, needle, nn), v.data());
    });

    memcpy(v.data() + N - nn, needle, nn * sizeof(char16_t));
    ASSERT_EQ(exlib::qmemmem(v.data(), N, needle, nn), v.data() + N - nn);

    std::printf("[qstring perf] qmemmem<char16_t>, %zu KiB, needle at end\n", N * sizeof(char16_t) / 1024);
    bench("memcmp per offset", N * sizeof(char16_t), [&] {
        return as_index(old_memmem(v.data() + (g_phase++ & 1), N - 1, needle, nn), v.data());
    });
    bench("qmemmem (NEON/SSE2)", N * sizeof(char16_t), [&] {
        return as_index(exlib::qmemmem(v.data() + (g_phase++ & 1), N - 1, needle, nn), v.data());
    });
}

TEST(exlib_qstring_perf, memmem_char)
{
    const size_t N = 64 * 1024;
    const char* needle = "needleNeedle";
    const size_t nn = strlen(needle);

    std::vector<char> v(N, 'x');

    ASSERT_EQ(exlib::qmemmem(v.data(), N, needle, nn), nullptr);

    std::printf("[qstring perf] qmemmem<char>, %zu KiB, needle absent\n", N / 1024);
    bench("old (libc/naive)", N, [&] {
        return as_index(old_char_memmem(v.data() + (g_phase++ & 1), N - 1, needle, nn), v.data());
    });
    bench("qmemmem (memchr+TwoWay)", N, [&] {
        return as_index(exlib::qmemmem(v.data() + (g_phase++ & 1), N - 1, needle, nn), v.data());
    });

    memcpy(v.data() + N - nn, needle, nn);
    ASSERT_EQ(exlib::qmemmem(v.data(), N, needle, nn), v.data() + N - nn);

    std::printf("[qstring perf] qmemmem<char>, %zu KiB, needle at end\n", N / 1024);
    bench("old (libc/naive)", N, [&] {
        return as_index(old_char_memmem(v.data() + (g_phase++ & 1), N - 1, needle, nn), v.data());
    });
    bench("qmemmem (memchr+TwoWay)", N, [&] {
        return as_index(exlib::qmemmem(v.data() + (g_phase++ & 1), N - 1, needle, nn), v.data());
    });

    // Every offset matches all but the final byte: the pattern that makes a
    // memcmp-per-candidate search quadratic.
    std::vector<char> patho(N, 'a');
    std::vector<char> bad(63, 'a');
    bad.push_back('b');

    std::printf("[qstring perf] qmemmem<char>, %zu KiB, prefix-only matches\n", N / 1024);
    bench("old (libc/naive)", N, [&] {
        return as_index(old_char_memmem(patho.data() + (g_phase++ & 1), N - 1, bad.data(), bad.size()), patho.data());
    });
    bench("qmemmem (memchr+TwoWay)", N, [&] {
        return as_index(exlib::qmemmem(patho.data() + (g_phase++ & 1), N - 1, bad.data(), bad.size()), patho.data());
    });
}
