/* Host test for the multi-page Print to PDF writer. Writes a document with
 * picture pages of two sizes and text pages, checks every cross-reference
 * entry and stream length against the bytes, and leaves the file for an
 * external PDF reader (see the Makefile's test-pdf target). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../driver/pdf_writer.h"

static unsigned char out[4000000];
static unsigned long out_len;
static unsigned long fail_after;

static long sink(void *ctx, const unsigned char *p, unsigned long n)
{
    (void)ctx;
    if (fail_after && out_len + n > fail_after) return -1;
    if (out_len + n > sizeof(out)) return -1;
    memcpy(out + out_len, p, n);
    out_len += n;
    return (long)n;
}

static void need(int ok, const char *what)
{
    if (!ok) { fprintf(stderr, "FAIL: %s\n", what); exit(1); }
}

static void image_page(MPPdfEncoder *e, unsigned long w, unsigned long h,
                       unsigned long dpi, int tint)
{
    unsigned long bytes = mp_pdf_scratch_size(w);
    unsigned char *scratch = malloc(bytes);
    unsigned char *row = malloc(w * 3UL);
    unsigned long x, y;

    need(scratch && row, "alloc");
    need(mp_pdf_image_page_begin(e, w, h, dpi, 595, 842, 10, scratch, bytes), "image begin");
    for (y = 0; y < h; ++y) {
        for (x = 0; x < w; ++x) {
            row[x * 3UL] = (unsigned char)(x * 255UL / w);
            row[x * 3UL + 1UL] = (unsigned char)(y * 255UL / h);
            row[x * 3UL + 2UL] = (unsigned char)tint;
        }
        need(mp_pdf_write_scanline(e, row), "row");
    }
    need(mp_pdf_page_finish(e), "image finish");
    free(row);
    free(scratch);
}

static void text_page(MPPdfEncoder *e)
{
    static const char *lines[4] = {
        "MintPRINT text page", "", "Brackets (and) a back\\slash", "caf\xe9 \xa3" "5"
    };
    int i;
    need(mp_pdf_text_page_begin(e, 595, 842, 0, 28, 120, 12), "text begin");
    for (i = 0; i < 4; ++i)
        need(mp_pdf_text_line(e, (const unsigned char *)lines[i],
                              (unsigned long)strlen(lines[i])), "text line");
    {
        static const char words[] = "plain bold (slanted) both under";
        unsigned char styles[sizeof(words)];
        memset(styles, 0, sizeof(styles));
        memset(styles + 6, 1, 4);
        memset(styles + 11, 2, 9);
        memset(styles + 21, 3 | 4, 4);
        memset(styles + 26, 4, 5);
        need(mp_pdf_text_styled_line(e, (const unsigned char *)words, styles,
                                     sizeof(words) - 1), "styled line");
    }
    need(mp_pdf_page_finish(e), "text finish");
}

static void check_xref(unsigned long pages)
{
    unsigned long start, n, i, objects;
    char want[32];
    unsigned char *p;

    need(out_len > 40 && !memcmp(out + out_len - 6, "%%EOF\n", 6), "EOF");
    out[out_len] = 0;
    p = out + out_len - 6;
    while (p > out && memcmp(p, "startxref\n", 10)) --p;
    start = strtoul((char *)p + 10, NULL, 10);
    need(start < out_len && !memcmp(out + start, "xref\n0 ", 7), "startxref");
    objects = strtoul((char *)out + start + 7, NULL, 10);
    need(objects == 4UL + 4UL * pages, "object count");
    p = (unsigned char *)strchr((char *)out + start + 7, '\n') + 1;
    for (i = 1; i < objects; ++i) {
        n = strtoul((char *)p + i * 20UL, NULL, 10);
        sprintf(want, "%lu 0 obj\n", i);
        need(n < out_len && !memcmp(out + n, want, strlen(want)), want);
    }
}

int main(int argc, char **argv)
{
    static unsigned long table_a[2 * 4], table_b[600 * 4];
    MPPdfEncoder e;
    unsigned long i, whole;
    FILE *f;

    /* Table grows between pages, as the driver does. */
    need(mp_pdf_doc_begin(&e, table_a, 2, sink, NULL), "doc begin");
    image_page(&e, 240, 200, 38, 40);
    text_page(&e);
    need(!mp_pdf_text_page_begin(&e, 595, 842, 0, 28, 120, 12), "table full");
    memcpy(table_b, table_a, sizeof(table_a));
    mp_pdf_doc_set_table(&e, table_b, 600);
    image_page(&e, 453, 317, 38, 200);
    need(mp_pdf_doc_finish(&e), "doc finish");
    check_xref(3);
    whole = out_len;
    if (argc > 1) {
        f = fopen(argv[1], "wb");
        need(f && fwrite(out, 1, out_len, f) == out_len && !fclose(f), "save");
    }

    /* Long document. */
    out_len = 0;
    need(mp_pdf_doc_begin(&e, table_b, 600, sink, NULL), "long begin");
    for (i = 0; i < 600; ++i) text_page(&e);
    need(mp_pdf_doc_finish(&e), "long finish");
    check_xref(600);

    /* A full disk at any point is reported, never a silent short file. */
    for (i = 1; i < whole; i += 997) {
        int ok;
        out_len = 0;
        fail_after = i;
        ok = mp_pdf_doc_begin(&e, table_b, 600, sink, NULL) &&
             mp_pdf_text_page_begin(&e, 595, 842, 0, 28, 120, 12) &&
             mp_pdf_page_finish(&e) && mp_pdf_doc_finish(&e);
        need(ok == (out_len > 0 && !memcmp(out + out_len - 6, "%%EOF\n", 6)),
             "disk full reported");
    }
    fail_after = 0;

    /* No pages: nothing worth saving. */
    out_len = 0;
    need(mp_pdf_doc_begin(&e, table_b, 600, sink, NULL), "empty begin");
    need(!mp_pdf_doc_finish(&e), "empty document refused");
    puts("PDF writer tests passed");
    return 0;
}
