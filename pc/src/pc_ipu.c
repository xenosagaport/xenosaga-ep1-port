/*
 * PS4: the game's movies, without the ffmpeg program the PC build starts for them.
 *
 * First the PS2's picture decoder (IPU) for the "ipum" texture movies, the
 * moving screens of consoles and holograms; the full-screen movies (PSS)
 * are further down.
 *
 * An ipum file: 16 bytes (magic, size, width, height, frames), then one
 * picture after another: a byte of flags, intra macroblocks in MPEG-2 (or
 * MPEG-1) coding without slices, and the end code 0x000001B0 on a byte
 * boundary. The code tables are those of ISO/IEC 13818-2 annex B (B-12 to
 * B-15).
 */
#include <emmintrin.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "pc_ipu.h"

typedef struct { uint16_t code; uint8_t len, run; int8_t level; } AcCode;      /* code: left-aligned in 16 bits, the sign follows */
typedef struct { uint8_t len, run; int8_t level; } AcEntry;
enum { RUN_END = 64, RUN_ESCAPE = 65 };

static const AcCode ac_b14[] = {
    { 0x8000, 2, 64, 0 }, { 0xc000, 2, 0, 1 }, { 0x6000, 3, 1, 1 }, { 0x4000, 4, 0, 2 }, { 0x5000, 4, 2, 1 },
    { 0x2800, 5, 0, 3 }, { 0x3800, 5, 3, 1 }, { 0x3000, 5, 4, 1 }, { 0x1800, 6, 1, 2 }, { 0x1c00, 6, 5, 1 },
    { 0x1400, 6, 6, 1 }, { 0x1000, 6, 7, 1 }, { 0x0c00, 7, 0, 4 }, { 0x0800, 7, 2, 2 }, { 0x0e00, 7, 8, 1 },
    { 0x0a00, 7, 9, 1 }, { 0x0400, 6, 65, 0 }, { 0x2600, 8, 0, 5 }, { 0x2100, 8, 0, 6 }, { 0x2500, 8, 1, 3 },
    { 0x2400, 8, 3, 2 }, { 0x2700, 8, 10, 1 }, { 0x2300, 8, 11, 1 }, { 0x2200, 8, 12, 1 }, { 0x2000, 8, 13, 1 },
    { 0x0280, 10, 0, 7 }, { 0x0300, 10, 1, 4 }, { 0x02c0, 10, 2, 3 }, { 0x03c0, 10, 4, 2 }, { 0x0240, 10, 5, 2 },
    { 0x0380, 10, 14, 1 }, { 0x0340, 10, 15, 1 }, { 0x0200, 10, 16, 1 }, { 0x01d0, 12, 0, 8 }, { 0x0180, 12, 0, 9 },
    { 0x0130, 12, 0, 10 }, { 0x0100, 12, 0, 11 }, { 0x01b0, 12, 1, 5 }, { 0x0140, 12, 2, 4 }, { 0x01c0, 12, 3, 3 },
    { 0x0120, 12, 4, 3 }, { 0x01e0, 12, 6, 2 }, { 0x0150, 12, 7, 2 }, { 0x0110, 12, 8, 2 }, { 0x01f0, 12, 17, 1 },
    { 0x01a0, 12, 18, 1 }, { 0x0190, 12, 19, 1 }, { 0x0170, 12, 20, 1 }, { 0x0160, 12, 21, 1 }, { 0x00d0, 13, 0, 12 },
    { 0x00c8, 13, 0, 13 }, { 0x00c0, 13, 0, 14 }, { 0x00b8, 13, 0, 15 }, { 0x00b0, 13, 1, 6 }, { 0x00a8, 13, 1, 7 },
    { 0x00a0, 13, 2, 5 }, { 0x0098, 13, 3, 4 }, { 0x0090, 13, 5, 3 }, { 0x0088, 13, 9, 2 }, { 0x0080, 13, 10, 2 },
    { 0x00f8, 13, 22, 1 }, { 0x00f0, 13, 23, 1 }, { 0x00e8, 13, 24, 1 }, { 0x00e0, 13, 25, 1 }, { 0x00d8, 13, 26, 1 },
    { 0x007c, 14, 0, 16 }, { 0x0078, 14, 0, 17 }, { 0x0074, 14, 0, 18 }, { 0x0070, 14, 0, 19 }, { 0x006c, 14, 0, 20 },
    { 0x0068, 14, 0, 21 }, { 0x0064, 14, 0, 22 }, { 0x0060, 14, 0, 23 }, { 0x005c, 14, 0, 24 }, { 0x0058, 14, 0, 25 },
    { 0x0054, 14, 0, 26 }, { 0x0050, 14, 0, 27 }, { 0x004c, 14, 0, 28 }, { 0x0048, 14, 0, 29 }, { 0x0044, 14, 0, 30 },
    { 0x0040, 14, 0, 31 }, { 0x0030, 15, 0, 32 }, { 0x002e, 15, 0, 33 }, { 0x002c, 15, 0, 34 }, { 0x002a, 15, 0, 35 },
    { 0x0028, 15, 0, 36 }, { 0x0026, 15, 0, 37 }, { 0x0024, 15, 0, 38 }, { 0x0022, 15, 0, 39 }, { 0x0020, 15, 0, 40 },
    { 0x003e, 15, 1, 8 }, { 0x003c, 15, 1, 9 }, { 0x003a, 15, 1, 10 }, { 0x0038, 15, 1, 11 }, { 0x0036, 15, 1, 12 },
    { 0x0034, 15, 1, 13 }, { 0x0032, 15, 1, 14 }, { 0x0013, 16, 1, 15 }, { 0x0012, 16, 1, 16 }, { 0x0011, 16, 1, 17 },
    { 0x0010, 16, 1, 18 }, { 0x0014, 16, 6, 3 }, { 0x001a, 16, 11, 2 }, { 0x0019, 16, 12, 2 }, { 0x0018, 16, 13, 2 },
    { 0x0017, 16, 14, 2 }, { 0x0016, 16, 15, 2 }, { 0x0015, 16, 16, 2 }, { 0x001f, 16, 27, 1 }, { 0x001e, 16, 28, 1 },
    { 0x001d, 16, 29, 1 }, { 0x001c, 16, 30, 1 }, { 0x001b, 16, 31, 1 },
};
static const AcCode ac_b15[] = {
    { 0x6000, 4, 64, 0 }, { 0x8000, 2, 0, 1 }, { 0x4000, 3, 1, 1 }, { 0xc000, 3, 0, 2 }, { 0x2800, 5, 2, 1 },
    { 0x7000, 4, 0, 3 }, { 0x3800, 5, 3, 1 }, { 0x1800, 6, 4, 1 }, { 0x3000, 5, 1, 2 }, { 0x1c00, 6, 5, 1 },
    { 0x0c00, 7, 6, 1 }, { 0x0800, 7, 7, 1 }, { 0xe000, 5, 0, 4 }, { 0x0e00, 7, 2, 2 }, { 0x0a00, 7, 8, 1 },
    { 0xf000, 7, 9, 1 }, { 0x0400, 6, 65, 0 }, { 0xe800, 5, 0, 5 }, { 0x1400, 6, 0, 6 }, { 0xf200, 7, 1, 3 },
    { 0x2600, 8, 3, 2 }, { 0xf400, 7, 10, 1 }, { 0x2100, 8, 11, 1 }, { 0x2500, 8, 12, 1 }, { 0x2400, 8, 13, 1 },
    { 0x1000, 6, 0, 7 }, { 0x2700, 8, 1, 4 }, { 0xfc00, 8, 2, 3 }, { 0xfd00, 8, 4, 2 }, { 0x0200, 9, 5, 2 },
    { 0x0280, 9, 14, 1 }, { 0x0380, 9, 15, 1 }, { 0x0340, 10, 16, 1 }, { 0xf600, 7, 0, 8 }, { 0xf800, 7, 0, 9 },
    { 0x2300, 8, 0, 10 }, { 0x2200, 8, 0, 11 }, { 0x2000, 8, 1, 5 }, { 0x0300, 10, 2, 4 }, { 0x01c0, 12, 3, 3 },
    { 0x0120, 12, 4, 3 }, { 0x01e0, 12, 6, 2 }, { 0x0150, 12, 7, 2 }, { 0x0110, 12, 8, 2 }, { 0x01f0, 12, 17, 1 },
    { 0x01a0, 12, 18, 1 }, { 0x0190, 12, 19, 1 }, { 0x0170, 12, 20, 1 }, { 0x0160, 12, 21, 1 }, { 0xfa00, 8, 0, 12 },
    { 0xfb00, 8, 0, 13 }, { 0xfe00, 8, 0, 14 }, { 0xff00, 8, 0, 15 }, { 0x00b0, 13, 1, 6 }, { 0x00a8, 13, 1, 7 },
    { 0x00a0, 13, 2, 5 }, { 0x0098, 13, 3, 4 }, { 0x0090, 13, 5, 3 }, { 0x0088, 13, 9, 2 }, { 0x0080, 13, 10, 2 },
    { 0x00f8, 13, 22, 1 }, { 0x00f0, 13, 23, 1 }, { 0x00e8, 13, 24, 1 }, { 0x00e0, 13, 25, 1 }, { 0x00d8, 13, 26, 1 },
    { 0x007c, 14, 0, 16 }, { 0x0078, 14, 0, 17 }, { 0x0074, 14, 0, 18 }, { 0x0070, 14, 0, 19 }, { 0x006c, 14, 0, 20 },
    { 0x0068, 14, 0, 21 }, { 0x0064, 14, 0, 22 }, { 0x0060, 14, 0, 23 }, { 0x005c, 14, 0, 24 }, { 0x0058, 14, 0, 25 },
    { 0x0054, 14, 0, 26 }, { 0x0050, 14, 0, 27 }, { 0x004c, 14, 0, 28 }, { 0x0048, 14, 0, 29 }, { 0x0044, 14, 0, 30 },
    { 0x0040, 14, 0, 31 }, { 0x0030, 15, 0, 32 }, { 0x002e, 15, 0, 33 }, { 0x002c, 15, 0, 34 }, { 0x002a, 15, 0, 35 },
    { 0x0028, 15, 0, 36 }, { 0x0026, 15, 0, 37 }, { 0x0024, 15, 0, 38 }, { 0x0022, 15, 0, 39 }, { 0x0020, 15, 0, 40 },
    { 0x003e, 15, 1, 8 }, { 0x003c, 15, 1, 9 }, { 0x003a, 15, 1, 10 }, { 0x0038, 15, 1, 11 }, { 0x0036, 15, 1, 12 },
    { 0x0034, 15, 1, 13 }, { 0x0032, 15, 1, 14 }, { 0x0013, 16, 1, 15 }, { 0x0012, 16, 1, 16 }, { 0x0011, 16, 1, 17 },
    { 0x0010, 16, 1, 18 }, { 0x0014, 16, 6, 3 }, { 0x001a, 16, 11, 2 }, { 0x0019, 16, 12, 2 }, { 0x0018, 16, 13, 2 },
    { 0x0017, 16, 14, 2 }, { 0x0016, 16, 15, 2 }, { 0x0015, 16, 16, 2 }, { 0x001f, 16, 27, 1 }, { 0x001e, 16, 28, 1 },
    { 0x001d, 16, 29, 1 }, { 0x001c, 16, 30, 1 }, { 0x001b, 16, 31, 1 },
};

