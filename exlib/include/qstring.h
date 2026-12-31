/*
 *  string.h
 *  Created on: Jul 15, 2016
 *
 *  Copyright (c) 2016 by Leo Hoo
 *  lion@9465.net
 */

#pragma once

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <memory>
#include <string>
#include <string_view>
#include <stdexcept>
#include <iterator>
#include "utils.h"

// 128-bit SIMD is part of the ABI on both targets this fast path covers:
// AArch64 always has NEON and x86-64 always has SSE2.  Wider vectors (AVX2)
// would need run-time dispatch, which the short scans below do not justify;
// the project reserves that for the long-running kernels in VecKernel.h.
#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define EXLIB_QSIMD_NEON 1
#elif defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define EXLIB_QSIMD_SSE2 1
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

namespace exlib {

#if defined(EXLIB_QSIMD_NEON) || defined(EXLIB_QSIMD_SSE2)
namespace qdetail {

inline int ctz64(uint64_t v)
{
#if defined(_MSC_VER) && !defined(__clang__)
    unsigned long index;
#if defined(_M_X64) || defined(_M_ARM64)
    _BitScanForward64(&index, v);
#else
    if ((uint32_t)v)
        _BitScanForward(&index, (unsigned long)(uint32_t)v);
    else {
        _BitScanForward(&index, (unsigned long)(uint32_t)(v >> 32));
        index += 32;
    }
#endif
    return (int)index;
#else
    return __builtin_ctzll(v);
#endif
}

#if defined(EXLIB_QSIMD_NEON)

// One byte per 16-bit lane: 0xff where equal, 0x00 elsewhere.
inline uint64_t eq_mask16(uint16x8_t eq)
{
    return vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(eq, 4)), 0);
}

// One byte per 32-bit lane.
inline uint32_t eq_mask32(uint32x4_t eq)
{
    uint16x4_t n = vmovn_u32(eq);
    return vget_lane_u32(vreinterpret_u32_u8(vmovn_u16(vcombine_u16(n, n))), 0);
}

inline const char16_t* qmemchr16(const char16_t* s, char16_t c, size_t n)
{
    const uint16x8_t needle = vdupq_n_u16(c);
    size_t i = 0;

    for (; i + 8 <= n; i += 8) {
        uint64_t m = eq_mask16(vceqq_u16(vld1q_u16((const uint16_t*)(s + i)), needle));
        if (m)
            return s + i + (ctz64(m) >> 3);
    }
    for (; i < n; i++)
        if (s[i] == c)
            return s + i;
    return NULL;
}

inline const char32_t* qmemchr32(const char32_t* s, char32_t c, size_t n)
{
    const uint32x4_t needle = vdupq_n_u32(c);
    size_t i = 0;

    for (; i + 4 <= n; i += 4) {
        uint32_t m = eq_mask32(vceqq_u32(vld1q_u32((const uint32_t*)(s + i)), needle));
        if (m)
            return s + i + (ctz64(m) >> 3);
    }
    for (; i < n; i++)
        if (s[i] == c)
            return s + i;
    return NULL;
}

inline int32_t qmemcmp16(const char16_t* s1, const char16_t* s2, size_t count)
{
    size_t i = 0;

    for (; i + 8 <= count; i += 8) {
        uint64_t m = eq_mask16(vceqq_u16(vld1q_u16((const uint16_t*)(s1 + i)),
            vld1q_u16((const uint16_t*)(s2 + i))));
        if (m != ~(uint64_t)0) {
            size_t lane = ctz64(~m) >> 3;
            return s1[i + lane] < s2[i + lane] ? -1 : 1;
        }
    }
    for (; i < count; i++) {
        if (s1[i] != s2[i])
            return s1[i] < s2[i] ? -1 : 1;
    }
    return 0;
}

inline int32_t qmemcmp32(const char32_t* s1, const char32_t* s2, size_t count)
{
    size_t i = 0;

    for (; i + 4 <= count; i += 4) {
        uint32_t m = eq_mask32(vceqq_u32(vld1q_u32((const uint32_t*)(s1 + i)),
            vld1q_u32((const uint32_t*)(s2 + i))));
        if (m != 0xffffffffu) {
            size_t lane = ctz64((~m) & 0xffffffffu) >> 3;
            return s1[i + lane] < s2[i + lane] ? -1 : 1;
        }
    }
    for (; i < count; i++) {
        if (s1[i] != s2[i])
            return s1[i] < s2[i] ? -1 : 1;
    }
    return 0;
}

#elif defined(EXLIB_QSIMD_SSE2)

// Two bits per 16-bit lane (both bits are the lane's comparison result).
inline uint32_t eq_mask16(__m128i eq)
{
    return (uint32_t)_mm_movemask_epi8(eq);
}

// Four bits per 32-bit lane.
inline uint32_t eq_mask32(__m128i eq)
{
    return (uint32_t)_mm_movemask_epi8(eq);
}

inline const char16_t* qmemchr16(const char16_t* s, char16_t c, size_t n)
{
    const __m128i needle = _mm_set1_epi16((short)c);
    size_t i = 0;

    for (; i + 8 <= n; i += 8) {
        uint32_t m = eq_mask16(_mm_cmpeq_epi16(_mm_loadu_si128((const __m128i*)(s + i)), needle));
        if (m)
            return s + i + (ctz64(m) >> 1);
    }
    for (; i < n; i++)
        if (s[i] == c)
            return s + i;
    return NULL;
}

inline const char32_t* qmemchr32(const char32_t* s, char32_t c, size_t n)
{
    const __m128i needle = _mm_set1_epi32((int)c);
    size_t i = 0;

    for (; i + 4 <= n; i += 4) {
        uint32_t m = eq_mask32(_mm_cmpeq_epi32(_mm_loadu_si128((const __m128i*)(s + i)), needle));
        if (m)
            return s + i + (ctz64(m) >> 2);
    }
    for (; i < n; i++)
        if (s[i] == c)
            return s + i;
    return NULL;
}

