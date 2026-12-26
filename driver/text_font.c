#include "text_font.h"

/* Units of the outlines: 512 to an em, and a cell is 308.25 of them. */
#define MP_FONT_X_HEIGHT 280L

int mp_font_size(MPFontSize *size, unsigned int cell, unsigned int line)
{
    long x_height;

    if (cell < 4U || cell > MP_FONT_MAX_CELL || line < 4U || line > 1024U)
        return 0;
    size->cell = cell;
    size->sx = (long)(((unsigned long)cell << 22) / 1233UL);
    size->sy = size->sx;
    /* Lines hardly further apart than the letters are high make them a little
     * lower: 15/16 of the line at most, for some air between. */
    if (size->sy > (long)(((unsigned long)line << 16) * 15UL / 512UL))
        size->sy = (long)(((unsigned long)line << 16) * 15UL / 512UL);
    /* Whole rows from the base line to the top of an x: even letters. */
    x_height = (MP_FONT_X_HEIGHT * size->sy + 0x7ffffL) >> 20;
    if (x_height < 1) x_height = 1;
    size->sy = (x_height << 20) / MP_FONT_X_HEIGHT;
    size->em = (unsigned int)((512L * size->sy + 0x7ffffL) >> 20);
    return 1;
}

static int mp_floor16(int v)
{
    return v >= 0 ? v >> 4 : -((15 - v) >> 4);
}

int mp_font_load(MPFontWork *w, const MPFontSize *size,
                 unsigned int code, unsigned int style)
{
    const unsigned char *p;
    unsigned int c, n = 0;
    long ux = 0, uy = 0;
    int x0 = 32767, x1 = -32768, y0 = 32767, y1 = -32768;

    if (code >= 0x20U && code < 0x7fU) code -= 0x20U;
    else if (code >= 0xa0U && code <= 0xffU) code -= 0xa0U - 95U;
    else return 0;
    p = mp_font_outlines + mp_font_index[code];
    w->contours = *p++;
    if (!w->contours || w->contours > sizeof(w->length)) return 0;
    w->bold = (style & MP_STYLE_BOLD) ? (int)(size->cell * 5U / 4U) : 0;

    for (c = 0; c < w->contours; ++c) {
        unsigned int count = *p++, i;
        const unsigned char *flags = p;
        int high = 32767, low = -32768;

        w->length[c] = (unsigned char)count;
        p += (count + 7U) >> 3;
        if (n + count > MP_FONT_POINTS) return 0;
        for (i = 0; i < count; ++i, ++n) {
            unsigned int axis;
            long x;
            int px, py;

            for (axis = 0; axis < 2U; ++axis) {
                int step = *p++;
                if (step == 128) {
                    step = ((int)p[0] << 8) | p[1];
                    if (step >= 32768) step -= 65536;
                    p += 2;
                } else if (step > 128) {
                    step -= 256;
                }
                if (axis) uy += step; else ux += step;
            }
            /* Leaning letters keep their place halfway up an x. */
            x = ux * size->sx;
            if (style & MP_STYLE_ITALIC)
                x += ((uy - MP_FONT_X_HEIGHT / 2L) * size->sy) / 5L;
            px = (int)((x + 0x8000L) >> 16) - (w->bold >> 1);
            py = -(int)((uy * size->sy + 0x8000L) >> 16);
            w->x[n] = (short)px;
            w->y[n] = (short)py;
            w->on[n] = (unsigned char)((flags[i >> 3] >> (7U - (i & 7U))) & 1U);
            if (px < x0) x0 = px;
            if (px > x1) x1 = px;
            if (py < high) high = py;
            if (py > low) low = py;
        }
        /* A flat stroke between the middles of two rows would be lost. */
        if (mp_floor16(high + 7) == mp_floor16(low + 7)) {
            int row = mp_floor16(high + 7) * 16 + 9;
            for (i = n - count; i < n; ++i)
                if (w->y[i] == low) w->y[i] = (short)row;
            low = row;
        }
        if (high < y0) y0 = high;
        if (low > y1) y1 = low;
    }
    w->left = mp_floor16(x0);
    w->top = mp_floor16(y0);
    w->rows = (unsigned int)(mp_floor16(y1 + 15) - w->top);
    w->words = (unsigned int)(mp_floor16(x1 + w->bold + 15) - w->left + 32) >> 5;
    if (!w->rows) w->rows = 1;
    return w->rows <= MP_FONT_ROWS;
}

/* Notes where a straight piece of outline crosses the middle of each row:
 * the place in 1/16 pixels, twice, and which way it goes in the low bit. */
static void mp_font_line(MPFontWork *w, int x0, int y0, int x1, int y1)
{
    unsigned int down = 1;
    int row, end;
    long x, slope;

    if (y0 == y1) return;
    if (y0 > y1) {
        int t = x0; x0 = x1; x1 = t;
        t = y0; y0 = y1; y1 = t;
        down = 0;
    }
    row = mp_floor16(y0 + 7);           /* the first middle at or after y0 */
    end = mp_floor16(y1 + 7);
    if (row == end) return;
    slope = ((long)(x1 - x0) * 4096L) / (y1 - y0);
    x = (long)x0 * 4096L + slope * ((long)row * 16L + 8L - y0);
    slope *= 16L;
    for (; row < end; ++row, x += slope) {
        int r = row - w->top;
        if (r < 0 || r >= (int)w->rows || w->count[r] >= MP_FONT_CROSSINGS)
            continue;
        w->crossing[r][w->count[r]++] =
            (short)((unsigned int)(((x + 2048L) >> 12) * 2L) | down);
    }
}