/* codes of up to 9 bits by their first 9; the longer ones start with six
 * zeros: by all 16 (10 that matter) */
static AcEntry ac_short[2][512], ac_long[2][1024];
static float dct_cos[8][8];

static void tables(void)
{
    static const struct { const AcCode *c; int n; } from[2] = {
        { ac_b14, sizeof(ac_b14) / sizeof(ac_b14[0]) }, { ac_b15, sizeof(ac_b15) / sizeof(ac_b15[0]) },
    };
    /* cos(k pi / 16) / 2, k = 0..8; k = 0 is the DC row's 1 / (2 sqrt 2) */
    static const float c[9] = { 0.35355339059f, 0.49039264020f, 0.46193976626f, 0.41573480615f, 0.35355339059f,
                                0.27778511651f, 0.19134171618f, 0.09754516101f, 0.0f };
    int t, i, k, x;

    for (t = 0; t < 2; t++)
        for (i = 0; i < from[t].n; i++) {
            const AcCode *a = &from[t].c[i];
            AcEntry e = { a->len, a->run, a->level };

            if (a->len <= 9)
                for (k = 0; k < 1 << (9 - a->len); k++)
                    ac_short[t][(a->code >> 7) + k] = e;
            if (a->code >> 10 == 0)
                for (k = 0; k < 1 << (16 - a->len); k++)
                    ac_long[t][a->code + k] = e;
        }
    for (k = 0; k < 8; k++)
        for (x = 0; x < 8; x++) {
            int m = (2 * x + 1) * k % 32;               /* cos(m pi / 16), folded into 0..8 */
            float sign = 1;

            if (m > 16)
                m = 32 - m;
            if (m > 8) {
                m = 16 - m;
                sign = -1;
            }
            dct_cos[k][x] = k ? (m ? sign * c[m] : sign * 0.5f) : c[0];
        }
}

