/*
 * PS4 build: memcpy, memmove, memset and memcmp, 16 bytes at a time, for both
 * the loader and the game image (which would otherwise come here through a
 * table). The toolchain's C library copies by words and compares byte by
 * byte; the GS compares its state with memcmp for every primitive.
 */
#include <emmintrin.h>
#include <stddef.h>
#include <stdint.h>

#define LOAD(p) _mm_loadu_si128((const __m128i *)(p))
#define STORE(p, v) _mm_storeu_si128((__m128i *)(p), v)
typedef uint64_t __attribute__((may_alias, aligned(1))) u64;
typedef uint32_t __attribute__((may_alias, aligned(1))) u32;
typedef uint16_t __attribute__((may_alias, aligned(1))) u16;

/* Everything is loaded before anything is stored: right for memmove as well. */
static inline void move_small(unsigned char *d, const unsigned char *s, size_t n)
{
    if (n >= 16) {                      /* 16..32 */
        __m128i a = LOAD(s), b = LOAD(s + n - 16);

        STORE(d, a);
        STORE(d + n - 16, b);
    } else if (n >= 8) {
        uint64_t a = *(const u64 *)s, b = *(const u64 *)(s + n - 8);

        *(u64 *)d = a;
        *(u64 *)(d + n - 8) = b;
    } else if (n >= 4) {
        uint32_t a = *(const u32 *)s, b = *(const u32 *)(s + n - 4);

        *(u32 *)d = a;
        *(u32 *)(d + n - 4) = b;
    } else if (n) {
        unsigned char a = s[0], b = s[n / 2], c = s[n - 1];

        d[0] = a;
        d[n / 2] = b;
        d[n - 1] = c;
    }
}

void *memmove(void *restrict_d, const void *src, size_t n)
{
    unsigned char *d = restrict_d;
    const unsigned char *s = src;

    if (n <= 32) {
        move_small(d, s, n);
    } else if ((uintptr_t)d - (uintptr_t)s >= n) {      /* upwards: to lower addresses, or apart */
        __m128i last = LOAD(s + n - 16), first = LOAD(s);
        unsigned char *end = d + n - 16, *d0 = d;
        size_t k = 16 - ((uintptr_t)d & 15);

        /* (the unaligned head is stored last: with the areas one below the other its store could reach the source) */
        d += k;
        s += k;
        for (; end - d >= 64; d += 64, s += 64) {
            __m128i a = LOAD(s), b = LOAD(s + 16), c = LOAD(s + 32), e = LOAD(s + 48);

            _mm_store_si128((__m128i *)d, a);
            _mm_store_si128((__m128i *)(d + 16), b);
            _mm_store_si128((__m128i *)(d + 32), c);
            _mm_store_si128((__m128i *)(d + 48), e);
        }
        for (; d < end; d += 16, s += 16)
            _mm_store_si128((__m128i *)d, LOAD(s));
        STORE(end, last);
        STORE(d0, first);
    } else {                                            /* downwards */
        __m128i first = LOAD(s);
        size_t k = n;

        while (k >= 16) {
            k -= 16;
            STORE(d + k, LOAD(s + k));
        }
        if (k)
            STORE(d, first);
    }
    return restrict_d;
}

void *memcpy(void *restrict d, const void *restrict s, size_t n) { return memmove(d, s, n); }

void *memset(void *dst, int c, size_t n)
{
    unsigned char *d = dst, *end = d + n;
    __m128i v = _mm_set1_epi8((char)c);

    if (n < 16) {
        uint64_t w = (unsigned char)c * 0x0101010101010101ull;

        if (n >= 8) {
            *(u64 *)d = w;
            *(u64 *)(end - 8) = w;
        } else if (n >= 4) {
            *(u32 *)d = (uint32_t)w;
            *(u32 *)(end - 4) = (uint32_t)w;
        } else if (n) {
            d[0] = d[n / 2] = end[-1] = (unsigned char)c;
        }
        return dst;
    }
    STORE(d, v);
    d = (unsigned char *)(((uintptr_t)d + 16) & ~(uintptr_t)15);
    for (; end - d >= 64; d += 64) {
        _mm_store_si128((__m128i *)d, v);
        _mm_store_si128((__m128i *)(d + 16), v);
        _mm_store_si128((__m128i *)(d + 32), v);
        _mm_store_si128((__m128i *)(d + 48), v);
    }
    for (; end - d >= 16; d += 16)
        _mm_store_si128((__m128i *)d, v);
    STORE(end - 16, v);
    return dst;
}

int memcmp(const void *pa, const void *pb, size_t n)
{
    const unsigned char *a = pa, *b = pb;

    for (; n >= 16; a += 16, b += 16, n -= 16) {
        unsigned m = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(LOAD(a), LOAD(b)));

        if (m != 0xFFFF) {
            int i = __builtin_ctz(~m);

            return a[i] - b[i];
        }
    }
    if (n >= 8 && *(const u64 *)a == *(const u64 *)b) {
        a += 8;
        b += 8;
        n -= 8;
    }
    for (; n; a++, b++, n--)
        if (*a != *b)
            return *a - *b;
    return 0;
}
