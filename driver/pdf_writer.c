/*
 * See pdf_writer.h for the overall design. Object numbering used
 * throughout this file:
 *   1 = Catalog     2 = Pages       3 = Page (this one page)
 *   4 = Image XObject (streamed - the JPEG bytes, verbatim)
 *   5 = Contents (the tiny fixed content stream that places the image)
 *   6 = deferred /Length integer for object 4, written after its stream
 *
 * Written to the file in the order 1, 2, 3, 5, 4, 6 - object 5's content
 * is fully known up front (unlike 4's), so it is written before 4 to
 * avoid needing any deferral for it too. PDF does not require objects to
 * appear in the file in numeric order; the xref table maps each object
 * number to wherever it actually landed.
 */

#include "pdf_writer.h"

static int mp_pdf_raw(MPPdfEncoder *e, const unsigned char *p, unsigned long n)
{
    if (e->failed) return 0;
    if (!n) return 1;
    if (!e->write_fn || e->write_fn(e->write_ctx, p, n) != (long)n) {
        e->failed = 1;
        return 0;
    }
    e->file_offset += n;
    return 1;
}

static unsigned long mp_pdf_strlen(const char *s)
{
    unsigned long n = 0;
    while (s && s[n]) ++n;
    return n;
}

static int mp_pdf_lit(MPPdfEncoder *e, const char *s)
{
    return mp_pdf_raw(e, (const unsigned char *)s, mp_pdf_strlen(s));
}

/* Digits of v, most-significant first, into buf. Returns the digit count
 * (always at least 1, for v == 0). buf must hold at least 10 bytes. */
static int mp_pdf_uint_to_buf(char *buf, unsigned long v)
{
    char tmp[10];
    int n = 0;
    int i;

    if (v == 0) {
        buf[0] = '0';
        return 1;
    }
    while (v && n < 10) {
        tmp[n++] = (char)('0' + (v % 10UL));
        v /= 10UL;
    }
    for (i = 0; i < n; ++i) buf[i] = tmp[n - 1 - i];
    return n;
}

static int mp_pdf_uint(MPPdfEncoder *e, unsigned long v)
{
    char buf[10];
    int n = mp_pdf_uint_to_buf(buf, v);
    return mp_pdf_raw(e, (const unsigned char *)buf, (unsigned long)n);
}

/* Zero-padded to exactly `width` digits, truncating any higher digits -
 * only ever used for the xref table's 10-digit offsets and 5-digit
 * generation numbers, both far too small to realistically overflow for
 * anything this driver produces. */
static int mp_pdf_uint_fixed(MPPdfEncoder *e, unsigned long v, int width)
{
    char buf[10];
    int i;

    for (i = width - 1; i >= 0; --i) {
        buf[i] = (char)('0' + (v % 10UL));
        v /= 10UL;
    }
    return mp_pdf_raw(e, (const unsigned char *)buf, (unsigned long)width);
}

static int mp_pdf_xref_entry(MPPdfEncoder *e, unsigned long offset, int free_entry)
{
    if (!mp_pdf_uint_fixed(e, offset, 10)) return 0;
    if (!mp_pdf_lit(e, " ")) return 0;
    if (!mp_pdf_uint_fixed(e, free_entry ? 65535UL : 0UL, 5)) return 0;
    return mp_pdf_lit(e, free_entry ? " f \n" : " n \n");
}

/* Bytes flowing through the JPEG encoder while the image XObject's stream
 * (object 4) is open - forwards to the real sink and counts them, both
 * for the running file offset (mp_pdf_raw already does that) and
 * separately for the stream's own byte count, needed for object 6. */
static long mp_pdf_jpeg_write_fn(void *ctx, const unsigned char *data, unsigned long len)
{
    MPPdfEncoder *e = (MPPdfEncoder *)ctx;
    if (!mp_pdf_raw(e, data, len)) return -1;
    e->image_stream_bytes += len;
    return (long)len;
}