typedef struct { const uint8_t *p; size_t bits, pos; } Bits;

/* the next 32 bits (zeros after the end) */
static inline uint32_t peek(const Bits *b)
{
    size_t at = b->pos >> 3, n = b->bits >> 3;
    uint64_t v = 0;
    int i;

    if (at + 8 <= n) {
        memcpy(&v, b->p + at, 8);
        v = __builtin_bswap64(v);
    } else {
        for (i = 0; i < 8; i++)
            v = v << 8 | (at + i < n ? b->p[at + i] : 0);
    }
    return (uint32_t)(v << (b->pos & 7) >> 32);
}

static inline uint32_t get(Bits *b, int n)
{
    uint32_t v = peek(b) >> (32 - n);

    b->pos += n;
    return v;
}

static const uint8_t zigzag[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};
static const uint8_t alternate[64] = {
    0, 8, 16, 24, 1, 9, 2, 10, 17, 25, 32, 40, 48, 56, 57, 49, 41, 33, 26, 18, 3, 11, 4, 12, 19, 27, 34, 42, 50, 58, 35, 43,
    51, 59, 20, 28, 5, 13, 6, 14, 21, 29, 36, 44, 52, 60, 37, 45, 53, 61, 22, 30, 7, 15, 23, 31, 38, 46, 54, 62, 39, 47, 55, 63,
};
static const uint8_t matrix[64] = {
    8, 16, 19, 22, 26, 27, 29, 34, 16, 16, 22, 24, 27, 29, 34, 37, 19, 22, 26, 27, 29, 34, 34, 38, 22, 22, 26, 27, 29, 34, 37, 40,
    22, 26, 27, 29, 32, 35, 40, 48, 26, 27, 29, 32, 35, 40, 48, 58, 26, 27, 29, 34, 38, 46, 56, 69, 27, 29, 35, 38, 46, 56, 69, 83,
};
static const uint8_t scale_steps[32] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 14, 16, 18, 20, 22, 24, 28, 32, 36, 40, 44, 48, 52, 56, 64, 72, 80, 88, 96, 104, 112,
};

/* Size of a DC difference: luminance 100 00 01 101 110 1110 ..., chrominance 00 01 10 110 1110 ... */
static int dc_size(Bits *b, int chroma)
{
    uint32_t v = peek(b);
    int ones;

    if (!chroma) {
        static const uint8_t size[8] = { 1, 1, 2, 2, 0, 3, 4, 0 }, len[8] = { 2, 2, 2, 2, 3, 3, 3, 0 };

        if (v >> 29 != 7) {
            b->pos += len[v >> 29];
            return size[v >> 29];
        }
        ones = __builtin_clz(~v | 1u << 22);            /* at most nine */
        b->pos += ones < 9 ? ones + 1 : 9;
        return ones + 2;
    }
    if (v >> 30 != 3) {
        b->pos += 2;
        return v >> 30;
    }
    ones = __builtin_clz(~v | 1u << 21);                /* at most ten */
    b->pos += ones < 10 ? ones + 1 : 10;
    return ones + 1;
}

/* One block: coefficients in, 8x8 samples out. 0 when the data is broken. */
static int block(Bits *b, int flags, int scale, int chroma, int *dc, uint8_t *out, int stride)
{
    const uint8_t *scan = flags & 0x10 ? alternate : zigzag;
    int table = (flags & 0x20) && !(flags & 0x80), mpeg1 = flags & 0x80, n = 0, size, odd, k, x, last_row = 0;
    float co[64] __attribute__((aligned(16)));
    __m128 mid[16], row[2];

    memset(co, 0, sizeof(co));
    size = dc_size(b, chroma);
    if (size) {
        int v = (int)get(b, size);

        *dc += v >> (size - 1) ? v : v - (1 << size) + 1;
    }
    k = *dc * (8 >> (flags & 3));
    co[0] = (float)k;
    odd = k;
    for (;;) {
        uint32_t v = peek(b);
        AcEntry e = v >> 26 ? ac_short[table][v >> 23] : ac_long[table][v >> 16];
        int level, q;

        if (!e.len)
            return 0;
        b->pos += e.len;
        if (e.run == RUN_END)
            break;
        if (e.run == RUN_ESCAPE) {
            n += get(b, 6) + 1;
            if (mpeg1) {
                level = (int8_t)get(b, 8);
                if (level == -128)
                    level = (int)get(b, 8) - 256;
                else if (level == 0)
                    level = (int)get(b, 8);
            } else {
                level = (int)get(b, 12);
                level -= (level & 0x800) << 1;
            }
        } else {
            n += e.run + 1;
            level = get(b, 1) ? -e.level : e.level;
        }
        if (n > 63)
            return 0;
        k = scan[n];
        q = (level < 0 ? -level : level) * scale * matrix[k] >> 4;
        if (mpeg1)
            q = (q - 1) | 1;
        if (level < 0)
            q = -q;
        odd ^= q;
        co[k] = (float)q;
        if (k >> 3 > last_row)
            last_row = k >> 3;
    }
    if (!mpeg1 && !(odd & 1)) {         /* mismatch control: the sum must be odd */
        int c = (int)co[63];

        co[63] = (float)(c & 1 ? c - 1 : c + 1);
        last_row = 7;
    }
    /* columns, then rows: sums of the cosine rows, four values at a time */
    for (k = 0; k < 8; k++) {
        __m128 lo = _mm_setzero_ps(), hi = _mm_setzero_ps();
        int r;

        for (r = 0; r <= last_row; r++) {
            __m128 c = _mm_set1_ps(dct_cos[r][k]);

            lo = _mm_add_ps(lo, _mm_mul_ps(c, _mm_load_ps(co + r * 8)));
            hi = _mm_add_ps(hi, _mm_mul_ps(c, _mm_load_ps(co + r * 8 + 4)));
        }
        mid[k * 2] = lo;
        mid[k * 2 + 1] = hi;
    }
    for (k = 0; k < 8; k++) {
        const float *m = (const float *)&mid[k * 2];

        row[0] = row[1] = _mm_setzero_ps();
        for (x = 0; x < 8; x++) {
            __m128 c = _mm_set1_ps(m[x]);

            row[0] = _mm_add_ps(row[0], _mm_mul_ps(c, _mm_loadu_ps(dct_cos[x])));
            row[1] = _mm_add_ps(row[1], _mm_mul_ps(c, _mm_loadu_ps(dct_cos[x] + 4)));
        }
        _mm_storel_epi64((__m128i *)(out + k * stride),
                         _mm_packus_epi16(_mm_packs_epi32(_mm_cvtps_epi32(row[0]), _mm_cvtps_epi32(row[1])), _mm_setzero_si128()));
    }
    return 1;
}

