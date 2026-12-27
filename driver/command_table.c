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
 * supported, and bold, italic and underline; other styling is ignored.
 */

#include <exec/types.h>
#include <exec/libraries.h>
#include <exec/io.h>
#include <exec/memory.h>
#include <devices/printer.h>
#include <devices/prtbase.h>
#include <intuition/preferences.h>
#include <proto/dos.h>
#include <proto/exec.h>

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
#include "text_font.h"

#define MP_TEXT_BLOCK_BYTES 1024UL
#define MP_TEXT_MAX_COLUMNS 136UL
#define MP_TEXT_TAB_COLUMNS 8UL
/* In the captured text a style is the byte 0x10 + MP_STYLE_...: no other
 * control characters but tab, line and form feed are ever kept. */
#define MP_TEXT_STYLE_CODE 0x10U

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
    UBYTE style;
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

static struct MPTextBlock *g_text_head = NULL;
static struct MPTextBlock *g_text_tail = NULL;
static BOOL g_text_seen = FALSE;
static BOOL g_text_capture_failed = FALSE;
static BOOL g_text_last_was_cr = FALSE;
static UBYTE g_text_style = 0;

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
    g_text_style = 0;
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
 * ESC and CSI are left to printer.device's command parser so standard Amiga
 * printer control sequences can still reach TextDoSpecial().  0xff is a letter,
 * y with two dots: left to printer.device it went to the parallel port, which
 * stopped AmigaOS 3.1 with "Printer Trouble".
 */
