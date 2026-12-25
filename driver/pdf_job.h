#ifndef MINTPRINT_PDF_JOB_H
#define MINTPRINT_PDF_JOB_H

/*
 * One Print to PDF document: the output file plus the page table its writer
 * needs. Shared by the graphics path (driver_core.c) and the PRT: text path
 * (command_table.c), which never have a document open at the same time.
 * Exec-only on the caller's side, like everything else reached from a
 * printer.device callback - all file access goes through spool.c.
 */

#include <exec/types.h>
#include "config.h"
#include "pdf_writer.h"

/* Opens the file and writes the document header. Harmless if already open. */
BOOL mp_pdf_job_begin(MPPdfEncoder *enc, const struct MPConfig *cfg);

/* Starts a page holding a width x height raster at cfg's resolution, on
 * cfg's paper. centred places a narrow raster in the middle of the paper. */
BOOL mp_pdf_job_image_page(MPPdfEncoder *enc, const struct MPConfig *cfg,
                           ULONG width, ULONG height, BOOL centred,
                           UBYTE *scratch, ULONG scratch_bytes);
/* Starts a real-text page; see mp_pdf_text_page_begin(). */
BOOL mp_pdf_job_text_page(MPPdfEncoder *enc, ULONG page_w, ULONG page_h,
                          ULONG left, ULONG first_baseline,
                          ULONG font_tenths, ULONG leading);

/* Completes and closes the file. With keep FALSE, or if anything went wrong
 * (a full disk above all), the unusable file is deleted. Returns TRUE only
 * when a finished PDF was left behind. Harmless if nothing is open. */
BOOL mp_pdf_job_end(MPPdfEncoder *enc, BOOL keep);

/* The current or most recent file's full name, for the log. */
const char *mp_pdf_job_filename(void);

#endif
