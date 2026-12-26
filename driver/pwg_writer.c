/*
 * PWG Raster page header layout, sync word, enum values, and the row
 * compression scheme are per the PWG 5102.4 "PWG Raster Format" spec
 * (CUPS raster v2 compatible): sync word "RaS2", a fixed 1796-byte page
 * header, then row data compressed with a PackBits-style scheme, all
 * multi-byte header fields in network byte order. Verified against the
 * public CUPS reference implementation (cups/raster.h, cups/raster-stream.c)
 * rather than from memory alone, since a byte-layout mistake here would
 * only surface as garbled physical output with no useful error message.
 */

#include "pwg_writer.h"
#include "bits_row.h"

static int mp_pwg_raw(MPPwgEncoder *e, const unsigned char *p, unsigned long n)
{
    if (e->failed) return 0;
    if (!n) return 1;
    if (!e->write_fn || e->write_fn(e->write_ctx, p, n) != (long)n) {
        e->failed = 1;
        return 0;
    }
    return 1;
}

static int mp_pwg_zeros(MPPwgEncoder *e, unsigned long n)
{
    static const unsigned char zero64[64] = { 0 };
    while (n > 0) {
        unsigned long chunk = n > 64UL ? 64UL : n;
        if (!mp_pwg_raw(e, zero64, chunk)) return 0;
        n -= chunk;
    }
    return 1;
}

static int mp_pwg_u32(MPPwgEncoder *e, unsigned long v)
{
    unsigned char b[4];
    b[0] = (unsigned char)(v >> 24);
    b[1] = (unsigned char)(v >> 16);
    b[2] = (unsigned char)(v >> 8);
    b[3] = (unsigned char)v;
    return mp_pwg_raw(e, b, 4);
}

static int mp_pwg_streq(const char *a, const char *b)
{
    unsigned long i = 0;
    if (!a || !b) return 0;
    while (a[i] && b[i] && a[i] == b[i]) ++i;
    return a[i] == 0 && b[i] == 0;
}

void mp_pwg_backside_transform(const char *sides, const char *sheet_back,
                               long *cross_feed, long *feed)
{
    int tumble = mp_pwg_streq(sides, "two-sided-short-edge");
    long x = 1;
    long y = 1;

    if (mp_pwg_streq(sheet_back, "rotated")) {
        if (!tumble) x = y = -1;
    } else if (mp_pwg_streq(sheet_back, "flipped")) {
        if (tumble) x = -1;
        else y = -1;
    } else if (mp_pwg_streq(sheet_back, "manual-tumble")) {
        if (tumble) x = y = -1;
    }

    if (cross_feed) *cross_feed = x;
    if (feed) *feed = y;
}

void mp_pwg_reverse_rgb_row(unsigned char *rgb, unsigned long width)
{
    unsigned long left = 0;
    unsigned long right;
    if (!rgb || !width) return;
    right = width - 1UL;
    while (left < right) {
        unsigned char r = rgb[left * 3UL + 0UL];
        unsigned char g = rgb[left * 3UL + 1UL];
        unsigned char b = rgb[left * 3UL + 2UL];
        rgb[left * 3UL + 0UL] = rgb[right * 3UL + 0UL];
        rgb[left * 3UL + 1UL] = rgb[right * 3UL + 1UL];
        rgb[left * 3UL + 2UL] = rgb[right * 3UL + 2UL];
        rgb[right * 3UL + 0UL] = r;
        rgb[right * 3UL + 1UL] = g;
        rgb[right * 3UL + 2UL] = b;
        ++left;
        --right;
    }
}

void mp_pwg_reverse_bits_row(unsigned char *out, const unsigned char *bits,
                             unsigned long width)
{
    unsigned long bytes = (width + 7UL) >> 3, i;
    unsigned int spare = (unsigned int)(bytes * 8UL - width);

    for (i = 0; i < bytes; ++i) {
        unsigned int b = bits[bytes - 1UL - i];
        if (b != 0U && b != 255U) {
            b = ((b & 0x55U) << 1) | ((b >> 1) & 0x55U);
            b = ((b & 0x33U) << 2) | ((b >> 2) & 0x33U);
            b = ((b & 0x0fU) << 4) | (b >> 4);
        }
        out[i] = (unsigned char)b;
    }
    if (!spare) return;
    for (i = 0; i < bytes; ++i)
        out[i] = (unsigned char)((out[i] << spare) |
                                 ((i + 1UL < bytes ? (unsigned int)out[i + 1UL] :
                                                     0xffU) >> (8U - spare)));
}

