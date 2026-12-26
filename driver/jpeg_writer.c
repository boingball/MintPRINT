#include "jpeg_writer.h"

static const unsigned char mp_q_luma[64] = {
     8, 9,10,11,12,13,14,15,
     9,10,11,12,13,14,15,16,
    10,11,12,13,14,15,16,17,
    11,12,13,14,15,16,17,18,
    12,13,14,15,16,17,18,19,
    13,14,15,16,17,18,19,20,
    14,15,16,17,18,19,20,21,
    15,16,17,18,19,20,21,22
};

static const unsigned char mp_q_chroma[64] = {
    10,11,12,13,14,15,16,17,
    11,12,13,14,15,16,17,18,
    12,13,14,15,16,17,18,19,
    13,14,15,16,17,18,19,20,
    14,15,16,17,18,19,20,21,
    15,16,17,18,19,20,21,22,
    16,17,18,19,20,21,22,23,
    17,18,19,20,21,22,23,24
};

/* JPEG zig-zag order as direct row-major coefficient indices.  The old
 * encoder rebuilt this sequence with nested loops for every AC coefficient
 * and every DQT byte.  A 64-byte table is vastly cheaper on 68k and is
 * format-identical. */
static const unsigned char mp_zigzag[64] = {
     0, 1, 8,16, 9, 2, 3,10,
    17,24,32,25,18,11, 4, 5,
    12,19,26,33,40,48,41,34,
    27,20,13, 6, 7,14,21,28,
    35,42,49,56,57,50,43,36,
    29,22,15,23,30,37,44,51,
    58,59,52,45,38,31,39,46,
    53,60,61,54,47,55,62,63
};

static long mp_round_shift(long v, int bits)
{
    long add = 1L << (bits - 1);
    if (v < 0) return -(((-v) + add) >> bits);
    return (v + add) >> bits;
}

/* AAN (Arai, Agui, Nakajima 1988) fast integer forward DCT - the same
 * algorithm family as IJG libjpeg's jfdctfst.c. A direct 8x8 matrix DCT
 * needs roughly 1024 multiplies per block; AAN restructures it into two
 * butterfly passes with about 80 multiplies and defers the non-uniform
 * coefficient scale until quantisation. */
#define MP_FDCT_CONST_BITS 8
#define MP_FDCT_FIX_0_382683433 98L
#define MP_FDCT_FIX_0_541196100 139L
#define MP_FDCT_FIX_0_707106781 181L
#define MP_FDCT_FIX_1_306562965 334L

const long mp_fdct_aan_scale[64] = {
    16384, 22725, 21407, 19266, 16384, 12873,  8867,  4520,
    22725, 31521, 29692, 26722, 22725, 17855, 12299,  6270,
    21407, 29692, 27969, 25172, 21407, 16819, 11585,  5906,
    19266, 26722, 25172, 22654, 19266, 15137, 10426,  5315,
    16384, 22725, 21407, 19266, 16384, 12873,  8867,  4520,
    12873, 17855, 16819, 15137, 12873, 10114,  6967,  3552,
     8867, 12299, 11585, 10426,  8867,  6967,  4799,  2446,
     4520,  6270,  5906,  5315,  4520,  3552,  2446,  1247
};

static int mp_abs(int v) { return v < 0 ? -v : v; }

static int mp_category(int v)
{
    unsigned int a = (unsigned int)mp_abs(v);
    int n = 0;
    while (a) { ++n; a >>= 1; }
    return n;
}

static unsigned int mp_amplitude_bits(int v, int size)
{
    if (size == 0) return 0;
    if (v >= 0) return (unsigned int)v;
    return (unsigned int)(v + ((1 << size) - 1));
}

static int mp_write_raw(MPJpegEncoder *e, const unsigned char *p,
                        unsigned long n)
{
    if (e->failed) return 0;
    if (!e->write_fn || e->write_fn(e->write_ctx, p, n) != (long)n) {
        e->failed = 1;
        return 0;
    }
    return 1;
}

static int mp_flush_out(MPJpegEncoder *e)
{
    if (!e->out_used) return !e->failed;
    if (!mp_write_raw(e, e->outbuf, e->out_used)) return 0;
    e->out_used = 0;
    return 1;
}

static int mp_put_byte(MPJpegEncoder *e, unsigned int b)
{
    if (e->failed) return 0;
    e->outbuf[e->out_used++] = (unsigned char)b;
    if (e->out_used == sizeof(e->outbuf)) return mp_flush_out(e);
    return 1;
}

static int mp_put_marker(MPJpegEncoder *e, unsigned int m)
{
    return mp_put_byte(e, 0xff) && mp_put_byte(e, m);
}

static int mp_put_u16(MPJpegEncoder *e, unsigned int v)
{
    return mp_put_byte(e, (v >> 8) & 255) && mp_put_byte(e, v & 255);
}

static int mp_emit_entropy_byte(MPJpegEncoder *e, unsigned int b)
{
    if (!mp_put_byte(e, b)) return 0;
    if (b == 0xff) return mp_put_byte(e, 0x00);
    return 1;
}

static int mp_put_bits(MPJpegEncoder *e, unsigned int bits, int count)
{
    if (count <= 0) return !e->failed;
    bits &= (count == 32) ? 0xffffffffUL : ((1UL << count) - 1UL);
    e->bit_acc = (e->bit_acc << count) | bits;
    e->bit_count += count;
    while (e->bit_count >= 8) {
        unsigned int b = (unsigned int)((e->bit_acc >>
                                         (e->bit_count - 8)) & 255UL);
        e->bit_count -= 8;
        if (!mp_emit_entropy_byte(e, b)) return 0;
    }
    return 1;
}

static int mp_flush_bits(MPJpegEncoder *e)
{
    if (e->bit_count > 0) {
        int pad = 8 - e->bit_count;
        unsigned int ones = (1U << pad) - 1U;
        if (!mp_put_bits(e, ones, pad)) return 0;
    }
    e->bit_acc = 0;
    e->bit_count = 0;
    return 1;
}