static inline uint8_t clip(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }

/* The picture at *pos (a byte offset, 0 at first) of the ipum file src as
 * w x h RGBA; *pos moves on to the next one. 0 at the end, or when the data
 * is broken. */
int pc_ipu_picture(const uint8_t *src, size_t size, size_t *pos, int w, int h, uint8_t *rgba)
{
    static int ready;
    int dc[3], mx, my, mbw = (w + 15) / 16, mbh = (h + 15) / 16, flags, scale = 1, i, x, y;
    Bits b;

    if (!ready) {
        tables();
        ready = 1;
    }
    if (*pos < 16)
        *pos = 16;
    if (*pos + 5 > size)
        return 0;
    b.p = src;
    b.bits = size * 8;
    b.pos = *pos * 8;
    flags = (int)get(&b, 8);
    dc[0] = dc[1] = dc[2] = 128 << (flags & 3);
    for (my = 0; my < mbh; my++)
        for (mx = 0; mx < mbw; mx++) {
            uint8_t luma[16 * 16], chroma[2][8 * 8];
            int quant;

            if (b.pos >= b.bits || ((mx || my) && !get(&b, 1)))         /* address increment: always the next one */
                return 0;
            quant = !get(&b, 1);                                        /* 1: intra; 01: intra with a new scale */
            if (quant && !get(&b, 1))
                return 0;
            if (flags & 4)
                get(&b, 1);                                             /* field or frame DCT */
            if (quant) {
                scale = (int)get(&b, 5);
                scale = flags & 0x40 ? scale_steps[scale] : scale * 2;
            }
            for (i = 0; i < 4; i++)
                if (!block(&b, flags, scale, 0, &dc[0], luma + (i >> 1) * 128 + (i & 1) * 8, 16))
                    return 0;
            for (i = 0; i < 2; i++)
                if (!block(&b, flags, scale, 1, &dc[1 + i], chroma[i], 8))
                    return 0;
            for (y = 0; y < 16 && my * 16 + y < h; y++) {
                uint8_t *o = rgba + ((size_t)(my * 16 + y) * w + mx * 16) * 4;

                for (x = 0; x < 16 && mx * 16 + x < w; x++, o += 4) {
                    int l = (luma[y * 16 + x] - 16) * 76309 + 32768;    /* BT.601, 16..235, in 1/65536 */
                    int u = chroma[0][(y >> 1) * 8 + (x >> 1)] - 128, v = chroma[1][(y >> 1) * 8 + (x >> 1)] - 128;

                    o[0] = clip((l + 104597 * v) >> 16);
                    o[1] = clip((l - 25675 * u - 53279 * v) >> 16);
                    o[2] = clip((l + 132201 * u) >> 16);
                    o[3] = 255;
                }
            }
        }
    b.pos = (b.pos + 7) & ~(size_t)7;
    for (i = 0; i < 64 && b.pos + 32 <= b.bits && peek(&b) != 0x1B0; i++)
        b.pos += 8;
    if (peek(&b) == 0x1B0)
        b.pos += 32;
    *pos = b.pos >> 3;
    return 1;
}

/* ---- full-screen movies (PSS: MPEG-2 video in a program stream) ----
 *
 * All of the game's are 512x448, progressive, with frame pictures and frame prediction only
 * (frame_pred_frame_dct), so that is what is decoded here (ISO/IEC 13818-2); anything else is
 * refused when its headers say so. Pictures come out in the order they are shown.
 */

typedef struct { uint8_t len; int8_t val; } Vlc;
typedef struct { uint8_t *p[3]; } Planes;              /* Y w x h, Cb and Cr half of it */

struct PcMpeg2 {
    int (*read)(void *ctx, uint8_t *dst, int n);
    void *ctx;
    uint8_t ps[65536 * 2];                              /* the program stream */
    int ps_at, ps_have, ps_end;
    uint8_t *es;                                        /* the video in it */
    size_t es_at, es_have, es_cap;
    int w, h, mbw, mbh;
    double fps;
    uint8_t intra[64], inter[64];
    int bad;
    /* the picture */
    int type, fcode[2][2], dc_shift, qst, ivlc, alt, started, refs;
    Planes frame[3];
    int fwd, bwd, cur;                                  /* of frame[]; bwd: the newest I or P */
    int shown_last;
};

static Vlc v_addr[2048], v_motion[2048], v_cbp[512];

static void vlc_put(Vlc *t, int bits, uint32_t code, int len, int val)
{
    int k;

    for (k = 0; k < 1 << (bits - len); k++)
        t[(code << (bits - len)) + k] = (Vlc){ (uint8_t)len, (int8_t)val };
}

