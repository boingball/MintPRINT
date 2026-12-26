/*
 * The letters of printed text: DejaVu Sans Mono for ISO Latin 1, kept as
 * outlines (driver/text_font_data.c, made by tools/mkfont.py) and filled in
 * at the exact size the page needs, so they are as sharp as the printer.
 * The font's licence is in docs/FONT-LICENSE.txt.
 *
 * Plain C without AmigaOS calls: the host tests use it too.
 */
#ifndef MINTPRINT_TEXT_FONT_H
#define MINTPRINT_TEXT_FONT_H

/* 32 bits on the Amiga and on the hosts the tests run on. */
typedef unsigned int MPFontWord;

#define MP_STYLE_BOLD      1U
#define MP_STYLE_ITALIC    2U
#define MP_STYLE_UNDERLINE 4U   /* drawn by the page, not part of a letter */
#define MP_FONT_STYLES     4U   /* the ones that change the letters */

#define MP_FONT_MAX_CELL   128U /* pixels: 1200 dpi at 10 an inch needs 120 */
#define MP_FONT_POINTS     256
#define MP_FONT_ROWS       288
#define MP_FONT_CROSSINGS  24

extern const unsigned short mp_font_index[];
extern const unsigned char mp_font_outlines[];

typedef struct MPFontSize {
    unsigned int cell;          /* pixels from one character to the next */
    unsigned int em;            /* the height of the font, pixels */
    long sx;                    /* 1/16 pixels a unit, times 65536 */
    long sy;
} MPFontSize;

/* Everything here is for one letter at a time; about 17 KB, not for a stack. */
typedef struct MPFontWork {
    short x[MP_FONT_POINTS];    /* 1/16 pixels, y down from the base line */
    short y[MP_FONT_POINTS];
    unsigned char on[MP_FONT_POINTS];
    unsigned char length[32];   /* of each contour */
    unsigned int contours;
    int bold;                   /* 1/16 pixels added to every stroke */
    /* The letter's box, for whoever keeps the picture: */
    int left;                   /* pixels from the cell's left edge */
    int top;                    /* rows from the base line; up is negative */
    unsigned int rows;
    unsigned int words;         /* MPFontWords in a row */
    unsigned char count[MP_FONT_ROWS];
    short crossing[MP_FONT_ROWS][MP_FONT_CROSSINGS];
} MPFontWork;

/* A size for cells this wide, in lines this high. 0 if it cannot be done. */
int mp_font_size(MPFontSize *size, unsigned int cell, unsigned int line);

/* Reads a letter and works out its box. 0 for one with nothing to print. */
int mp_font_load(MPFontWork *work, const MPFontSize *size,
                 unsigned int code, unsigned int style);

/* Fills in the loaded letter: work->rows rows of work->words words, a 1 for
 * ink, the high bit on the left. */
void mp_font_fill(MPFontWork *work, MPFontWord *bits);

/* Prints one row of a letter: clears the ink's bits in row, from bit x on.
 * row must be aligned for MPFontWord and have a word to spare at its end. */
void mp_font_blit(unsigned char *row, long x, const MPFontWord *bits,
                  unsigned int words);

#endif