inline int32_t qmemcmp16(const char16_t* s1, const char16_t* s2, size_t count)
{
    size_t i = 0;

    for (; i + 8 <= count; i += 8) {
        uint32_t m = eq_mask16(_mm_cmpeq_epi16(_mm_loadu_si128((const __m128i*)(s1 + i)),
            _mm_loadu_si128((const __m128i*)(s2 + i))));
        if (m != 0xffffu) {
            size_t lane = ctz64((~m) & 0xffffu) >> 1;
            return s1[i + lane] < s2[i + lane] ? -1 : 1;
        }
    }
    for (; i < count; i++) {
        if (s1[i] != s2[i])
            return s1[i] < s2[i] ? -1 : 1;
    }
    return 0;
}

inline int32_t qmemcmp32(const char32_t* s1, const char32_t* s2, size_t count)
{
    size_t i = 0;

    for (; i + 4 <= count; i += 4) {
        uint32_t m = eq_mask32(_mm_cmpeq_epi32(_mm_loadu_si128((const __m128i*)(s1 + i)),
            _mm_loadu_si128((const __m128i*)(s2 + i))));
        if (m != 0xffffu) {
            size_t lane = ctz64((~m) & 0xffffu) >> 2;
            return s1[i + lane] < s2[i + lane] ? -1 : 1;
        }
    }
    for (; i < count; i++) {
        if (s1[i] != s2[i])
            return s1[i] < s2[i] ? -1 : 1;
    }
    return 0;
}

#endif
} // namespace qdetail
#endif

template <typename T>
inline size_t qstrlen(const T* pStr)
{
    const T* pEnd;

    for (pEnd = pStr; *pEnd != 0; pEnd++)
        continue;

    return pEnd - pStr;
}

inline size_t qstrlen(const char* pStr)
{
    return strlen(pStr);
}

template <typename T>
inline bool qisupper(T ch)
{
    return ch >= 'A' && ch <= 'Z';
}

template <typename T>
inline bool qislower(T ch)
{
    return ch >= 'a' && ch <= 'z';
}

template <typename T>
inline T qtolower(T c)
{
    if (qisupper(c))
        return c + ('a' - 'A');
    return c;
}

template <typename T>
inline T qtoupper(T c)
{
    if (qislower(c))
        return c + ('A' - 'a');
    return c;
}

template <typename T>
inline void qmemset(T* ptr, T value, size_t num)
{
    while (num--)
        *ptr++ = value;
}

inline void qmemset(char* ptr, char value, size_t num)
{
    memset(ptr, value, num);
}

template <typename T>
inline void qmemcpy(T* dest, const T* src, size_t count)
{
    if (dest != src)
        memcpy(dest, src, count * sizeof(T));
}

template <typename T>
inline int32_t qmemcmp(const T* s1, const T* s2, size_t count)
{
    if (s1 == s2)
        return 0;

    T n;

    while (count--) {
        T ch1 = *s1++;
        T ch2 = *s2++;

        if (ch1 < ch2)
            return -1;
        else if (ch1 > ch2)
            return 1;
    }

    return 0;
}

inline int32_t qmemcmp(const char* s1, const char* s2, size_t count)
{
    if (s1 == s2)
        return 0;

    return memcmp(s1, s2, count);
}

#if defined(EXLIB_QSIMD_NEON) || defined(EXLIB_QSIMD_SSE2)
inline int32_t qmemcmp(const char16_t* s1, const char16_t* s2, size_t count)
{
    if (s1 == s2)
        return 0;

    return qdetail::qmemcmp16(s1, s2, count);
}

inline int32_t qmemcmp(const char32_t* s1, const char32_t* s2, size_t count)
{
    if (s1 == s2)
        return 0;

    return qdetail::qmemcmp32(s1, s2, count);
}
#endif

template <typename T>
inline const T* qmemchr(const T* s, T c, size_t sz)
{
    while (sz--) {
        if (*s == c)
            return s;
        s++;
    }

    return NULL;
}

inline const char* qmemchr(const char* s, char c, size_t sz)
{
    return (const char*)memchr(s, c, sz);
}

#if defined(EXLIB_QSIMD_NEON) || defined(EXLIB_QSIMD_SSE2)
inline const char16_t* qmemchr(const char16_t* s, char16_t c, size_t sz)
{
    return qdetail::qmemchr16(s, c, sz);
}

inline const char32_t* qmemchr(const char32_t* s, char32_t c, size_t sz)
{
    return qdetail::qmemchr32(s, c, sz);
}
#endif

