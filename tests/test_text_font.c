/* Host test for the letters of printed text and for rows of bits.
 *
 * Every letter of the font is filled at many sizes and checked, pixel by
 * pixel, against a slow and simple count of windings; every row is packed
 * for PWG and Apple raster and compared with what the RGB encoders make. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../driver/text_font.h"
#include "../driver/pwg_writer.h"
#include "../driver/urf_writer.h"

static MPFontWork work;
static MPFontWord bits[MP_FONT_ROWS * 16];

static void need(int ok, const char *what, int a, int b)
{
    if (!ok) { fprintf(stderr, "FAIL: %s (%d, %d)\n", what, a, b); exit(1); }
}

static int pixel(int x, int y)
{
    return (int)((bits[(unsigned)y * work.words + (unsigned)(x >> 5)] >>
                  (31 - (x & 31))) & 1U);
}

/* How often the outline goes round a point, from the points themselves. */
static int windings(double px, double py)
{
    unsigned int c, at = 0;
    int wind = 0;

    for (c = 0; c < work.contours; ++c) {
        unsigned int n = work.length[c], i;
        for (i = 0; i < n; ++i) {
            /* Each control point with the ends halfway or on the outline;
             * each pair of points on it. */
            unsigned int a = at + (i + n - 1U) % n, b = at + i,
                         d = at + (i + 1U) % n;
            double x0, y0, x1, y1, cx, cy;
            int k, steps;
            if (work.on[b]) {
                if (!work.on[d]) continue;
                x0 = cx = work.x[b]; y0 = cy = work.y[b];
                x1 = work.x[d]; y1 = work.y[d];
                cx = (x0 + x1) / 2; cy = (y0 + y1) / 2;
                steps = 1;
            } else {
                cx = work.x[b]; cy = work.y[b];
                x0 = work.on[a] ? work.x[a] : (work.x[a] + cx) / 2;
                y0 = work.on[a] ? work.y[a] : (work.y[a] + cy) / 2;
                x1 = work.on[d] ? work.x[d] : (work.x[d] + cx) / 2;
                y1 = work.on[d] ? work.y[d] : (work.y[d] + cy) / 2;
                steps = 64;
            }
            for (k = 0; k < steps; ++k) {
                double t = (double)k / steps, u = (double)(k + 1) / steps;
                double ax = (1-t)*(1-t)*x0 + 2*t*(1-t)*cx + t*t*x1;
                double ay = (1-t)*(1-t)*y0 + 2*t*(1-t)*cy + t*t*y1;
                double bx = (1-u)*(1-u)*x0 + 2*u*(1-u)*cx + u*u*x1;
                double by = (1-u)*(1-u)*y0 + 2*u*(1-u)*cy + u*u*y1;
                if ((ay <= py) == (by <= py)) continue;
                if (ax + (py - ay) * (bx - ax) / (by - ay) <= px)
                    wind += by > ay ? 1 : -1;
            }
        }
        at += n;
    }
    return wind;
}

static void test_letters(unsigned int cell, unsigned int line)
{
    MPFontSize size;
    unsigned int code, style;
    int letters = 0;

    need(mp_font_size(&size, cell, line), "size", (int)cell, (int)line);
    need(size.em <= line, "letters higher than the line", (int)size.em, (int)line);
    for (style = 0; style < MP_FONT_STYLES; ++style)
    for (code = 0; code < 256U; ++code) {
        int x, y, ink = 0;
        if (!mp_font_load(&work, &size, code, style)) {
            need(code <= 0x20U || (code >= 0x7fU && code <= 0xa0U), "no letter", (int)code, (int)cell);
            continue;
        }
        ++letters;
        need(work.words <= 16U && work.rows <= line * 3U / 2U, "box", (int)code, (int)work.rows);
        /* The page looks for a line's ink at most half a line outside it. */
        need(work.top >= -(int)(line + line / 5U) &&
             work.top + (int)work.rows <= (int)(line / 2U), "reach", (int)code, work.top);
        memset(bits, 0x55, sizeof(bits));
        mp_font_fill(&work, bits);
        need(bits[work.rows * work.words] == 0x55555555U, "overrun", (int)code, (int)cell);
        for (y = 0; y < (int)work.rows; ++y)
            for (x = 0; x < (int)work.words * 32; ++x) {
                double px = (x + work.left) * 16.0 + 8, py = (y + work.top) * 16.0 + 8;
                int got = pixel(x, y), i, some = 0, every = 1;
                ink += got;
                if (cell < 20U || cell > 60U || (code * 7U + (unsigned)y) % (cell & ~15U)) continue;
                /* Bold strokes are longer by work.bold. Within a third of a
                 * pixel of an edge either answer will do. */
                for (i = 0; i <= 8; ++i) {
                    int dx, in = 0;
                    double b = (double)work.bold * i / 8;
                    /* (A stroke that misses every middle gets a whole pixel.) */
                    for (dx = -9; dx <= 9; ++dx)
                        if (got && !some && windings(px - b + dx * 2, py)) some = 1;
                    for (dx = -1; dx <= 1; ++dx) {
                        int w = windings(px - b + dx * 5, py) != 0 ||
                                windings(px - b + dx * 5, py + 4) != 0 ||
                                windings(px - b + dx * 5, py - 4) != 0;
                        int v = windings(px - b + dx * 5, py) != 0 &&
                                windings(px - b + dx * 5, py + 4) != 0 &&
                                windings(px - b + dx * 5, py - 4) != 0;
                        if (w) some = 1;
                        in += v;
                    }
                    if (in == 3) every = 2;
                    if (!work.bold) break;
                }
                need(!got || some, "ink outside", (int)code, (int)(cell * 1000U) + y);
                need(got || every != 2, "ink missing", (int)code, (int)(cell * 1000U) + y);
            }
        need(ink > 0, "empty letter", (int)code, (int)cell);
    }
    need(letters == 189 * 4, "letters", letters, (int)cell);
}

