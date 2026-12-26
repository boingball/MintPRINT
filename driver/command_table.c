/*
 * MintPRINT alphanumeric/PRT: support.
 *
 * printer.device sends normal AmigaDOS PRT: character output through the
 * driver's ped_ConvFunc hook.  MintPRINT has no parallel/serial transport of
 * its own (the V44 driver deliberately declares PRTA_NoIO), so capture those
 * characters here and turn them into ordinary raster pages at DriverClose.
 * The pages then use exactly the same configured IPP document family as the
 * graphics path: JPEG, PWG Raster, PDF or PostScript.
 *
 * The command table remains deliberately conservative for the first text
 * implementation.  Plain characters, CR/LF, TAB, wrapping and form feed are
 * supported; most printer escape-language styling is still ignored.
 */

#include <exec/types.h>
#include <exec/libraries.h>
#include <exec/io.h>
#include <exec/memory.h>
#include <devices/printer.h>
#include <devices/prtbase.h>
#include <intuition/preferences.h>
#include <graphics/gfx.h>
#include <graphics/gfxbase.h>
#include <graphics/rastport.h>
#include <graphics/text.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/graphics.h>

#include "config.h"
#include "jpeg_writer.h"
#include "pwg_writer.h"
#include "pdf_writer.h"
#include "pdf_job.h"
#include "postscript_writer.h"
#include "urf_writer.h"
#include "ipp_client.h"
#include "media_size.h"
#include "spool.h"

#define MP_TEXT_BLOCK_BYTES 1024UL
#define MP_TEXT_MAX_COLUMNS 136UL
#define MP_TEXT_TAB_COLUMNS 8UL

/* Text-capture job file base names, combined with g_text_config.spool (see
 * driver_core.c's identical MP_JOB_BASE_ names and mp_build_spool_paths()
 * for the graphics-dump path, and driver/config.c's SPOOL=) into the
 * g_text_file_* buffers below by mp_build_text_spool_paths(). */
/* const char *, not CONST_STRPTR - see driver_core.c's identical
 * MP_JOB_BASE_* comment for why. */
#define MP_TEXT_BASE_JPEG ((const char *)"MintPRINT-text.jpg")
#define MP_TEXT_BASE_PWG  ((const char *)"MintPRINT-text.pwg")
#define MP_TEXT_BASE_PDF  ((const char *)"MintPRINT-text.pdf")
#define MP_TEXT_BASE_PS   ((const char *)"MintPRINT-text.ps")
#define MP_TEXT_BASE_URF  ((const char *)"MintPRINT-text.urf")
#define MP_TEXT_BASE_BACK ((const char *)"MintPRINT-text-back.rgb")

#define MP_TEXT_SPOOL_PATH_MAX (MP_CONFIG_OPTION_MAX + 40) /* + "MPSPOOL/" + base name */
static char g_text_file_jpeg[MP_TEXT_SPOOL_PATH_MAX];
static char g_text_file_pwg[MP_TEXT_SPOOL_PATH_MAX];
static char g_text_file_pdf[MP_TEXT_SPOOL_PATH_MAX];
static char g_text_file_ps[MP_TEXT_SPOOL_PATH_MAX];
static char g_text_file_urf[MP_TEXT_SPOOL_PATH_MAX];
static char g_text_file_back[MP_TEXT_SPOOL_PATH_MAX];

enum {
    MP_TEXT_ENGINE_JPEG = 0,
    MP_TEXT_ENGINE_PWG = 1,
    MP_TEXT_ENGINE_PDF = 2,
    MP_TEXT_ENGINE_POSTSCRIPT = 3,
    MP_TEXT_ENGINE_URF = 4
};

struct MPTextBlock {
    struct MPTextBlock *next;
    ULONG used;
    UBYTE data[MP_TEXT_BLOCK_BYTES];
};

struct MPTextCursor {
    struct MPTextBlock *block;
    ULONG offset;
};

extern struct ExecBase *SysBase;
extern struct PrinterData *PD;
extern int PRT_STDARGS DriverOpen(struct IORequest *ior);
extern VOID PRT_STDARGS DriverClose(struct IORequest *ior);
extern LONG PRT_STDARGS DoSpecial(UWORD *command, UBYTE output_buffer[],
                                  BYTE *current_line_position,
                                  BYTE *current_line_spacing,
                                  BYTE *crlf_flag, STRPTR params);
extern VOID MintPRINTNoteVerticalAdvance(ULONG vmi_216ths);
extern VOID MintPRINTResetVerticalAdvances(void);

/* Required by proto/graphics.h library stubs.  Text output opens the library
 * only while DriverClose is rasterising captured PRT: data. */
struct GfxBase *GfxBase = NULL;

static struct MPTextBlock *g_text_head = NULL;
static struct MPTextBlock *g_text_tail = NULL;
static BOOL g_text_seen = FALSE;
static BOOL g_text_capture_failed = FALSE;
static BOOL g_text_last_was_cr = FALSE;

static struct MPConfig g_text_config;
static MPJpegEncoder g_text_jpeg;
static MPPwgEncoder g_text_pwg;
static MPPdfEncoder g_text_pdf;
static MPPostScriptEncoder g_text_postscript;
static MPUrfEncoder g_text_urf;
/* Backside row reordering for duplex PRT text jobs - see
 * mp_text_pwg_accept_row()/mp_text_pwg_replay_backside() below. Mirrors
 * driver_core.c's g_pwg_aux_open/g_pwg_aux_bytes, kept as separate state
 * since the text and graphics paths never render concurrently but each
 * still own their PWG encoder instance. */
static BOOL g_text_pwg_aux_open = FALSE;
static ULONG g_text_pwg_aux_bytes = 0;

static BOOL mp_text_streq(const char *a, const char *b)
{
    ULONG i = 0;
    if (!a || !b) return FALSE;
    while (a[i] && b[i] && a[i] == b[i]) ++i;
    return a[i] == 0 && b[i] == 0;
}

static char unsupported[] = "\377";