/* Writes the sync word plus the 1796-byte page header for one srgb_8
 * (8-bit sRGB, chunked/interleaved RGB) page. Field order/sizes match
 * cups_page_header2_t exactly - see the file comment. Anything not
 * relevant to a single simple page (media handling, ICC/rendering-intent
 * strings, etc.) is left zeroed, which is its documented default. */
static int mp_pwg_write_header(MPPwgEncoder *e, int write_sync)
{
    static const unsigned char sync[4] = { 'R', 'a', 'S', '2' };
    static const unsigned char media_class[64] = "PwgRaster";

    if (write_sync && !mp_pwg_raw(e, sync, 4)) return 0;

    /* PWG 5102.4 identifies this stream through MediaClass. CUPS emits
     * exactly "PwgRaster" here; leaving it empty creates a non-canonical
     * header that stricter raster decoders may reject. */
    if (!mp_pwg_raw(e, media_class, sizeof(media_class))) return 0;

    /* MediaColor, MediaType, OutputType: char[64] x 3 */
    if (!mp_pwg_zeros(e, 64UL * 3UL)) return 0;

    /* AdvanceDistance, AdvanceMedia, Collate, CutMedia */
    if (!mp_pwg_zeros(e, 4UL * 4UL)) return 0;
    if (!mp_pwg_u32(e, e->duplex)) return 0;

    /* HWResolution[2] */
    if (!mp_pwg_u32(e, e->dpi) || !mp_pwg_u32(e, e->dpi)) return 0;

    /* ImagingBoundingBox[4] */
    if (!mp_pwg_zeros(e, 4UL * 4UL)) return 0;

    /* InsertSheet, Jog, LeadingEdge */
    if (!mp_pwg_zeros(e, 4UL * 3UL)) return 0;

    /* Margins[2] */
    if (!mp_pwg_zeros(e, 4UL * 2UL)) return 0;

    /* ManualFeed, MediaPosition, MediaWeight, MirrorPrint, NegativePrint */
    if (!mp_pwg_zeros(e, 4UL * 5UL)) return 0;

    /* NumCopies */
    if (!mp_pwg_u32(e, 1UL)) return 0;

    /* Orientation, OutputFaceUp */
    if (!mp_pwg_zeros(e, 4UL * 2UL)) return 0;

    /* PageSize[2] - points (1/72in). Deliberately the caller-supplied
     * physical page size (see mp_pwg_begin), NOT derived from the pixel
     * raster - a page size computed purely from width/height at an
     * assumed DPI can (and, on real hardware, did) end up contradicting
     * whatever media the surrounding IPP job attributes already told the
     * printer to use, which at least one real printer flatly rejected as
     * a document-format error rather than reconciling the two. */
    if (!mp_pwg_u32(e, e->page_pts_x) ||
        !mp_pwg_u32(e, e->page_pts_y)) return 0;

    /* Separations, TraySwitch, Tumble */
    if (!mp_pwg_zeros(e, 4UL * 2UL) ||
        !mp_pwg_u32(e, e->tumble)) return 0;

    /* cupsWidth, cupsHeight */
    if (!mp_pwg_u32(e, e->width) || !mp_pwg_u32(e, e->height)) return 0;

    /* cupsMediaType */
    if (!mp_pwg_zeros(e, 4UL)) return 0;

    /* cupsBitsPerColor, cupsBitsPerPixel, cupsBytesPerLine */
    if (!mp_pwg_u32(e, 8UL) || !mp_pwg_u32(e, 24UL) ||
        !mp_pwg_u32(e, e->bytes_per_line)) return 0;

    /* cupsColorOrder (0 = chunked/interleaved), cupsColorSpace (19 = sRGB) */
    if (!mp_pwg_u32(e, 0UL) || !mp_pwg_u32(e, 19UL)) return 0;

    /* RaS2 selects the PackBits-like raster stream compression. This field
     * means additional device compression and must remain zero for PWG. */
    if (!mp_pwg_u32(e, 0UL)) return 0;

    /* cupsRowCount is rows per device band, not the page height. The CUPS
     * PWG initializer leaves it and the feed/step fields at zero. */
    if (!mp_pwg_zeros(e, 4UL * 3UL)) return 0;

    /* cupsNumColors */
    if (!mp_pwg_u32(e, 3UL)) return 0;

    /* cupsBorderlessScalingFactor, cupsPageSize[2], cupsImagingBBox[4]
     * (all float) */
    if (!mp_pwg_zeros(e, 4UL * (1UL + 2UL + 4UL))) return 0;

    /* cupsInteger[0..2]: TotalPageCount (unknown), CrossFeedTransform,
     * FeedTransform. PWG 5102.4 requires front sides to be 1/1 and reverse
     * sides to reflect pwg-raster-document-sheet-back. */
    if (!mp_pwg_u32(e, 0UL) ||
        !mp_pwg_u32(e, e->cross_feed_transform) ||
        !mp_pwg_u32(e, e->feed_transform)) return 0;

    /* cupsInteger[3..15], cupsReal[16] */
    if (!mp_pwg_zeros(e, 4UL * (13UL + 16UL))) return 0;

    /* cupsString[16][64], cupsMarkerType[64], cupsRenderingIntent[64],
     * cupsPageSizeName[64] */
    if (!mp_pwg_zeros(e, 64UL * (16UL + 1UL + 1UL + 1UL))) return 0;

    return !e->failed;
}