static void mpeg2_tables(void)
{
    /* B-1, macroblock address increment 1..33; B-10, motion code 0..16 (then its sign); B-9, coded blocks */
    static const struct { uint8_t c, l; } addr[33] = {
        { 1, 1 }, { 3, 3 }, { 2, 3 }, { 3, 4 }, { 2, 4 }, { 3, 5 }, { 2, 5 }, { 7, 7 }, { 6, 7 }, { 11, 8 }, { 10, 8 },
        { 9, 8 }, { 8, 8 }, { 7, 8 }, { 6, 8 }, { 23, 10 }, { 22, 10 }, { 21, 10 }, { 20, 10 }, { 19, 10 }, { 18, 10 },
        { 35, 11 }, { 34, 11 }, { 33, 11 }, { 32, 11 }, { 31, 11 }, { 30, 11 }, { 29, 11 }, { 28, 11 }, { 27, 11 },
        { 26, 11 }, { 25, 11 }, { 24, 11 } };
    static const struct { uint8_t c, l; } motion[17] = {
        { 1, 1 }, { 1, 2 }, { 1, 3 }, { 1, 4 }, { 3, 6 }, { 5, 7 }, { 4, 7 }, { 3, 7 }, { 11, 9 }, { 10, 9 }, { 9, 9 },
        { 17, 10 }, { 16, 10 }, { 15, 10 }, { 14, 10 }, { 13, 10 }, { 12, 10 } };
    static const struct { uint8_t c, l; } cbp[64] = {
        { 1, 9 }, { 11, 5 }, { 9, 5 }, { 13, 6 }, { 13, 4 }, { 23, 7 }, { 19, 7 }, { 31, 8 }, { 12, 4 }, { 22, 7 },
        { 18, 7 }, { 30, 8 }, { 19, 5 }, { 27, 8 }, { 23, 8 }, { 19, 8 }, { 11, 4 }, { 21, 7 }, { 17, 7 }, { 29, 8 },
        { 17, 5 }, { 25, 8 }, { 21, 8 }, { 17, 8 }, { 15, 6 }, { 15, 8 }, { 13, 8 }, { 3, 9 }, { 15, 5 }, { 11, 8 },
        { 7, 8 }, { 7, 9 }, { 10, 4 }, { 20, 7 }, { 16, 7 }, { 28, 8 }, { 14, 6 }, { 14, 8 }, { 12, 8 }, { 2, 9 },
        { 16, 5 }, { 24, 8 }, { 20, 8 }, { 16, 8 }, { 14, 5 }, { 10, 8 }, { 6, 8 }, { 6, 9 }, { 18, 5 }, { 26, 8 },
        { 22, 8 }, { 18, 8 }, { 13, 5 }, { 9, 8 }, { 5, 8 }, { 5, 9 }, { 12, 5 }, { 8, 8 }, { 4, 8 }, { 4, 9 },
        { 7, 3 }, { 10, 5 }, { 8, 5 }, { 12, 6 } };
    int i;

    for (i = 0; i < 33; i++)
        vlc_put(v_addr, 11, addr[i].c, addr[i].l, i + 1);
    for (i = 0; i < 17; i++)
        vlc_put(v_motion, 11, motion[i].c, motion[i].l, i);
    for (i = 0; i < 64; i++)
        vlc_put(v_cbp, 9, cbp[i].c, cbp[i].l, i);
}

/* More of the video: 0 at the end of the file. */
static int es_more(PcMpeg2 *m)
{
    for (;;) {
        uint8_t *p = m->ps + m->ps_at;
        int have = m->ps_have - m->ps_at, id, n;

        if (have < 65542 && !m->ps_end) {               /* room for the largest packet */
            memmove(m->ps, p, have);
            m->ps_at = 0;
            m->ps_have = have;
            n = m->read(m->ctx, m->ps + have, (int)sizeof(m->ps) - have);
            if (n <= 0)
                m->ps_end = 1;
            else
                m->ps_have += n;
            continue;
        }
        if (have < 9)
            return 0;
        if (p[0] || p[1] || p[2] != 1) {
            m->ps_at++;
            continue;
        }
        id = p[3];
        if (id == 0xb9)
            return 0;
        if (id == 0xba) {
            if (have < 14)
                return 0;
            m->ps_at += 14 + (p[13] & 7);
            if (m->ps_at > m->ps_have)
                return 0;
            continue;
        }
        if (id < 0xbb) {
            m->ps_at += 4;
            continue;
        }
        n = p[4] << 8 | p[5];
        if (have < 6 + n)
            return 0;
        m->ps_at += 6 + n;
        if ((id & 0xf0) != 0xe0 || n < 3 + p[8])
            continue;
        n -= 3 + p[8];
        p += 9 + p[8];
        if (m->es_at > 1 << 20) {
            memmove(m->es, m->es + m->es_at, m->es_have - m->es_at);
            m->es_have -= m->es_at;
            m->es_at = 0;
        }
        if (m->es_have + n > m->es_cap) {
            size_t cap = (m->es_have + n) * 2;
            uint8_t *q = realloc(m->es, cap);

            if (!q)
                return 0;
            m->es = q;
            m->es_cap = cap;
        }
        memcpy(m->es + m->es_have, p, n);
        m->es_have += n;
        return 1;
    }
}

/* The next start code and all up to the one after it: its offset from es_at is always 0
 * afterwards, *len is the unit's length. 0 at the end. */
static int es_unit(PcMpeg2 *m, size_t *len)
{
    size_t i;

    for (;; m->es_at++) {                               /* to a start code */
        while (m->es_have - m->es_at < 4)
            if (!es_more(m))
                return 0;
        if (!m->es[m->es_at] && !m->es[m->es_at + 1] && m->es[m->es_at + 2] == 1)
            break;
    }
    for (i = 4;; i++) {
        const uint8_t *p, *q;

        while (m->es_have - m->es_at < i + 3)
            if (!es_more(m)) {
                *len = m->es_have - m->es_at;
                return 1;
            }
        /* a 1 with two zeros in front */
        p = m->es + m->es_at;
        q = memchr(p + i + 2, 1, m->es_have - m->es_at - i - 2);
        if (!q) {
            i = m->es_have - m->es_at - 3;
            if (!es_more(m)) {
                *len = m->es_have - m->es_at;
                return 1;
            }
            continue;
        }
        i = q - p - 2;
        if (!p[i] && !p[i + 1]) {
            *len = i;
            return 1;
        }
    }
}

static void idct(const float *co, int last_row, __m128i *out)
{
    __m128 mid[16], a, b;
    int k, r, x;

    for (k = 0; k < 8; k++) {
        a = b = _mm_setzero_ps();
        for (r = 0; r <= last_row; r++) {
            __m128 c = _mm_set1_ps(dct_cos[r][k]);

            a = _mm_add_ps(a, _mm_mul_ps(c, _mm_load_ps(co + r * 8)));
            b = _mm_add_ps(b, _mm_mul_ps(c, _mm_load_ps(co + r * 8 + 4)));
        }
        mid[k * 2] = a;
        mid[k * 2 + 1] = b;
    }
    for (k = 0; k < 8; k++) {
        const float *c = (const float *)&mid[k * 2];

        a = b = _mm_setzero_ps();
        for (x = 0; x < 8; x++) {
            __m128 v = _mm_set1_ps(c[x]);

            a = _mm_add_ps(a, _mm_mul_ps(v, _mm_loadu_ps(dct_cos[x])));
            b = _mm_add_ps(b, _mm_mul_ps(v, _mm_loadu_ps(dct_cos[x] + 4)));
        }
        out[k] = _mm_packs_epi32(_mm_cvtps_epi32(a), _mm_cvtps_epi32(b));
    }
}