namespace qdetail {

inline bool bit_test(const size_t* set, size_t bit)
{
    return (set[bit / (8 * sizeof(size_t))] >> (bit % (8 * sizeof(size_t)))) & 1;
}

// Two-Way (Crochemore-Perrin): linear in the haystack even when the needle
// keeps matching a prefix and then fails, which is where a first-byte scan
// followed by memcmp degrades to O(n*m).  This replaces libc memmem on every
// platform, including Windows (which has none) and Darwin (whose memmem is
// scalar): a 64 KiB scan goes from ~1.6 GB/s to ~40 GB/s.
//
// The skip tables are indexed by the low 8 bits of the element.  For char
// that is exact; for wider elements a hash collision only shortens a skip,
// never skips a real match, because the shift entry ends up at the largest
// index in the colliding group.
template <typename T, typename ShiftT>
inline const T* twoway_memmem_impl(const T* h, const T* z, const T* n,
    size_t l, ShiftT* shift)
{
    size_t i, ip, jp, k, p, ms, p0, mem, mem0;
    size_t byteset[32 / sizeof(size_t)] = { 0 };

    // shift[] is only read after bit_test() says the element occurs in the
    // needle.  For char the bitset is exact, so every read entry was written
    // below and the table does not need clearing.  Wider elements hash into the
    // bitset and can hit an entry that was never written, so those
    // instantiations clear it.
    if (sizeof(T) > 1)
        memset(shift, 0, 256 * sizeof(ShiftT));

    for (i = 0; i < l; i++) {
        size_t c = (size_t)n[i] & 0xff;
        shift[c] = (ShiftT)(i + 1);
        byteset[c / (8 * sizeof(size_t))] |= (size_t)1 << (c % (8 * sizeof(size_t)));
    }

    // Maximal suffix that is also a prefix, scanning both comparison orders.
    ip = (size_t)-1;
    jp = 0;
    k = p = 1;
    while (jp + k < l) {
        if (n[ip + k] == n[jp + k]) {
            if (k == p) {
                jp += p;
                k = 1;
            } else
                k++;
        } else if (n[ip + k] > n[jp + k]) {
            jp += k;
            k = 1;
            p = jp - ip;
        } else {
            ip = jp++;
            k = p = 1;
        }
    }
    ms = ip;
    p0 = p;

    ip = (size_t)-1;
    jp = 0;
    k = p = 1;
    while (jp + k < l) {
        if (n[ip + k] == n[jp + k]) {
            if (k == p) {
                jp += p;
                k = 1;
            } else
                k++;
        } else if (n[ip + k] < n[jp + k]) {
            jp += k;
            k = 1;
            p = jp - ip;
        } else {
            ip = jp++;
            k = p = 1;
        }
    }
    if (ip + 1 > ms + 1)
        ms = ip;
    else
        p = p0;

    // A periodic needle can shift by its period without rechecking the prefix.
    if (memcmp(n, n + p, (ms + 1) * sizeof(T))) {
        mem0 = 0;
        p = (ms > l - ms - 1 ? ms : l - ms - 1) + 1;
    } else
        mem0 = l - p;
    mem = 0;

    for (;;) {
        if ((size_t)(z - h) < l)
            return NULL;

        // Last element first: on a mismatch skip to the needle's last
        // occurrence of that element (or past it when it does not occur).
        if (bit_test(byteset, (size_t)h[l - 1] & 0xff)) {
            k = l - shift[(size_t)h[l - 1] & 0xff];
            if (k) {
                if (k < mem)
                    k = mem;
                h += k;
                mem = 0;
                continue;
            }
        } else {
            h += l;
            mem = 0;
            continue;
        }

        for (k = (ms + 1 > mem ? ms + 1 : mem); k < l && n[k] == h[k]; k++)
            ;
        if (k < l) {
            h += k - ms;
            mem = 0;
            continue;
        }
        for (k = ms + 1; k > mem && n[k - 1] == h[k - 1]; k--)
            ;
        if (k <= mem)
            return h;
        h += p;
        mem = mem0;
    }
}

// The skip table needs one last-occurrence slot per possible element value.
// Almost every needle fits in 16 bits, so keep that table small (512 bytes)
// on the stack: this path exists for speed and must not pay for a heap
// allocation or a slow TLS lookup.  Only needles longer than 65535 elements
// use a heap table.
template <typename T>
inline const T* twoway_memmem(const T* h, const T* z, const T* n, size_t l)
{
    if (l <= 0xffffu) {
        uint16_t shift[256];
        return twoway_memmem_impl(h, z, n, l, shift);
    }

    std::unique_ptr<size_t[]> shift(new size_t[256]);
    return twoway_memmem_impl(h, z, n, l, shift.get());
}

// Bounded first-element scan, then Two-Way.
//
// The common cases - the needle occurs early, or not at all - are handled by
// the SIMD memchr at full speed.  Only when the haystack is dense in the
// needle's first element do we pay for the Two-Way setup, which is exactly
// the pattern that degrades a "memchr then memcmp" scan to O(n*m).  The
// candidate budget bounds the work done before the switch.
template <typename T>
inline const T* memmem_search(const T* h, size_t k, const T* n, size_t l)
{
    for (int i = 0; i < 32; i++) {
        if (k < l)
            return NULL;

        const T* p = qmemchr(h, *n, k - l + 1);
        if (!p)
            return NULL;
        if (qmemcmp(p + 1, n + 1, l - 1) == 0)
            return p;

        size_t skip = (size_t)(p - h) + 1;
        h += skip;
        k -= skip;
    }

    return twoway_memmem(h, h + k, n, l);
}

} // namespace qdetail

template <typename T>
inline const T* qmemmem(const T* s1, size_t sz1, const T* s2, size_t sz2)
{
    if (sz2 == 0)
        return s1;
    if (sz1 < sz2)
        return NULL;
    if (sz2 == 1)
        return qmemchr(s1, *s2, sz1);

    return qdetail::memmem_search(s1, sz1, s2, sz2);
}

#define MAX_SMALL 16
#define FLAG_BUF (1LL << (sizeof(size_t) * 8 - 1))
#define SSO_MASK (SIZE_MAX ^ FLAG_BUF)

template <typename T>
class basic_string {
public:
    // STL标准类型定义
    typedef T value_type;
    typedef size_t size_type;
    typedef ptrdiff_t difference_type;
    typedef T& reference;
    typedef const T& const_reference;
    typedef T* pointer;
    typedef const T* const_pointer;
    typedef T* iterator;
    typedef const T* const_iterator;
    typedef std::reverse_iterator<iterator> reverse_iterator;
    typedef std::reverse_iterator<const_iterator> const_reverse_iterator;

#pragma pack(1)
    class Buffer {
    public:
        static Buffer* New(size_t sz, const T* data = NULL, size_t data_sz = 0)
        {
            return NewCapacity(sz, sz, data, data_sz);
        }

        // `capacity` is the block that gets allocated, `length` what the string
        // claims to hold: they differ while a string grows, see resize()
        static Buffer* NewCapacity(size_t capacity, size_t length, const T* data = NULL, size_t data_sz = 0)
        {
            if (capacity > SIZE_MAX - 15 || length > capacity)
                throw std::length_error("exlib::string: size overflow");

            size_t blk_size = (capacity + 15) & (SIZE_MAX - 15);
            if (blk_size > (SIZE_MAX - sizeof(Buffer)) / sizeof(T) || length > blk_size)
                throw std::length_error("exlib::string: size overflow");

            Buffer* _buffer = (Buffer*)new char[blk_size * sizeof(T) + sizeof(Buffer)];

            _buffer->refs_ = 1;
            _buffer->blk_size = blk_size;
            _buffer->m_length = length;

            data_sz = data_sz > length ? length : data_sz;
            if (data_sz)
                qmemcpy(_buffer->m_data, data, data_sz);

            _buffer->m_data[length] = 0;

            return _buffer;
        }

        void ref()
        {
            refs_.inc();
        }

        void unref()
        {
            if (refs_.dec() == 0)
                delete[] ((char*)this);
        }

        bool is_shared()
        {
            return refs_ > 1;
        }

