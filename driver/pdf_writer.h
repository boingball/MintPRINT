#ifndef MINTPRINT_PDF_WRITER_H
#define MINTPRINT_PDF_WRITER_H

#include "jpeg_writer.h"

/*
 * Minimal streaming single-page PDF encoder.
 *
 * Wraps the existing JPEG encoder's output as-is: PDF's DCTDecode filter
 * embeds a raw baseline JPEG bitstream verbatim, so this writes no new
 * pixel encoder at all, just a small, fixed-shape PDF container around
 * the same byte stream mp_jpeg_*() already produces - one page, one
 * Catalog/Pages/Page/XObject/Contents object set, a cross-reference
 * table, and a trailer.
 *
 * Never buffers the page: rows stream straight through to the JPEG
 * encoder exactly as the JPEG-only path does. The one PDF field that
 * genuinely cannot be known until the image stream finishes - its own
 * byte length, conventionally declared in the object dictionary BEFORE
 * the stream data - is instead written as a separate object appearing
 * AFTER the stream ends (`/Length 6 0 R`, an indirect reference; object 6
 * is a plain integer written once the byte count is actually known).
 * This is standard, valid PDF, and avoids needing to buffer the stream
 * or seek back into the file to patch a length field afterward.
 */

typedef long (*MPPdfWriteFn)(void *ctx, const unsigned char *data, unsigned long len);

typedef struct MPPdfEncoder {
    unsigned long width;
    unsigned long height;
    MPPdfWriteFn write_fn;
    void *write_ctx;
    unsigned long file_offset;     /* running total bytes written so far */
    unsigned long obj_offset[7];   /* [1..6] - byte offset of each object, for xref */
    unsigned long image_stream_bytes;
    unsigned long text_size;    /* of the font, in tenths of a point */
    MPJpegEncoder jpeg;
    int failed;
    /* Multi-page document state (mp_pdf_doc_*() below). Unused, and zero,
     * for the single-page mp_pdf_begin()/mp_pdf_finish() pair. */
    unsigned long *page_table;     /* MP_PDF_PAGE_WORDS entries per page */
    unsigned long page_capacity;
    unsigned long page_count;      /* pages started so far */
    int page_open;
} MPPdfEncoder;

unsigned long mp_pdf_scratch_size(unsigned long width);
/* dpi is the capture resolution the raster was rendered at, used to derive
 * MediaBox from width/height (see pdf_writer.c). Pass 0 to fall back to
 * the previous fixed 300dpi behaviour. */
int mp_pdf_begin(MPPdfEncoder *enc, unsigned long width, unsigned long height,
                 unsigned long dpi,
                 unsigned char *scratch, unsigned long scratch_size,
                 MPPdfWriteFn write_fn, void *write_ctx);
int mp_pdf_write_scanline(MPPdfEncoder *enc, const unsigned char *rgb);
int mp_pdf_finish(MPPdfEncoder *enc);

/*
 * Multi-page documents (Print to PDF: one file per print job).
 *
 *   mp_pdf_doc_begin()
 *     mp_pdf_image_page_begin() / mp_pdf_write_scanline() x height /
 *     mp_pdf_page_finish()                          - a graphics page
 *     mp_pdf_text_page_begin() / mp_pdf_text_line() / mp_pdf_page_finish()
 *                                                   - a real-text page
 *   mp_pdf_doc_finish()
 *
 * Still strictly streaming: the page list and cross-reference table are the
 * last things in the file, so the only thing kept in memory is four byte
 * offsets per page. The caller owns that table (MP_PDF_PAGE_WORDS unsigned
 * longs per page) and may swap in a larger copy between pages with
 * mp_pdf_doc_set_table(). Nothing is ever patched after being written.
 *
 * Object numbers: 1 Catalog, 2 Pages, 3 Font, then four per page -
 * Page, Contents, Image (null on a text page), deferred stream length.
 */
#define MP_PDF_PAGE_WORDS 4UL

int mp_pdf_doc_begin(MPPdfEncoder *enc, unsigned long *page_table,
                     unsigned long page_capacity,
                     MPPdfWriteFn write_fn, void *write_ctx);
void mp_pdf_doc_set_table(MPPdfEncoder *enc, unsigned long *page_table,
                          unsigned long page_capacity);
/* page_w/page_h are the paper size in points; the picture is placed at its
 * true size against the top edge, `left` points in. A picture bigger than
 * the paper (or page_w/page_h of 0) gets a page of its own size instead. */
int mp_pdf_image_page_begin(MPPdfEncoder *enc, unsigned long width,
                            unsigned long height, unsigned long dpi,
                            unsigned long page_w, unsigned long page_h,
                            unsigned long left,
                            unsigned char *scratch,
                            unsigned long scratch_size);
/* Dimensions in points. The font is Courier, so the characters stay real
 * text (searchable, selectable, sharp at any zoom) and a page costs a few
 * kilobytes instead of a rendered picture. font_tenths is the size in
 * tenths of a point; leading is the distance between baselines. */
int mp_pdf_text_page_begin(MPPdfEncoder *enc, unsigned long page_w,
                           unsigned long page_h, unsigned long left,
                           unsigned long first_baseline,
                           unsigned long font_tenths, unsigned long leading);
/* One line of ISO-8859-1 text (the Amiga's own character set). Call once per
 * line, in order, with length 0 for a blank line. */
int mp_pdf_text_line(MPPdfEncoder *enc, const unsigned char *text,
                     unsigned long length);
/* A byte for each character: 1 bold, 2 italic, 4 underlined, together. */
int mp_pdf_text_styled_line(MPPdfEncoder *enc, const unsigned char *text,
                            const unsigned char *styles, unsigned long length);
int mp_pdf_page_finish(MPPdfEncoder *enc);
int mp_pdf_doc_finish(MPPdfEncoder *enc);

#endif