static long mp_fdct_mul(long var, long c)
{
    return mp_round_shift(var * c, MP_FDCT_CONST_BITS);
}

static void mp_fdct_pass(long *data, int base, int stride)
{
    long t0, t1, t2, t3, t4, t5, t6, t7;
    long t10, t11, t12, t13;
    long z1, z2, z3, z4, z5, z11, z13;
    long v0 = data[base + 0 * stride];
    long v1 = data[base + 1 * stride];
    long v2 = data[base + 2 * stride];
    long v3 = data[base + 3 * stride];
    long v4 = data[base + 4 * stride];
    long v5 = data[base + 5 * stride];
    long v6 = data[base + 6 * stride];
    long v7 = data[base + 7 * stride];

    t0 = v0 + v7; t7 = v0 - v7;
    t1 = v1 + v6; t6 = v1 - v6;
    t2 = v2 + v5; t5 = v2 - v5;
    t3 = v3 + v4; t4 = v3 - v4;

    t10 = t0 + t3; t13 = t0 - t3;
    t11 = t1 + t2; t12 = t1 - t2;

    data[base + 0 * stride] = t10 + t11;
    data[base + 4 * stride] = t10 - t11;

    z1 = mp_fdct_mul(t12 + t13, MP_FDCT_FIX_0_707106781);
    data[base + 2 * stride] = t13 + z1;
    data[base + 6 * stride] = t13 - z1;

    t10 = t4 + t5;
    t11 = t5 + t6;
    t12 = t6 + t7;

    z5 = mp_fdct_mul(t10 - t12, MP_FDCT_FIX_0_382683433);
    z2 = mp_fdct_mul(t10, MP_FDCT_FIX_0_541196100) + z5;
    z4 = mp_fdct_mul(t12, MP_FDCT_FIX_1_306562965) + z5;
    z3 = mp_fdct_mul(t11, MP_FDCT_FIX_0_707106781);

    z11 = t7 + z3;
    z13 = t7 - z3;

    data[base + 5 * stride] = z13 + z2;
    data[base + 3 * stride] = z13 - z2;
    data[base + 1 * stride] = z11 + z4;
    data[base + 7 * stride] = z11 - z4;
}

void mp_fdct(const short *block, long *out)
{
    int i;
    for (i = 0; i < 64; ++i) out[i] = (long)block[i];
    for (i = 0; i < 8; ++i) mp_fdct_pass(out, i * 8, 1);
    for (i = 0; i < 8; ++i) mp_fdct_pass(out, i, 8);
}

static int mp_quantize_by(long raw, long den)
{
    long num = raw * 2048L;
    long half = den >> 1;

    /* Most coefficients round to zero.  Find that out without the division:
     * this driver is built for the 68000, where a 32-bit division is a
     * library call. */
    if (num < half && num > -half) return 0;
    if (num < 0) return (int)(-(((-num) + den / 2) / den));
    return (int)((num + den / 2) / den);
}

int mp_quantize_aan(long raw, int q, long aan_scale)
{
    return mp_quantize_by(raw, (long)q * aan_scale);
}

static int mp_emit_dc(MPJpegEncoder *e, int diff)
{
    int size = mp_category(diff);
    if (size > 11) size = 11;
    if (!mp_put_bits(e, (unsigned int)size, 4)) return 0;
    return mp_put_bits(e, mp_amplitude_bits(diff, size), size);
}

static int mp_ac_code_for(int run, int size)
{
    if (run == 0 && size == 0) return 0;
    if (run == 15 && size == 0) return 1;
    return 2 + run * 10 + (size - 1);
}

static int mp_emit_ac_symbol(MPJpegEncoder *e, int run, int size)
{
    int code = mp_ac_code_for(run, size);
    return mp_put_bits(e, (unsigned int)code, 8);
}

static int mp_block_constant(const short *samples, short *value_out)
{
    short value;
    int k;

    value = samples[0];
    for (k = 1; k < 64; ++k) {
        if (samples[k] != value) return 0;
    }
    if (value_out) *value_out = value;
    return 1;
}

/* Remembered blocks of pure black and white, which is what text is made of:
 * the same few letter shapes, at the same few offsets, hundreds of times on
 * a page.  An entry holds the finished code bits of the 63 AC coefficients,
 * so a block seen before needs no transform, no 64 quantisations and no
 * coding, and comes out bit for bit the same. */
#define MP_JPEG_AC_WORDS 73     /* 63 symbols of at most 18 bits, and one */
struct MPJpegCacheEntry {
    unsigned char key[8];       /* one bit a pixel, set = white */
    short used;
    short dc;
    short bits;
    unsigned short word[MP_JPEG_AC_WORDS];
};

static struct MPJpegCacheEntry *mp_cache_slot(MPJpegEncoder *e,
                                              const unsigned char *key)
{
    unsigned int h = 0;
    int i;

    for (i = 0; i < 8; ++i) h = (h * 5U + (h >> 11) + key[i]) & 0xffffU;
    h ^= h >> 6;
    return (struct MPJpegCacheEntry *)e->cache + (h & e->cache_mask);
}

static int mp_encode_cached(MPJpegEncoder *e, const struct MPJpegCacheEntry *c,
                            int *dc_pred)
{
    int diff = c->dc - *dc_pred;
    int left = c->bits;
    const unsigned short *w = c->word;

    *dc_pred = c->dc;
    if (!mp_emit_dc(e, diff)) return 0;
    /* Whole words at a time: the bits waiting in the encoder stay as many as
     * they are, and two bytes go out. */
    if (left >= 16) {
        int waiting = e->bit_count;
        unsigned long acc = e->bit_acc & ((1UL << waiting) - 1UL);

        for (; left >= 16; left -= 16) {
            unsigned int b;

            if (e->out_used + 4UL > sizeof(e->outbuf) && !mp_flush_out(e))
                return 0;
            acc = (acc << 16) | *w++;
            b = (unsigned int)((acc >> (waiting + 8)) & 255UL);
            e->outbuf[e->out_used++] = (unsigned char)b;
            if (b == 255U) e->outbuf[e->out_used++] = 0;
            b = (unsigned int)((acc >> waiting) & 255UL);
            e->outbuf[e->out_used++] = (unsigned char)b;
            if (b == 255U) e->outbuf[e->out_used++] = 0;
            acc &= (1UL << waiting) - 1UL;
        }
        e->bit_acc = acc;
        if (e->out_used == sizeof(e->outbuf) && !mp_flush_out(e)) return 0;
    }
    return left ? mp_put_bits(e, (unsigned int)*w >> (16 - left), left) :
                  !e->failed;
}