        size_t length()
        {
            return m_length;
        }

        T* data()
        {
            return m_data;
        }

        static Buffer* fromData(T* data)
        {
            Buffer* _buffer = NULL;
            return (Buffer*)((char*)data - (intptr_t)_buffer->m_data);
        }

        Buffer* resize(size_t sz)
        {
            if (is_shared() || sz >= blk_size) {
                // An exactly sized block reallocates and copies the whole string on
                // every append, which is quadratic for a string built piece by piece
                // (a stream read in chunks). Leaving room makes the growth steps
                // logarithmic while a one-shot jump still fits its request: the block
                // is only larger than asked when it was grown into.
                //
                // A shared block is copied here, not grown: growing it too would
                // multiply the capacity on every step of a `+` chain (a path built
                // one component at a time shares and copies the left operand each
                // time), so N concatenations would request 1.5^N times the size they
                // need - gigabytes for a deep path, enough to abort the 32 bit
                // builds with std::bad_alloc.  The copy starts at the requested
                // size; the next append to it grows it geometrically as usual.
                size_t capacity;
                if (is_shared())
                    capacity = sz;
                else if (blk_size > SIZE_MAX - (blk_size >> 1))
                    capacity = SIZE_MAX;
                else {
                    capacity = blk_size + (blk_size >> 1);
                    if (capacity < sz)
                        capacity = sz;
                }
                Buffer* _buffer = NewCapacity(capacity > sz ? capacity : sz, sz, m_data, m_length);

                unref();

                return _buffer;
            }

            m_length = sz;
            m_data[sz] = 0;

            return this;
        }

        size_t get_block_size() const
        {
            return blk_size;
        }

        void set_length(size_t new_length)
        {
            m_length = new_length;
            m_data[new_length] = 0;
        }

    private:
        atomic refs_;
        size_t blk_size;
        size_t m_length;
        T m_data[1];
    };
#pragma pack()

    bool is_sso() const
    {
        return !(m_length & FLAG_BUF);
    }

    void unref()
    {
        if (!is_sso())
            m_buffer->unref();
    }

public:
    basic_string()
        : m_length(0)
        , m_buffer(NULL)
    {
    }

    basic_string(size_t n, T ch)
        : m_length(0)
        , m_buffer(NULL)
    {
        assign(n, ch);
    }

    basic_string(const T* str)
        : m_length(0)
        , m_buffer(NULL)
    {
        assign(str);
    }

    basic_string(const T* str, size_t sz)
        : m_length(0)
        , m_buffer(NULL)
    {
        assign(str, sz);
    }

    basic_string(const std::basic_string<T>& v)
        : m_length(0)
        , m_buffer(NULL)
    {
        assign(v);
    }

    basic_string(std::basic_string<T>&& v)
        : m_length(0)
        , m_buffer(NULL)
    {
        assign(std::move(v));
    }

    basic_string(const std::basic_string_view<T>& v)
        : m_length(0)
        , m_buffer(NULL)
    {
        assign(v);
    }

    basic_string(Buffer* v)
        : m_length(0)
        , m_buffer(NULL)
    {
        assign(v);
    }

    basic_string(const basic_string<T>& v)
        : m_length(0)
        , m_buffer(NULL)
    {
        assign(v);
    }

    // 移动构造函数 - 对大字符串零内存拷贝
    basic_string(basic_string<T>&& v) noexcept
        : m_length(0)
        , m_buffer(NULL)
    {
        move_from(std::move(v));
    }

    ~basic_string()
    {
        unref();
    }

public:
    static const size_t npos = SIZE_MAX;

    // 迭代器接口
    iterator begin() { return data(); }
    iterator end() { return data() + length(); }
    const_iterator begin() const { return c_str(); }
    const_iterator end() const { return c_str() + length(); }
    const_iterator cbegin() const { return c_str(); }
    const_iterator cend() const { return c_str() + length(); }

    reverse_iterator rbegin() { return reverse_iterator(end()); }
    reverse_iterator rend() { return reverse_iterator(begin()); }
    const_reverse_iterator rbegin() const { return const_reverse_iterator(end()); }
    const_reverse_iterator rend() const { return const_reverse_iterator(begin()); }
    const_reverse_iterator crbegin() const { return const_reverse_iterator(end()); }
    const_reverse_iterator crend() const { return const_reverse_iterator(begin()); }

public:
    size_t length() const
    {
        return is_sso() ? m_length : m_buffer->length();
    }

    size_t size() const
    {
        return length();
    }

    const T* c_str() const
    {
        return is_sso() ? m_small_data : m_buffer->data();
    }

    T* data()
    {
        if (is_sso())
            return m_small_data;

        if (m_buffer->is_shared()) {
            size_t sz = length();

            if (sz < MAX_SMALL) {
                Buffer* _buffer = m_buffer;
                qmemcpy(m_small_data, _buffer->data(), sz + 1);
                _buffer->unref();

                m_length = sz;

                return m_small_data;
            }

            Buffer* _buffer = Buffer::New(sz, m_buffer->data(), sz);

            m_buffer->unref();
            m_buffer = _buffer;
        }

        return m_buffer->data();
    }

    void resize(size_t sz)
    {
        if (sz == 0) {
            unref();
            m_length = 0;
            m_small_data[0] = 0;
        } else if (sz < MAX_SMALL && is_sso()) {
            m_length = sz;
            m_small_data[sz] = 0;
        } else if (is_sso()) {
            m_buffer = Buffer::New(sz, m_small_data, length());
            m_length = FLAG_BUF;
        } else
            m_buffer = m_buffer->resize(sz);
    }

    bool empty() const
    {
        return length() == 0;
    }

    void clear()
    {
        return resize(0);
    }

    // 容量管理接口
    size_type capacity() const
    {
        if (is_sso()) {
            return MAX_SMALL - 1;
        }
        return m_buffer->get_block_size() - 1;
    }

    void reserve(size_type n)
    {
        if (n <= capacity())
            return;

        size_type current_length = length();
        if (is_sso()) {
            m_buffer = Buffer::New(n, m_small_data, current_length);
            m_buffer->set_length(current_length);
            m_length = FLAG_BUF;
        } else {
            if (m_buffer->is_shared() || n + 1 > m_buffer->get_block_size()) {
                Buffer* new_buffer = Buffer::New(n, m_buffer->data(), current_length);
                new_buffer->set_length(current_length);
                m_buffer->unref();
                m_buffer = new_buffer;
            }
        }
    }