char *CommandTable[77] = {
    unsupported, unsupported, unsupported, unsupported, unsupported,
    unsupported, unsupported, unsupported, unsupported, unsupported,
    unsupported, unsupported, unsupported, unsupported, unsupported,
    unsupported, unsupported, unsupported, unsupported, unsupported,
    unsupported, unsupported, unsupported, unsupported, unsupported,
    unsupported, unsupported, unsupported, unsupported, unsupported,
    unsupported, unsupported, unsupported, unsupported, unsupported,
    unsupported, unsupported, unsupported, unsupported, unsupported,
    unsupported, unsupported, unsupported, unsupported, unsupported,
    unsupported, unsupported, unsupported, unsupported, unsupported,
    unsupported, unsupported, unsupported, unsupported, unsupported,
    unsupported, unsupported, unsupported, unsupported, unsupported,
    unsupported, unsupported, unsupported, unsupported, unsupported,
    unsupported, unsupported, unsupported, unsupported, unsupported,
    unsupported, unsupported, unsupported, unsupported, unsupported,
    unsupported, unsupported
};

static void mp_text_log(const char *text)
{
    if (g_text_config.debug)
        mp_spool_log(text);
}

static void mp_text_free_capture(void)
{
    struct MPTextBlock *block = g_text_head;

    while (block) {
        struct MPTextBlock *next = block->next;
        FreeMem(block, (ULONG)sizeof(*block));
        block = next;
    }

    g_text_head = NULL;
    g_text_tail = NULL;
    g_text_seen = FALSE;
    g_text_capture_failed = FALSE;
    g_text_last_was_cr = FALSE;
}

static BOOL mp_text_append(UBYTE c)
{
    struct MPTextBlock *block;

    if (!g_text_tail || g_text_tail->used == MP_TEXT_BLOCK_BYTES) {
        block = (struct MPTextBlock *)AllocMem((ULONG)sizeof(*block),
                                               MEMF_PUBLIC | MEMF_CLEAR);
        if (!block) {
            g_text_capture_failed = TRUE;
            return FALSE;
        }
        if (g_text_tail)
            g_text_tail->next = block;
        else
            g_text_head = block;
        g_text_tail = block;
    }

    g_text_tail->data[g_text_tail->used++] = c;
    return TRUE;
}

/*
 * Character conversion hook for printer.device CMD_WRITE/PRT: traffic.
 * Returning zero means "do not add this character to printer.device's
 * primitive output buffer".  That is exactly what MintPRINT wants: retain the
 * character for IPP rasterisation instead of leaking it to parallel.device or
 * serial.device (especially important for the pre-V44/OS3.1 driver, which
 * cannot declare PRTA_NoIO).
 *
 * ESC/CSI/0xff are left to printer.device's command parser so standard Amiga
 * printer control sequences can still reach TextDoSpecial().
 */
LONG PRT_STDARGS ConvFunc(UBYTE *buf, UBYTE c, LONG crlf_flag)
{
    (void)buf;
    (void)crlf_flag;

    if (c == 0x1b || c == 0x9b || c == 0xff)
        return -1;

    /* A processed FF is also a graphics-page boundary. Do this before the
     * text-capture error guard: a failed text allocation must not prevent a
     * pending graphics page from being closed. Keep the existing captured
     * FF below for genuine text documents; graphics-only control traffic
     * never sets g_text_seen and therefore creates no extra text job. */
    if (c == '\f')
        MintPRINTGraphicsFormFeed();

    if (g_text_capture_failed)
        return 0;

    if (c == '\r') {
        if (!mp_text_append('\n'))
            return 0;
        g_text_last_was_cr = TRUE;
        return 0;
    }

    if (c == '\n') {
        MintPRINTNoteVerticalAdvance(0);
        if (g_text_last_was_cr) {
            g_text_last_was_cr = FALSE;
            return 0;
        }
        mp_text_append('\n');
        return 0;
    }

    g_text_last_was_cr = FALSE;

    if (c == '\f' || c == '\t' || (c >= 0x20 && c != 0x7f)) {
        if (mp_text_append(c) && c != '\f' && c != '\t' && c != ' ')
            g_text_seen = TRUE;
    }

    return 0;
}

/* printer.device can express line movement as the standard aIND/aNEL
 * commands (ESC D / ESC E) instead of literal LF/CRLF bytes.  Preserve those
 * two layout operations in our captured text stream; all other command-table
 * operations still use the existing graphics-era DoSpecial no-op for now. */
LONG PRT_STDARGS TextDoSpecial(UWORD *command, UBYTE output_buffer[],
                               BYTE *current_line_position,
                               BYTE *current_line_spacing,
                               BYTE *crlf_flag, STRPTR params)
{
    if (command && (*command == aIND || *command == aNEL)) {
        ULONG vmi = current_line_spacing ?
                    (ULONG)(UBYTE)*current_line_spacing : 0UL;
        MintPRINTNoteVerticalAdvance(vmi);
        g_text_last_was_cr = FALSE;
        if (!g_text_capture_failed)
            mp_text_append('\n');
        return 0;
    }

    return DoSpecial(command, output_buffer, current_line_position,
                     current_line_spacing, crlf_flag, params);
}

static BOOL mp_text_next(struct MPTextCursor *cursor, UBYTE *out)
{
    while (cursor->block) {
        if (cursor->offset < cursor->block->used) {
            *out = cursor->block->data[cursor->offset++];
            return TRUE;
        }
        cursor->block = cursor->block->next;
        cursor->offset = 0;
    }
    return FALSE;
}

static BOOL mp_text_has_more(const struct MPTextCursor *cursor)
{
    struct MPTextBlock *block = cursor->block;
    ULONG offset = cursor->offset;

    while (block) {
        if (offset < block->used)
            return TRUE;
        block = block->next;
        offset = 0;
    }
    return FALSE;
}

/* Same scheme as driver_core.c's mp_build_spool_path() - see that comment
 * for why there's no snprintf/strcpy. Called once per TextDriverClose()
 * right after g_text_config is loaded, mirroring mp_build_spool_paths(). */
static void mp_build_text_spool_path(char *dst, ULONG cap,
                                     const char *base_name)
{
    BOOL use_ram = !g_text_config.spool[0] ||
                   mp_text_streq(g_text_config.spool, "RAM");
    const char *prefix = use_ram ? "T:" : g_text_config.spool;
    ULONG i, j;

    i = 0;
    while (prefix[i] && i + 1 < cap) { dst[i] = prefix[i]; ++i; }
    if (!use_ram) {
        const char *dirname = MP_SPOOL_DIR_NAME "/";
        for (j = 0; dirname[j] && i + 1 < cap; ++j, ++i) dst[i] = dirname[j];
    }
    for (j = 0; base_name[j] && i + 1 < cap; ++j, ++i) dst[i] = base_name[j];
    dst[i] = 0;
}