LONG PRT_STDARGS ConvFunc(UBYTE *buf, UBYTE c, LONG crlf_flag)
{
    (void)buf;
    (void)crlf_flag;

    if (c == 0x1b || c == 0x9b)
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
 * two layout operations and the letters' style in our captured text stream;
 * all other command-table operations still use the existing graphics-era
 * DoSpecial no-op for now. */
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

    if (command) {
        UBYTE style = g_text_style;

        switch (*command) {
            case aRIS: case aRIN: case aSGR0: style = 0; break;
            case aSGR1:  style |= MP_STYLE_BOLD; break;
            case aSGR22: style &= (UBYTE)~MP_STYLE_BOLD; break;
            case aSGR3:  style |= MP_STYLE_ITALIC; break;
            case aSGR23: style &= (UBYTE)~MP_STYLE_ITALIC; break;
            case aSGR4:  style |= MP_STYLE_UNDERLINE; break;
            case aSGR24: style &= (UBYTE)~MP_STYLE_UNDERLINE; break;
        }
        if (style != g_text_style) {
            g_text_style = style;
            if (!g_text_capture_failed)
                mp_text_append((UBYTE)(MP_TEXT_STYLE_CODE | style));
        }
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
                                UBYTE *lines, UBYTE *styles, UBYTE *lengths,
                                ULONG max_lines, ULONG max_columns,
                                BOOL *form_feed)
{
    ULONG line = 0;
    ULONG col = 0;
    UBYTE c;

    *form_feed = FALSE;

    for (;;) {
        struct MPTextCursor before = *cursor;
        UBYTE *dst;
        UBYTE *dst_style;

        if (line >= max_lines || !mp_text_next(cursor, &c))
            break;
        /* A full line goes on in the next one only when there is more of it:
         * a line that just fits must not leave an empty one behind it. */
        if (col >= max_columns && (c == '\t' || (c >= 0x20 && c != 0x7f))) {
            lengths[line++] = (UBYTE)col;
            col = 0;
            if (line >= max_lines) {
                *cursor = before;       /* the next page starts with it */
                break;
            }
        }
        dst = lines + line * (max_columns + 1UL);
        dst_style = styles + line * (max_columns + 1UL);

        if ((c & 0xf8U) == MP_TEXT_STYLE_CODE) {
            cursor->style = (UBYTE)(c & 7U);
            continue;
        }

        if (c == '\f') {
            if (col) {
                lengths[line] = (UBYTE)col;
                ++line;
                col = 0;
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
            while (col < next_tab) {
                dst_style[col] = cursor->style;
                dst[col++] = ' ';
            }
        } else if (c >= 0x20 && c != 0x7f) {
            dst_style[col] = cursor->style;
            dst[col++] = c;
        }
    }

    if (line < max_lines && col) {
        lengths[line] = (UBYTE)col;
        ++line;
    }

    /* A form feed right after a full page ends that page, not an empty one. */
    if (line >= max_lines && !*form_feed) {
        struct MPTextCursor before = *cursor;

        if (mp_text_next(cursor, &c) && c == '\f')
            *form_feed = TRUE;
        else
            *cursor = before;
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
static BOOL mp_text_pwg_accept_row(BOOL defer, const UBYTE *bits, BOOL same)
{
    const unsigned char *encoded;
    unsigned long encoded_length;
    UBYTE be[4];

    if (same ? !mp_pwg_encode_same_scanline(&g_text_pwg, &encoded,
                                            &encoded_length) :
               !mp_pwg_encode_bits_scanline(&g_text_pwg, bits, &encoded,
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

/* The letters used so far in a document, filled in at its size.  They come
 * from the outlines in text_font.c the first time each is needed. */
struct MPTextGlyph {
    WORD left;                  /* pixels from the cell's left edge */
    WORD top;                   /* rows from the base line */
    UWORD rows;
    UWORD words;                /* MPFontWords in a row */
    ULONG bytes;                /* of this allocation */
    /* MPFontWord bits[rows][words] */
};

#define MP_TEXT_GLYPH_BITS(g) ((const MPFontWord *)((g) + 1))

struct MPTextLetters {
    MPFontSize size;
    BOOL full;                  /* no memory for another letter */
    struct MPTextGlyph *glyph[MP_FONT_STYLES][256];
    UBYTE blank[MP_FONT_STYLES][256];   /* nothing to print */
    MPFontWork work;
};

static struct MPTextLetters *g_text_letters = NULL;

static void mp_text_letters_flush(struct MPTextLetters *letters)
{
    ULONG style, code;

    for (style = 0; style < MP_FONT_STYLES; ++style) {
        for (code = 0; code < 256UL; ++code) {
            struct MPTextGlyph *glyph = letters->glyph[style][code];
            if (glyph)
                FreeMem(glyph, glyph->bytes);
            letters->glyph[style][code] = NULL;
        }
    }
}

static void mp_text_letters_free(void)
{
    if (!g_text_letters)
        return;
    mp_text_letters_flush(g_text_letters);
    FreeMem(g_text_letters, (ULONG)sizeof(*g_text_letters));
    g_text_letters = NULL;
}

/* NULL for a letter with nothing to print, or (letters->full) no memory. */
static const struct MPTextGlyph *mp_text_letter(struct MPTextLetters *letters,
                                                ULONG code, ULONG style)
{
    struct MPTextGlyph *glyph;
    ULONG bytes;

    style &= MP_STYLE_BOLD | MP_STYLE_ITALIC;
    glyph = letters->glyph[style][code];
    if (glyph || letters->blank[style][code])
        return glyph;
    if (!mp_font_load(&letters->work, &letters->size, code, style)) {
        letters->blank[style][code] = 1;
        return NULL;
    }
    bytes = (ULONG)sizeof(*glyph) + (ULONG)letters->work.rows *
            (ULONG)letters->work.words * (ULONG)sizeof(MPFontWord);
    glyph = (struct MPTextGlyph *)AllocMem(bytes, MEMF_PUBLIC);
    if (!glyph) {
        letters->full = TRUE;
        return NULL;
    }
    glyph->left = (WORD)letters->work.left;
    glyph->top = (WORD)letters->work.top;
    glyph->rows = (UWORD)letters->work.rows;
    glyph->words = (UWORD)letters->work.words;
    glyph->bytes = bytes;
    mp_font_fill(&letters->work, (MPFontWord *)(glyph + 1));
    letters->glyph[style][code] = glyph;
    return glyph;
}

/* One line's letters, looked up once for all of its rows. */
struct MPTextLine {
    ULONG index;                /* which line, or MP_TEXT_NO_LINE */
    ULONG count;                /* letters with something to print */
    LONG first, end;            /* the rows with ink, from the base line */
    BOOL underlined;
    const struct MPTextGlyph *glyph[MP_TEXT_MAX_COLUMNS];
    UWORD x[MP_TEXT_MAX_COLUMNS];
};

#define MP_TEXT_NO_LINE 0xffffffffUL

/* The rows of one page of text, as bits: 1 is white, as the encoders want
 * them.  Accents reach into the line above and tails into the one below, so
 * a row can have ink of two lines. */
struct MPTextPage {
    UBYTE *rows;                /* the ink row, a white row, a turned row */
    ULONG row_bytes;
    ULONG rows_bytes;
    const UBYTE *last;          /* the row returned last */
    BOOL white;                 /* it is empty paper */
    BOOL same;                  /* it is the one before it once more */
    BOOL reverse;
    ULONG width;
    ULONG top_margin;
    ULONG left_px;
    ULONG cell_width;
    ULONG line_height;
    LONG base;                  /* of a line's rows, the base line */
    LONG under;                 /* underlines: rows below the base line */
    LONG under_rows;
    ULONG max_columns;
    const UBYTE *lines;
    const UBYTE *styles;
    const UBYTE *lengths;
    ULONG line_count;
    struct MPTextLine *line;    /* two of them: odd and even lines */
};

/* White on both sides of a row, for letters that reach over its ends. */
#define MP_TEXT_ROW_SLACK 32UL

static void mp_text_whiten(UBYTE *p, ULONG bytes)
{
    ULONG *w = (ULONG *)p;      /* (from AllocMem: aligned) */

    while (bytes >= 4UL) { *w++ = 0xffffffffUL; bytes -= 4UL; }
    p = (UBYTE *)w;
    while (bytes--) *p++ = 255;
}

static void mp_text_page_free(struct MPTextPage *page)
{
    if (page->rows)
        FreeMem(page->rows, page->rows_bytes);
    page->rows = NULL;
}

/* Clean up with mp_text_page_free(), whatever this returns; the letters stay
 * for the next page, until mp_text_letters_free(). */
static BOOL mp_text_page_init(struct MPTextPage *page, ULONG width, ULONG dpi,
                              ULONG left_px, ULONG cell_width,
                              ULONG line_height, ULONG max_columns,
                              const UBYTE *lines, const UBYTE *styles,
                              const UBYTE *lengths, ULONG line_count,
                              BOOL reverse)
{
    ULONG em;

    page->rows = NULL;
    if (!width || !line_height || max_columns > MP_TEXT_MAX_COLUMNS)
        return FALSE;

    if (!g_text_letters) {
        g_text_letters = (struct MPTextLetters *)
            AllocMem((ULONG)sizeof(*g_text_letters), MEMF_PUBLIC | MEMF_CLEAR);
        if (!g_text_letters ||
            !mp_font_size(&g_text_letters->size, (unsigned int)cell_width,
                          (unsigned int)line_height)) {
            mp_text_log("MintPRINT: PRT text has no letters of this size");
            return FALSE;
        }
    }
    em = (ULONG)g_text_letters->size.em;

    page->width = width;
    page->row_bytes = (((width + 31UL) >> 5) << 2) + 2UL * MP_TEXT_ROW_SLACK;
    page->rows_bytes = page->row_bytes * 3UL +
                       2UL * (ULONG)sizeof(struct MPTextLine);
    page->rows = (UBYTE *)AllocMem(page->rows_bytes, MEMF_PUBLIC);
    if (!page->rows)
        return FALSE;
    mp_text_whiten(page->rows, page->row_bytes * 3UL);
    page->line = (struct MPTextLine *)(page->rows + page->row_bytes * 3UL);
    page->line[0].index = MP_TEXT_NO_LINE;
    page->line[1].index = MP_TEXT_NO_LINE;

    page->top_margin = dpi / 4UL;
    page->left_px = left_px;
    page->cell_width = cell_width;
    page->line_height = line_height;
    /* The letters' height is .76 em above the base line and .24 below. */
    page->base = (line_height > em ? (LONG)((line_height - em) / 2UL) : 0L) +
                 (LONG)((em * 39UL + 25UL) / 50UL);
    page->under = (LONG)((em * 11UL + 50UL) / 100UL);
    page->under_rows = (LONG)((em + 12UL) / 24UL);
    if (page->under_rows < 1L) page->under_rows = 1L;
    page->max_columns = max_columns;
    page->lines = lines;
    page->styles = styles;
    page->lengths = lengths;
    page->line_count = line_count;
    page->last = NULL;
    page->reverse = reverse;
    return TRUE;
}

/* The letters of a line.  Without memory for all of them the others are
 * forgotten first; NULL if that was not enough. */
static struct MPTextLine *mp_text_page_line(struct MPTextPage *page,
                                            ULONG index)
{
    struct MPTextLine *line = &page->line[index & 1UL];
    const UBYTE *text = page->lines + index * (page->max_columns + 1UL);
    const UBYTE *styles = page->styles + index * (page->max_columns + 1UL);
    ULONG tries, i;

    if (line->index == index)
        return line;
    for (tries = 0; tries < 2UL; ++tries) {
        ULONG x = page->left_px;

        g_text_letters->full = FALSE;
        line->index = index;
        line->count = 0;
        line->first = 0x7fff;
        line->end = -0x7fff;
        line->underlined = FALSE;
        for (i = 0; i < (ULONG)page->lengths[index] &&
                    !g_text_letters->full; ++i, x += page->cell_width) {
            const struct MPTextGlyph *glyph;

            if (styles[i] & MP_STYLE_UNDERLINE)
                line->underlined = TRUE;
            glyph = mp_text_letter(g_text_letters, text[i], styles[i]);
            if (!glyph || x >= page->width)
                continue;
            line->glyph[line->count] = glyph;
            line->x[line->count++] = (UWORD)x;
            if (glyph->top < line->first)
                line->first = glyph->top;
            if ((LONG)glyph->top + (LONG)glyph->rows > line->end)
                line->end = (LONG)glyph->top + (LONG)glyph->rows;
        }
        if (line->underlined) {
            if (page->under < line->first)
                line->first = page->under;
            if (page->under + page->under_rows > line->end)
                line->end = page->under + page->under_rows;
        }
        if (!g_text_letters->full)
            return line;
        mp_text_letters_flush(g_text_letters);
        page->line[0].index = MP_TEXT_NO_LINE;
        page->line[1].index = MP_TEXT_NO_LINE;
    }
    mp_text_log("MintPRINT: PRT text ran out of memory for its letters");
    return NULL;
}

static void mp_text_underline(const struct MPTextPage *page, UBYTE *row,
                              ULONG index)
{
    const UBYTE *styles = page->styles + index * (page->max_columns + 1UL);
    ULONG i, x = page->left_px;

    for (i = 0; i < (ULONG)page->lengths[index]; ++i, x += page->cell_width) {
        ULONG at, end = x + page->cell_width;

        if (!(styles[i] & MP_STYLE_UNDERLINE))
            continue;
        if (end > page->width)
            end = page->width;
        for (at = x; at < end; ++at)
            row[at >> 3] &= (UBYTE)~(0x80U >> (at & 7UL));
    }
}

/* Row y of the page; page->white and page->same tell what the caller may
 * skip.  NULL without memory. */
static const UBYTE *mp_text_page_row(struct MPTextPage *page, ULONG y)
{
    UBYTE *ink = page->rows + MP_TEXT_ROW_SLACK;
    UBYTE *white = ink + page->row_bytes;
    UBYTE *turned = white + page->row_bytes;
    LONG down = (LONG)y - (LONG)page->top_margin;
    LONG at = down < 0 ? -1L : down / (LONG)page->line_height;
    LONG index;
    BOOL drawn = FALSE;

    for (index = at - 1L; index <= at + 1L; ++index) {
        struct MPTextLine *line;
        LONG row;
        ULONG i;

        if (index < 0L || index >= (LONG)page->line_count ||
            !page->lengths[index])
            continue;
        row = down - index * (LONG)page->line_height - page->base;
        /* The neighbours reach half a line over at the most; only two lines'
         * letters are kept at a time. */
        if (row < -page->base - (LONG)page->line_height / 2L ||
            row >= (LONG)page->line_height - page->base +
                   (LONG)page->line_height / 2L)
            continue;
        line = mp_text_page_line(page, (ULONG)index);
        if (!line)
            return NULL;
        if (row < line->first || row >= line->end)
            continue;
        if (!drawn)
            mp_text_whiten(page->rows, page->row_bytes);
        drawn = TRUE;
        for (i = 0; i < line->count; ++i) {
            const struct MPTextGlyph *glyph = line->glyph[i];
            LONG r = row - (LONG)glyph->top;

            if (r < 0L || r >= (LONG)glyph->rows)
                continue;
            if (glyph->words == 1U)
                mp_font_blit(ink, (LONG)line->x[i] + glyph->left,
                             MP_TEXT_GLYPH_BITS(glyph) + r, 1U);
            else
                mp_font_blit(ink, (LONG)line->x[i] + glyph->left,
                             MP_TEXT_GLYPH_BITS(glyph) + r * glyph->words,
                             glyph->words);
        }
        if (line->underlined && row >= page->under &&
            row < page->under + page->under_rows)
            mp_text_underline(page, ink, (ULONG)index);
    }

    page->white = !drawn;
    page->same = !drawn && page->last == white;
    if (!drawn) {
        page->last = white;
    } else if (page->reverse) {
        mp_pwg_reverse_bits_row(turned, ink, page->width);
        page->last = turned;
    } else {
        page->last = ink;
    }
    return page->last;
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
                                      ULONG line_height,
                                      ULONG max_columns, UBYTE *lines,
                                      UBYTE *styles,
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

    page.rows = NULL;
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
                           line_height, max_columns,
                           lines, styles, lengths, line_count, cross_feed < 0))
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
        const UBYTE *bits = mp_text_page_row(&page, y);

        if (!bits || !mp_text_pwg_accept_row(defer_rows, bits, page.same)) {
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

/* The JPEG encoder at work inside the engine, if there is one. */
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
    return mp_urf_write_bits_scanline(&g_text_urf, row) ? TRUE : FALSE;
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
                               ULONG line_height,
                               ULONG max_columns, UBYTE *lines,
                               UBYTE *styles,
                               UBYTE *lengths, ULONG line_count)
{
    struct MPTextPage page;
    struct DateStamp lap;
    LONG render_ticks;
    struct MPConfig submit_config;
    struct MPIPPResult result;
    UBYTE *scratch = NULL;
    UBYTE *cache = NULL;
    ULONG cache_blocks = 0;
    ULONG cache_bytes = 0;
    ULONG scratch_bytes;
    ULONG y;
    LONG ipp_rc;
    BOOL ok = FALSE;
    CONST_STRPTR filename = mp_text_filename(engine);

    page.rows = NULL;
    if (!width || !height)
        return FALSE;

    DateStamp(&lap);
    if (!mp_text_page_init(&page, width, dpi, left_px, cell_width,
                           line_height, max_columns,
                           lines, styles, lengths, line_count, FALSE))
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
        /* As many as fit easily: a quarter of the largest free piece. */
        for (cache_blocks = MP_JPEG_CACHE_BLOCKS; cache_blocks >= 128UL && !cache;
             cache_blocks >>= 1) {
            cache_bytes = mp_jpeg_cache_size((unsigned int)cache_blocks);
            if (cache_blocks > 128UL &&
                cache_bytes > AvailMem(MEMF_PUBLIC | MEMF_LARGEST) / 4UL)
                continue;
            cache = (UBYTE *)AllocMem(cache_bytes, MEMF_PUBLIC);
            if (cache) {
                mp_jpeg_set_cache(mp_text_jpeg(engine), cache,
                                  (unsigned int)cache_blocks);
                break;
            }
        }
    }

    for (y = 0; y < height; ++y) {
        const UBYTE *bits = mp_text_page_row(&page, y);

        if (!bits || !mp_text_write_scanline(engine, bits, &page)) {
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
        FreeMem(cache, cache_bytes);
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
                             const UBYTE *styles,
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
        if (!mp_pdf_text_styled_line(&g_text_pdf,
                                     lines + i * (max_columns + 1UL),
                                     styles + i * (max_columns + 1UL),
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
    ULONG left_column;
    ULONG right_column;
    ULONG left_px;
    ULONG max_columns;
    ULONG max_lines;
    ULONG line_stride;
    UBYTE *lines = NULL;        /* the characters of a page, */
    UBYTE *styles = NULL;       /* the style of each (behind them), */
    UBYTE *lengths = NULL;      /* and how many are in each line */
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
    if (!cell_width) cell_width = 1;
    if (!line_height) line_height = 1;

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
    lines = (UBYTE *)AllocMem(max_lines * line_stride * 2UL,
                              MEMF_PUBLIC | MEMF_CLEAR);
    lengths = (UBYTE *)AllocMem(max_lines, MEMF_PUBLIC | MEMF_CLEAR);
    if (!lines || !lengths) {
        mp_text_log("MintPRINT: PRT text page buffer allocation failed");
        all_ok = FALSE;
        goto done;
    }
    styles = lines + max_lines * line_stride;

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
    cursor.style = 0;

    while (mp_text_has_more(&cursor)) {
        ULONG line_count;
        ULONG i;
        BOOL form_feed;

        for (i = 0; i < max_lines * line_stride * 2UL; ++i)
            lines[i] = 0;
        for (i = 0; i < max_lines; ++i)
            lengths[i] = 0;

        line_count = mp_text_parse_page(&cursor, lines, styles, lengths,
                                        max_lines, max_columns, &form_feed);

        if (!line_count && !form_feed)
            break;

        if (g_text_config.print_to_pdf) {
            if (!mp_text_pdf_page(width, height, dpi, left_px, cpi, lpi,
                                  max_columns, lines, styles, lengths,
                                  line_count)) {
                all_ok = FALSE;
                break;
            }
            ++page_count;
        } else if (want_duplex) {
            if (!mp_text_print_page_duplex(width, height, dpi, left_px,
                                           cell_width, line_height,
                                           max_columns, lines, styles,
                                           lengths, line_count,
                                           page_count)) {
                all_ok = FALSE;
                break;
            }
            ++page_count;
        } else if (!mp_text_print_page(engine, width, height, dpi, left_px,
                                       cell_width, line_height,
                                       max_columns, lines, styles, lengths,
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
        mp_text_log("MintPRINT: PRT text render begin");
        if (!mp_text_print_document())
            mp_text_log("MintPRINT: PRT text render failed");
        mp_text_letters_free();
    }

    mp_text_free_capture();
}