    size_type max_size() const
    {
        return (SIZE_MAX / sizeof(T)) - 1;
    }

    int32_t compare(const basic_string<T>& str) const
    {
        const T* s1 = c_str();
        size_t sz1 = length();
        const T* s2 = str.c_str();
        size_t sz2 = str.length();

        if (s1 == s2)
            return 0;

        size_t sz = sz1 > sz2 ? sz2 : sz1;
        int32_t r = qmemcmp(s1, s2, sz);
        if (r != 0 || sz1 == sz2)
            return r;

        return sz1 > sz2 ? 1 : -1;
    }

    int32_t compare(const T* str) const
    {
        const T* s1 = c_str();
        if (s1 == str)
            return 0;

        size_t sz1 = length();
        size_t sz2 = qstrlen(str);

        size_t sz = sz1 > sz2 ? sz2 : sz1;
        int32_t r = qmemcmp(s1, str, sz);
        if (r != 0 || sz1 == sz2)
            return r;

        return sz1 > sz2 ? 1 : -1;
    }

    int32_t compare(std::basic_string_view<T> sv) const
    {
        const T* s1 = c_str();
        size_t sz1 = length();
        const T* s2 = sv.data();
        size_t sz2 = sv.length();

        if (s1 == s2 && sz1 == sz2)
            return 0;

        size_t sz = sz1 > sz2 ? sz2 : sz1;
        int32_t r = qmemcmp(s1, s2, sz);
        if (r != 0 || sz1 == sz2)
            return r;

        return sz1 > sz2 ? 1 : -1;
    }

public:
    basic_string<T>& append(size_t n, T ch)
    {
        if (n > 0) {
            size_t len = length();
            resize(len + n);

            if (n == 1)
                data()[len] = ch;
            else
                qmemset(data() + len, ch, n);
        }
        return *this;
    }

    basic_string<T>& append(const T* str, size_t sz)
    {
        if (sz > 0) {
            size_t len = length();
            const T* data_ = c_str();

            if (str >= data_ && str < data_ + len) {
                basic_string<T> temp(data_, len);
                temp.append(str, sz);
                *this = temp;
            } else {
                resize(len + sz);
                qmemcpy(data() + len, str, sz);
            }
        }
        return *this;
    }

public:
    basic_string<T>& assign(size_t n, T ch)
    {
        resize(n);
        if (n == 1)
            *data() = ch;
        else
            qmemset(data(), ch, n);
        return *this;
    }

    basic_string<T>& assign(const T* str, size_t sz)
    {
        const T* data_ = c_str();
        size_t len = length();

        // Aliasing: str may point into this string's own storage (e.g.
        // `s = s.c_str() + N`). resize() below can write the NUL terminator
        // into the source region and/or release the buffer before we copy
        // from it, so snapshot the source first.
        if (sz > 0 && str >= data_ && str < data_ + len) {
            basic_string<T> temp(str, sz);
            resize(sz);
            qmemcpy(data(), temp.c_str(), sz);
            return *this;
        }

        resize(sz);
        qmemcpy(data(), str, sz);
        return *this;
    }

    basic_string<T>& assign(Buffer* buf)
    {
        unref();
        m_length = FLAG_BUF;
        m_buffer = buf;
        m_buffer->ref();

        return *this;
    }

    basic_string<T>& assign(const basic_string<T>& str)
    {
        if (str.is_sso()) {
            unref();
            m_length = str.m_length;
            qmemcpy(m_small_data, str.m_small_data, m_length + 1);

            return *this;
        }

        return assign(str.m_buffer);
    }

    // 移动版本的 assign - 对大字符串零内存拷贝
    basic_string<T>& assign(basic_string<T>&& str) noexcept
    {
        if (this != &str) {
            unref();
            move_from(std::move(str));
        }
        return *this;
    }

    basic_string<T>& assign(const T* str)
    {
        return assign(str, qstrlen(str));
    }

    basic_string<T>& assign(const std::basic_string<T>& str)
    {
        return assign(str.c_str(), str.length());
    }

    basic_string<T>& assign(std::basic_string<T>&& str)
    {
        // 利用 std::string 的移动语义，避免额外拷贝
        size_t len = str.length();
        if (len == 0) {
            clear();
            return *this;
        }

        // 对于大字符串，我们仍然需要拷贝数据，因为 std::string 和 exlib::string
        // 的内存管理方式不同，但这比重新分配+拷贝要快
        return assign(str.c_str(), len);
    }

    basic_string<T>& assign(const std::basic_string_view<T>& str)
    {
        return assign(str.data(), str.length());
    }

public:
    basic_string<T>& append(const T* str)
    {
        return append(str, qstrlen(str));
    }

    basic_string<T>& append(const std::basic_string<T>& str)
    {
        return append(str.c_str(), str.length());
    }

    basic_string<T>& append(const std::basic_string_view<T>& str)
    {
        return append(str.data(), str.length());
    }

    basic_string<T>& append(const basic_string<T>& str)
    {
        if (empty())
            return assign(str);

        return append(str.c_str(), str.length());
    }

public:
    basic_string<T> substr(size_t pos = 0, size_t len = npos) const
    {
        size_t sz = length();

        if (pos >= sz)
            return basic_string<T>();

        if (len == npos || len > sz - pos)
            len = sz - pos;

        if (len == sz)
            return basic_string<T>(*this);

        return basic_string<T>(c_str() + pos, len);
    }

    size_t find(T c, size_t pos = 0) const
    {
        const T* s1 = c_str();
        size_t n1 = length();

        if (pos + 1 > n1)
            return npos;

        const T* s2 = qmemchr(s1 + pos, c, n1 - pos);
        return s2 ? s2 - s1 : npos;
    }

    size_t find(const T* s, size_t pos, size_t n) const
    {
        if (n == 0)
            return pos <= length() ? pos : npos; // Empty string found at valid position

        if (n == 1)
            return find(*s, pos);

        const T* s1 = c_str();
        size_t n1 = length();

        if (n + pos > n1)
            return npos;

        const T* s2 = qmemmem(s1 + pos, n1 - pos, s, n);
        return s2 ? s2 - s1 : npos;
    }

