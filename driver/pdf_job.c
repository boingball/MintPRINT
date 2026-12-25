/* Print to PDF document handling - see pdf_job.h. */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>

#include "pdf_job.h"
#include "media_size.h"
#include "spool.h"

#define MP_PDF_JOB_FIRST_PAGES 16UL

static char g_pdf_job_name[MP_CONFIG_PDF_DIR_MAX + 32];
static unsigned long *g_pdf_job_table = NULL;
static ULONG g_pdf_job_table_pages = 0;
static BOOL g_pdf_job_open = FALSE;

static ULONG mp_pdf_job_table_bytes(ULONG pages)
{
    return pages * MP_PDF_PAGE_WORDS * (ULONG)sizeof(unsigned long);
}

static void mp_pdf_job_free_table(void)
{
    if (g_pdf_job_table)
        FreeMem(g_pdf_job_table, mp_pdf_job_table_bytes(g_pdf_job_table_pages));
    g_pdf_job_table = NULL;
    g_pdf_job_table_pages = 0;
}

static long mp_pdf_job_write(void *ctx, const unsigned char *data,
                             unsigned long length)
{
    (void)ctx;
    return mp_spool_job_write((const UBYTE *)data, (ULONG)length) ?
           (long)length : -1L;
}

const char *mp_pdf_job_filename(void)
{
    return g_pdf_job_name;
}

BOOL mp_pdf_job_begin(MPPdfEncoder *enc, const struct MPConfig *cfg)
{
    if (g_pdf_job_open) return TRUE;

    g_pdf_job_table = (unsigned long *)AllocMem(
        mp_pdf_job_table_bytes(MP_PDF_JOB_FIRST_PAGES), MEMF_PUBLIC);
    if (!g_pdf_job_table) return FALSE;
    g_pdf_job_table_pages = MP_PDF_JOB_FIRST_PAGES;

    if (!mp_spool_pdf_open(cfg->pdf_dir, g_pdf_job_name,
                           sizeof(g_pdf_job_name))) {
        mp_pdf_job_free_table();
        return FALSE;
    }
    g_pdf_job_open = TRUE;

    if (!mp_pdf_doc_begin(enc, g_pdf_job_table, g_pdf_job_table_pages,
                          mp_pdf_job_write, NULL)) {
        mp_pdf_job_end(enc, FALSE);
        return FALSE;
    }
    return TRUE;
}

/* Doubles the page table when the next page would not fit. */
static BOOL mp_pdf_job_reserve(MPPdfEncoder *enc)
{
    unsigned long *bigger;
    ULONG pages, i, words;

    if (!g_pdf_job_open) return FALSE;
    if (enc->page_count < g_pdf_job_table_pages) return TRUE;

    pages = g_pdf_job_table_pages * 2UL;
    bigger = (unsigned long *)AllocMem(mp_pdf_job_table_bytes(pages),
                                       MEMF_PUBLIC);
    if (!bigger) return FALSE;
    words = g_pdf_job_table_pages * MP_PDF_PAGE_WORDS;
    for (i = 0; i < words; ++i) bigger[i] = g_pdf_job_table[i];
    mp_pdf_doc_set_table(enc, bigger, pages);
    mp_pdf_job_free_table();
    g_pdf_job_table = bigger;
    g_pdf_job_table_pages = pages;
    return TRUE;
}

BOOL mp_pdf_job_image_page(MPPdfEncoder *enc, const struct MPConfig *cfg,
                           ULONG width, ULONG height, BOOL centred,
                           UBYTE *scratch, ULONG scratch_bytes)
{
    ULONG dpi = cfg->resolution ? cfg->resolution : 300UL;
    unsigned long paper_w = 0, paper_h = 0;
    ULONG image_w = (width * 72UL) / dpi;
    ULONG image_h = (height * 72UL) / dpi;
    ULONG left = 0;

    if (!mp_pdf_job_reserve(enc)) return FALSE;

    /* Upright paper unless only the sideways sheet is wide enough. The
     * raster's own shape does not decide it: a wide picture printed across
     * the top of an upright sheet belongs on an upright sheet. */
    mp_media_page_points(cfg->media, 1UL, 2UL, &paper_w, &paper_h);
    if (paper_w && image_w > paper_w) {
        /* printer.device rounds; a few points over is still this paper. */
        if (image_w - paper_w <= 6UL && image_h <= paper_h + 6UL) {
            paper_w = image_w;
        } else {
            unsigned long t = paper_w;
            paper_w = paper_h;
            paper_h = t;
        }
    }
    if (paper_h && image_h > paper_h && image_h - paper_h <= 6UL)
        paper_h = image_h;
    if (centred && paper_w > image_w) left = (paper_w - image_w) / 2UL;

    return mp_pdf_image_page_begin(enc, width, height, dpi, paper_w, paper_h,
                                   left, scratch, scratch_bytes) ?
           TRUE : FALSE;
}

BOOL mp_pdf_job_text_page(MPPdfEncoder *enc, ULONG page_w, ULONG page_h,
                          ULONG left, ULONG first_baseline,
                          ULONG font_tenths, ULONG leading)
{
    if (!mp_pdf_job_reserve(enc)) return FALSE;
    return mp_pdf_text_page_begin(enc, page_w, page_h, left, first_baseline,
                                  font_tenths, leading) ? TRUE : FALSE;
}

BOOL mp_pdf_job_end(MPPdfEncoder *enc, BOOL keep)
{
    BOOL ok = FALSE;

    if (g_pdf_job_open) {
        if (keep) ok = mp_pdf_doc_finish(enc) ? TRUE : FALSE;
        mp_spool_job_close();
        if (!ok) mp_spool_job_delete((CONST_STRPTR)g_pdf_job_name);
        g_pdf_job_open = FALSE;
    }
    mp_pdf_job_free_table();
    return ok;
}