static int mp_encode_block(MPJpegEncoder *e, const short *samples,
                           const unsigned char *qtable, int *dc_pred)
{
    long coeff[64];
    int qcoeff[64];
    const long *den;
    int k, run;
    int dc, diff;
    short constant_value;

    ++e->blocks_total;

    /* A constant 8x8 block has one DC coefficient and 63 exact zero AC
     * coefficients.  Printing spends a lot of time on white page margins
     * and flat colour areas, so avoid the complete AAN transform plus 64
     * quantisation divisions for those blocks.  Calling the existing DC
     * quantiser with the mathematically exact raw AAN DC (64 * sample)
     * preserves the current bitstream maths and leaves only one divide. */
    if (mp_block_constant(samples, &constant_value)) {
        ++e->blocks_constant;
        dc = mp_quantize_aan((long)constant_value * 64L,
                             (int)qtable[0], mp_fdct_aan_scale[0]);
        diff = dc - *dc_pred;
        *dc_pred = dc;
        if (!mp_emit_dc(e, diff)) return 0;
        return mp_emit_ac_symbol(e, 0, 0);
    }

    mp_fdct(samples, coeff);
    den = qtable == mp_q_luma ? e->divisor[0] : e->divisor[1];
    for (k = 0; k < 64; ++k)
        qcoeff[k] = mp_quantize_by(coeff[k], den[k]);

    dc = qcoeff[0];
    diff = dc - *dc_pred;
    *dc_pred = dc;
    if (!mp_emit_dc(e, diff)) return 0;

    run = 0;
    for (k = 1; k < 64; ++k) {
        int idx = (int)mp_zigzag[k];
        int v = qcoeff[idx];
        int size;
        if (v == 0) {
            ++run;
            continue;
        }
        while (run >= 16) {
            if (!mp_emit_ac_symbol(e, 15, 0)) return 0;
            run -= 16;
        }
        size = mp_category(v);
        if (size > 10) size = 10;
        if (!mp_emit_ac_symbol(e, run, size) ||
            !mp_put_bits(e, mp_amplitude_bits(v, size), size))
            return 0;
        run = 0;
    }
    if (run) return mp_emit_ac_symbol(e, 0, 0);
    return 1;
}

/* What a block of black and white needs besides, made once a page: the
 * transform of each of the 256 possible rows of 8 pixels, and how to quantise
 * without a division. */
struct MPJpegTables {
    short row[256][8];
    unsigned short least[64];   /* what rounds to 1, in zigzag order */
    unsigned short reciprocal[64];      /* 2^27 / divisor */
    unsigned long divisor[64];
};

static void mp_make_tables(const MPJpegEncoder *e, struct MPJpegTables *t)
{
    int i, k;

    for (i = 0; i < 256; ++i) {
        long v[8];

        for (k = 0; k < 8; ++k) v[k] = (i & (0x80 >> k)) ? 127L : -128L;
        mp_fdct_pass(v, 0, 1);
        for (k = 0; k < 8; ++k) t->row[i][k] = (short)v[k];
    }
    for (k = 0; k < 64; ++k) {
        long den = e->divisor[0][mp_zigzag[k]];

        t->divisor[k] = (unsigned long)den;
        t->least[k] = (unsigned short)(((den >> 1) + 2047L) >> 11);
        t->reciprocal[k] = (unsigned short)((1L << 27) / den);
    }
}

/* mp_fdct_mul() for a var of 16 bits: one short multiplication. */
static short mp_fdct_mul16(short var, short c)
{
    long v = (long)var * (long)c;

    if (v < 0) return (short)-((-v + 128L) >> 8);
    return (short)((v + 128L) >> 8);
}

/* Fills in an entry of the cache: the same arithmetic as mp_encode_block(),
 * but all of it fits 16 bits here, and the rows are ready made. */