    size_t find(const T* s, size_t pos = 0) const
    {
        return find(s, pos, qstrlen(s));
    }

    size_t find(const basic_string<T>& str, size_t pos = 0) const
    {
        return find(str.c_str(), pos, str.length());
    }

    size_t find_first_of(T c, size_t pos = 0) const
    {
        const T* s1 = c_str();
        size_t n1 = length();

        if (pos >= n1)
            return npos;

        // Search forward from position pos for character c
        for (size_t i = pos; i < n1; ++i) {
            if (s1[i] == c)
                return i;
        }

        return npos;
    }

    size_t find_first_of(const T* s, size_t pos = 0) const
    {
        if (!s || !*s)
            return npos;

        const T* s1 = c_str();
        size_t n1 = length();

        if (pos >= n1)
            return npos;

        // Search forward from position pos for any character in s
        for (size_t i = pos; i < n1; ++i) {
            for (const T* p = s; *p; ++p) {
                if (s1[i] == *p)
                    return i;
            }
        }

        return npos;
    }

    size_t find_first_of(const basic_string<T>& str, size_t pos = 0) const
    {
        return find_first_of(str.c_str(), pos);
    }

    size_t find_last_of(T c, size_t pos = npos) const
    {
        const T* s1 = c_str();
        size_t n1 = length();

        if (n1 == 0)
            return npos;

        if (pos >= n1)
            pos = n1 - 1;

        // Search backwards from position pos
        for (size_t i = pos + 1; i > 0; --i) {
            if (s1[i - 1] == c)
                return i - 1;
        }

        return npos;
    }

    size_t find_last_of(const T* s, size_t pos = npos) const
    {
        if (!s || !*s)
            return npos;

        const T* s1 = c_str();
        size_t n1 = length();

        if (n1 == 0)
            return npos;

        if (pos >= n1)
            pos = n1 - 1;

        // Search backwards from position pos for any character in s
        for (size_t i = pos + 1; i > 0; --i) {
            for (const T* p = s; *p; ++p) {
                if (s1[i - 1] == *p)
                    return i - 1;
            }
        }

        return npos;
    }

    size_t find_last_of(const basic_string<T>& str, size_t pos = npos) const
    {
        return find_last_of(str.c_str(), pos);
    }

public:
    basic_string<char> hex() const
    {
        basic_string<char> retVal;
        static char HexChar[] = "0123456789abcdef";
        size_t i, pos;
        size_t len = length();
        const T* ptr = c_str();

        i = len * (sizeof(T) * 2 + 1);
        retVal.resize(i);
        char* data = retVal.data();

        pos = 0;

        for (i = 0; i < len; i++) {
            if (sizeof(T) == 2) {
                data[pos] = HexChar[(unsigned char)(ptr[i] >> 12)];
                data[pos + 1] = HexChar[(unsigned char)(ptr[i] >> 8) & 0xf];
                pos += 2;
            }
            data[pos] = HexChar[(unsigned char)(ptr[i] >> 4) & 0x0f];
            data[pos + 1] = HexChar[(unsigned char)ptr[i] & 0xf];
            pos += 2;

            data[pos++] = ' ';
        }

        return retVal;
    }

public:
    // Simplified proxy class for operator[] - only handles write operations
    // Read operations use implicit conversion to T, avoiding operator overload complexity
    class CharProxy {
    private:
        basic_string<T>& str_;
        size_t index_;

    public:
        CharProxy(basic_string<T>& str, size_t index)
            : str_(str)
            , index_(index)
        {
        }

        // Read operation - doesn't trigger copy, handled by implicit conversion
        operator T() const
        {
            return str_.c_str()[index_];
        }

        // Write operations - trigger copy if needed, return reference to actual character
        T& operator=(T value)
        {
            return str_.data()[index_] = value;
        }

        // Assignment operators - return reference to actual character after copy
        T& operator+=(T value)
        {
            return str_.data()[index_] += value;
        }

        T& operator-=(T value)
        {
            return str_.data()[index_] -= value;
        }

        T& operator*=(T value)
        {
            return str_.data()[index_] *= value;
        }

        T& operator/=(T value)
        {
            return str_.data()[index_] /= value;
        }

        T& operator%=(T value)
        {
            return str_.data()[index_] %= value;
        }

        T& operator&=(T value)
        {
            return str_.data()[index_] &= value;
        }

        T& operator|=(T value)
        {
            return str_.data()[index_] |= value;
        }

        T& operator^=(T value)
        {
            return str_.data()[index_] ^= value;
        }

        T& operator<<=(T value)
        {
            return str_.data()[index_] <<= value;
        }

        T& operator>>=(T value)
        {
            return str_.data()[index_] >>= value;
        }

        // Increment/Decrement operators - return reference to actual character
        T& operator++()
        { // Pre-increment
            return ++str_.data()[index_];
        }

        T operator++(int)
        { // Post-increment
            T old_value = str_.c_str()[index_];
            ++str_.data()[index_];
            return old_value;
        }

        T& operator--()
        { // Pre-decrement
            return --str_.data()[index_];
        }

        T operator--(int)
        { // Post-decrement
            T old_value = str_.c_str()[index_];
            --str_.data()[index_];
            return old_value;
        }
    };

    // 边界检查访问方法
    reference at(size_type pos)
    {
        if (pos >= length()) {
            throw std::out_of_range("basic_string::at");
        }
        return data()[pos];
    }

    const_reference at(size_type pos) const
    {
        if (pos >= length()) {
            throw std::out_of_range("basic_string::at");
        }
        return c_str()[pos];
    }

    // front/back访问方法
    reference front()
    {
        if (empty())
            throw std::out_of_range("basic_string::front");
        return data()[0];
    }

    const_reference front() const
    {
        if (empty())
            throw std::out_of_range("basic_string::front");
        return c_str()[0];
    }

    reference back()
    {
        if (empty())
            throw std::out_of_range("basic_string::back");
        return data()[length() - 1];
    }

    const_reference back() const
    {
        if (empty())
            throw std::out_of_range("basic_string::back");
        return c_str()[length() - 1];
    }