static void mp_build_text_spool_paths(void)
{
    mp_build_text_spool_path(g_text_file_jpeg, sizeof(g_text_file_jpeg), MP_TEXT_BASE_JPEG);
    mp_build_text_spool_path(g_text_file_pwg,  sizeof(g_text_file_pwg),  MP_TEXT_BASE_PWG);
    mp_build_text_spool_path(g_text_file_pdf,  sizeof(g_text_file_pdf),  MP_TEXT_BASE_PDF);
    mp_build_text_spool_path(g_text_file_ps,   sizeof(g_text_file_ps),   MP_TEXT_BASE_PS);
    mp_build_text_spool_path(g_text_file_urf,  sizeof(g_text_file_urf),  MP_TEXT_BASE_URF);
    mp_build_text_spool_path(g_text_file_back, sizeof(g_text_file_back), MP_TEXT_BASE_BACK);
}

static int mp_text_engine(const struct MPConfig *cfg)
{
    if (cfg->engine[0] == 'p' && cfg->engine[1] == 'w')
        return MP_TEXT_ENGINE_PWG;
    if (cfg->engine[0] == 'p' && cfg->engine[1] == 'd')
        return MP_TEXT_ENGINE_PDF;
    if (cfg->engine[0] == 'p' && cfg->engine[1] == 'o')
        return MP_TEXT_ENGINE_POSTSCRIPT;
    if (cfg->engine[0] == 'u' && cfg->engine[1] == 'r')
        return MP_TEXT_ENGINE_URF;
    return MP_TEXT_ENGINE_JPEG;
}

static CONST_STRPTR mp_text_filename(int engine)
{
    switch (engine) {
        case MP_TEXT_ENGINE_PWG: return (CONST_STRPTR)g_text_file_pwg;
        case MP_TEXT_ENGINE_PDF: return (CONST_STRPTR)g_text_file_pdf;
        case MP_TEXT_ENGINE_POSTSCRIPT: return (CONST_STRPTR)g_text_file_ps;
        case MP_TEXT_ENGINE_URF: return (CONST_STRPTR)g_text_file_urf;
        default: return (CONST_STRPTR)g_text_file_jpeg;
    }
}

static CONST_STRPTR mp_text_format(int engine)
{
    switch (engine) {
        case MP_TEXT_ENGINE_PWG: return (CONST_STRPTR)"image/pwg-raster";
        case MP_TEXT_ENGINE_PDF: return (CONST_STRPTR)"application/pdf";
        case MP_TEXT_ENGINE_POSTSCRIPT:
            return (CONST_STRPTR)"application/postscript";
        case MP_TEXT_ENGINE_URF: return (CONST_STRPTR)"image/urf";
        default: return (CONST_STRPTR)"image/jpeg";
    }
}

static long mp_text_file_write(void *ctx, const unsigned char *data,
                               unsigned long length)
{
    (void)ctx;
    if (!mp_spool_job_write((const UBYTE *)data, (ULONG)length))
        return -1;
    return (long)length;
}

static ULONG mp_text_page_width(ULONG dpi, ULONG *height_out)
{
    ULONG x100;
    ULONG y100;
    ULONG width;
    ULONG height;

    if (!mp_media_dimensions_100mm(g_text_config.media, &x100, &y100)) {
        x100 = 21000UL;
        y100 = 29700UL;
    }

    width = (x100 * dpi + 1270UL) / 2540UL;
    height = (y100 * dpi + 1270UL) / 2540UL;

    if (!width || !height || width > 65535UL || height > 65535UL) {
        width = (21000UL * dpi + 1270UL) / 2540UL;
        height = (29700UL * dpi + 1270UL) / 2540UL;
    }

    *height_out = height;
    return width;
}

static ULONG mp_text_cpi(void)
{
    if (!PD)
        return 10UL;
    if (PD->pd_Preferences.PrintPitch == ELITE)
        return 12UL;
    if (PD->pd_Preferences.PrintPitch == FINE)
        return 15UL;
    return 10UL;
}

static ULONG mp_text_lpi(void)
{
    if (PD && PD->pd_Preferences.PrintSpacing == EIGHT_LPI)
        return 8UL;
    return 6UL;
}

static ULONG mp_text_parse_page(struct MPTextCursor *cursor,
                                UBYTE *lines, UBYTE *lengths,
                                ULONG max_lines, ULONG max_columns,
                                BOOL *form_feed)
{
    ULONG line = 0;
    ULONG col = 0;
    UBYTE c;

    *form_feed = FALSE;

    while (line < max_lines && mp_text_next(cursor, &c)) {
        UBYTE *dst = lines + line * (max_columns + 1UL);

        if (c == '\f') {
            if (col) {
                lengths[line] = (UBYTE)col;
                ++line;
            }
            *form_feed = TRUE;
            break;
        }

        if (c == '\n') {
            lengths[line] = (UBYTE)col;
            ++line;
            col = 0;
            continue;
        }

        if (c == '\t') {
            ULONG next_tab = ((col / MP_TEXT_TAB_COLUMNS) + 1UL) *
                             MP_TEXT_TAB_COLUMNS;
            if (next_tab > max_columns)
                next_tab = max_columns;
            while (col < next_tab)
                dst[col++] = ' ';
        } else if (c >= 0x20 && c != 0x7f) {
            dst[col++] = c;
        }

        if (col >= max_columns) {
            lengths[line] = (UBYTE)col;
            ++line;
            col = 0;
        }
    }

    if (line < max_lines && col) {
        lengths[line] = (UBYTE)col;
        ++line;
    }

    return line;
}

static BOOL mp_text_begin_encoder(int engine, ULONG width, ULONG height,
                                  UBYTE *scratch, ULONG scratch_bytes)
{
    ULONG page_x = 0;
    ULONG page_y = 0;
    ULONG dpi = g_text_config.resolution ? g_text_config.resolution : 300UL;

    switch (engine) {
        case MP_TEXT_ENGINE_PWG:
            return mp_pwg_begin_page(&g_text_pwg, width, height, 0, 0, dpi,
                                     TRUE, FALSE, FALSE, 1, 1,
                                     scratch, scratch_bytes,
                                     mp_text_file_write, NULL) ? TRUE : FALSE;
        case MP_TEXT_ENGINE_PDF:
            return mp_pdf_begin(&g_text_pdf, width, height, dpi,
                                scratch, scratch_bytes,
                                mp_text_file_write, NULL) ? TRUE : FALSE;
        case MP_TEXT_ENGINE_POSTSCRIPT:
            mp_media_page_points(g_text_config.media, width, height,
                                 &page_x, &page_y);
            mp_postscript_set_scaling(g_text_config.scaling);
            return mp_postscript_begin(&g_text_postscript, width, height,
                                       page_x, page_y, dpi,
                                       scratch, scratch_bytes,
                                       mp_text_file_write, NULL) ? TRUE : FALSE;
        case MP_TEXT_ENGINE_URF:
            return mp_urf_begin(&g_text_urf, width, height, dpi,
                                mp_urf_quality_value(g_text_config.quality),
                                scratch, scratch_bytes,
                                mp_text_file_write, NULL) ? TRUE : FALSE;
        default:
            return mp_jpeg_begin_dpi(&g_text_jpeg, width, height, dpi,
                                     scratch, scratch_bytes,
                                     mp_text_file_write, NULL) ? TRUE : FALSE;
    }
}