static void mp_code_bits_block(const struct MPJpegTables *t,
                               struct MPJpegCacheEntry *c,
                               const unsigned char *key)
{
    short data[64];
    unsigned short *w = c->word;
    unsigned long acc = 0;
    int have = 0, total = 0, run = 0, k;

    for (k = 0; k < 8; ++k) {
        const short *from = t->row[key[k]];
        short *to = data + k * 8;

        to[0] = from[0]; to[1] = from[1]; to[2] = from[2]; to[3] = from[3];
        to[4] = from[4]; to[5] = from[5]; to[6] = from[6]; to[7] = from[7];
        c->key[k] = key[k];
    }
    for (k = 0; k < 8; ++k) {   /* mp_fdct_pass() down a column */
        short *d = data + k;
        short t0 = (short)(d[0] + d[56]), t7 = (short)(d[0] - d[56]);
        short t1 = (short)(d[8] + d[48]), t6 = (short)(d[8] - d[48]);
        short t2 = (short)(d[16] + d[40]), t5 = (short)(d[16] - d[40]);
        short t3 = (short)(d[24] + d[32]), t4 = (short)(d[24] - d[32]);
        short t10 = (short)(t0 + t3), t13 = (short)(t0 - t3);
        short t11 = (short)(t1 + t2), t12 = (short)(t1 - t2);
        short z1, z2, z3, z4, z5, z11, z13;

        d[0] = (short)(t10 + t11);
        d[32] = (short)(t10 - t11);
        z1 = mp_fdct_mul16((short)(t12 + t13), MP_FDCT_FIX_0_707106781);
        d[16] = (short)(t13 + z1);
        d[48] = (short)(t13 - z1);

        t10 = (short)(t4 + t5);
        t11 = (short)(t5 + t6);
        t12 = (short)(t6 + t7);
        z5 = mp_fdct_mul16((short)(t10 - t12), MP_FDCT_FIX_0_382683433);
        z2 = (short)(mp_fdct_mul16(t10, MP_FDCT_FIX_0_541196100) + z5);
        z4 = (short)(mp_fdct_mul16(t12, MP_FDCT_FIX_1_306562965) + z5);
        z3 = mp_fdct_mul16(t11, MP_FDCT_FIX_0_707106781);
        z11 = (short)(t7 + z3);
        z13 = (short)(t7 - z3);
        d[40] = (short)(z13 + z2);
        d[24] = (short)(z13 - z2);
        d[8] = (short)(z11 + z4);
        d[56] = (short)(z11 - z4);
    }

    for (k = 0; k < 64; ++k) {
        short raw = data[mp_zigzag[k]];
        unsigned short size = (unsigned short)(raw < 0 ? -raw : raw);
        unsigned short v;
        unsigned long rest, den;
        int bits, code;

        if (size < t->least[k]) {
            if (k) ++run; else c->dc = 0;
            continue;
        }
        /* (size * 2048 + den / 2) / den: about, and then exactly */
        den = t->divisor[k];
        v = (unsigned short)(((unsigned long)size * t->reciprocal[k]) >> 16);
        rest = ((unsigned long)size << 11) + (den >> 1) -
               (((unsigned long)v * (unsigned short)(den >> 16)) << 16) -
               (unsigned long)v * (unsigned short)den;
        while (rest >= den) { ++v; rest -= den; }
        if (!k) {
            c->dc = (short)(raw < 0 ? -(int)v : (int)v);
            continue;
        }
        for (; run >= 16; run -= 16) {
            acc = (acc << 8) | 1UL;     /* 16 zeros */
            have += 8;
            if (have >= 16) {
                have -= 16;
                *w++ = (unsigned short)(acc >> have);
                total += 16;
            }
        }
        if (v < 16) bits = v < 4 ? (v < 2 ? 1 : 2) : (v < 8 ? 3 : 4);
        else for (bits = 5; v >> bits; ++bits) ;
        if (raw < 0) v = (unsigned short)((1U << bits) - 1U - v);
        code = 2 + run * 10 + bits - 1;         /* mp_ac_code_for() */
        run = 0;
        acc = (acc << 8) | (unsigned long)code;
        have += 8;
        if (have >= 16) {
            have -= 16;
            *w++ = (unsigned short)(acc >> have);
            total += 16;
        }
        acc = (acc << bits) | v;
        have += bits;
        if (have >= 16) {
            have -= 16;
            *w++ = (unsigned short)(acc >> have);
            total += 16;
        }
    }
    if (run) {
        acc <<= 8;                              /* the end of the block */
        have += 8;
        if (have >= 16) {
            have -= 16;
            *w++ = (unsigned short)(acc >> have);
            total += 16;
        }
    }
    if (have) *w = (unsigned short)(acc << (16 - have));
    c->bits = (short)(total + have);
    c->used = 1;
}

/* The constant-block path above for a sample value already known. */
static int mp_encode_constant_block(MPJpegEncoder *e, int value,
                                    const unsigned char *qtable, int *dc_pred)
{
    int dc = mp_quantize_aan((long)value * 64L, (int)qtable[0],
                             mp_fdct_aan_scale[0]);
    int diff = dc - *dc_pred;

    ++e->blocks_total;
    ++e->blocks_constant;
    *dc_pred = dc;
    if (!mp_emit_dc(e, diff)) return 0;
    return mp_emit_ac_symbol(e, 0, 0);
}

/* Whole-longword access to packed RGB rows. Any even address will do on every
 * 68k; other hosts (the tests) get natural alignment. */
typedef unsigned long __attribute__((__may_alias__)) mp_word;
#ifdef __m68k__
#define MP_WORD_ALIGNED(p) (((unsigned long)(p) & 1UL) == 0UL)
#else
#define MP_WORD_ALIGNED(p) \
    (((unsigned long)(p) & (unsigned long)(sizeof(mp_word) - 1)) == 0UL)
#endif
#define MP_WORDS_PER_48 (48 / (int)sizeof(mp_word))

/* TRUE when all 16x16 pixels of an MCU are pure white - most of a normal
 * document. Checking 768 bytes as longwords, usually failing within the first
 * few on anything else, replaces 256 RGB-to-luma and 64 chroma conversions. */
static int mp_mcu_is_white(const unsigned char *p, unsigned long stride)
{
    int row, i;

    for (row = 0; row < 16; ++row, p += stride) {
        if (MP_WORD_ALIGNED(p)) {
            const mp_word *w = (const mp_word *)p;
            for (i = 0; i < MP_WORDS_PER_48; ++i)
                if (w[i] != ~(mp_word)0) return 0;
        } else {
            for (i = 0; i < 48; ++i)
                if (p[i] != 255) return 0;
        }
    }
    return 1;
}

/* TRUE when no pixel of the MCU has a colour: its two chroma blocks are then
 * exactly zero, and its luma is the grey itself.  A coloured MCU is found
 * out at its first coloured pixel. */
static int mp_mcu_is_grey(const unsigned char *p, unsigned long stride)
{
    int row, i;

    for (row = 0; row < 16; ++row, p += stride) {
        const unsigned char *q = p;
        for (i = 0; i < 16; ++i, q += 3)
            if (q[0] != q[1] || q[1] != q[2]) return 0;
    }
    return 1;
}