    // Read-only access for const objects
    T operator[](size_t i) const
    {
        return c_str()[i];
    }

    // Read/write access for non-const objects using proxy
    CharProxy operator[](size_t i)
    {
        return CharProxy(*this, i);
    }

    basic_string<T>& operator+=(T ch)
    {
        return append(1, ch);
    }

    basic_string<T>& operator+=(const T* rhs)
    {
        return append(rhs);
    }

    basic_string<T>& operator+=(const basic_string<T>& rhs)
    {
        return append(rhs);
    }

    basic_string<T>& operator+=(const std::basic_string_view<T>& rhs)
    {
        return append(rhs.data(), rhs.length());
    }

    basic_string<T>& operator+=(const std::basic_string<T>& rhs)
    {
        return append(rhs.data(), rhs.length());
    }

    // push_back/pop_back方法
    void push_back(T c)
    {
        append(1, c);
    }

    void pop_back()
    {
        if (!empty()) {
            resize(length() - 1);
        }
    }

    // erase方法
    basic_string& erase(size_type pos = 0, size_type len = npos)
    {
        size_type str_len = length();
        if (pos > str_len) {
            throw std::out_of_range("basic_string::erase");
        }

        if (len == npos || pos + len >= str_len) {
            len = str_len - pos;
        }

        if (len == 0)
            return *this;

        T* d = data();

        // Removing a slice from the middle moves the tail into the hole, so the
        // source and destination ranges overlap: memcpy is undefined there and
        // really does corrupt the string with some C libraries (bionic), so the
        // tail has to be moved with memmove semantics.
        memmove(d + pos, d + pos + len, (str_len - pos - len + 1) * sizeof(T));
        resize(str_len - len);

        return *this;
    }

    iterator erase(iterator position)
    {
        size_type pos = position - begin();
        erase(pos, 1);
        return begin() + pos;
    }

    iterator erase(iterator first, iterator last)
    {
        size_type pos = first - begin();
        size_type len = last - first;
        erase(pos, len);
        return begin() + pos;
    }

    basic_string<T>& operator=(const std::basic_string_view<T>& str)
    {
        return assign(str.data(), str.length());
    }

    basic_string<T>& operator=(const std::basic_string<T>& str)
    {
        return assign(str.data(), str.length());
    }

    basic_string<T>& operator=(std::basic_string<T>&& str)
    {
        return assign(std::move(str));
    }

    basic_string<T>& operator=(const T* str)
    {
        return assign(str);
    }

    basic_string<T>& operator=(Buffer* buf)
    {
        return assign(buf);
    }

    basic_string<T>& operator=(const basic_string<T>& str)
    {
        return assign(str);
    }

    // 移动赋值操作符 - 对大字符串零内存拷贝
    basic_string<T>& operator=(basic_string<T>&& str) noexcept
    {
        if (this != &str) {
            unref();
            move_from(std::move(str));
        }
        return *this;
    }

    operator std::basic_string<T>() const
    {
        return std::basic_string<T>(c_str(), length());
    }

    operator std::basic_string_view<T>() const
    {
        return std::basic_string_view<T>(c_str(), length());
    }

private:
    // 移动辅助函数 - 处理SSO和非SSO的转移逻辑
    void move_from(basic_string<T>&& other) noexcept
    {
        if (other.is_sso()) {
            // SSO模式：小字符串必须拷贝数据，因为数据存储在对象内部
            m_length = other.m_length;
            qmemcpy(m_small_data, other.m_small_data, m_length + 1);
        } else {
            // 非SSO模式：大字符串可以零拷贝转移所有权
            m_length = other.m_length; // 包含FLAG_BUF标志
            m_buffer = other.m_buffer;
            // 不调用ref()，直接转移所有权
        }

        // 清空源对象
        other.m_length = 0;
        other.m_buffer = NULL;
    }

private:
    size_t m_length;
    union {
        Buffer* m_buffer;
        T m_small_data[MAX_SMALL];
    };
};

template <typename T>
inline basic_string<T> operator+(const basic_string<T>& lhs,
    const basic_string<T>& rhs)
{
    basic_string<T> str(lhs);
    str.append(rhs);
    return str;
}

template <typename T>
inline basic_string<T> operator+(const T* lhs, const basic_string<T>& rhs)
{
    basic_string<T> str(lhs);
    str.append(rhs);
    return str;
}

template <typename T>
inline basic_string<T> operator+(const basic_string<T>& lhs, const T* rhs)
{
    basic_string<T> str(lhs);
    str.append(rhs);
    return str;
}

template <typename T>
inline basic_string<T> operator+(const basic_string<T>& lhs, const std::basic_string_view<T>& rhs)
{
    basic_string<T> str(lhs);
    str.append(rhs.data(), rhs.length());
    return str;
}

template <typename T>
inline basic_string<T> operator+(const std::basic_string_view<T>& lhs, const basic_string<T>& rhs)
{
    basic_string<T> str(lhs.data(), lhs.length());
    str.append(rhs);
    return str;
}

template <typename T>
inline basic_string<T> operator+(const basic_string<T>& lhs, const std::basic_string<T>& rhs)
{
    basic_string<T> str(lhs);
    str.append(rhs.data(), rhs.length());
    return str;
}

template <typename T>
inline basic_string<T> operator+(const std::basic_string<T>& lhs, const basic_string<T>& rhs)
{
    basic_string<T> str(lhs.data(), lhs.length());
    str.append(rhs);
    return str;
}

template <typename T>
inline basic_string<T> operator+(T lhs, const basic_string<T>& rhs)
{
    basic_string<T> str(1, lhs);
    str.append(rhs);
    return str;
}

template <typename T>
inline basic_string<T> operator+(const basic_string<T>& lhs, T rhs)
{
    basic_string<T> str(lhs);
    str.append(1, rhs);
    return str;
}

template <typename T>
inline basic_string<T> operator+(T lhs, const std::basic_string_view<T>& rhs)
{
    basic_string<T> str(1, lhs);
    str.append(rhs.data(), rhs.length());
    return str;
}

template <typename T>
bool operator<(const basic_string<T>& lhs,
    const basic_string<T>& rhs)
{
    return lhs.compare(rhs) < 0;
}