/* Encodes one RGB scanline using only the "repeat run" half of PWG/CUPS
 * raster's PackBits-style scheme (control byte 0-127 = "next pixel
 * repeated (byte+1) times", 1-128 pixels). A run of matching pixels
 * compresses normally; any pixel that does not extend a run is simply
 * emitted as its own trivial run of one. This never needs the format's
 * other, more failure-prone "literal run" encoding (byte 129-255, with
 * its own separate minimum-length and byte-value-overflow edge cases)
 * to still be a fully valid, decodable stream - see pwg_writer.h. */
static int mp_pwg_build_row(MPPwgEncoder *e, const unsigned char *rgb,
                            unsigned long *encoded_length)
{
    unsigned long px = 0;
    unsigned long out = 0;
    unsigned char *scratch = e->scratch;

    if (out >= e->scratch_size) return 0;
    scratch[out++] = 0; /* line-repeat count: this line's data appears once */

    while (px < e->width) {
        const unsigned char *p0 = rgb + px * 3UL;
        unsigned long run = 1;

        while (run < 128UL && (px + run) < e->width) {
            const unsigned char *pn = rgb + (px + run) * 3UL;
            if (pn[0] != p0[0] || pn[1] != p0[1] || pn[2] != p0[2]) break;
            ++run;
        }

        if (out + 1UL + 3UL > e->scratch_size) return 0;
        scratch[out++] = (unsigned char)(run - 1UL);
        scratch[out++] = p0[0];
        scratch[out++] = p0[1];
        scratch[out++] = p0[2];

        px += run;
    }

    if (encoded_length) *encoded_length = out;
    return 1;
}

unsigned long mp_pwg_scratch_size(unsigned long width)
{
    if (!width || width > 0x0fffffffUL) return 0;
    /* Worst case: every pixel is its own run (1 control + 3 data bytes),
     * plus the 1-byte line-repeat-count prefix. */
    return width * 4UL + 16UL;
}

int mp_pwg_begin(MPPwgEncoder *e, unsigned long width, unsigned long height,
                 unsigned long page_pts_x, unsigned long page_pts_y,
                 unsigned long dpi,
                 unsigned char *scratch, unsigned long scratch_size,
                 MPPwgWriteFn write_fn, void *write_ctx)
{
    return mp_pwg_begin_page(e, width, height, page_pts_x, page_pts_y,
                             dpi, 1, 0, 0, 1, 1,
                             scratch, scratch_size,
                             write_fn, write_ctx);
}