static int mp_encode_white_mcu(MPJpegEncoder *e)
{
    int i;

    if (e->dc_y == e->white_dc && !e->dc_cb && !e->dc_cr) {
        /* After white: six blocks of twelve zero bits.  Whatever bits are
         * waiting fill the first byte with zeros and leave as many. */
        if (e->out_used + 9UL >= sizeof(e->outbuf) && !mp_flush_out(e))
            return 0;
        e->outbuf[e->out_used++] =
            (unsigned char)((e->bit_acc << (8 - e->bit_count)) & 255UL);
        for (i = 0; i < 8; ++i) e->outbuf[e->out_used++] = 0;
        e->bit_acc = 0;
        e->blocks_total += 6UL;
        e->blocks_constant += 6UL;
        return !e->failed;
    }
    for (i = 0; i < 4; ++i)
        if (!mp_encode_constant_block(e, 127, mp_q_luma, &e->dc_y)) return 0;
    return mp_encode_constant_block(e, 0, mp_q_chroma, &e->dc_cb) &&
           mp_encode_constant_block(e, 0, mp_q_chroma, &e->dc_cr);
}

static int mp_encode_grey_mcu(MPJpegEncoder *e, const unsigned char *src,
                              unsigned long stride)
{
    short block[64];
    int by, bx, yy, xx;

    for (by = 0; by < 2; ++by) {
        for (bx = 0; bx < 2; ++bx) {
            const unsigned char *row = src + (unsigned long)(by * 8) * stride +
                                       (unsigned long)(bx * 24);
            short *d = block;

            for (yy = 0; yy < 8; ++yy, row += stride) {
                const unsigned char *p = row;
                for (xx = 0; xx < 8; ++xx, p += 3)
                    *d++ = (short)((int)p[0] - 128);
            }
            if (!mp_encode_block(e, block, mp_q_luma, &e->dc_y)) return 0;
        }
    }
    return mp_encode_constant_block(e, 0, mp_q_chroma, &e->dc_cb) &&
           mp_encode_constant_block(e, 0, mp_q_chroma, &e->dc_cr);
}

/* One luma block of a black and white page, one bit a pixel. */
static int mp_encode_bits_block(MPJpegEncoder *e, const unsigned char *key)
{
    short block[64];
    short *d = block;
    int i, mask;

    for (i = 1; i < 8 && key[i] == key[0]; ++i) ;
    if (i == 8 && (key[0] == 0 || key[0] == 255))
        return mp_encode_constant_block(e, key[0] ? 127 : -128, mp_q_luma,
                                        &e->dc_y);
    if (e->cache) {
        struct MPJpegCacheEntry *c = mp_cache_slot(e, key);

        for (i = 0; c->used && i < 8 && c->key[i] == key[i]; ++i) ;
        if (i == 8) {
            ++e->blocks_total;
            return mp_encode_cached(e, c, &e->dc_y);
        }
        ++e->blocks_total;
        mp_code_bits_block((const struct MPJpegTables *)e->tables, c, key);
        return mp_encode_cached(e, c, &e->dc_y);
    }
    for (i = 0; i < 8; ++i)
        for (mask = 0x80; mask; mask >>= 1)
            *d++ = (short)((key[i] & mask) ? 127 : -128);
    return mp_encode_block(e, block, mp_q_luma, &e->dc_y);
}

/* mp_encode_mcu_row() for rows of bits. */
static int mp_encode_bits_row(MPJpegEncoder *e)
{
    unsigned long mcus = (e->width + 15UL) / 16UL;
    unsigned long stride = mcus * 2UL;
    unsigned long mx;

    for (mx = 0; mx < mcus; ++mx) {
        const unsigned char *p = e->scratch + mx * 2UL;
        unsigned char key[4][8];
        int i;

        for (i = 0; i < 16 && (p[0] & p[1]) == 255; ++i) p += stride;
        if (i == 16) {
            if (!mp_encode_white_mcu(e)) return 0;
            continue;
        }
        p = e->scratch + mx * 2UL;
        for (i = 0; i < 8; ++i, p += stride) {
            key[0][i] = p[0];
            key[1][i] = p[1];
        }
        for (i = 0; i < 8; ++i, p += stride) {
            key[2][i] = p[0];
            key[3][i] = p[1];
        }
        for (i = 0; i < 4; ++i)
            if (!mp_encode_bits_block(e, key[i])) return 0;
        if (!mp_encode_constant_block(e, 0, mp_q_chroma, &e->dc_cb) ||
            !mp_encode_constant_block(e, 0, mp_q_chroma, &e->dc_cr))
            return 0;
    }
    ++e->mcu_rows_done;
    return 1;
}

static void mp_copy_row(unsigned char *dst, const unsigned char *src,
                        unsigned long bytes)
{
    if (MP_WORD_ALIGNED(dst) && MP_WORD_ALIGNED(src)) {
        mp_word *d = (mp_word *)dst;
        const mp_word *s = (const mp_word *)src;
        unsigned long words = bytes / (unsigned long)sizeof(mp_word);

        bytes -= words * (unsigned long)sizeof(mp_word);
        while (words >= 4UL) {
            d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3];
            d += 4; s += 4;
            words -= 4UL;
        }
        while (words--) *d++ = *s++;
        dst = (unsigned char *)d;
        src = (const unsigned char *)s;
    }
    while (bytes--) *dst++ = *src++;
}

static unsigned char mp_get_rgb(const MPJpegEncoder *e, int row,
                                unsigned long x, int c)
{
    unsigned long sx = x < e->width ? x : (e->width - 1);
    int sr = row;
    if (sr < 0) sr = 0;
    if (sr > 15) sr = 15;
    return e->scratch[((unsigned long)sr * e->width + sx) * 3UL +
                      (unsigned long)c];
}

static short mp_y_from_rgb(int r, int g, int b)
{
    return (short)(((77 * r + 150 * g + 29 * b + 128) >> 8) - 128);
}

static short mp_cb_from_rgb(int r, int g, int b)
{
    return (short)(((-43 * r - 85 * g + 128 * b + 128) >> 8));
}

static short mp_cr_from_rgb(int r, int g, int b)
{
    return (short)(((128 * r - 107 * g - 21 * b + 128) >> 8));
}