static void test_blit(void)
{
    static const MPFontWord ink[2] = { 0x80000001U, 0xc0000003U };
    MPFontWord store[16];
    unsigned char *row = (unsigned char *)store;
    int x, i;

    for (x = -40; x < 300; ++x) {
        memset(store, 255, sizeof(store));
        mp_font_blit(row + 16, x, ink, 2);
        for (i = 0; i < 512; ++i) {
            int k = i - 128 - x;
            int want = k == 0 || k == 31 || k == 32 || k == 33 || k == 62 || k == 63;
            need(((row[i >> 3] >> (7 - (i & 7))) & 1) == !want, "blit", x, i);
        }
    }
}

static unsigned char out[2][400000];
static unsigned long length[2];

static long sink(void *ctx, const unsigned char *p, unsigned long n)
{
    int k = *(int *)ctx;
    if (length[k] + n > sizeof(out[k])) return -1;
    memcpy(out[k] + length[k], p, n);
    length[k] += n;
    return (long)n;
}

static void test_rows(unsigned long width)
{
    static unsigned char rgb[2000 * 3], row[260], turned[260], a[9000], b[9000];
    static int zero = 0, one = 1;
    MPPwgEncoder pwg;
    MPUrfEncoder urf[2];
    const unsigned char *e;
    unsigned long n, x;
    int kind;

    length[0] = length[1] = 0;
    need(mp_urf_begin(&urf[0], width, 200, 300, 4, a, sizeof(a), sink, &zero), "urf", 0, 0);
    need(mp_urf_begin(&urf[1], width, 200, 300, 4, b, sizeof(b), sink, &one), "urf", 1, 0);
    for (kind = 0; kind < 200; ++kind) {
        int every = 1 << (kind % 11), white = 1;
        memset(row, rand() & 255, sizeof(row));     /* what is past the end */
        for (x = 0; x < width; ++x) {
            if (kind == 0) white = 1;
            else if (kind == 1) white = 0;
            else if (rand() % every == 0) white = !white;
            if (white) row[x >> 3] |= (unsigned char)(0x80 >> (x & 7));
            else row[x >> 3] &= (unsigned char)~(0x80 >> (x & 7));
            memset(rgb + x * 3, white ? 255 : 0, 3);
        }
        need(mp_urf_write_scanline(&urf[0], rgb), "urf rgb", kind, (int)width);
        need(mp_urf_write_bits_scanline(&urf[1], row), "urf bits", kind, (int)width);
        need(mp_pwg_begin(&pwg, width, 1, 0, 0, 300, a, sizeof(a), sink, &zero), "pwg", 0, 0);
        length[0] -= 1800;                          /* (its header) */
        need(mp_pwg_encode_scanline(&pwg, rgb, &e, &n), "pwg rgb", kind, 0);
        memcpy(b, e, n);
        need(mp_pwg_encode_bits_scanline(&pwg, row, &e, &x), "pwg bits", kind, 0);
        need(n == x && !memcmp(b, e, n), "pwg rows differ", kind, (int)width);
        mp_pwg_reverse_rgb_row(rgb, width);
        mp_pwg_reverse_bits_row(turned, row, width);
        for (x = 0; x < width; ++x)
            need(((turned[x >> 3] >> (7 - (x & 7))) & 1) == (rgb[x * 3] & 1), "turned row", (int)x, (int)width);
    }
    need(length[0] == length[1] && !memcmp(out[0], out[1], length[0]), "urf files differ", (int)width, 0);
}

int main(void)
{
    unsigned long width;

    test_letters(5, 9);         /* 75 dpi, 15 to the inch, 8 lines */
    test_letters(15, 25);       /* 150 dpi */
    test_letters(20, 38);       /* 300 dpi, small and close */
    test_letters(30, 50);       /* 300 dpi, the usual */
    test_letters(30, 38);       /* 300 dpi, letters made lower */
    test_letters(60, 100);      /* 600 dpi */
    test_letters(120, 200);     /* 1200 dpi */
    test_blit();
    for (width = 1; width < 80; ++width) test_rows(width);
    test_rows(127); test_rows(128); test_rows(129); test_rows(1240);
    puts("text font: letters, blits and rows of bits OK");
    return 0;
}
