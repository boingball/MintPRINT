/*
 * A row of black on white, a bit a pixel (1 is white), packed for PWG and
 * Apple raster: exactly the bytes the RGB encoders make of the same row, but
 * without 24 bits for each of its pixels on the way.
 */
#ifndef MINTPRINT_BITS_ROW_H
#define MINTPRINT_BITS_ROW_H

static unsigned long mp_bits_row_pack(unsigned char *out,
                                      const unsigned char *bits,
                                      unsigned long width)
{
    unsigned char *o = out;
    unsigned long px = 0;

    *o++ = 0;                           /* this row's data appears once */
    while (px < width) {
        unsigned char all = (bits[px >> 3] & (0x80U >> (px & 7UL))) ? 255 : 0;
        unsigned long end = px + 1UL;

        for (;;) {                      /* to the end of this colour */
            while (end & 7UL) {
                if (end >= width ||
                    ((bits[end >> 3] ^ all) & (0x80U >> (end & 7UL))))
                    goto found;
                ++end;
            }
            while (end < width && bits[end >> 3] == all) end += 8UL;
            if (end >= width ||
                ((bits[end >> 3] ^ all) & 0x80U))
                break;
            ++end;
        }
found:
        if (end > width) end = width;
        while (px < end) {
            unsigned long run = end - px;
            if (run > 128UL) run = 128UL;
            *o++ = (unsigned char)(run - 1UL);
            *o++ = all;
            *o++ = all;
            *o++ = all;
            px += run;
        }
    }
    return (unsigned long)(o - out);
}

#endif