static BOOL mp_text_finish_encoder(int engine)
{
    switch (engine) {
        case MP_TEXT_ENGINE_PWG:
            return mp_pwg_finish(&g_text_pwg) ? TRUE : FALSE;
        case MP_TEXT_ENGINE_PDF:
            return mp_pdf_finish(&g_text_pdf) ? TRUE : FALSE;
        case MP_TEXT_ENGINE_POSTSCRIPT:
            return mp_postscript_finish(&g_text_postscript) ? TRUE : FALSE;
        case MP_TEXT_ENGINE_URF:
            return mp_urf_finish(&g_text_urf) ? TRUE : FALSE;
        default:
            return mp_jpeg_finish(&g_text_jpeg) ? TRUE : FALSE;
    }
}

static ULONG mp_text_scratch_size(int engine, ULONG width)
{
    switch (engine) {
        case MP_TEXT_ENGINE_PWG: return mp_pwg_scratch_size(width);
        case MP_TEXT_ENGINE_PDF: return mp_pdf_scratch_size(width);
        case MP_TEXT_ENGINE_POSTSCRIPT: return mp_postscript_scratch_size(width);
        case MP_TEXT_ENGINE_URF: return mp_urf_scratch_size(width);
        default: return mp_jpeg_scratch_size(width);
    }
}

static void mp_text_pwg_close_aux(void)
{
    if (g_text_pwg_aux_open) {
        mp_spool_aux_close();
        g_text_pwg_aux_open = FALSE;
    }
    mp_spool_job_delete((CONST_STRPTR)g_text_file_back);
    g_text_pwg_aux_bytes = 0;
}

/* Appends one already-PWG-encoded row to the deferred backside store
 * (length-prefixed the same way driver_core.c's mp_pwg_accept_row() does),
 * or writes it straight through when no reordering is needed. */
static BOOL mp_text_pwg_accept_row(BOOL defer, const UBYTE *rgb, BOOL same)
{
    const unsigned char *encoded;
    unsigned long encoded_length;
    UBYTE be[4];

    if (same ? !mp_pwg_encode_same_scanline(&g_text_pwg, &encoded,
                                            &encoded_length) :
               !mp_pwg_encode_scanline(&g_text_pwg, rgb, &encoded,
                                       &encoded_length))
        return FALSE;

    if (!defer)
        return mp_pwg_write_encoded_scanline(&g_text_pwg, encoded,
                                             encoded_length) ? TRUE : FALSE;

    if (!g_text_pwg_aux_open ||
        encoded_length > 0xffffffffUL - 4UL - g_text_pwg_aux_bytes)
        return FALSE;

    be[0] = (UBYTE)(encoded_length >> 24);
    be[1] = (UBYTE)(encoded_length >> 16);
    be[2] = (UBYTE)(encoded_length >> 8);
    be[3] = (UBYTE)encoded_length;
    if (!mp_spool_aux_write((const UBYTE *)encoded, (ULONG)encoded_length) ||
        !mp_spool_aux_write(be, 4UL)) {
        return FALSE;
    }
    g_text_pwg_aux_bytes += (ULONG)encoded_length + 4UL;
    return TRUE;
}

/* Replays rows stored by mp_text_pwg_accept_row() in reverse, turning the
 * forward render order this file's row loop needs (see mp_text_page_row()'s
 * dependency on ascending rows within a text line, in
 * mp_text_print_page_duplex() below) into the reversed feed order a
 * two-sided-*'s reverse-side sheet needs on the wire. Byte-for-byte the
 * same walk as driver_core.c's mp_pwg_replay_backside(). */
static BOOL mp_text_pwg_replay_backside(ULONG rows, UBYTE *scratch,
                                        ULONG scratch_bytes)
{
    ULONG out_row;
    ULONG cursor;

    if (!g_text_pwg_aux_open) return TRUE;

    cursor = g_text_pwg_aux_bytes;

    for (out_row = 0; out_row < rows; ++out_row) {
        UBYTE be[4];
        ULONG encoded_length;

        if (cursor < 4UL || !mp_spool_aux_read(cursor - 4UL, be, 4UL)) {
            mp_text_log("MintPRINT: PRT text backside row length read failed");
            return FALSE;
        }
        encoded_length = ((ULONG)be[0] << 24) | ((ULONG)be[1] << 16) |
                         ((ULONG)be[2] << 8) | (ULONG)be[3];
        if (!encoded_length || encoded_length > scratch_bytes ||
            cursor < encoded_length + 4UL) {
            mp_text_log("MintPRINT: PRT text backside row length invalid");
            return FALSE;
        }
        cursor -= encoded_length + 4UL;
        if (!mp_spool_aux_read(cursor, scratch, encoded_length)) {
            mp_text_log("MintPRINT: PRT text backside row read failed");
            return FALSE;
        }
        if (!mp_pwg_write_encoded_scanline(&g_text_pwg, scratch,
                                           encoded_length)) {
            mp_text_log("MintPRINT: PRT text backside encode failed");
            return FALSE;
        }
    }

    if (cursor != 0) {
        mp_text_log("MintPRINT: PRT text backside row store trailing data");
        return FALSE;
    }

    mp_text_pwg_close_aux();
    return TRUE;
}

/* The rows of one page of text.  A page is mostly empty paper, and each of
 * the font's few rows is repeated several times to make a letter the right
 * size, so a row is only drawn when it differs from the one before.  Filling
 * and drawing every one of the 3508 rows of an A4 page separately took
 * minutes on a 68020 or 68030. */