/* One block of a macroblock, put (intra) or added to what the movement gave. */
static int mpeg2_block(PcMpeg2 *m, Bits *b, int intra, int scale, int chroma, int *dc, uint8_t *out, int stride)
{
    const uint8_t *scan = m->alt ? alternate : zigzag, *mat = intra ? m->intra : m->inter;
    int table = intra && m->ivlc, n, level, q, k, odd = 0, last_row = 0;
    float co[64] __attribute__((aligned(16)));
    __m128i px[8], zero = _mm_setzero_si128();

    memset(co, 0, sizeof(co));
    n = intra ? 0 : -1;
    if (intra) {
        int size = dc_size(b, chroma);

        if (size) {
            int v = (int)get(b, size);

            *dc += v >> (size - 1) ? v : v - (1 << size) + 1;
        }
        odd = *dc * (8 >> m->dc_shift);
        co[0] = (float)odd;
    }
    for (;;) {
        uint32_t v = peek(b);
        AcEntry e;

        if (n < 0 && v >> 31) {                         /* the first coefficient: a lone 1 is run 0, level 1 */
            b->pos += 1;
            n = 0;
            level = get(b, 1) ? -1 : 1;
        } else {
            e = v >> 26 ? ac_short[table][v >> 23] : ac_long[table][v >> 16];
            if (!e.len)
                return 0;
            b->pos += e.len;
            if (e.run == RUN_END)
                break;
            if (e.run == RUN_ESCAPE) {
                n += get(b, 6) + 1;
                level = (int)get(b, 12);
                level -= (level & 0x800) << 1;
            } else {
                n += e.run + 1;
                level = get(b, 1) ? -e.level : e.level;
            }
        }
        if (n > 63)
            return 0;
        k = scan[n];
        q = level < 0 ? -level : level;
        q = intra ? q * scale * mat[k] >> 4 : (2 * q + 1) * scale * mat[k] >> 5;
        if (level < 0)
            q = q > 2048 ? -2048 : -q;
        else if (q > 2047)
            q = 2047;
        odd ^= q;
        co[k] = (float)q;
        if (k >> 3 > last_row)
            last_row = k >> 3;
    }
    if (!(odd & 1)) {
        int c = (int)co[63];

        co[63] = (float)(c & 1 ? c - 1 : c + 1);
        last_row = 7;
    }
    idct(co, last_row, px);
    for (k = 0; k < 8; k++, out += stride) {
        __m128i v = px[k];

        if (!intra)
            v = _mm_add_epi16(v, _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i *)out), zero));
        _mm_storel_epi64((__m128i *)out, _mm_packus_epi16(v, zero));
    }
    return 1;
}

/* n x n samples (16 or 8) from src moved by half samples; avg: the mean with what is there */
static void move_block(uint8_t *dst, const uint8_t *src, int stride, int n, int hx, int hy, int avg)
{
    __m128i zero = _mm_setzero_si128(), two = _mm_set1_epi16(2);
    int y, x;

    for (y = 0; y < n; y++, dst += stride, src += stride)
        for (x = 0; x < n; x += 8) {
#define AT(o) _mm_loadl_epi64((const __m128i *)(src + x + (o)))
            __m128i v;

            if (hx && hy) {
                v = _mm_add_epi16(_mm_add_epi16(_mm_unpacklo_epi8(AT(0), zero), _mm_unpacklo_epi8(AT(1), zero)),
                                  _mm_add_epi16(_mm_unpacklo_epi8(AT(stride), zero), _mm_unpacklo_epi8(AT(stride + 1), zero)));
                v = _mm_srli_epi16(_mm_add_epi16(v, two), 2);
                v = _mm_packus_epi16(v, zero);
            } else
                v = hx ? _mm_avg_epu8(AT(0), AT(1)) : hy ? _mm_avg_epu8(AT(0), AT(stride)) : AT(0);
#undef AT
            if (avg)
                v = _mm_avg_epu8(v, _mm_loadl_epi64((const __m128i *)(dst + x)));
            _mm_storel_epi64((__m128i *)(dst + x), v);
        }
}

static void predict(PcMpeg2 *m, const Planes *ref, int mx, int my, const int *mv, int avg)
{
    int c;

    for (c = 0; c < 3; c++) {
        int n = c ? 8 : 16, w = c ? m->mbw * 8 : m->mbw * 16, h = c ? m->mbh * 8 : m->mbh * 16;
        int vx = c ? mv[0] / 2 : mv[0], vy = c ? mv[1] / 2 : mv[1];
        int x = mx * n + (vx >> 1), y = my * n + (vy >> 1), hx = vx & 1, hy = vy & 1;

        /* (a broken stream only: never outside the picture) */
        if (x < 0) x = hx = 0;
        if (y < 0) y = hy = 0;
        if (x + n + hx > w) { x = w - n; hx = 0; }
        if (y + n + hy > h) { y = h - n; hy = 0; }
        move_block(m->frame[m->cur].p[c] + (size_t)my * n * w + mx * n, ref->p[c] + (size_t)y * w + x, w, n, hx, hy, avg);
    }
}

static int motion(Bits *b, int fcode, int *pmv)
{
    int t;

    for (t = 0; t < 2; t++) {
        /* fcode: horizontal in the high half */
        int f = t ? fcode & 15 : fcode >> 4, r = f - 1, code, d;
        Vlc v = v_motion[peek(b) >> 21];

        if (!v.len)
            return 0;
        b->pos += v.len;
        code = v.val;
        if (code) {
            int neg = (int)get(b, 1);

            d = r ? ((code - 1) << r) + (int)get(b, r) + 1 : code;
            d = pmv[t] + (neg ? -d : d);
            r = 16 << r;                                /* wraps into -r..r-1 */
            if (d < -r) d += 2 * r;
            if (d >= r) d -= 2 * r;
            pmv[t] = d;
        }
    }
    return 1;
}

enum { MB_QUANT = 1, MB_FWD = 2, MB_BWD = 4, MB_PATTERN = 8, MB_INTRA = 16 };

