#ifndef MINTPRINT_JPEG_WRITER_H
#define MINTPRINT_JPEG_WRITER_H

typedef long (*MPJpegWriteFn)(void *ctx, const unsigned char *data, unsigned long len);

typedef struct MPJpegEncoder {
    unsigned long width;
    unsigned long height;
    unsigned long dpi;
    unsigned long rows_in;
    unsigned long mcu_rows_done;
    unsigned long blocks_total;
    unsigned long blocks_constant;
    unsigned char *scratch;
    unsigned long scratch_size;
    MPJpegWriteFn write_fn;
    void *write_ctx;
    unsigned char outbuf[4096];
    unsigned long out_used;
    unsigned long bit_acc;
    int bit_count;
    int dc_y;
    int dc_cb;
    int dc_cr;
    int failed;
    unsigned long white_rows;   /* rows of this block row, all white so far */
    int white_dc;               /* the DC value of white */
    long divisor[2][64];        /* luma, chroma: table times AAN scale */
    int bits_rows;              /* the rows held are rows of bits */
    void *cache;                /* see mp_jpeg_set_cache() */
    void *tables;               /* (the start of the same memory) */
    unsigned int cache_mask;
} MPJpegEncoder;

unsigned long mp_jpeg_scratch_size(unsigned long width);
int mp_jpeg_begin_dpi(MPJpegEncoder *enc, unsigned long width, unsigned long height,
                      unsigned long dpi,
                      unsigned char *scratch, unsigned long scratch_size,
                      MPJpegWriteFn write_fn, void *write_ctx);
int mp_jpeg_begin(MPJpegEncoder *enc, unsigned long width, unsigned long height,
                  unsigned char *scratch, unsigned long scratch_size,
                  MPJpegWriteFn write_fn, void *write_ctx);
int mp_jpeg_write_scanline(MPJpegEncoder *enc, const unsigned char *rgb);
/* The same as writing a scanline of 255s, for next to nothing. */
int mp_jpeg_write_white_scanline(MPJpegEncoder *enc);
/* The same for a row of black and white only, one bit a pixel: set is white,
 * the first pixel is bit 7.  Much faster than RGB.  Within 16 rows, counted
 * from the top of the page, use one kind of row (white rows go with both). */
int mp_jpeg_write_bits_scanline(MPJpegEncoder *enc, const unsigned char *bits);
/* Optional, for pages written as bits (text): memory for remembered blocks,
 * mp_jpeg_cache_size() bytes, longword aligned, the caller's until the page
 * is finished.  Call it after mp_jpeg_begin().  The file is the same with or
 * without.  blocks is a power of two; a page of text has several thousand
 * different ones. */
#define MP_JPEG_CACHE_BLOCKS 2048
unsigned long mp_jpeg_cache_size(unsigned int blocks);
void mp_jpeg_set_cache(MPJpegEncoder *enc, void *memory, unsigned int blocks);
int mp_jpeg_finish(MPJpegEncoder *enc);

/* Below this line: otherwise-internal AAN forward-DCT/quantiser pieces,
 * exposed only so tests/test_jpeg_writer.c can drive them directly and
 * verify the DCT math (encode -> dequantise -> reference IDCT -> compare
 * against the original block) without needing a full JPEG bitstream
 * decoder on the host. Not meant for use outside the encoder and its
 * test. */
void mp_fdct(const short *block, long *out);
int mp_quantize_aan(long raw, int q, long aan_scale);
extern const long mp_fdct_aan_scale[64];

#endif