#define MP_TEXT_MAX_GLYPH 128   /* pixels: 1200 dpi at 10 a inch needs 90 */
struct MPTextPage {
    struct RastPort rp;
    struct BitMap bitmap;
    struct TextFont *font;
    PLANEPTR plane;
    BOOL packed;                /* rows are bits, for the JPEG encoder */
    const UBYTE *last;          /* the row returned last */
    BOOL white;                 /* it is empty paper */
    BOOL same;                  /* it is the one before it once more */
    UBYTE *rgb;                 /* the ink row, then a white row */
    ULONG rgb_bytes;
    ULONG width;
    ULONG source_width;
    ULONG source_height;
    ULONG top_margin;
    ULONG left_px;
    ULONG cell_width;
    ULONG glyph_width;
    ULONG glyph_xoff;
    ULONG glyph_top;
    ULONG glyph_height;
    ULONG line_height;
    ULONG max_columns;
    const UBYTE *lines;
    const UBYTE *lengths;
    ULONG line_count;
    ULONG drawn_line;           /* the line in the bitmap, */
    ULONG drawn_row;            /* and its row in the ink row */
    BOOL reverse;
    UBYTE column[MP_TEXT_MAX_GLYPH];    /* the font's column of each pixel */
};

#define MP_TEXT_NOT_DRAWN 0xffffffffUL

static void mp_text_whiten(UBYTE *p, ULONG bytes)
{
    ULONG *w = (ULONG *)p;      /* (from AllocMem: aligned) */

    while (bytes >= 4UL) { *w++ = 0xffffffffUL; bytes -= 4UL; }
    p = (UBYTE *)w;
    while (bytes--) *p++ = 255;
}

static void mp_text_page_free(struct MPTextPage *page)
{
    if (page->rgb)
        FreeMem(page->rgb, page->rgb_bytes * 2UL);
    if (page->plane)
        FreeRaster(page->plane, page->source_width, page->source_height);
    page->rgb = NULL;
    page->plane = NULL;
}

/* Clean up with mp_text_page_free(), whatever this returns. */
static BOOL mp_text_page_init(struct MPTextPage *page, ULONG width, ULONG dpi,
                              ULONG left_px, ULONG cell_width,
                              ULONG line_height, ULONG glyph_height,
                              ULONG max_columns, const UBYTE *lines,
                              const UBYTE *lengths, ULONG line_count,
                              BOOL packed, BOOL reverse)
{
    ULONG i;

    page->plane = NULL;
    page->rgb = NULL;
    if (!GfxBase || !GfxBase->DefaultFont || !width || !line_height)
        return FALSE;

    if ((cell_width * 3UL) / 4UL > MP_TEXT_MAX_GLYPH)
        return FALSE;

    page->font = GfxBase->DefaultFont;
    page->source_height = (ULONG)page->font->tf_YSize;
    page->source_width = max_columns * (ULONG)page->font->tf_XSize;
    if (!page->source_width || !page->source_height)
        return FALSE;

    InitBitMap(&page->bitmap, 1, (LONG)page->source_width,
               (LONG)page->source_height);
    page->plane = AllocRaster(page->source_width, page->source_height);
    if (!page->plane)
        return FALSE;
    page->bitmap.Planes[0] = page->plane;

    InitRastPort(&page->rp);
    page->rp.BitMap = &page->bitmap;
    SetFont(&page->rp, page->font);
    SetAPen(&page->rp, 1);
    SetBPen(&page->rp, 0);
    SetDrMd(&page->rp, JAM1);

    page->width = width;
    page->packed = packed;
    page->rgb_bytes = ((packed ? (width + 7UL) >> 3 : width * 3UL) + 3UL) &
                      ~3UL;
    page->rgb = (UBYTE *)AllocMem(page->rgb_bytes * 2UL, MEMF_PUBLIC);
    if (!page->rgb)
        return FALSE;
    mp_text_whiten(page->rgb, page->rgb_bytes * 2UL);

    page->top_margin = dpi / 4UL;
    page->left_px = left_px;
    page->cell_width = cell_width;
    page->glyph_width = (cell_width * 3UL) / 4UL;
    if (!page->glyph_width)
        page->glyph_width = 1;
    for (i = 0; i < page->glyph_width; ++i)
        page->column[i] = (UBYTE)((i * (ULONG)page->font->tf_XSize) /
                                  page->glyph_width);
    page->glyph_xoff = (cell_width > page->glyph_width) ?
                       (cell_width - page->glyph_width) / 2UL : 0;
    page->line_height = line_height;
    page->glyph_height = glyph_height;
    page->glyph_top = (line_height > glyph_height) ?
                      (line_height - glyph_height) / 2UL : 0;
    page->max_columns = max_columns;
    page->lines = lines;
    page->lengths = lengths;
    page->line_count = line_count;
    page->drawn_line = MP_TEXT_NOT_DRAWN;
    page->drawn_row = MP_TEXT_NOT_DRAWN;
    page->last = NULL;
    page->reverse = reverse;
    return TRUE;
}

/* Row y of the page, as RGB or bits; page->white and page->same tell what the
 * caller may skip.  It may not write to the row: the next one is often the
 * same. */
static const UBYTE *mp_text_page_row(struct MPTextPage *page, ULONG y)
{
    ULONG line_index;
    ULONG inside;
    ULONG source_y;
    ULONG count;
    ULONG char_index;
    ULONG src_base;
    ULONG x;
    const UBYTE *bits;
    const UBYTE *before = page->last;

    page->white = TRUE;
    page->same = before == page->rgb + page->rgb_bytes;
    page->last = page->rgb + page->rgb_bytes;
    if (y < page->top_margin)
        return page->last;
    line_index = (y - page->top_margin) / page->line_height;
    inside = (y - page->top_margin) % page->line_height;
    if (line_index >= page->line_count || !page->lengths[line_index] ||
        inside < page->glyph_top ||
        inside >= page->glyph_top + page->glyph_height)
        return page->last;

    page->white = FALSE;
    page->same = FALSE;
    page->last = page->rgb;
    count = (ULONG)page->lengths[line_index];
    source_y = ((inside - page->glyph_top) * page->source_height) /
               page->glyph_height;
    if (page->drawn_line != line_index) {
        SetRast(&page->rp, 0);
        Move(&page->rp, 0, (LONG)page->font->tf_Baseline);
        Text(&page->rp,
             (CONST_STRPTR)(page->lines +
                            line_index * (page->max_columns + 1UL)), count);
        WaitBlit();
        page->drawn_line = line_index;
        page->drawn_row = MP_TEXT_NOT_DRAWN;
    }
    if (page->drawn_row == source_y) {
        page->same = before == page->rgb;
        return page->rgb;
    }

    mp_text_whiten(page->rgb, page->rgb_bytes);
    bits = (const UBYTE *)page->plane +
           source_y * (ULONG)page->bitmap.BytesPerRow;
    x = page->left_px + page->glyph_xoff;
    src_base = 0;
    for (char_index = 0; char_index < count; ++char_index) {
        ULONG gx;

        for (gx = 0; gx < page->glyph_width; ++gx) {
            ULONG src_x = src_base + page->column[gx];
            ULONG out_x = x + gx;

            if (!(bits[src_x >> 3] & (UBYTE)(0x80U >> (src_x & 7UL))))
                continue;
            if (out_x >= page->width)
                break;
            if (page->packed) {
                page->rgb[out_x >> 3] &= (UBYTE)~(0x80U >> (out_x & 7UL));
            } else {
                UBYTE *out = page->rgb + out_x * 3UL;
                out[0] = 0;
                out[1] = 0;
                out[2] = 0;
            }
        }
        x += page->cell_width;
        src_base += (ULONG)page->font->tf_XSize;
    }
    if (page->reverse)
        mp_pwg_reverse_rgb_row(page->rgb, page->width);
    page->drawn_row = source_y;
    return page->rgb;
}