static int mb_type(Bits *b, int type)
{
    static const struct { uint8_t c, l, f; } p[7] = {
        { 1, 1, MB_FWD | MB_PATTERN }, { 1, 2, MB_PATTERN }, { 1, 3, MB_FWD }, { 3, 5, MB_INTRA },
        { 2, 5, MB_QUANT | MB_FWD | MB_PATTERN }, { 1, 5, MB_QUANT | MB_PATTERN }, { 1, 6, MB_QUANT | MB_INTRA } };
    static const struct { uint8_t c, l, f; } bi[11] = {
        { 2, 2, MB_FWD | MB_BWD }, { 3, 2, MB_FWD | MB_BWD | MB_PATTERN }, { 2, 3, MB_BWD }, { 3, 3, MB_BWD | MB_PATTERN },
        { 2, 4, MB_FWD }, { 3, 4, MB_FWD | MB_PATTERN }, { 3, 5, MB_INTRA }, { 2, 5, MB_QUANT | MB_FWD | MB_BWD | MB_PATTERN },
        { 3, 6, MB_QUANT | MB_FWD | MB_PATTERN }, { 2, 6, MB_QUANT | MB_BWD | MB_PATTERN }, { 1, 6, MB_QUANT | MB_INTRA } };
    uint32_t v = peek(b);
    int i;

    if (type == 1) {
        if (v >> 31) { b->pos += 1; return MB_INTRA; }
        if (v >> 30 == 1) { b->pos += 2; return MB_INTRA | MB_QUANT; }
        return 0;
    }
    if (type == 2) {
        for (i = 0; i < 7; i++)
            if (v >> (32 - p[i].l) == p[i].c) { b->pos += p[i].l; return p[i].f; }
        return 0;
    }
    for (i = 0; i < 11; i++)
        if (v >> (32 - bi[i].l) == bi[i].c) { b->pos += bi[i].l; return bi[i].f; }
    return 0;
}

static void mpeg2_slice(PcMpeg2 *m, const uint8_t *p, size_t len)
{
    Bits b = { p, len * 8, 32 };
    int row = p[3] - 1, at = row * m->mbw - 1, end = (row + 1) * m->mbw, first = 1, scale, i, flags = 0;
    int dc[3], pmv[2][2] = { { 0, 0 }, { 0, 0 } }, dir = 0;
    Planes *o = &m->frame[m->cur];

    if (row >= m->mbh)
        return;
    dc[0] = dc[1] = dc[2] = 128 << m->dc_shift;
    scale = (int)get(&b, 5);
    scale = m->qst ? scale_steps[scale] : scale * 2;
    while (get(&b, 1))                                  /* extra information */
        get(&b, 8);
    while (b.pos < b.bits && (peek(&b) >> 9)) {         /* (23 zeros: the next start code) */
        int inc = 0, cbp, mx, my;
        Vlc v;

        while (peek(&b) >> 21 == 8) {                   /* escape */
            b.pos += 11;
            inc += 33;
        }
        v = v_addr[peek(&b) >> 21];
        if (!v.len)
            return;
        b.pos += v.len;
        inc += v.val;
        if (at + inc >= end)
            return;
        if (!first && inc > 1) {                        /* skipped ones */
            dc[0] = dc[1] = dc[2] = 128 << m->dc_shift;
            if (m->type == 2)
                pmv[0][0] = pmv[0][1] = 0;
            for (i = 1; i < inc; i++) {
                mx = (at + i) % m->mbw;
                if (m->type == 2)
                    predict(m, &m->frame[m->fwd], mx, row, pmv[0], 0);
                else {
                    if (dir & MB_FWD)
                        predict(m, &m->frame[m->fwd], mx, row, pmv[0], 0);
                    if (dir & MB_BWD)
                        predict(m, &m->frame[m->bwd], mx, row, pmv[1], !!(dir & MB_FWD));
                }
            }
        }
        first = 0;
        at += inc;
        mx = at % m->mbw;
        my = at / m->mbw;
        flags = mb_type(&b, m->type);
        if (!flags)
            return;
        if (flags & MB_QUANT) {
            scale = (int)get(&b, 5);
            scale = m->qst ? scale_steps[scale] : scale * 2;
        }
        if (flags & MB_INTRA) {
            pmv[0][0] = pmv[0][1] = pmv[1][0] = pmv[1][1] = 0;
            cbp = 63;
        } else {
            dc[0] = dc[1] = dc[2] = 128 << m->dc_shift;
            if ((flags & MB_FWD) && !motion(&b, m->fcode[0][0] << 4 | m->fcode[0][1], pmv[0]))
                return;
            if ((flags & MB_BWD) && !motion(&b, m->fcode[1][0] << 4 | m->fcode[1][1], pmv[1]))
                return;
            dir = flags & (MB_FWD | MB_BWD);
            if (m->type == 2 && !(flags & MB_FWD)) {
                pmv[0][0] = pmv[0][1] = 0;
                dir = MB_FWD;
            }
            if (dir & MB_FWD)
                predict(m, &m->frame[m->fwd], mx, my, pmv[0], 0);
            if (dir & MB_BWD)
                predict(m, &m->frame[m->bwd], mx, my, pmv[1], !!(dir & MB_FWD));
            cbp = 0;
            if (flags & MB_PATTERN) {
                v = v_cbp[peek(&b) >> 23];
                if (!v.len)
                    return;
                b.pos += v.len;
                cbp = v.val;
            }
        }
        for (i = 0; i < 6; i++)
            if (cbp & 32 >> i) {
                int c = i < 4 ? 0 : i - 3, w = c ? m->mbw * 8 : m->mbw * 16;
                uint8_t *d = o->p[c] + (c ? (size_t)my * 8 * w + mx * 8 :
                                        (size_t)(my * 16 + (i >> 1) * 8) * w + mx * 16 + (i & 1) * 8);

                if (!mpeg2_block(m, &b, flags & MB_INTRA, scale, c, &dc[c], d, w))
                    return;
            }
    }
}

static void mpeg2_rgba(const PcMpeg2 *m, const Planes *f, uint8_t *o)
{
    int x, y, w = m->mbw * 16;

    for (y = 0; y < m->h; y++) {
        const uint8_t *l = f->p[0] + (size_t)y * w, *cb = f->p[1] + (size_t)(y >> 1) * (w / 2), *cr = f->p[2] + (size_t)(y >> 1) * (w / 2);

        for (x = 0; x < m->w; x++, o += 4) {
            int v = (l[x] - 16) * 76309 + 32768, u = cb[x >> 1] - 128, r = cr[x >> 1] - 128;       /* (as above) */

            o[0] = clip((v + 104597 * r) >> 16);
            o[1] = clip((v - 25675 * u - 53279 * r) >> 16);
            o[2] = clip((v + 132201 * u) >> 16);
            o[3] = 255;
        }
    }
}