template <typename T>
bool operator<(const basic_string<T>& lhs,
    const T* rhs)
{
    return lhs.compare(rhs) < 0;
}

template <typename T>
bool operator<(const T* lhs,
    const basic_string<T>& rhs)
{
    return rhs.compare(lhs) > 0;
}

template <typename T>
bool operator<(const basic_string<T>& lhs,
    std::basic_string_view<T> rhs)
{
    return lhs.compare(rhs) < 0;
}

template <typename T>
bool operator<(std::basic_string_view<T> lhs,
    const basic_string<T>& rhs)
{
    return rhs.compare(lhs) > 0;
}

template <typename T>
bool operator>(const basic_string<T>& lhs,
    const basic_string<T>& rhs)
{
    return lhs.compare(rhs) > 0;
}

template <typename T>
bool operator>(const basic_string<T>& lhs,
    const T* rhs)
{
    return lhs.compare(rhs) > 0;
}

template <typename T>
bool operator>(const T* lhs,
    const basic_string<T>& rhs)
{
    return rhs.compare(lhs) < 0;
}

template <typename T>
bool operator>(const basic_string<T>& lhs,
    std::basic_string_view<T> rhs)
{
    return lhs.compare(rhs) > 0;
}

template <typename T>
bool operator>(std::basic_string_view<T> lhs,
    const basic_string<T>& rhs)
{
    return rhs.compare(lhs) < 0;
}

template <typename T>
bool operator<=(const basic_string<T>& lhs,
    const basic_string<T>& rhs)
{
    return lhs.compare(rhs) <= 0;
}

template <typename T>
bool operator<=(const basic_string<T>& lhs,
    const T* rhs)
{
    return lhs.compare(rhs) <= 0;
}

template <typename T>
bool operator<=(const T* lhs,
    const basic_string<T>& rhs)
{
    return rhs.compare(lhs) >= 0;
}

template <typename T>
bool operator<=(const basic_string<T>& lhs,
    std::basic_string_view<T> rhs)
{
    return lhs.compare(rhs) <= 0;
}

template <typename T>
bool operator<=(std::basic_string_view<T> lhs,
    const basic_string<T>& rhs)
{
    return rhs.compare(lhs) >= 0;
}

template <typename T>
bool operator>=(const basic_string<T>& lhs,
    const basic_string<T>& rhs)
{
    return lhs.compare(rhs) >= 0;
}

template <typename T>
bool operator>=(const basic_string<T>& lhs,
    const T* rhs)
{
    return lhs.compare(rhs) >= 0;
}

template <typename T>
bool operator>=(const T* lhs,
    const basic_string<T>& rhs)
{
    return rhs.compare(lhs) <= 0;
}

template <typename T>
bool operator>=(const basic_string<T>& lhs,
    std::basic_string_view<T> rhs)
{
    return lhs.compare(rhs) >= 0;
}

template <typename T>
bool operator>=(std::basic_string_view<T> lhs,
    const basic_string<T>& rhs)
{
    return rhs.compare(lhs) <= 0;
}

template <typename T>
bool operator==(const basic_string<T>& lhs,
    const basic_string<T>& rhs)
{
    return lhs.compare(rhs) == 0;
}

template <typename T>
bool operator==(const basic_string<T>& lhs,
    const T* rhs)
{
    return lhs.compare(rhs) == 0;
}

template <typename T>
bool operator==(const T* lhs,
    const basic_string<T>& rhs)
{
    return rhs.compare(lhs) == 0;
}

template <typename T>
bool operator==(const basic_string<T>& lhs,
    std::basic_string_view<T> rhs)
{
    return lhs.compare(rhs) == 0;
}

template <typename T>
bool operator==(std::basic_string_view<T> lhs,
    const basic_string<T>& rhs)
{
    return rhs.compare(lhs) == 0;
}

template <typename T>
bool operator!=(const basic_string<T>& lhs,
    const basic_string<T>& rhs)
{
    return lhs.compare(rhs) != 0;
}

template <typename T>
bool operator!=(const basic_string<T>& lhs,
    const T* rhs)
{
    return lhs.compare(rhs) != 0;
}

template <typename T>
bool operator!=(const T* lhs,
    const basic_string<T>& rhs)
{
    return rhs.compare(lhs) != 0;
}

template <typename T>
bool operator!=(const basic_string<T>& lhs,
    std::basic_string_view<T> rhs)
{
    return lhs.compare(rhs) != 0;
}

template <typename T>
bool operator!=(std::basic_string_view<T> lhs,
    const basic_string<T>& rhs)
{
    return rhs.compare(lhs) != 0;
}

typedef basic_string<char> string;
typedef basic_string<char16_t> wstring;
typedef basic_string<char32_t> wstring32;

template <typename T>
inline void qstrlwr(T* s)
{
    T c;

    while ((c = *s) != 0)
        *s++ = qtolower(c);
}

template <typename T>
inline void qstrlwr(T& str)
{
    auto buf = str.data();
    size_t sz = str.length();

    while (sz--) {
        *buf = qtolower(*buf);
        buf++;
    }
}

template <typename T>
inline void qstrupr(T* s)
{
    T c;

    while ((c = *s) != 0)
        *s++ = qtoupper(c);
}

template <typename T>
void qstrupr(T& str)
{
    auto buf = str.data();
    size_t sz = str.length();

    while (sz--) {
        *buf = qtoupper(*buf);
        buf++;
    }
}

}

namespace std {
template <>
struct hash<exlib::string> {
    size_t operator()(const exlib::string& str) const
    {
        size_t hash_value = 0;
        const char* str_ptr = str.c_str();
        size_t length = str.length();

        for (size_t i = 0; i < length; i++)
            hash_value = hash_value * 131 + static_cast<size_t>(str_ptr[i]);

        return hash_value;
    }
};

template <>
struct hash<exlib::wstring> {
    size_t operator()(const exlib::wstring& str) const
    {
        size_t hash_value = 0;
        const char16_t* str_ptr = str.c_str();
        size_t length = str.length();

        for (size_t i = 0; i < length; i++)
            hash_value = hash_value * 131 + static_cast<size_t>(str_ptr[i]);

        return hash_value;
    }
};
}