/* Duplex counterpart of mp_text_print_page(): renders one PWG page into the
 * job file that mp_text_print_document() keeps open across every page of
 * the document (instead of one independent per-page job), so the whole
 * document submits as a single multi-page IPP job with the real sides=
 * attribute honoured - see mp_pwg_backside_transform()'s cross_feed/feed
 * and driver_core.c's mp_job_begin()/mp_page_finalize() for the graphics
 * path this mirrors. page_index is 0-based across the whole document;
 * odd physical pages (0, 2, 4, ...) are fronts, even ones are backs. */
static BOOL mp_text_print_page_duplex(ULONG width, ULONG height, ULONG dpi,
                                      ULONG left_px, ULONG cell_width,
                                      ULONG line_height, ULONG glyph_height,
                                      ULONG max_columns, UBYTE *lines,
                                      UBYTE *lengths, ULONG line_count,
                                      ULONG page_index)
{
    struct MPTextPage page;
    UBYTE *scratch = NULL;
    ULONG scratch_bytes;
    ULONG y;
    BOOL ok = FALSE;
    BOOL backside;
    BOOL tumble;
    BOOL defer_rows;
    BOOL write_sync;
    LONG cross_feed = 1;
    LONG feed = 1;

    page.plane = NULL;
    page.rgb = NULL;
    if (!width || !height)
        return FALSE;

    scratch_bytes = mp_pwg_scratch_size(width);
    if (!scratch_bytes)
        goto done;
    scratch = (UBYTE *)AllocMem(scratch_bytes, MEMF_PUBLIC);
    if (!scratch)
        goto done;

    backside = ((page_index + 1UL) & 1UL) == 0UL;
    tumble = mp_text_streq(g_text_config.sides, "two-sided-short-edge");
    if (backside)
        mp_pwg_backside_transform(g_text_config.sides,
                                  g_text_config.pwg_sheet_back,
                                  &cross_feed, &feed);
    defer_rows = backside && feed < 0;

    if (!mp_text_page_init(&page, width, dpi, left_px, cell_width,
                           line_height, glyph_height, max_columns,
                           lines, lengths, line_count, FALSE, cross_feed < 0))
        goto done;

    write_sync = (page_index == 0UL);

    if (!mp_pwg_begin_page(&g_text_pwg, width, height, 0, 0, dpi,
                           write_sync, TRUE, tumble, cross_feed, feed,
                           scratch, scratch_bytes,
                           mp_text_file_write, NULL)) {
        mp_text_log("MintPRINT: PRT text duplex page begin failed");
        goto done;
    }

    if (defer_rows) {
        g_text_pwg_aux_open = mp_spool_aux_open((CONST_STRPTR)g_text_file_back);
        if (!g_text_pwg_aux_open) {
            mp_text_log("MintPRINT: PRT text backside row store open failed");
            goto done;
        }
    }

    for (y = 0; y < height; ++y) {
        const UBYTE *rgb = mp_text_page_row(&page, y);

        if (!mp_text_pwg_accept_row(defer_rows, rgb, page.same)) {
            mp_text_log("MintPRINT: PRT text duplex encoder row failed");
            goto done;
        }
    }

    if (defer_rows &&
        !mp_text_pwg_replay_backside(height, scratch, scratch_bytes)) {
        mp_text_log("MintPRINT: PRT text backside replay failed");
        goto done;
    }

    if (!mp_pwg_finish(&g_text_pwg)) {
        mp_text_log("MintPRINT: PRT text duplex encoder finish failed");
        goto done;
    }

    ok = TRUE;

done:
    if (g_text_pwg_aux_open)
        mp_text_pwg_close_aux();
    if (scratch)
        FreeMem(scratch, scratch_bytes);
    mp_text_page_free(&page);
    return ok;
}

/* The JPEG encoder at work inside the engine, if there is one: these take
 * their rows as bits. */
static MPJpegEncoder *mp_text_jpeg(int engine)
{
    switch (engine) {
        case MP_TEXT_ENGINE_JPEG: return &g_text_jpeg;
        case MP_TEXT_ENGINE_PDF: return &g_text_pdf.jpeg;
        case MP_TEXT_ENGINE_POSTSCRIPT: return &g_text_postscript.jpeg;
        default: return NULL;
    }
}

static BOOL mp_text_write_scanline(int engine, const UBYTE *row,
                                   const struct MPTextPage *page)
{
    MPJpegEncoder *jpeg = mp_text_jpeg(engine);

    if (jpeg) {
        if (page->white)
            return mp_jpeg_write_white_scanline(jpeg) ? TRUE : FALSE;
        return mp_jpeg_write_bits_scanline(jpeg, row) ? TRUE : FALSE;
    }
    if (engine == MP_TEXT_ENGINE_PWG)
        return mp_text_pwg_accept_row(FALSE, row, page->same);
    if (page->same)
        return mp_urf_write_same_scanline(&g_text_urf) ? TRUE : FALSE;
    return mp_urf_write_scanline(&g_text_urf, row) ? TRUE : FALSE;
}

/* Time since *since in 1/50 s, for the debug log; *since becomes now. */
static LONG mp_text_lap(struct DateStamp *since)
{
    struct DateStamp now;
    LONG ticks;

    DateStamp(&now);
    ticks = ((now.ds_Days - since->ds_Days) * 1440L +
             (now.ds_Minute - since->ds_Minute)) * 60L * TICKS_PER_SECOND +
            now.ds_Tick - since->ds_Tick;
    *since = now;
    return ticks;
}