int mp_pwg_begin_page(MPPwgEncoder *e,
                      unsigned long width, unsigned long height,
                      unsigned long page_pts_x, unsigned long page_pts_y,
                      unsigned long dpi, int write_sync,
                      int duplex, int tumble,
                      long cross_feed_transform, long feed_transform,
                      unsigned char *scratch, unsigned long scratch_size,
                      MPPwgWriteFn write_fn, void *write_ctx)
{
    unsigned long need;
    if (!e || !width || !height || width > 65535UL || height > 65535UL ||
        !scratch || !write_fn)
        return 0;
    need = mp_pwg_scratch_size(width);
    if (!need || scratch_size < need) return 0;

    e->width = width;
    e->height = height;
    e->bytes_per_line = width * 3UL;
    e->rows_written = 0;
    e->last_length = 0;
    e->dpi = dpi ? dpi : 300UL;
    e->duplex = duplex ? 1UL : 0UL;
    e->tumble = tumble ? 1UL : 0UL;
    e->cross_feed_transform =
        cross_feed_transform < 0 ? 0xffffffffUL : 1UL;
    e->feed_transform = feed_transform < 0 ? 0xffffffffUL : 1UL;
    /* Fall back to the pixel-derived size (previous behaviour) only when
     * the caller has no real physical page size to offer. */
    e->page_pts_x = page_pts_x ? page_pts_x : (width * 72UL) / e->dpi;
    e->page_pts_y = page_pts_y ? page_pts_y : (height * 72UL) / e->dpi;
    e->scratch = scratch;
    e->scratch_size = scratch_size;
    e->write_fn = write_fn;
    e->write_ctx = write_ctx;
    e->failed = 0;

    return mp_pwg_write_header(e, write_sync);
}

int mp_pwg_write_scanline(MPPwgEncoder *e, const unsigned char *rgb)
{
    const unsigned char *encoded;
    unsigned long encoded_length;
    if (!mp_pwg_encode_scanline(e, rgb, &encoded, &encoded_length)) return 0;
    return mp_pwg_write_encoded_scanline(e, encoded, encoded_length);
}

int mp_pwg_encode_scanline(MPPwgEncoder *e, const unsigned char *rgb,
                           const unsigned char **encoded,
                           unsigned long *encoded_length)
{
    if (!e || e->failed || !rgb || !encoded || !encoded_length ||
        e->rows_written >= e->height) return 0;
    if (!mp_pwg_build_row(e, rgb, encoded_length)) {
        e->failed = 1;
        return 0;
    }
    e->last_length = *encoded_length;
    *encoded = e->scratch;
    return 1;
}

int mp_pwg_encode_bits_scanline(MPPwgEncoder *e, const unsigned char *bits,
                                const unsigned char **encoded,
                                unsigned long *encoded_length)
{
    if (!e || e->failed || !bits || !encoded || !encoded_length ||
        e->rows_written >= e->height) return 0;
    *encoded_length = mp_bits_row_pack(e->scratch, bits, e->width);
    e->last_length = *encoded_length;
    *encoded = e->scratch;
    return 1;
}

int mp_pwg_encode_same_scanline(MPPwgEncoder *e,
                                const unsigned char **encoded,
                                unsigned long *encoded_length)
{
    if (!e || e->failed || !encoded || !encoded_length || !e->last_length ||
        e->rows_written >= e->height) return 0;
    *encoded = e->scratch;
    *encoded_length = e->last_length;
    return 1;
}

int mp_pwg_write_encoded_scanline(MPPwgEncoder *e,
                                  const unsigned char *encoded,
                                  unsigned long encoded_length)
{
    if (!e || e->failed || !encoded || !encoded_length ||
        encoded_length > e->scratch_size ||
        e->rows_written >= e->height) return 0;
    if (!mp_pwg_raw(e, encoded, encoded_length)) {
        e->failed = 1;
        return 0;
    }
    ++e->rows_written;
    return 1;
}

int mp_pwg_finish(MPPwgEncoder *e)
{
    if (!e || e->failed) return 0;
    return e->rows_written == e->height;
}

int mp_pwg_grow(MPPwgEncoder *e, unsigned long extra_rows)
{
    unsigned long new_height;
    if (!e || e->failed || !extra_rows) return 0;
    new_height = e->height + extra_rows;
    if (new_height < e->height || new_height > 65535UL) return 0;
    e->height = new_height;
    return 1;
}