static int mp_encode_mcu_row(MPJpegEncoder *e)
{
    unsigned long mx;
    unsigned long mcus = (e->width + 15UL) / 16UL;
    unsigned long full_mcus = e->width / 16UL;
    unsigned long stride = e->width * 3UL;
    short block[64];
    short cb_block[64];
    short cr_block[64];

    for (mx = 0; mx < mcus; ++mx) {
        int by, bx, yy, xx;

        /* Nearly every MCU in a normal printer raster is a complete 16x16
         * block.  For those interior MCUs every source coordinate is known
         * in range, so calling mp_get_rgb() three times per component adds
         * bounds checks, row clamping and repeated address arithmetic for no
         * benefit.  Walk the packed RGB scratch rows directly instead.
         *
         * The old accessor path is retained below for the final partial MCU
         * of widths that are not a multiple of 16, preserving edge-repeat
         * padding exactly.  A4 at 300 dpi is 2480 pixels wide = 155 complete
         * MCUs, so the common benchmark/job never needs the slow path. */
        if (mx < full_mcus) {
            unsigned long base_x = mx * 16UL;

            if (mp_mcu_is_white(e->scratch + base_x * 3UL, stride)) {
                if (!mp_encode_white_mcu(e)) return 0;
                continue;
            }
            if (mp_mcu_is_grey(e->scratch + base_x * 3UL, stride)) {
                if (!mp_encode_grey_mcu(e, e->scratch + base_x * 3UL, stride))
                    return 0;
                continue;
            }

            for (by = 0; by < 2; ++by) {
                for (bx = 0; bx < 2; ++bx) {
                    for (yy = 0; yy < 8; ++yy) {
                        const unsigned char *p =
                            e->scratch +
                            (unsigned long)(by * 8 + yy) * stride +
                            (base_x + (unsigned long)(bx * 8)) * 3UL;
                        for (xx = 0; xx < 8; ++xx) {
                            int r = p[0];
                            int g = p[1];
                            int b = p[2];
                            block[yy * 8 + xx] = mp_y_from_rgb(r, g, b);
                            p += 3;
                        }
                    }
                    if (!mp_encode_block(e, block, mp_q_luma, &e->dc_y))
                        return 0;
                }
            }

            for (yy = 0; yy < 8; ++yy) {
                const unsigned char *p0 =
                    e->scratch + (unsigned long)(yy * 2) * stride +
                    base_x * 3UL;
                const unsigned char *p1 = p0 + stride;

                for (xx = 0; xx < 8; ++xx) {
                    unsigned long off = (unsigned long)xx * 6UL;
                    int r = p0[off] + p0[off + 3UL] +
                            p1[off] + p1[off + 3UL];
                    int g = p0[off + 1UL] + p0[off + 4UL] +
                            p1[off + 1UL] + p1[off + 4UL];
                    int b = p0[off + 2UL] + p0[off + 5UL] +
                            p1[off + 2UL] + p1[off + 5UL];
                    int idx = yy * 8 + xx;

                    r = (r + 2) >> 2;
                    g = (g + 2) >> 2;
                    b = (b + 2) >> 2;
                    cb_block[idx] = mp_cb_from_rgb(r, g, b);
                    cr_block[idx] = mp_cr_from_rgb(r, g, b);
                }
            }
            if (!mp_encode_block(e, cb_block, mp_q_chroma, &e->dc_cb))
                return 0;
            if (!mp_encode_block(e, cr_block, mp_q_chroma, &e->dc_cr))
                return 0;
            continue;
        }

        /* Partial right-edge MCU: preserve the original clamped accessor. */
        for (by = 0; by < 2; ++by) {
            for (bx = 0; bx < 2; ++bx) {
                for (yy = 0; yy < 8; ++yy) {
                    for (xx = 0; xx < 8; ++xx) {
                        unsigned long x = mx * 16UL +
                                          (unsigned long)(bx * 8 + xx);
                        int row = by * 8 + yy;
                        int r = mp_get_rgb(e, row, x, 0);
                        int g = mp_get_rgb(e, row, x, 1);
                        int b = mp_get_rgb(e, row, x, 2);
                        block[yy * 8 + xx] = mp_y_from_rgb(r, g, b);
                    }
                }
                if (!mp_encode_block(e, block, mp_q_luma, &e->dc_y))
                    return 0;
            }
        }

        for (yy = 0; yy < 8; ++yy) {
            for (xx = 0; xx < 8; ++xx) {
                unsigned long x0 = mx * 16UL + (unsigned long)(xx * 2);
                int row0 = yy * 2;
                int r = 0, g = 0, b = 0, dy, dx;
                int idx = yy * 8 + xx;

                for (dy = 0; dy < 2; ++dy) {
                    for (dx = 0; dx < 2; ++dx) {
                        r += mp_get_rgb(e, row0 + dy,
                                        x0 + (unsigned long)dx, 0);
                        g += mp_get_rgb(e, row0 + dy,
                                        x0 + (unsigned long)dx, 1);
                        b += mp_get_rgb(e, row0 + dy,
                                        x0 + (unsigned long)dx, 2);
                    }
                }
                r = (r + 2) >> 2;
                g = (g + 2) >> 2;
                b = (b + 2) >> 2;
                cb_block[idx] = mp_cb_from_rgb(r, g, b);
                cr_block[idx] = mp_cr_from_rgb(r, g, b);
            }
        }
        if (!mp_encode_block(e, cb_block, mp_q_chroma, &e->dc_cb)) return 0;
        if (!mp_encode_block(e, cr_block, mp_q_chroma, &e->dc_cr)) return 0;
    }
    ++e->mcu_rows_done;
    return 1;
}