static BOOL mp_text_print_page(int engine, ULONG width, ULONG height,
                               ULONG dpi, ULONG left_px, ULONG cell_width,
                               ULONG line_height, ULONG glyph_height,
                               ULONG max_columns, UBYTE *lines,
                               UBYTE *lengths, ULONG line_count)
{
    struct MPTextPage page;
    struct DateStamp lap;
    LONG render_ticks;
    struct MPConfig submit_config;
    struct MPIPPResult result;
    UBYTE *scratch = NULL;
    UBYTE *cache = NULL;
    ULONG scratch_bytes;
    ULONG y;
    LONG ipp_rc;
    BOOL ok = FALSE;
    CONST_STRPTR filename = mp_text_filename(engine);

    page.plane = NULL;
    page.rgb = NULL;
    if (!width || !height)
        return FALSE;

    DateStamp(&lap);
    if (!mp_text_page_init(&page, width, dpi, left_px, cell_width,
                           line_height, glyph_height, max_columns,
                           lines, lengths, line_count,
                           mp_text_jpeg(engine) != NULL, FALSE))
        goto done;

    scratch_bytes = mp_text_scratch_size(engine, width);
    if (!scratch_bytes)
        goto done;
    scratch = (UBYTE *)AllocMem(scratch_bytes, MEMF_PUBLIC);
    if (!scratch)
        goto done;

    if (!mp_spool_job_open(filename))
        goto done;

    if (!mp_text_begin_encoder(engine, width, height, scratch, scratch_bytes)) {
        mp_spool_job_close();
        if (!g_text_config.debug)
            mp_spool_job_delete(filename);
        goto done;
    }

    /* Remembered letter shapes; without the memory it is only slower. */
    if (mp_text_jpeg(engine)) {
        cache = (UBYTE *)AllocMem(mp_jpeg_cache_size(), MEMF_PUBLIC);
        if (cache)
            mp_jpeg_set_cache(mp_text_jpeg(engine), cache);
    }

    for (y = 0; y < height; ++y) {
        const UBYTE *rgb = mp_text_page_row(&page, y);

        if (!mp_text_write_scanline(engine, rgb, &page)) {
            mp_text_log("MintPRINT: PRT text encoder row failed");
            mp_spool_job_close();
            if (!g_text_config.debug)
                mp_spool_job_delete(filename);
            goto done;
        }
    }

    if (!mp_text_finish_encoder(engine)) {
        mp_text_log("MintPRINT: PRT text encoder finish failed");
        mp_spool_job_close();
        if (!g_text_config.debug)
            mp_spool_job_delete(filename);
        goto done;
    }

    mp_spool_job_close();
    render_ticks = mp_text_lap(&lap);

    submit_config = g_text_config;
    /* This one-page-per-IPP-job route is only reached for engines that don't
     * support PWG duplex accumulation (see mp_text_print_document()'s
     * want_duplex check and mp_text_print_page_duplex() above, which handles
     * real two-sided PWG text jobs as one multi-page submission instead).
     * Never advertise duplex on these independent one-page jobs - doing so
     * would create a blank reverse side on many printers. */
    submit_config.sides[0] = 0;

    ipp_rc = mp_spool_ipp_submit(&submit_config, filename,
                                 mp_text_format(engine), &result);
    /* Where the time of a slow page went: here, or in the printer. */
    MintPRINTLogNumbers("PRT text page lines/render/send (1/50 s)",
                        (LONG)line_count, render_ticks, mp_text_lap(&lap));
    MintPRINTLogNumbers("PRT text IPP result error/http/status",
                        result.error, result.http_status,
                        (LONG)result.ipp_status);
    if (ipp_rc != 0) {
        mp_text_log("MintPRINT: PRT text IPP submission failed");
        goto submitted;
    }

    mp_text_log("MintPRINT: PRT text page submitted");
    ok = TRUE;

submitted:
    if (!g_text_config.debug)
        mp_spool_job_delete(filename);

done:
    if (cache)
        FreeMem(cache, mp_jpeg_cache_size());
    if (scratch)
        FreeMem(scratch, scratch_bytes);
    mp_text_page_free(&page);
    return ok;
}

/* Print to PDF: one page of real Courier text. The same page geometry as
 * the raster path (quarter-inch top margin, the pitch and spacing from
 * Printer Preferences) expressed in points. Courier's advance is 0.6 of its
 * size, so 120/cpi points gives exactly one character cell per column. */
static BOOL mp_text_pdf_page(ULONG width, ULONG height, ULONG dpi,
                             ULONG left_px, ULONG cpi, ULONG lpi,
                             ULONG max_columns, const UBYTE *lines,
                             const UBYTE *lengths, ULONG line_count)
{
    ULONG leading = 72UL / lpi;
    ULONG i;

    if (!mp_pdf_job_begin(&g_text_pdf, &g_text_config) ||
        !mp_pdf_job_text_page(&g_text_pdf, (width * 72UL + dpi / 2UL) / dpi,
                              (height * 72UL + dpi / 2UL) / dpi,
                              (left_px * 72UL) / dpi,
                              18UL + (leading * 4UL) / 5UL,
                              1200UL / cpi, leading))
        return FALSE;
    for (i = 0; i < line_count; ++i) {
        if (!mp_pdf_text_line(&g_text_pdf, lines + i * (max_columns + 1UL),
                              (ULONG)lengths[i]))
            return FALSE;
    }
    return mp_pdf_page_finish(&g_text_pdf) ? TRUE : FALSE;
}