static void mp_font_curve(MPFontWork *w, int x0, int y0, int cx, int cy,
                          int x1, int y1)
{
    int bend = x0 - 2 * cx + x1, other = y0 - 2 * cy + y1;
    int shift, i, n, x = x0, y = y0;

    if (bend < 0) bend = -bend;
    bend += other < 0 ? -other : other;
    /* Pieces short enough to stay within an eighth of a pixel. */
    for (shift = 0; shift < 4 && bend > (8 << (2 * shift)); ++shift) ;
    n = 1 << shift;
    for (i = 1; i <= n; ++i) {
        long a = (long)(n - i) * (n - i), b = 2L * i * (n - i), c = (long)i * i;
        long half = (1L << (2 * shift)) >> 1;
        int nx = (int)((a * x0 + b * cx + c * x1 + half) >> (2 * shift));
        int ny = (int)((a * y0 + b * cy + c * y1 + half) >> (2 * shift));
        mp_font_line(w, x, y, nx, ny);
        x = nx;
        y = ny;
    }
}

void mp_font_fill(MPFontWork *w, MPFontWord *bits)
{
    unsigned int c, r, i, at = 0;

    for (r = 0; r < w->rows; ++r) w->count[r] = 0;
    for (i = 0; i < w->rows * w->words; ++i) bits[i] = 0;

    for (c = 0; c < w->contours; ++c) {
        unsigned int n = w->length[c], start = 0;
        const short *px = w->x + at, *py = w->y + at;
        const unsigned char *on = w->on + at;
        int x, y, sx, sy;

        at += n;
        if (n < 2U) continue;
        while (start < n && !on[start]) ++start;
        if (start < n) {
            sx = px[start];
            sy = py[start];
        } else {                        /* all control points */
            start = n - 1U;
            sx = (px[n - 1U] + px[0]) / 2;
            sy = (py[n - 1U] + py[0]) / 2;
        }
        x = sx;
        y = sy;
        for (i = 1; i <= n; ++i) {
            unsigned int k = (start + i) % n;

            if (on[k]) {
                mp_font_line(w, x, y, px[k], py[k]);
                x = px[k];
                y = py[k];
            } else {
                unsigned int next = (k + 1U) % n;
                int ex, ey;

                if (i == n) { ex = sx; ey = sy; }
                else if (on[next]) { ex = px[next]; ey = py[next]; ++i; }
                else {
                    ex = (px[k] + px[next]) / 2;
                    ey = (py[k] + py[next]) / 2;
                }
                mp_font_curve(w, x, y, px[k], py[k], ex, ey);
                x = ex;
                y = ey;
            }
        }
        mp_font_line(w, x, y, sx, sy);
    }

    for (r = 0; r < w->rows; ++r) {
        short *v = w->crossing[r];
        MPFontWord *row = bits + r * w->words;
        unsigned int n = w->count[r], k;
        int wind = 0, from = 0;

        for (i = 1; i < n; ++i) {
            short t = v[i];
            for (k = i; k && v[k - 1U] > t; --k) v[k] = v[k - 1U];
            v[k] = t;
        }
        for (i = 0; i < n; ++i) {
            int was = wind;

            wind += (v[i] & 1) ? 1 : -1;
            if (!was) {
                from = v[i] >> 1;
            } else if (!wind) {
                int a = mp_floor16(from + 7) - w->left;
                int b = mp_floor16((v[i] >> 1) + w->bold + 7) - w->left;

                if (b <= a) b = a + 1;  /* never lose a thin stroke */
                if (a < 0) a = 0;
                if (b > (int)(w->words * 32U)) b = (int)(w->words * 32U);
                for (; a < b; ++a)
                    row[a >> 5] |= (MPFontWord)0x80000000U >> (a & 31);
            }
        }
    }
}

void mp_font_blit(unsigned char *row, long x, const MPFontWord *bits,
                  unsigned int words)
{
    unsigned int shift = (unsigned int)(x & 31L);
    unsigned char *at = row + ((x - (long)shift) / 8L);

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    MPFontWord *d = (MPFontWord *)at;

    while (words--) {
        MPFontWord b = *bits++;
        if (b) {
            d[0] &= ~(b >> shift);
            if (shift) d[1] &= ~(b << (32U - shift));
        }
        ++d;
    }
#else
    while (words--) {
        MPFontWord b = *bits++, one = b >> shift;
        MPFontWord two = shift ? b << (32U - shift) : 0U;
        int i;
        for (i = 0; i < 4; ++i) {
            at[i] &= (unsigned char)~(one >> (24 - 8 * i));
            at[4 + i] &= (unsigned char)~(two >> (24 - 8 * i));
        }
        at += 4;
    }
#endif
}