unsigned long mp_pdf_scratch_size(unsigned long width)
{
    /* The JPEG encoder embedded verbatim is the only per-row scratch this
     * needs - every PDF-specific write above is small, fixed-size ASCII. */
    return mp_jpeg_scratch_size(width);
}

int mp_pdf_begin(MPPdfEncoder *e, unsigned long width, unsigned long height,
                 unsigned long dpi,
                 unsigned char *scratch, unsigned long scratch_size,
                 MPPdfWriteFn write_fn, void *write_ctx)
{
    unsigned long pdf_w, pdf_h;

    if (!e || !width || !height || width > 65535UL || height > 65535UL ||
        !scratch || !write_fn)
        return 0;

    e->width = width;
    e->height = height;
    e->write_fn = write_fn;
    e->write_ctx = write_ctx;
    e->file_offset = 0;
    e->image_stream_bytes = 0;
    e->failed = 0;
    e->page_table = 0;
    e->page_capacity = 0;
    e->page_count = 0;
    e->page_open = 0;
    if (!dpi) dpi = 300UL;

    /* MediaBox in points (1/72in), from pixels at the capture DPI -
     * matches the PWG Raster path's PageSize field exactly (see
     * pwg_writer.c). */
    pdf_w = (width * 72UL) / dpi;
    pdf_h = (height * 72UL) / dpi;
    if (!pdf_w) pdf_w = 1UL;
    if (!pdf_h) pdf_h = 1UL;

    if (!mp_pdf_lit(e, "%PDF-1.4\n")) return 0;

    e->obj_offset[1] = e->file_offset;
    if (!mp_pdf_lit(e, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n")) return 0;

    e->obj_offset[2] = e->file_offset;
    if (!mp_pdf_lit(e, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n")) return 0;

    e->obj_offset[3] = e->file_offset;
    if (!mp_pdf_lit(e, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 ")) return 0;
    if (!mp_pdf_uint(e, pdf_w)) return 0;
    if (!mp_pdf_lit(e, " ")) return 0;
    if (!mp_pdf_uint(e, pdf_h)) return 0;
    if (!mp_pdf_lit(e, "] /Resources << /XObject << /Im0 4 0 R >> >> /Contents 5 0 R >>\nendobj\n")) return 0;

    /* Object 5 (content stream): fully known up front, so written whole
     * here rather than deferred like object 4's length. */
    {
        char cbuf[48];
        unsigned long clen = 0;
        int n;

        /* Scales by the MediaBox's point dimensions (pdf_w/pdf_h), not the
         * raw pixel width/height - PDF images occupy the unit square in
         * their own image space, and "cm" here maps that square onto the
         * page in USER SPACE UNITS (points), which is what MediaBox is
         * expressed in. Using pixel counts here would draw the image far
         * larger than the page itself. */
        n = mp_pdf_uint_to_buf(cbuf + clen, pdf_w); clen += (unsigned long)n;
        cbuf[clen++] = ' '; cbuf[clen++] = '0'; cbuf[clen++] = ' '; cbuf[clen++] = '0'; cbuf[clen++] = ' ';
        n = mp_pdf_uint_to_buf(cbuf + clen, pdf_h); clen += (unsigned long)n;
        cbuf[clen++] = ' '; cbuf[clen++] = '0'; cbuf[clen++] = ' '; cbuf[clen++] = '0';
        cbuf[clen++] = ' '; cbuf[clen++] = 'c'; cbuf[clen++] = 'm'; cbuf[clen++] = '\n';
        cbuf[clen++] = '/'; cbuf[clen++] = 'I'; cbuf[clen++] = 'm'; cbuf[clen++] = '0';
        cbuf[clen++] = ' '; cbuf[clen++] = 'D'; cbuf[clen++] = 'o'; cbuf[clen++] = '\n';

        e->obj_offset[5] = e->file_offset;
        if (!mp_pdf_lit(e, "5 0 obj\n<< /Length ")) return 0;
        if (!mp_pdf_uint(e, clen)) return 0;
        if (!mp_pdf_lit(e, " >>\nstream\n")) return 0;
        if (!mp_pdf_raw(e, (const unsigned char *)cbuf, clen)) return 0;
        if (!mp_pdf_lit(e, "\nendstream\nendobj\n")) return 0;
    }

    e->obj_offset[4] = e->file_offset;
    if (!mp_pdf_lit(e, "4 0 obj\n<< /Type /XObject /Subtype /Image /Width ")) return 0;
    if (!mp_pdf_uint(e, width)) return 0;
    if (!mp_pdf_lit(e, " /Height ")) return 0;
    if (!mp_pdf_uint(e, height)) return 0;
    if (!mp_pdf_lit(e, " /ColorSpace /DeviceRGB /BitsPerComponent 8"
                        " /Filter /DCTDecode /Length 6 0 R >>\nstream\n")) return 0;

    if (!mp_jpeg_begin_dpi(&e->jpeg, width, height, dpi,
                           scratch, scratch_size,
                           mp_pdf_jpeg_write_fn, e)) {
        e->failed = 1;
        return 0;
    }

    return !e->failed;
}

int mp_pdf_write_scanline(MPPdfEncoder *e, const unsigned char *rgb)
{
    if (!e || e->failed || !rgb) return 0;
    if (!mp_jpeg_write_scanline(&e->jpeg, rgb)) {
        e->failed = 1;
        return 0;
    }
    return 1;
}

int mp_pdf_finish(MPPdfEncoder *e)
{
    unsigned long xref_offset;
    int i;

    if (!e || e->failed) return 0;
    if (!mp_jpeg_finish(&e->jpeg)) {
        e->failed = 1;
        return 0;
    }

    if (!mp_pdf_lit(e, "endstream\nendobj\n")) return 0;

    e->obj_offset[6] = e->file_offset;
    if (!mp_pdf_lit(e, "6 0 obj\n")) return 0;
    if (!mp_pdf_uint(e, e->image_stream_bytes)) return 0;
    if (!mp_pdf_lit(e, "\nendobj\n")) return 0;

    xref_offset = e->file_offset;
    if (!mp_pdf_lit(e, "xref\n0 7\n")) return 0;
    if (!mp_pdf_xref_entry(e, 0UL, 1)) return 0;
    for (i = 1; i <= 6; ++i) {
        if (!mp_pdf_xref_entry(e, e->obj_offset[i], 0)) return 0;
    }

    if (!mp_pdf_lit(e, "trailer\n<< /Size 7 /Root 1 0 R >>\nstartxref\n")) return 0;
    if (!mp_pdf_uint(e, xref_offset)) return 0;
    if (!mp_pdf_lit(e, "\n%%EOF\n")) return 0;

    return !e->failed;
}

/* ------------------------------------------------------------------- *
 * Multi-page documents - see pdf_writer.h.
 * ------------------------------------------------------------------- */

#define MP_PDF_PAGE_NONE  0
#define MP_PDF_PAGE_IMAGE 1
#define MP_PDF_PAGE_TEXT  2

/* First of the four object numbers belonging to a 0-based page. */
#define MP_PDF_PAGE_OBJ(page) (4UL + (page) * MP_PDF_PAGE_WORDS)

static int mp_pdf_obj_open(MPPdfEncoder *e, unsigned long number)
{
    if (!mp_pdf_uint(e, number)) return 0;
    return mp_pdf_lit(e, " 0 obj\n");
}

/* Starts one of the current page's four objects, recording where it is. */
static int mp_pdf_page_obj(MPPdfEncoder *e, unsigned long which)
{
    unsigned long page = e->page_count - 1UL;

    e->page_table[page * MP_PDF_PAGE_WORDS + which] = e->file_offset;
    return mp_pdf_obj_open(e, MP_PDF_PAGE_OBJ(page) + which);
}

int mp_pdf_doc_begin(MPPdfEncoder *e, unsigned long *page_table,
                     unsigned long page_capacity,
                     MPPdfWriteFn write_fn, void *write_ctx)
{
    /* The comment line of high-bit bytes marks the file as binary for
     * transfer programs, as the PDF specification recommends. */
    static const unsigned char binary_mark[6] = {
        '%', 0xe2, 0xe3, 0xcf, 0xd3, '\n'
    };

    if (!e || !page_table || !page_capacity || !write_fn) return 0;

    e->width = 0;
    e->height = 0;
    e->write_fn = write_fn;
    e->write_ctx = write_ctx;
    e->file_offset = 0;
    e->image_stream_bytes = 0;
    e->failed = 0;
    e->page_table = page_table;
    e->page_capacity = page_capacity;
    e->page_count = 0;
    e->page_open = MP_PDF_PAGE_NONE;

    if (!mp_pdf_lit(e, "%PDF-1.4\n")) return 0;
    if (!mp_pdf_raw(e, binary_mark, 6UL)) return 0;

    e->obj_offset[1] = e->file_offset;
    if (!mp_pdf_lit(e, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n"))
        return 0;
    e->obj_offset[3] = e->file_offset;
    return mp_pdf_lit(e, "3 0 obj\n<< /Type /Font /Subtype /Type1"
                         " /BaseFont /Courier /Encoding /WinAnsiEncoding >>"
                         "\nendobj\n");
}

void mp_pdf_doc_set_table(MPPdfEncoder *e, unsigned long *page_table,
                          unsigned long page_capacity)
{
    if (!e || !page_table || page_capacity < e->page_count) return;
    e->page_table = page_table;
    e->page_capacity = page_capacity;
}

static int mp_pdf_page_common(MPPdfEncoder *e, unsigned long page_w,
                              unsigned long page_h, int kind)
{
    static const char * const styled[3] = {
        "\n/F1 << /Type /Font /Subtype /Type1 /BaseFont /Courier-Bold",
        "\n/F2 << /Type /Font /Subtype /Type1 /BaseFont /Courier-Oblique",
        "\n/F3 << /Type /Font /Subtype /Type1 /BaseFont /Courier-BoldOblique"
    };
    unsigned long base;
    unsigned int i;

    if (!e || e->failed || !e->page_table || e->page_open || !page_w ||
        !page_h || e->page_count >= e->page_capacity)
        return 0;

    ++e->page_count;
    base = MP_PDF_PAGE_OBJ(e->page_count - 1UL);
    e->page_open = kind;
    e->image_stream_bytes = 0;

    if (!mp_pdf_page_obj(e, 0UL)) return 0;
    if (!mp_pdf_lit(e, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 ")) return 0;
    if (!mp_pdf_uint(e, page_w)) return 0;
    if (!mp_pdf_lit(e, " ")) return 0;
    if (!mp_pdf_uint(e, page_h)) return 0;
    if (kind == MP_PDF_PAGE_IMAGE) {
        if (!mp_pdf_lit(e, "] /Resources << /XObject << /Im0 ")) return 0;
        if (!mp_pdf_uint(e, base + 2UL)) return 0;
        if (!mp_pdf_lit(e, " 0 R >> >> /Contents ")) return 0;
    } else {
        if (!mp_pdf_lit(e, "] /Resources << /Font << /F0 3 0 R")) return 0;
        for (i = 0; i < 3U; ++i) {
            if (!mp_pdf_lit(e, styled[i]) ||
                !mp_pdf_lit(e, " /Encoding /WinAnsiEncoding >>")) return 0;
        }
        if (!mp_pdf_lit(e, " >> >> /Contents ")) return 0;
    }
    if (!mp_pdf_uint(e, base + 1UL)) return 0;
    return mp_pdf_lit(e, " 0 R >>\nendobj\n");
}

int mp_pdf_image_page_begin(MPPdfEncoder *e, unsigned long width,
                            unsigned long height, unsigned long dpi,
                            unsigned long page_w, unsigned long page_h,
                            unsigned long left,
                            unsigned char *scratch,
                            unsigned long scratch_size)
{
    unsigned long pdf_w, pdf_h, bottom, clen, digits;
    char tmp[10];

    if (!e || !width || !height || width > 65535UL || height > 65535UL ||
        !scratch)
        return 0;
    if (!dpi) dpi = 300UL;
    pdf_w = (width * 72UL) / dpi;
    pdf_h = (height * 72UL) / dpi;
    if (!pdf_w) pdf_w = 1UL;
    if (!pdf_h) pdf_h = 1UL;
    e->width = width;
    e->height = height;

    if (page_w < pdf_w || page_h < pdf_h) {
        page_w = pdf_w;
        page_h = pdf_h;
    }
    if (left > page_w - pdf_w) left = page_w - pdf_w;
    bottom = page_h - pdf_h;

    if (!mp_pdf_page_common(e, page_w, page_h, MP_PDF_PAGE_IMAGE)) return 0;

    /* "<w> 0 0 <h> <left> <bottom> cm\n/Im0 Do\n" - see mp_pdf_begin() for
     * why the scale is in points and not the raster's pixels. */
    digits = (unsigned long)mp_pdf_uint_to_buf(tmp, pdf_w);
    digits += (unsigned long)mp_pdf_uint_to_buf(tmp, pdf_h);
    digits += (unsigned long)mp_pdf_uint_to_buf(tmp, left);
    digits += (unsigned long)mp_pdf_uint_to_buf(tmp, bottom);
    clen = digits + 5UL + 1UL + 1UL + 4UL + 8UL;
    if (!mp_pdf_page_obj(e, 1UL)) return 0;
    if (!mp_pdf_lit(e, "<< /Length ")) return 0;
    if (!mp_pdf_uint(e, clen)) return 0;
    if (!mp_pdf_lit(e, " >>\nstream\n")) return 0;
    if (!mp_pdf_uint(e, pdf_w)) return 0;
    if (!mp_pdf_lit(e, " 0 0 ")) return 0;
    if (!mp_pdf_uint(e, pdf_h)) return 0;
    if (!mp_pdf_lit(e, " ")) return 0;
    if (!mp_pdf_uint(e, left)) return 0;
    if (!mp_pdf_lit(e, " ")) return 0;
    if (!mp_pdf_uint(e, bottom)) return 0;
    if (!mp_pdf_lit(e, " cm\n/Im0 Do\n")) return 0;
    if (!mp_pdf_lit(e, "endstream\nendobj\n")) return 0;

    if (!mp_pdf_page_obj(e, 2UL)) return 0;
    if (!mp_pdf_lit(e, "<< /Type /XObject /Subtype /Image /Width ")) return 0;
    if (!mp_pdf_uint(e, width)) return 0;
    if (!mp_pdf_lit(e, " /Height ")) return 0;
    if (!mp_pdf_uint(e, height)) return 0;
    if (!mp_pdf_lit(e, " /ColorSpace /DeviceRGB /BitsPerComponent 8"
                       " /Filter /DCTDecode /Length ")) return 0;
    if (!mp_pdf_uint(e, MP_PDF_PAGE_OBJ(e->page_count - 1UL) + 3UL)) return 0;
    if (!mp_pdf_lit(e, " 0 R >>\nstream\n")) return 0;

    if (!mp_jpeg_begin_dpi(&e->jpeg, width, height, dpi,
                           scratch, scratch_size,
                           mp_pdf_jpeg_write_fn, e)) {
        e->failed = 1;
        return 0;
    }
    return !e->failed;
}

static int mp_pdf_text_raw(MPPdfEncoder *e, const unsigned char *p,
                           unsigned long n)
{
    if (!mp_pdf_raw(e, p, n)) return 0;
    e->image_stream_bytes += n;
    return 1;
}

static int mp_pdf_text_lit(MPPdfEncoder *e, const char *s)
{
    return mp_pdf_text_raw(e, (const unsigned char *)s, mp_pdf_strlen(s));
}

static int mp_pdf_text_uint(MPPdfEncoder *e, unsigned long v)
{
    char buf[10];
    int n = mp_pdf_uint_to_buf(buf, v);
    return mp_pdf_text_raw(e, (const unsigned char *)buf, (unsigned long)n);
}

/* /F0 is Courier, /F1 bold, /F2 oblique, /F3 both. */
static int mp_pdf_text_font(MPPdfEncoder *e, unsigned int style)
{
    return mp_pdf_text_lit(e, "/F") && mp_pdf_text_uint(e, style) &&
           mp_pdf_text_lit(e, " ") &&
           mp_pdf_text_uint(e, e->text_size / 10UL) &&
           mp_pdf_text_lit(e, ".") &&
           mp_pdf_text_uint(e, e->text_size % 10UL) &&
           mp_pdf_text_lit(e, " Tf\n");
}

int mp_pdf_text_page_begin(MPPdfEncoder *e, unsigned long page_w,
                           unsigned long page_h, unsigned long left,
                           unsigned long first_baseline,
                           unsigned long font_tenths, unsigned long leading)
{
    if (!mp_pdf_page_common(e, page_w, page_h, MP_PDF_PAGE_TEXT)) return 0;

    /* No image: keep the numbering uniform with an explicit null object. */
    if (!mp_pdf_page_obj(e, 2UL)) return 0;
    if (!mp_pdf_lit(e, "null\nendobj\n")) return 0;

    if (!mp_pdf_page_obj(e, 1UL)) return 0;
    if (!mp_pdf_lit(e, "<< /Length ")) return 0;
    if (!mp_pdf_uint(e, MP_PDF_PAGE_OBJ(e->page_count - 1UL) + 3UL)) return 0;
    if (!mp_pdf_lit(e, " 0 R >>\nstream\n")) return 0;

    e->text_size = font_tenths;
    if (!mp_pdf_text_lit(e, "BT\n") || !mp_pdf_text_font(e, 0U)) return 0;
    if (!mp_pdf_text_uint(e, leading)) return 0;
    if (!mp_pdf_text_lit(e, " TL\n")) return 0;
    if (!mp_pdf_text_uint(e, left)) return 0;
    if (!mp_pdf_text_lit(e, " ")) return 0;
    if (!mp_pdf_text_uint(e, page_h > first_baseline ?
                                 page_h - first_baseline : 0UL)) return 0;
    return mp_pdf_text_lit(e, " Td\n");
}

/* (text) Tj */
static int mp_pdf_text_show(MPPdfEncoder *e, const unsigned char *text,
                            unsigned long length)
{
    unsigned long i;
    unsigned long start = 0;

    if (!mp_pdf_text_lit(e, "(")) return 0;
    for (i = 0; i < length; ++i) {
        if (text[i] == '(' || text[i] == ')' || text[i] == '\\') {
            if (!mp_pdf_text_raw(e, text + start, i - start)) return 0;
            if (!mp_pdf_text_lit(e, "\\")) return 0;
            start = i;
        }
    }
    if (!mp_pdf_text_raw(e, text + start, length - start)) return 0;
    return mp_pdf_text_lit(e, ") Tj");
}

int mp_pdf_text_line(MPPdfEncoder *e, const unsigned char *text,
                     unsigned long length)
{
    return mp_pdf_text_styled_line(e, text, (const unsigned char *)0, length);
}

int mp_pdf_text_styled_line(MPPdfEncoder *e, const unsigned char *text,
                            const unsigned char *styles, unsigned long length)
{
    unsigned long i, end;
    unsigned int font = 0, under = 0;

    if (!e || e->failed || e->page_open != MP_PDF_PAGE_TEXT) return 0;
    if (!text || !length) return mp_pdf_text_lit(e, "T*\n");

    for (i = 0; i < length; i = end) {
        unsigned int style = styles ? styles[i] & 3U : 0U;

        for (end = i; end < length &&
                      (styles ? styles[end] & 3U : 0U) == style; ++end)
            if (styles && (styles[end] & 4U)) under = 1U;
        if (style != font) {
            if (!mp_pdf_text_lit(e, "\n") || !mp_pdf_text_font(e, style))
                return 0;
            font = style;
        }
        if (!mp_pdf_text_show(e, text + i, end - i)) return 0;
    }
    if (font && (!mp_pdf_text_lit(e, "\n") || !mp_pdf_text_font(e, 0U)))
        return 0;
    if (under) {
        /* The line again from its start, with only its underlines. */
        if (!mp_pdf_text_lit(e, "\n0 0 Td (")) return 0;
        for (i = 0; i < length; ++i)
            if (!mp_pdf_text_lit(e, (styles[i] & 4U) ? "_" : " ")) return 0;
        if (!mp_pdf_text_lit(e, ") Tj")) return 0;
    }
    return mp_pdf_text_lit(e, " T*\n");
}

int mp_pdf_page_finish(MPPdfEncoder *e)
{
    if (!e || e->failed || !e->page_open) return 0;

    if (e->page_open == MP_PDF_PAGE_IMAGE) {
        if (!mp_jpeg_finish(&e->jpeg)) {
            e->failed = 1;
            return 0;
        }
    } else {
        if (!mp_pdf_text_lit(e, "ET\n")) return 0;
    }
    if (!mp_pdf_lit(e, "\nendstream\nendobj\n")) return 0;
    if (!mp_pdf_page_obj(e, 3UL)) return 0;
    if (!mp_pdf_uint(e, e->image_stream_bytes)) return 0;
    if (!mp_pdf_lit(e, "\nendobj\n")) return 0;
    e->page_open = MP_PDF_PAGE_NONE;
    return 1;
}

int mp_pdf_doc_finish(MPPdfEncoder *e)
{
    unsigned long xref_offset;
    unsigned long objects;
    unsigned long i;

    if (!e || e->failed || !e->page_table || e->page_open || !e->page_count)
        return 0;

    e->obj_offset[2] = e->file_offset;
    if (!mp_pdf_lit(e, "2 0 obj\n<< /Type /Pages /Count ")) return 0;
    if (!mp_pdf_uint(e, e->page_count)) return 0;
    if (!mp_pdf_lit(e, " /Kids [")) return 0;
    for (i = 0; i < e->page_count; ++i) {
        if (!mp_pdf_lit(e, (i & 7UL) ? " " : "\n")) return 0;
        if (!mp_pdf_uint(e, MP_PDF_PAGE_OBJ(i))) return 0;
        if (!mp_pdf_lit(e, " 0 R")) return 0;
    }
    if (!mp_pdf_lit(e, "\n] >>\nendobj\n")) return 0;

    objects = MP_PDF_PAGE_OBJ(e->page_count);
    xref_offset = e->file_offset;
    if (!mp_pdf_lit(e, "xref\n0 ")) return 0;
    if (!mp_pdf_uint(e, objects)) return 0;
    if (!mp_pdf_lit(e, "\n")) return 0;
    if (!mp_pdf_xref_entry(e, 0UL, 1)) return 0;
    for (i = 1UL; i <= 3UL; ++i)
        if (!mp_pdf_xref_entry(e, e->obj_offset[i], 0)) return 0;
    for (i = 0; i < e->page_count * MP_PDF_PAGE_WORDS; ++i)
        if (!mp_pdf_xref_entry(e, e->page_table[i], 0)) return 0;

    if (!mp_pdf_lit(e, "trailer\n<< /Size ")) return 0;
    if (!mp_pdf_uint(e, objects)) return 0;
    if (!mp_pdf_lit(e, " /Root 1 0 R >>\nstartxref\n")) return 0;
    if (!mp_pdf_uint(e, xref_offset)) return 0;
    if (!mp_pdf_lit(e, "\n%%EOF\n")) return 0;
    return !e->failed;
}