static BOOL mp_text_print_document(void)
{
    struct MPTextCursor cursor;
    ULONG dpi;
    ULONG width;
    ULONG height;
    ULONG cpi;
    ULONG lpi;
    ULONG cell_width;
    ULONG line_height;
    ULONG glyph_height;
    ULONG left_column;
    ULONG right_column;
    ULONG left_px;
    ULONG max_columns;
    ULONG max_lines;
    ULONG line_stride;
    UBYTE *lines = NULL;
    UBYTE *lengths = NULL;
    int engine;
    BOOL all_ok = TRUE;
    BOOL want_duplex;
    ULONG page_count = 0;

    if (!g_text_seen || !g_text_head)
        return TRUE;

    dpi = g_text_config.resolution ? g_text_config.resolution : 300UL;
    width = mp_text_page_width(dpi, &height);
    cpi = mp_text_cpi();
    lpi = mp_text_lpi();
    cell_width = (dpi + cpi / 2UL) / cpi;
    line_height = (dpi + lpi / 2UL) / lpi;
    glyph_height = (line_height * 4UL) / 5UL;
    if (!cell_width) cell_width = 1;
    if (!line_height) line_height = 1;
    if (!glyph_height) glyph_height = 1;

    left_column = (PD && PD->pd_Preferences.PrintLeftMargin) ?
                  (ULONG)PD->pd_Preferences.PrintLeftMargin : 1UL;
    right_column = (PD && PD->pd_Preferences.PrintRightMargin) ?
                   (ULONG)PD->pd_Preferences.PrintRightMargin : 80UL;
    if (left_column < 1UL)
        left_column = 1UL;
    if (right_column < left_column)
        right_column = left_column + 79UL;
    if (right_column > MP_TEXT_MAX_COLUMNS)
        right_column = MP_TEXT_MAX_COLUMNS;

    left_px = (left_column - 1UL) * cell_width;
    if (left_px >= width)
        left_px = dpi / 4UL;

    max_columns = right_column - left_column + 1UL;
    if (left_px + max_columns * cell_width > width)
        max_columns = (width - left_px) / cell_width;
    if (!max_columns)
        max_columns = 1UL;
    if (max_columns > MP_TEXT_MAX_COLUMNS)
        max_columns = MP_TEXT_MAX_COLUMNS;

    if (height > dpi / 2UL)
        max_lines = (height - dpi / 2UL) / line_height;
    else
        max_lines = height / line_height;
    if (!max_lines)
        max_lines = 1UL;
    if (max_lines > 255UL)
        max_lines = 255UL;

    line_stride = max_columns + 1UL;
    lines = (UBYTE *)AllocMem(max_lines * line_stride,
                              MEMF_PUBLIC | MEMF_CLEAR);
    lengths = (UBYTE *)AllocMem(max_lines, MEMF_PUBLIC | MEMF_CLEAR);
    if (!lines || !lengths) {
        mp_text_log("MintPRINT: PRT text page buffer allocation failed");
        all_ok = FALSE;
        goto done;
    }

    engine = mp_text_engine(&g_text_config);
    /* Real two-sided output needs every page in one multi-page PWG job
     * (see mp_text_print_page_duplex()); other engines still fall back to
     * the original one-sided-per-page route below. */
    want_duplex = (engine == MP_TEXT_ENGINE_PWG) && g_text_config.sides[0] == 't';
    if (want_duplex) {
        if (!mp_spool_job_open(mp_text_filename(engine))) {
            mp_text_log("MintPRINT: PRT text duplex job open failed");
            all_ok = FALSE;
            goto done;
        }
    }

    cursor.block = g_text_head;
    cursor.offset = 0;

    while (mp_text_has_more(&cursor)) {
        ULONG line_count;
        ULONG i;
        BOOL form_feed;

        for (i = 0; i < max_lines * line_stride; ++i)
            lines[i] = 0;
        for (i = 0; i < max_lines; ++i)
            lengths[i] = 0;

        line_count = mp_text_parse_page(&cursor, lines, lengths,
                                        max_lines, max_columns, &form_feed);

        if (!line_count && !form_feed)
            break;

        if (g_text_config.print_to_pdf) {
            if (!mp_text_pdf_page(width, height, dpi, left_px, cpi, lpi,
                                  max_columns, lines, lengths, line_count)) {
                all_ok = FALSE;
                break;
            }
            ++page_count;
        } else if (want_duplex) {
            if (!mp_text_print_page_duplex(width, height, dpi, left_px,
                                           cell_width, line_height,
                                           glyph_height, max_columns,
                                           lines, lengths, line_count,
                                           page_count)) {
                all_ok = FALSE;
                break;
            }
            ++page_count;
        } else if (!mp_text_print_page(engine, width, height, dpi, left_px,
                                       cell_width, line_height, glyph_height,
                                       max_columns, lines, lengths,
                                       line_count)) {
            all_ok = FALSE;
            break;
        }
    }

    if (g_text_config.print_to_pdf) {
        if (!mp_pdf_job_end(&g_text_pdf, all_ok && page_count > 0))
            all_ok = FALSE;
        else
            mp_text_log("MintPRINT: PRT text saved as PDF");
    }

    if (want_duplex) {
        mp_spool_job_close();
        if (all_ok && page_count > 0) {
            struct MPIPPResult result;
            LONG ipp_rc = mp_spool_ipp_submit(&g_text_config,
                                              mp_text_filename(engine),
                                              mp_text_format(engine),
                                              &result);
            if (ipp_rc != 0) {
                mp_text_log("MintPRINT: PRT text duplex IPP submission failed");
                all_ok = FALSE;
            } else {
                mp_text_log("MintPRINT: PRT text duplex job submitted");
            }
        }
        if (!g_text_config.debug)
            mp_spool_job_delete(mp_text_filename(engine));
    }

done:
    if (lengths)
        FreeMem(lengths, max_lines);
    if (lines)
        FreeMem(lines, max_lines * line_stride);
    return all_ok;
}

/* These wrappers let one driver support both printer.device graphics dumps and
 * PRT:/CMD_WRITE text.  Graphics state remains owned by driver_core.c. */
int PRT_STDARGS TextDriverOpen(struct IORequest *ior)
{
    mp_text_free_capture();
    return DriverOpen(ior);
}

VOID PRT_STDARGS TextDriverClose(struct IORequest *ior)
{
    /* Finish any graphics page first so the spool process has no open job file
     * when text starts its own encoder/submission sequence. */
    DriverClose(ior);

    mp_config_defaults(&g_text_config);
    mp_spool_config_load(&g_text_config);
    mp_build_text_spool_paths();

    if (g_text_capture_failed) {
        mp_text_log("MintPRINT: PRT text capture ran out of memory");
    } else if (g_text_seen) {
        GfxBase = (struct GfxBase *)OpenLibrary((CONST_STRPTR)"graphics.library", 37);
        if (!GfxBase) {
            mp_text_log("MintPRINT: PRT text could not open graphics.library");
        } else {
            mp_text_log("MintPRINT: PRT text render begin");
            if (!mp_text_print_document())
                mp_text_log("MintPRINT: PRT text render failed");
            CloseLibrary((struct Library *)GfxBase);
            GfxBase = NULL;
        }
    }

    mp_text_free_capture();
}