static int mp_write_headers(MPJpegEncoder *e)
{
    int i, t;
    unsigned int density = (unsigned int)(e->dpi ? e->dpi : 300UL);
    unsigned char jfif[14] = {
        'J','F','I','F',0, 1,1, 1, 0,0, 0,0, 0,0
    };

    /* JFIF density is an unsigned 16-bit pixels-per-inch value. The raw
     * JPEG engine used to hard-code 300 here even when the selected raster
     * was 600 dpi, so a consumer using physical JPEG density rather than
     * only IPP media/scaling could interpret the page at twice its intended
     * size. Keep the metadata tied to the actual capture resolution. */
    if (density == 0U) density = 300U;
    if (density > 65535U) density = 65535U;
    jfif[8] = (unsigned char)(density >> 8);
    jfif[9] = (unsigned char)density;
    jfif[10] = (unsigned char)(density >> 8);
    jfif[11] = (unsigned char)density;

    if (!mp_put_marker(e, 0xd8)) return 0;
    if (!mp_put_marker(e, 0xe0) || !mp_put_u16(e, 16)) return 0;
    for (i = 0; i < 14; ++i) if (!mp_put_byte(e, jfif[i])) return 0;

    if (!mp_put_marker(e, 0xdb) || !mp_put_u16(e, 132)) return 0;
    for (t = 0; t < 2; ++t) {
        const unsigned char *q = t ? mp_q_chroma : mp_q_luma;
        if (!mp_put_byte(e, (unsigned int)t)) return 0;
        for (i = 0; i < 64; ++i) {
            int idx = (int)mp_zigzag[i];
            if (!mp_put_byte(e, q[idx])) return 0;
        }
    }

    if (!mp_put_marker(e, 0xc0) || !mp_put_u16(e, 17)) return 0;
    if (!mp_put_byte(e, 8) || !mp_put_u16(e, (unsigned int)e->height) ||
        !mp_put_u16(e, (unsigned int)e->width) || !mp_put_byte(e, 3))
        return 0;
    if (!mp_put_byte(e, 1) || !mp_put_byte(e, 0x22) ||
        !mp_put_byte(e, 0)) return 0;
    if (!mp_put_byte(e, 2) || !mp_put_byte(e, 0x11) ||
        !mp_put_byte(e, 1)) return 0;
    if (!mp_put_byte(e, 3) || !mp_put_byte(e, 0x11) ||
        !mp_put_byte(e, 1)) return 0;

    if (!mp_put_marker(e, 0xc4) || !mp_put_u16(e, 418)) return 0;
    for (t = 0; t < 2; ++t) {
        if (!mp_put_byte(e, (unsigned int)t)) return 0;
        for (i = 1; i <= 16; ++i)
            if (!mp_put_byte(e, i == 4 ? 12 : 0)) return 0;
        for (i = 0; i < 12; ++i)
            if (!mp_put_byte(e, i)) return 0;
    }
    for (t = 0; t < 2; ++t) {
        int run, size;
        if (!mp_put_byte(e, 0x10U | (unsigned int)t)) return 0;
        for (i = 1; i <= 16; ++i)
            if (!mp_put_byte(e, i == 8 ? 162 : 0)) return 0;
        if (!mp_put_byte(e, 0x00) || !mp_put_byte(e, 0xf0)) return 0;
        for (run = 0; run < 16; ++run)
            for (size = 1; size <= 10; ++size)
                if (!mp_put_byte(e, (unsigned int)((run << 4) | size)))
                    return 0;
    }

    if (!mp_put_marker(e, 0xda) || !mp_put_u16(e, 12) ||
        !mp_put_byte(e, 3)) return 0;
    if (!mp_put_byte(e, 1) || !mp_put_byte(e, 0x00)) return 0;
    if (!mp_put_byte(e, 2) || !mp_put_byte(e, 0x11)) return 0;
    if (!mp_put_byte(e, 3) || !mp_put_byte(e, 0x11)) return 0;
    if (!mp_put_byte(e, 0) || !mp_put_byte(e, 63) ||
        !mp_put_byte(e, 0)) return 0;
    return mp_flush_out(e);
}

unsigned long mp_jpeg_scratch_size(unsigned long width)
{
    if (!width || width > 0x05555555UL) return 0;
    return width * 3UL * 16UL;
}

static void mp_whiten(unsigned char *p, unsigned long n)
{
    if (MP_WORD_ALIGNED(p))
        for (; n >= sizeof(mp_word); n -= sizeof(mp_word),
                                     p += sizeof(mp_word))
            *(mp_word *)p = ~(mp_word)0;
    while (n--) *p++ = 255;
}

int mp_jpeg_begin_dpi(MPJpegEncoder *e, unsigned long width, unsigned long height,
                      unsigned long dpi,
                      unsigned char *scratch, unsigned long scratch_size,
                      MPJpegWriteFn write_fn, void *write_ctx)
{
    unsigned long need;
    int k;

    if (!e || !width || !height || width > 65535UL || height > 65535UL ||
        !scratch || !write_fn)
        return 0;
    need = mp_jpeg_scratch_size(width);
    if (!need || scratch_size < need) return 0;

    e->width = width;
    e->height = height;
    e->dpi = dpi ? dpi : 300UL;
    e->rows_in = 0;
    e->mcu_rows_done = 0;
    e->blocks_total = 0;
    e->blocks_constant = 0;
    e->scratch = scratch;
    e->scratch_size = scratch_size;
    e->write_fn = write_fn;
    e->write_ctx = write_ctx;
    e->out_used = 0;
    e->bit_acc = 0;
    e->bit_count = 0;
    e->dc_y = e->dc_cb = e->dc_cr = 0;
    e->white_rows = 0;
    e->bits_rows = 0;
    for (k = 0; k < 64; ++k) {
        e->divisor[0][k] = (long)mp_q_luma[k] * mp_fdct_aan_scale[k];
        e->divisor[1][k] = (long)mp_q_chroma[k] * mp_fdct_aan_scale[k];
    }
    e->white_dc = mp_quantize_by(127L * 64L, e->divisor[0][0]);
    e->cache = 0;
    e->tables = 0;
    e->cache_mask = 0;
    e->failed = 0;
    mp_whiten(scratch, need);
    return mp_write_headers(e);
}