static int mpeg2_sequence(PcMpeg2 *m, const uint8_t *p, size_t len)
{
    static const double rates[9] = { 0, 24000.0 / 1001, 24, 25, 30000.0 / 1001, 30, 50, 60000.0 / 1001, 60 };
    Bits b = { p, len * 8, 32 };
    int w = (int)get(&b, 12), h = (int)get(&b, 12), rate, i, c;

    get(&b, 4);
    rate = (int)get(&b, 4);
    get(&b, 30);                                        /* bit rate, marker, buffer size, constrained */
    if (w < 16 || h < 16 || w > 1920 || h > 1088 || (m->w && (w != m->w || h != m->h)))
        return 0;
    if (get(&b, 1))
        for (i = 0; i < 64; i++)
            m->intra[zigzag[i]] = (uint8_t)get(&b, 8);
    else
        memcpy(m->intra, matrix, 64);
    if (get(&b, 1))
        for (i = 0; i < 64; i++)
            m->inter[zigzag[i]] = (uint8_t)get(&b, 8);
    else
        memset(m->inter, 16, 64);
    m->fps = rate > 0 && rate < 9 ? rates[rate] : rates[4];
    if (m->w)
        return 1;
    m->w = w;
    m->h = h;
    m->mbw = (w + 15) / 16;
    m->mbh = (h + 15) / 16;
    for (i = 0; i < 3; i++)
        for (c = 0; c < 3; c++) {
            size_t n = (size_t)m->mbw * m->mbh * (c ? 64 : 256);

            m->frame[i].p[c] = malloc(n + 16);          /* (rows are read 8 at a time, one further for half samples) */
            if (!m->frame[i].p[c])
                return 0;
            memset(m->frame[i].p[c], c ? 128 : 16, n + 16);
        }
    return 1;
}

PcMpeg2 *pc_mpeg2_open(int (*read)(void *, uint8_t *, int), void *ctx)
{
    static int ready;
    PcMpeg2 *m = calloc(1, sizeof(*m));
    size_t len;

    if (!m)
        return NULL;
    if (!ready) {
        tables();
        mpeg2_tables();
        ready = 1;
    }
    m->read = read;
    m->ctx = ctx;
    m->fwd = 0;
    m->bwd = 1;
    m->cur = 2;
    while (es_unit(m, &len)) {
        if (m->es[m->es_at + 3] == 0xb3) {
            if (!mpeg2_sequence(m, m->es + m->es_at, len))
                break;
            return m;
        }
        m->es_at += len;
    }
    pc_mpeg2_close(m);
    return NULL;
}

void pc_mpeg2_close(PcMpeg2 *m)
{
    int i;

    if (!m)
        return;
    for (i = 0; i < 9; i++)
        free(m->frame[i / 3].p[i % 3]);
    free(m->es);
    free(m);
}

void pc_mpeg2_size(const PcMpeg2 *m, int *w, int *h, double *fps)
{
    *w = m->w;
    *h = m->h;
    *fps = m->fps;
}

/* The next picture to show as w x h RGBA; 0 at the end, -1 when the movie is of a kind not decoded here. */
int pc_mpeg2_picture(PcMpeg2 *m, uint8_t *rgba)
{
    size_t len;

    for (;;) {
        const uint8_t *p;
        int more = es_unit(m, &len), id, t;

        p = m->es + m->es_at;
        id = more ? p[3] : 0xb7;
        if (m->started && (id == 0 || id > 0xaf) && id != 0xb5 && id != 0xb2) {        /* the picture is complete */
            m->started = 0;
            if (m->type == 3) {
                if (m->refs < 2)
                    continue;                           /* (its first reference was never there) */
                mpeg2_rgba(m, &m->frame[m->cur], rgba);
                return 1;
            }
            t = m->fwd;                                 /* the older reference goes, the new one waits for its turn */
            m->fwd = m->bwd;
            m->bwd = m->cur;
            m->cur = t;
            if (m->refs < 2)
                m->refs++;
            if (m->refs == 2) {
                mpeg2_rgba(m, &m->frame[m->fwd], rgba);
                return 1;
            }
            continue;
        }
        if (!more) {
            if (!m->refs || m->shown_last)
                return 0;
            m->shown_last = 1;
            mpeg2_rgba(m, &m->frame[m->bwd], rgba);
            return 1;
        }
        m->es_at += len;
        if (id == 0xb3) {
            if (!mpeg2_sequence(m, p, len))
                return -1;
        } else if (id == 0 && len >= 6) {
            m->type = p[5] >> 3 & 7;
            if (m->type < 1 || m->type > 3)
                return -1;
        } else if (id == 0xb5 && len >= 9 && p[4] >> 4 == 8) {          /* picture coding extension */
            m->fcode[0][0] = p[4] & 15;
            m->fcode[0][1] = p[5] >> 4;
            m->fcode[1][0] = p[5] & 15;
            m->fcode[1][1] = p[6] >> 4;
            m->dc_shift = p[6] >> 2 & 3;
            m->qst = p[7] >> 4 & 1;
            m->ivlc = p[7] >> 3 & 1;
            m->alt = p[7] >> 2 & 1;
            if ((p[6] & 3) != 3 || !(p[7] >> 6 & 1) || (p[7] >> 5 & 1))
                return -1;                              /* fields, or hidden vectors */
        } else if (id == 0xb5 && len >= 6 && p[4] >> 4 == 1) {
            if ((p[5] >> 1 & 3) != 1)
                return -1;                              /* not 4:2:0 */
        } else if (id >= 1 && id <= 0xaf) {
            if (!m->started) {
                m->started = 1;
                if ((m->type == 2 && !m->refs) || (m->type == 3 && m->refs < 2))
                    continue;
            }
            /* for a P picture the newest reference is the one it starts from */
            if (m->type == 2) {
                int keep = m->fwd;

                m->fwd = m->bwd;
                mpeg2_slice(m, p, len);
                m->fwd = keep;
            } else if (m->type == 1 || m->refs == 2)
                mpeg2_slice(m, p, len);
        }
    }
}