int mp_jpeg_begin(MPJpegEncoder *e, unsigned long width, unsigned long height,
                  unsigned char *scratch, unsigned long scratch_size,
                  MPJpegWriteFn write_fn, void *write_ctx)
{
    return mp_jpeg_begin_dpi(e, width, height, 300UL, scratch, scratch_size,
                             write_fn, write_ctx);
}

unsigned long mp_jpeg_cache_size(unsigned int blocks)
{
    return (unsigned long)sizeof(struct MPJpegTables) +
           (unsigned long)blocks *
           (unsigned long)sizeof(struct MPJpegCacheEntry);
}

void mp_jpeg_set_cache(MPJpegEncoder *e, void *memory, unsigned int blocks)
{
    struct MPJpegTables *t = (struct MPJpegTables *)memory;
    struct MPJpegCacheEntry *c;
    unsigned int i;

    if (!memory || !blocks) return;
    c = (struct MPJpegCacheEntry *)(t + 1);
    e->tables = memory;
    e->cache = (void *)c;
    e->cache_mask = blocks - 1U;
    for (i = 0; i < blocks; ++i) c[i].used = 0;
    mp_make_tables(e, t);
}

static unsigned long mp_row_bytes(const MPJpegEncoder *e)
{
    return e->bits_rows ? (e->width + 15UL) / 16UL * 2UL : e->width * 3UL;
}

/* The white rows above this one were only counted so far. */
static void mp_settle_white_rows(MPJpegEncoder *e)
{
    if (e->white_rows) mp_whiten(e->scratch, e->white_rows * mp_row_bytes(e));
    e->white_rows = 0;
}

static int mp_encode_rows(MPJpegEncoder *e)
{
    return e->bits_rows ? mp_encode_bits_row(e) : mp_encode_mcu_row(e);
}

static int mp_encode_white_row(MPJpegEncoder *e)
{
    unsigned long mcus = (e->width + 15UL) / 16UL;

    while (mcus--)
        if (!mp_encode_white_mcu(e)) return 0;
    ++e->mcu_rows_done;
    return 1;
}

/* One all-white row.  While a row of blocks has nothing else in it, nothing
 * is stored or looked at: most of a page of text is empty paper. */
int mp_jpeg_write_white_scanline(MPJpegEncoder *e)
{
    unsigned long row;

    if (!e || e->failed || e->rows_in >= e->height) return 0;
    row = e->rows_in & 15UL;
    if (e->white_rows == row) ++e->white_rows;
    else mp_whiten(e->scratch + row * mp_row_bytes(e), mp_row_bytes(e));
    ++e->rows_in;
    if ((e->rows_in & 15UL) == 0) {
        if (e->white_rows == 16UL) {
            e->white_rows = 0;
            if (!mp_encode_white_row(e)) return 0;
        } else {
            if (!mp_encode_rows(e)) return 0;
        }
    }
    return !e->failed;
}

int mp_jpeg_write_bits_scanline(MPJpegEncoder *e, const unsigned char *bits)
{
    unsigned long row, bytes, whole, i;
    unsigned char *d;

    if (!e || e->failed || !bits || e->rows_in >= e->height) return 0;
    row = e->rows_in & 15UL;
    if (!e->bits_rows) {
        /* Rows of both kinds cannot share a row of blocks. */
        if (row != e->white_rows) return 0;
        e->bits_rows = 1;
    }
    mp_settle_white_rows(e);
    bytes = mp_row_bytes(e);
    whole = e->width >> 3;
    d = e->scratch + row * bytes;
    mp_copy_row(d, bits, whole);
    if (whole < bytes) {
        /* The last pixel goes on to the end of its block. */
        unsigned int left = (unsigned int)(e->width & 7UL);
        unsigned int fill;

        if (left) {
            unsigned int last = bits[whole];
            fill = (last >> (8U - left)) & 1U ? 255U : 0U;
            d[whole] = (unsigned char)((last & (0xff00U >> left)) |
                                       (fill & (255U >> left)));
            i = whole + 1UL;
        } else {
            fill = bits[whole - 1UL] & 1U ? 255U : 0U;
            i = whole;
        }
        for (; i < bytes; ++i) d[i] = (unsigned char)fill;
    }
    ++e->rows_in;
    if ((e->rows_in & 15UL) == 0 && !mp_encode_bits_row(e)) return 0;
    return !e->failed;
}

int mp_jpeg_write_scanline(MPJpegEncoder *e, const unsigned char *rgb)
{
    unsigned long row;
    unsigned long bytes;

    if (!e || e->failed || !rgb || e->rows_in >= e->height) return 0;
    row = e->rows_in & 15UL;
    bytes = e->width * 3UL;
    if (e->bits_rows) {
        if (row != e->white_rows) return 0;
        e->bits_rows = 0;
    }
    mp_settle_white_rows(e);
    mp_copy_row(e->scratch + row * bytes, rgb, bytes);
    ++e->rows_in;
    if ((e->rows_in & 15UL) == 0) {
        if (!mp_encode_mcu_row(e)) return 0;
    }
    return !e->failed;
}

int mp_jpeg_finish(MPJpegEncoder *e)
{
    unsigned long bytes;
    unsigned long row;
    unsigned long i;

    if (!e || e->failed) return 0;
    if (e->rows_in != e->height) return 0;
    bytes = mp_row_bytes(e);
    row = e->rows_in & 15UL;
    if (row != 0 && e->white_rows == row) {
        e->white_rows = 0;
        if (!mp_encode_white_row(e)) return 0;
    } else if (row != 0) {
        unsigned long srcrow = row ? (row - 1UL) : 0UL;
        while (row < 16UL) {
            for (i = 0; i < bytes; ++i)
                e->scratch[row * bytes + i] = e->scratch[srcrow * bytes + i];
            ++row;
        }
        if (!mp_encode_rows(e)) return 0;
    }
    if (!mp_flush_bits(e)) return 0;
    if (!mp_flush_out(e)) return 0;
    if (!mp_put_marker(e, 0xd9)) return 0;
    return mp_flush_out(e) && !e->failed;
}
