/* linenoise.c -- guerrilla line editing library against the idea that a
 * line editing lib needs to be 20,000 lines of C code.
 *
 * You can find the latest source code at:
 *
 *   http://github.com/antirez/linenoise
 *
 * Does a number of crazy assumptions that happen to be true in 99.9999% of
 * the 2010 UNIX computers around.
 *
 * ------------------------------------------------------------------------
 *
 * Copyright (c) 2010-2016, Redis Ltd.
 * Copyright (c) 2010-2013, Pieter Noordhuis <pcnoordhuis at gmail dot com>
 *
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met:
 *
 *  *  Redistributions of source code must retain the above copyright
 *     notice, this list of conditions and the following disclaimer.
 *
 *  *  Redistributions in binary form must reproduce the above copyright
 *     notice, this list of conditions and the following disclaimer in the
 *     documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 * ------------------------------------------------------------------------
 *
 * References:
 * - http://invisible-island.net/xterm/ctlseqs/ctlseqs.html
 * - http://www.3waylabs.com/nw/WWW/products/wizcon/vt220.html
 *
 * Todo list:
 * - Filter bogus Ctrl+<char> combinations.
 * - Win32 support
 *
 * Bloat:
 * - History search like Ctrl+r in readline?
 *
 * List of escape sequences used by this program, we do everything just
 * with three sequences. In order to be so cheap we may have some
 * flickering effect with some slow terminal, but the lesser sequences
 * the more compatible.
 *
 * EL (Erase Line)
 *    Sequence: ESC [ n K
 *    Effect: if n is 0 or missing, clear from cursor to end of line
 *    Effect: if n is 1, clear from beginning of line to cursor
 *    Effect: if n is 2, clear entire line
 *
 * CUF (CUrsor Forward)
 *    Sequence: ESC [ n C
 *    Effect: moves cursor forward n chars
 *
 * CUB (CUrsor Backward)
 *    Sequence: ESC [ n D
 *    Effect: moves cursor backward n chars
 *
 * The following is used to get the terminal width if getting
 * the width with the TIOCGWINSZ ioctl fails
 *
 * DSR (Device Status Report)
 *    Sequence: ESC [ 6 n
 *    Effect: reports the current cusor position as ESC [ n ; m R
 *            where n is the row and m is the column
 *
 * When multi line mode is enabled, we also use an additional escape
 * sequence. However multi line editing is disabled by default.
 *
 * CUU (Cursor Up)
 *    Sequence: ESC [ n A
 *    Effect: moves cursor up of n chars.
 *
 * CUD (Cursor Down)
 *    Sequence: ESC [ n B
 *    Effect: moves cursor down of n chars.
 *
 * When linenoiseClearScreen() is called, two additional escape sequences
 * are used in order to clear the screen and position the cursor at home
 * position.
 *
 * CUP (Cursor position)
 *    Sequence: ESC [ H
 *    Effect: moves the cursor to upper left corner
 *
 * ED (Erase display)
 *    Sequence: ESC [ 2 J
 *    Effect: clear the whole screen
 *
 */

#define _DEFAULT_SOURCE /* For fchmod() */
#define _BSD_SOURCE     /* For fchmod() */
#include <termios.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "linenoise.h"

#define LINENOISE_DEFAULT_HISTORY_MAX_LEN 100
#define LINENOISE_MAX_LINE 4096
static char *unsupported_term[] = {"dumb","cons25","emacs",NULL};
static linenoiseCompletionCallback *completionCallback = NULL;
static linenoiseHintsCallback *hintsCallback = NULL;
static linenoiseFreeHintsCallback *freeHintsCallback = NULL;

static struct termios orig_termios; /* In order to restore at exit.*/
static int maskmode = 0; /* Show "***" instead of input. For passwords. */
static int rawmode = 0; /* For atexit() function to check if restore is needed*/
static int mlmode = 0;  /* Multi line mode. Default is single line. */
static int atexit_registered = 0; /* Register atexit just 1 time. */
static int history_max_len = LINENOISE_DEFAULT_HISTORY_MAX_LEN;
static int history_len = 0;
static char **history = NULL;
static int *history_sensitive = NULL; /* An array records whether each line in
                                       * history is sensitive. */

/* The linenoiseState structure represents the state during line editing.
 * We pass this state to functions implementing specific editing
 * functionalities. */
struct linenoiseState {
    int ifd;            /* Terminal stdin file descriptor. */
    int ofd;            /* Terminal stdout file descriptor. */
    char *buf;          /* Edited line buffer. */
    size_t buflen;      /* Edited line buffer size. */
    const char *prompt; /* Prompt to display. */
    size_t plen;        /* Prompt length. */
    size_t pos;         /* Current cursor position. */
    size_t oldpos;      /* Previous refresh cursor position, in columns
                         * from the start of the prompt (multiline mode). */
    size_t len;         /* Current edited line length. */
    size_t cols;        /* Number of columns in terminal. */
    size_t maxrows;     /* Maximum num of rows used so far (multiline mode) */
    int history_index;  /* The history index we are currently editing. */
};

enum KEY_ACTION{
	KEY_NULL = 0,	    /* NULL */
	CTRL_A = 1,         /* Ctrl+a */
	CTRL_B = 2,         /* Ctrl-b */
	CTRL_C = 3,         /* Ctrl-c */
	CTRL_D = 4,         /* Ctrl-d */
	CTRL_E = 5,         /* Ctrl-e */
	CTRL_F = 6,         /* Ctrl-f */
	CTRL_H = 8,         /* Ctrl-h */
	TAB = 9,            /* Tab */
	NL = 10,            /* Enter typed before raw mode was enabled */
	CTRL_K = 11,        /* Ctrl+k */
	CTRL_L = 12,        /* Ctrl+l */
	ENTER = 13,         /* Enter */
	CTRL_N = 14,        /* Ctrl-n */
	CTRL_P = 16,        /* Ctrl-p */
	CTRL_T = 20,        /* Ctrl-t */
	CTRL_U = 21,        /* Ctrl+u */
	CTRL_W = 23,        /* Ctrl+w */
	ESC = 27,           /* Escape */
	BACKSPACE =  127    /* Backspace */
};

static void linenoiseAtExit(void);
int linenoiseHistoryAdd(const char *line, int is_sensitive);
static void refreshLine(struct linenoiseState *l);

/* Debugging macro. */
#if 0
FILE *lndebug_fp = NULL;
#define lndebug(...) \
    do { \
        if (lndebug_fp == NULL) { \
            lndebug_fp = fopen("/tmp/lndebug.txt","a"); \
            fprintf(lndebug_fp, \
            "[%d %d %d] p: %d, rows: %d, rpos: %d, max: %d, oldmax: %d\n", \
            (int)l->len,(int)l->pos,(int)l->oldpos,plen,rows,rpos, \
            (int)l->maxrows,old_rows); \
        } \
        fprintf(lndebug_fp, ", " __VA_ARGS__); \
        fflush(lndebug_fp); \
    } while (0)
#else
#define lndebug(fmt, ...)
#endif

/* ======================= Low level terminal handling ====================== */

/* Enable "mask mode". When it is enabled, instead of the input that
 * the user is typing, the terminal will just display a corresponding
 * number of asterisks, like "****". This is useful for passwords and other
 * secrets that should not be displayed. */
void linenoiseMaskModeEnable(void) {
    maskmode = 1;
}

/* Disable mask mode. */
void linenoiseMaskModeDisable(void) {
    maskmode = 0;
}

/* Set if to use or not the multi line mode. */
void linenoiseSetMultiLine(int ml) {
    mlmode = ml;
}

/* Return true if the terminal name is in the list of terminals we know are
 * not able to understand basic escape sequences. */
static int isUnsupportedTerm(void) {
    char *term = getenv("TERM");
    int j;

    if (term == NULL) return 0;
    for (j = 0; unsupported_term[j]; j++)
        if (!strcasecmp(term,unsupported_term[j])) return 1;
    return 0;
}

/* Raw mode: 1960's magic. */
static int enableRawMode(int fd) {
    struct termios raw;

    if (!isatty(STDIN_FILENO)) goto fatal;
    if (!atexit_registered) {
        atexit(linenoiseAtExit);
        atexit_registered = 1;
    }
    if (tcgetattr(fd,&orig_termios) == -1) goto fatal;

    raw = orig_termios;  /* modify the original mode */
    /* input modes: no break, no CR to NL, no parity check, no strip char,
     * no start/stop output control. */
    raw.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    /* output modes - disable post processing */
    raw.c_oflag &= ~(OPOST);
    /* control modes - set 8 bit chars */
    raw.c_cflag |= (CS8);
    /* local modes - choing off, canonical off, no extended functions,
     * no signal chars (^Z,^C) */
    raw.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
    /* control chars - set return condition: min number of bytes and timer.
     * We want read to return every single byte, without timeout. */
    raw.c_cc[VMIN] = 1; raw.c_cc[VTIME] = 0; /* 1 byte, no timer */

    /* put terminal in raw mode */
    if (tcsetattr(fd,TCSANOW,&raw) < 0) goto fatal;
    rawmode = 1;
    return 0;

fatal:
    errno = ENOTTY;
    return -1;
}

static void disableRawMode(int fd) {
    /* Don't even check the return value as it's too late. */
    if (rawmode && tcsetattr(fd,TCSANOW,&orig_termios) != -1)
        rawmode = 0;
}

/* Use the ESC [6n escape sequence to query the horizontal cursor position
 * and return it. On error -1 is returned, on success the position of the
 * cursor. */
static int getCursorPosition(int ifd, int ofd) {
    char buf[32];
    int cols, rows;
    unsigned int i = 0;

    /* Report cursor location */
    if (write(ofd, "\x1b[6n", 4) != 4) return -1;

    /* Read the response: ESC [ rows ; cols R */
    while (i < sizeof(buf)-1) {
        if (read(ifd,buf+i,1) != 1) break;
        if (buf[i] == 'R') break;
        i++;
    }
    buf[i] = '\0';

    /* Parse it. */
    if (buf[0] != ESC || buf[1] != '[') return -1;
    if (sscanf(buf+2,"%d;%d",&rows,&cols) != 2) return -1;
    return cols;
}

/* Try to get the number of columns in the current terminal, or assume 80
 * if it fails. */
static int getColumns(int ifd, int ofd) {
    struct winsize ws;

    if (ioctl(1, TIOCGWINSZ, &ws) == -1 || ws.ws_col == 0) {
        /* ioctl() failed. Try to query the terminal itself. */
        int start, cols;

        /* Get the initial position so we can restore it later. */
        start = getCursorPosition(ifd,ofd);
        if (start == -1) goto failed;

        /* Go to right margin and get position. */
        if (write(ofd,"\x1b[999C",6) != 6) goto failed;
        cols = getCursorPosition(ifd,ofd);
        if (cols == -1) goto failed;

        /* Restore position. */
        if (cols > start) {
            char seq[32];
            snprintf(seq,32,"\x1b[%dD",cols-start);
            if (write(ofd,seq,strlen(seq)) == -1) {
                /* Can't recover... */
            }
        }
        return cols;
    } else {
        return ws.ws_col;
    }

failed:
    return 80;
}

/* Clear the screen. Used to handle ctrl+l */
void linenoiseClearScreen(void) {
    if (write(STDOUT_FILENO,"\x1b[H\x1b[2J",7) <= 0) {
        /* nothing to do, just to avoid warning. */
    }
}

/* Beep, used for completion when there is nothing to complete or when all
 * the choices were already shown. */
static void linenoiseBeep(void) {
    fprintf(stderr, "\x7");
    fflush(stderr);
}

/* ============================== Completion ================================ */

/* Free a list of completion option populated by linenoiseAddCompletion(). */
static void freeCompletions(linenoiseCompletions *lc) {
    size_t i;
    for (i = 0; i < lc->len; i++)
        free(lc->cvec[i]);
    if (lc->cvec != NULL)
        free(lc->cvec);
}

/* This is an helper function for linenoiseEdit() and is called when the
 * user types the <tab> key in order to complete the string currently in the
 * input.
 *
 * The state of the editing is encapsulated into the pointed linenoiseState
 * structure as described in the structure definition. */
static int completeLine(struct linenoiseState *ls) {
    linenoiseCompletions lc = { 0, NULL };
    int nread, nwritten;
    char c = 0;

    completionCallback(ls->buf,&lc);
    if (lc.len == 0) {
        linenoiseBeep();
    } else {
        size_t stop = 0, i = 0;

        while(!stop) {
            /* Show completion or original buffer */
            if (i < lc.len) {
                struct linenoiseState saved = *ls;

                ls->len = ls->pos = strlen(lc.cvec[i]);
                ls->buf = lc.cvec[i];
                refreshLine(ls);
                ls->len = saved.len;
                ls->pos = saved.pos;
                ls->buf = saved.buf;
            } else {
                refreshLine(ls);
            }

            nread = read(ls->ifd,&c,1);
            if (nread <= 0) {
                freeCompletions(&lc);
                return -1;
            }

            switch(c) {
                case 9: /* tab */
                    i = (i+1) % (lc.len+1);
                    if (i == lc.len) linenoiseBeep();
                    break;
                case 27: /* escape */
                    /* Re-show original buffer */
                    if (i < lc.len) refreshLine(ls);
                    stop = 1;
                    break;
                default:
                    /* Update buffer and return */
                    if (i < lc.len) {
                        nwritten = snprintf(ls->buf,ls->buflen,"%s",lc.cvec[i]);
                        ls->len = ls->pos = nwritten;
                    }
                    stop = 1;
                    break;
            }
        }
    }

    freeCompletions(&lc);
    return c; /* Return last read character */
}

/* Register a callback function to be called for tab-completion. */
void linenoiseSetCompletionCallback(linenoiseCompletionCallback *fn) {
    completionCallback = fn;
}

/* Register a hits function to be called to show hits to the user at the
 * right of the prompt. */
void linenoiseSetHintsCallback(linenoiseHintsCallback *fn) {
    hintsCallback = fn;
}

/* Register a function to free the hints returned by the hints callback
 * registered with linenoiseSetHintsCallback(). */
void linenoiseSetFreeHintsCallback(linenoiseFreeHintsCallback *fn) {
    freeHintsCallback = fn;
}

/* This function is used by the callback function registered by the user
 * in order to add completion options given the input string when the
 * user typed <tab>. See the example.c source code for a very easy to
 * understand example. */
void linenoiseAddCompletion(linenoiseCompletions *lc, const char *str) {
    size_t len = strlen(str);
    char *copy, **cvec;

    copy = malloc(len+1);
    if (copy == NULL) return;
    memcpy(copy,str,len+1);
    cvec = realloc(lc->cvec,sizeof(char*)*(lc->len+1));
    if (cvec == NULL) {
        free(copy);
        return;
    }
    lc->cvec = cvec;
    lc->cvec[lc->len++] = copy;
}

/* ============================= UTF-8 support ============================== */

/* Return false if the locale names an encoding other than UTF-8. Without one,
 * as in the C locale, the terminal is most likely UTF-8 anyway. */
static int isUtf8Locale(void) {
    static int utf8 = -1;

    if (utf8 == -1) {
        char *locale = getenv("LC_ALL");
        if (!locale || !*locale) locale = getenv("LC_CTYPE");
        if (!locale || !*locale) locale = getenv("LANG");
        char *enc = locale ? strchr(locale,'.') : NULL;
        utf8 = !enc || !strncasecmp(enc,".utf-8",6) || !strncasecmp(enc,".utf8",5);
    }
    return utf8;
}

/* Length in bytes of the character at the start of 's', at most 'len'. A byte
 * that doesn't start a valid sequence is a character of its own, and so is
 * every byte if the encoding isn't UTF-8. If the sequence is cut short by the
 * end of the string, '*partial' is set to 1. */
static size_t utf8CharLen(const char *s, size_t len, int *partial) {
    unsigned char c = s[0];
    size_t n = (c >= 0xc2 && c <= 0xdf) ? 2 :
               (c >= 0xe0 && c <= 0xef) ? 3 :
               (c >= 0xf0 && c <= 0xf4) ? 4 : 1;

    if (partial) *partial = 0;
    if (n > 1 && !isUtf8Locale()) return 1;
    for (size_t i = 1; i < n; i++) {
        if (i == len) {
            if (partial) *partial = 1;
            return 1;
        }
        unsigned char d = s[i];
        if ((d & 0xc0) != 0x80) return 1;
        /* Overlong encodings, surrogates and values above U+10FFFF. */
        if (i == 1 && ((c == 0xe0 && d < 0xa0) || (c == 0xed && d > 0x9f) ||
                       (c == 0xf0 && d < 0x90) || (c == 0xf4 && d > 0x8f))) return 1;
    }
    return n;
}

/* Length in bytes of the character that ends right before 'pos'. */
static size_t utf8PrevCharLen(const char *buf, size_t pos) {
    for (size_t n = 2; n <= 4 && n <= pos; n++)
        if (utf8CharLen(buf+pos-n,n,NULL) == n) return n;
    return 1;
}

struct unicodeRange {
    unsigned int first, last;
};

/* Generated from Unicode 16.0. Unassigned code points between two ranges are
 * included to join them. Zero width: categories Mn, Me and Cf, without the soft
 * hyphen and the prepended marks, and the Hangul medial vowels and final
 * consonants. Double width: East Asian Width W and F. */
static const struct unicodeRange zeroWidthRanges[] = {
    {0x0300,0x036f}, {0x0483,0x0489}, {0x0591,0x05bd}, {0x05bf,0x05bf},
    {0x05c1,0x05c2}, {0x05c4,0x05c5}, {0x05c7,0x05c7}, {0x0610,0x061a},
    {0x061c,0x061c}, {0x064b,0x065f}, {0x0670,0x0670}, {0x06d6,0x06dc},
    {0x06df,0x06e4}, {0x06e7,0x06e8}, {0x06ea,0x06ed}, {0x0711,0x0711},
    {0x0730,0x074a}, {0x07a6,0x07b0}, {0x07eb,0x07f3}, {0x07fd,0x07fd},
    {0x0816,0x0819}, {0x081b,0x0823}, {0x0825,0x0827}, {0x0829,0x082d},
    {0x0859,0x085b}, {0x0897,0x089f}, {0x08ca,0x08e1}, {0x08e3,0x0902},
    {0x093a,0x093a}, {0x093c,0x093c}, {0x0941,0x0948}, {0x094d,0x094d},
    {0x0951,0x0957}, {0x0962,0x0963}, {0x0981,0x0981}, {0x09bc,0x09bc},
    {0x09c1,0x09c4}, {0x09cd,0x09cd}, {0x09e2,0x09e3}, {0x09fe,0x0a02},
    {0x0a3c,0x0a3c}, {0x0a41,0x0a51}, {0x0a70,0x0a71}, {0x0a75,0x0a75},
    {0x0a81,0x0a82}, {0x0abc,0x0abc}, {0x0ac1,0x0ac8}, {0x0acd,0x0acd},
    {0x0ae2,0x0ae3}, {0x0afa,0x0b01}, {0x0b3c,0x0b3c}, {0x0b3f,0x0b3f},
    {0x0b41,0x0b44}, {0x0b4d,0x0b56}, {0x0b62,0x0b63}, {0x0b82,0x0b82},
    {0x0bc0,0x0bc0}, {0x0bcd,0x0bcd}, {0x0c00,0x0c00}, {0x0c04,0x0c04},
    {0x0c3c,0x0c3c}, {0x0c3e,0x0c40}, {0x0c46,0x0c56}, {0x0c62,0x0c63},
    {0x0c81,0x0c81}, {0x0cbc,0x0cbc}, {0x0cbf,0x0cbf}, {0x0cc6,0x0cc6},
    {0x0ccc,0x0ccd}, {0x0ce2,0x0ce3}, {0x0d00,0x0d01}, {0x0d3b,0x0d3c},
    {0x0d41,0x0d44}, {0x0d4d,0x0d4d}, {0x0d62,0x0d63}, {0x0d81,0x0d81},
    {0x0dca,0x0dca}, {0x0dd2,0x0dd6}, {0x0e31,0x0e31}, {0x0e34,0x0e3a},
    {0x0e47,0x0e4e}, {0x0eb1,0x0eb1}, {0x0eb4,0x0ebc}, {0x0ec8,0x0ece},
    {0x0f18,0x0f19}, {0x0f35,0x0f35}, {0x0f37,0x0f37}, {0x0f39,0x0f39},
    {0x0f71,0x0f7e}, {0x0f80,0x0f84}, {0x0f86,0x0f87}, {0x0f8d,0x0fbc},
    {0x0fc6,0x0fc6}, {0x102d,0x1030}, {0x1032,0x1037}, {0x1039,0x103a},
    {0x103d,0x103e}, {0x1058,0x1059}, {0x105e,0x1060}, {0x1071,0x1074},
    {0x1082,0x1082}, {0x1085,0x1086}, {0x108d,0x108d}, {0x109d,0x109d},
    {0x1160,0x11ff}, {0x135d,0x135f}, {0x1712,0x1714}, {0x1732,0x1733},
    {0x1752,0x1753}, {0x1772,0x1773}, {0x17b4,0x17b5}, {0x17b7,0x17bd},
    {0x17c6,0x17c6}, {0x17c9,0x17d3}, {0x17dd,0x17dd}, {0x180b,0x180f},
    {0x1885,0x1886}, {0x18a9,0x18a9}, {0x1920,0x1922}, {0x1927,0x1928},
    {0x1932,0x1932}, {0x1939,0x193b}, {0x1a17,0x1a18}, {0x1a1b,0x1a1b},
    {0x1a56,0x1a56}, {0x1a58,0x1a60}, {0x1a62,0x1a62}, {0x1a65,0x1a6c},
    {0x1a73,0x1a7f}, {0x1ab0,0x1b03}, {0x1b34,0x1b34}, {0x1b36,0x1b3a},
    {0x1b3c,0x1b3c}, {0x1b42,0x1b42}, {0x1b6b,0x1b73}, {0x1b80,0x1b81},
    {0x1ba2,0x1ba5}, {0x1ba8,0x1ba9}, {0x1bab,0x1bad}, {0x1be6,0x1be6},
    {0x1be8,0x1be9}, {0x1bed,0x1bed}, {0x1bef,0x1bf1}, {0x1c2c,0x1c33},
    {0x1c36,0x1c37}, {0x1cd0,0x1cd2}, {0x1cd4,0x1ce0}, {0x1ce2,0x1ce8},
    {0x1ced,0x1ced}, {0x1cf4,0x1cf4}, {0x1cf8,0x1cf9}, {0x1dc0,0x1dff},
    {0x200b,0x200f}, {0x202a,0x202e}, {0x2060,0x206f}, {0x20d0,0x20f0},
    {0x2cef,0x2cf1}, {0x2d7f,0x2d7f}, {0x2de0,0x2dff}, {0x302a,0x302d},
    {0x3099,0x309a}, {0xa66f,0xa672}, {0xa674,0xa67d}, {0xa69e,0xa69f},
    {0xa6f0,0xa6f1}, {0xa802,0xa802}, {0xa806,0xa806}, {0xa80b,0xa80b},
    {0xa825,0xa826}, {0xa82c,0xa82c}, {0xa8c4,0xa8c5}, {0xa8e0,0xa8f1},
    {0xa8ff,0xa8ff}, {0xa926,0xa92d}, {0xa947,0xa951}, {0xa980,0xa982},
    {0xa9b3,0xa9b3}, {0xa9b6,0xa9b9}, {0xa9bc,0xa9bd}, {0xa9e5,0xa9e5},
    {0xaa29,0xaa2e}, {0xaa31,0xaa32}, {0xaa35,0xaa36}, {0xaa43,0xaa43},
    {0xaa4c,0xaa4c}, {0xaa7c,0xaa7c}, {0xaab0,0xaab0}, {0xaab2,0xaab4},
    {0xaab7,0xaab8}, {0xaabe,0xaabf}, {0xaac1,0xaac1}, {0xaaec,0xaaed},
    {0xaaf6,0xaaf6}, {0xabe5,0xabe5}, {0xabe8,0xabe8}, {0xabed,0xabed},
    {0xfb1e,0xfb1e}, {0xfe00,0xfe0f}, {0xfe20,0xfe2f}, {0xfeff,0xfeff},
    {0xfff9,0xfffb}, {0x101fd,0x101fd}, {0x102e0,0x102e0}, {0x10376,0x1037a},
    {0x10a01,0x10a0f}, {0x10a38,0x10a3f}, {0x10ae5,0x10ae6}, {0x10d24,0x10d27},
    {0x10d69,0x10d6d}, {0x10eab,0x10eac}, {0x10efc,0x10eff}, {0x10f46,0x10f50},
    {0x10f82,0x10f85}, {0x11001,0x11001}, {0x11038,0x11046}, {0x11070,0x11070},
    {0x11073,0x11074}, {0x1107f,0x11081}, {0x110b3,0x110b6}, {0x110b9,0x110ba},
    {0x110c2,0x110c2}, {0x11100,0x11102}, {0x11127,0x1112b}, {0x1112d,0x11134},
    {0x11173,0x11173}, {0x11180,0x11181}, {0x111b6,0x111be}, {0x111c9,0x111cc},
    {0x111cf,0x111cf}, {0x1122f,0x11231}, {0x11234,0x11234}, {0x11236,0x11237},
    {0x1123e,0x1123e}, {0x11241,0x11241}, {0x112df,0x112df}, {0x112e3,0x112ea},
    {0x11300,0x11301}, {0x1133b,0x1133c}, {0x11340,0x11340}, {0x11366,0x11374},
    {0x113bb,0x113c0}, {0x113ce,0x113ce}, {0x113d0,0x113d0}, {0x113d2,0x113d2},
    {0x113e1,0x113e2}, {0x11438,0x1143f}, {0x11442,0x11444}, {0x11446,0x11446},
    {0x1145e,0x1145e}, {0x114b3,0x114b8}, {0x114ba,0x114ba}, {0x114bf,0x114c0},
    {0x114c2,0x114c3}, {0x115b2,0x115b5}, {0x115bc,0x115bd}, {0x115bf,0x115c0},
    {0x115dc,0x115dd}, {0x11633,0x1163a}, {0x1163d,0x1163d}, {0x1163f,0x11640},
    {0x116ab,0x116ab}, {0x116ad,0x116ad}, {0x116b0,0x116b5}, {0x116b7,0x116b7},
    {0x1171d,0x1171d}, {0x1171f,0x1171f}, {0x11722,0x11725}, {0x11727,0x1172b},
    {0x1182f,0x11837}, {0x11839,0x1183a}, {0x1193b,0x1193c}, {0x1193e,0x1193e},
    {0x11943,0x11943}, {0x119d4,0x119db}, {0x119e0,0x119e0}, {0x11a01,0x11a0a},
    {0x11a33,0x11a38}, {0x11a3b,0x11a3e}, {0x11a47,0x11a47}, {0x11a51,0x11a56},
    {0x11a59,0x11a5b}, {0x11a8a,0x11a96}, {0x11a98,0x11a99}, {0x11c30,0x11c3d},
    {0x11c3f,0x11c3f}, {0x11c92,0x11ca7}, {0x11caa,0x11cb0}, {0x11cb2,0x11cb3},
    {0x11cb5,0x11cb6}, {0x11d31,0x11d45}, {0x11d47,0x11d47}, {0x11d90,0x11d91},
    {0x11d95,0x11d95}, {0x11d97,0x11d97}, {0x11ef3,0x11ef4}, {0x11f00,0x11f01},
    {0x11f36,0x11f3a}, {0x11f40,0x11f40}, {0x11f42,0x11f42}, {0x11f5a,0x11f5a},
    {0x13430,0x13440}, {0x13447,0x13455}, {0x1611e,0x16129}, {0x1612d,0x1612f},
    {0x16af0,0x16af4}, {0x16b30,0x16b36}, {0x16f4f,0x16f4f}, {0x16f8f,0x16f92},
    {0x16fe4,0x16fe4}, {0x1bc9d,0x1bc9e}, {0x1bca0,0x1bca3}, {0x1cf00,0x1cf46},
    {0x1d167,0x1d169}, {0x1d173,0x1d182}, {0x1d185,0x1d18b}, {0x1d1aa,0x1d1ad},
    {0x1d242,0x1d244}, {0x1da00,0x1da36}, {0x1da3b,0x1da6c}, {0x1da75,0x1da75},
    {0x1da84,0x1da84}, {0x1da9b,0x1daaf}, {0x1e000,0x1e02a}, {0x1e08f,0x1e08f},
    {0x1e130,0x1e136}, {0x1e2ae,0x1e2ae}, {0x1e2ec,0x1e2ef}, {0x1e4ec,0x1e4ef},
    {0x1e5ee,0x1e5ef}, {0x1e8d0,0x1e8d6}, {0x1e944,0x1e94a}, {0xe0001,0xe01ef},
};

static const struct unicodeRange doubleWidthRanges[] = {
    {0x1100,0x115f}, {0x231a,0x231b}, {0x2329,0x232a}, {0x23e9,0x23ec},
    {0x23f0,0x23f0}, {0x23f3,0x23f3}, {0x25fd,0x25fe}, {0x2614,0x2615},
    {0x2630,0x2637}, {0x2648,0x2653}, {0x267f,0x267f}, {0x268a,0x268f},
    {0x2693,0x2693}, {0x26a1,0x26a1}, {0x26aa,0x26ab}, {0x26bd,0x26be},
    {0x26c4,0x26c5}, {0x26ce,0x26ce}, {0x26d4,0x26d4}, {0x26ea,0x26ea},
    {0x26f2,0x26f3}, {0x26f5,0x26f5}, {0x26fa,0x26fa}, {0x26fd,0x26fd},
    {0x2705,0x2705}, {0x270a,0x270b}, {0x2728,0x2728}, {0x274c,0x274c},
    {0x274e,0x274e}, {0x2753,0x2755}, {0x2757,0x2757}, {0x2795,0x2797},
    {0x27b0,0x27b0}, {0x27bf,0x27bf}, {0x2b1b,0x2b1c}, {0x2b50,0x2b50},
    {0x2b55,0x2b55}, {0x2e80,0x3029}, {0x302e,0x303e}, {0x3041,0x3096},
    {0x309b,0x3247}, {0x3250,0xa4c6}, {0xa960,0xa97c}, {0xac00,0xd7a3},
    {0xf900,0xfaff}, {0xfe10,0xfe19}, {0xfe30,0xfe6b}, {0xff01,0xff60},
    {0xffe0,0xffe6}, {0x16fe0,0x16fe3}, {0x16ff0,0x1b2fb}, {0x1d300,0x1d376},
    {0x1f004,0x1f004}, {0x1f0cf,0x1f0cf}, {0x1f18e,0x1f18e}, {0x1f191,0x1f19a},
    {0x1f200,0x1f320}, {0x1f32d,0x1f335}, {0x1f337,0x1f37c}, {0x1f37e,0x1f393},
    {0x1f3a0,0x1f3ca}, {0x1f3cf,0x1f3d3}, {0x1f3e0,0x1f3f0}, {0x1f3f4,0x1f3f4},
    {0x1f3f8,0x1f43e}, {0x1f440,0x1f440}, {0x1f442,0x1f4fc}, {0x1f4ff,0x1f53d},
    {0x1f54b,0x1f54e}, {0x1f550,0x1f567}, {0x1f57a,0x1f57a}, {0x1f595,0x1f596},
    {0x1f5a4,0x1f5a4}, {0x1f5fb,0x1f64f}, {0x1f680,0x1f6c5}, {0x1f6cc,0x1f6cc},
    {0x1f6d0,0x1f6d2}, {0x1f6d5,0x1f6df}, {0x1f6eb,0x1f6ec}, {0x1f6f4,0x1f6fc},
    {0x1f7e0,0x1f7f0}, {0x1f90c,0x1f93a}, {0x1f93c,0x1f945}, {0x1f947,0x1f9ff},
    {0x1fa70,0x1faf8}, {0x20000,0x3fffd},
};

static int inUnicodeRanges(unsigned int cp, const struct unicodeRange *ranges, size_t count) {
    size_t lo = 0, hi = count;

    while (lo < hi) {
        size_t mid = lo+(hi-lo)/2;
        if (cp > ranges[mid].last) lo = mid+1;
        else if (cp < ranges[mid].first) hi = mid;
        else return 1;
    }
    return 0;
}

/* Number of terminal columns used by the character of 'n' bytes at 's'. This
 * doesn't use wcwidth() since it depends on the locale, that we don't set. */
static size_t utf8CharWidth(const char *s, size_t n) {
    unsigned int cp;

    if (n == 1) return 1;
    cp = (unsigned char)s[0] & (0xff >> (n+1));
    for (size_t i = 1; i < n; i++) cp = (cp << 6) | ((unsigned char)s[i] & 0x3f);
    if (inUnicodeRanges(cp,zeroWidthRanges,sizeof(zeroWidthRanges)/sizeof(zeroWidthRanges[0]))) return 0;
    if (inUnicodeRanges(cp,doubleWidthRanges,sizeof(doubleWidthRanges)/sizeof(doubleWidthRanges[0]))) return 2;
    return 1;
}

/* Return the column reached after writing 'len' bytes of 's' starting from
 * column 'col'. Columns are counted from the start of the first row, without
 * going back to zero on the next rows. A wide character that doesn't fit at
 * the end of a row goes to the next one, leaving a column unused. */
static size_t advanceColumns(size_t col, const char *s, size_t len, size_t cols) {
    while (len) {
        size_t n = utf8CharLen(s,len,NULL);
        size_t width = utf8CharWidth(s,n);

        if (width == 2 && col % cols == cols-1) col++;
        col += width;
        s += n;
        len -= n;
    }
    return col;
}

/* =========================== Line editing ================================= */

/* We define a very simple "append buffer" structure, that is an heap
 * allocated string where we can append to. This is useful in order to
 * write all the escape sequences in a buffer and flush them to the standard
 * output in a single call, to avoid flickering effects. */
struct abuf {
    char *b;
    int len;
};

static void abInit(struct abuf *ab) {
    ab->b = NULL;
    ab->len = 0;
}

static void abAppend(struct abuf *ab, const char *s, int len) {
    char *new = realloc(ab->b,ab->len+len);

    if (new == NULL) return;
    memcpy(new+ab->len,s,len);
    ab->b = new;
    ab->len += len;
}

static void abFree(struct abuf *ab) {
    free(ab->b);
}

/* Helper of refreshSingleLine() and refreshMultiLine() to show hints
 * to the right of the prompt. */
void refreshShowHints(struct abuf *ab, struct linenoiseState *l, int plen) {
    char seq[64];
    if (hintsCallback && plen+l->len < l->cols) {
        int color = -1, bold = 0;
        char *hint = hintsCallback(l->buf,&color,&bold);
        if (hint) {
            int hintlen = strlen(hint);
            int hintmaxlen = l->cols-(plen+l->len);
            if (hintlen > hintmaxlen) hintlen = hintmaxlen;
            if (bold == 1 && color == -1) color = 37;
            if (color != -1 || bold != 0)
                snprintf(seq,64,"\033[%d;%d;49m",bold,color);
            else
                seq[0] = '\0';
            abAppend(ab,seq,strlen(seq));
            abAppend(ab,hint,hintlen);
            if (color != -1 || bold != 0)
                abAppend(ab,"\033[0m",4);
            /* Call the function to free the hint returned. */
            if (freeHintsCallback) freeHintsCallback(hint);
        }
    }
}

/* Single line low level line refresh.
 *
 * Rewrite the currently edited line accordingly to the buffer content,
 * cursor position, and number of columns of the terminal. */
static void refreshSingleLine(struct linenoiseState *l) {
    char seq[64];
    size_t plen = strlen(l->prompt);
    int fd = l->ofd;
    char *buf = l->buf;
    size_t len = l->len;
    size_t pos = l->pos;
    struct abuf ab;

    while((plen+pos) >= l->cols) {
        buf++;
        len--;
        pos--;
    }
    while (plen+len > l->cols) {
        len--;
    }

    abInit(&ab);
    /* Cursor to left edge */
    snprintf(seq,64,"\r");
    abAppend(&ab,seq,strlen(seq));
    /* Write the prompt and the current buffer content */
    abAppend(&ab,l->prompt,strlen(l->prompt));
    if (maskmode == 1) {
        while (len--) abAppend(&ab,"*",1);
    } else {
        abAppend(&ab,buf,len);
    }
    /* Show hits if any. */
    refreshShowHints(&ab,l,plen);
    /* Erase to right */
    snprintf(seq,64,"\x1b[0K");
    abAppend(&ab,seq,strlen(seq));
    /* Move cursor to original position. */
    snprintf(seq,64,"\r\x1b[%dC", (int)(pos+plen));
    abAppend(&ab,seq,strlen(seq));
    if (write(fd,ab.b,ab.len) == -1) {} /* Can't recover from write error. */
    abFree(&ab);
}

/* Multi line low level line refresh.
 *
 * Rewrite the currently edited line accordingly to the buffer content,
 * cursor position, and number of columns of the terminal. */
static void refreshMultiLine(struct linenoiseState *l) {
    char seq[64];
    int plen = strlen(l->prompt);
    size_t pcols = advanceColumns(0,l->prompt,plen,l->cols);
    /* Columns up to the cursor and up to the end of the buffer. In mask mode
     * we write one asterisk per byte. */
    size_t poscols = maskmode ? pcols+l->pos :
                     advanceColumns(pcols,l->buf,l->pos,l->cols);
    size_t lencols = maskmode ? pcols+l->len :
                     advanceColumns(poscols,l->buf+l->pos,l->len-l->pos,l->cols);
    int rows = (lencols+l->cols-1)/l->cols; /* rows used by current buf. */
    int rpos = (l->oldpos+l->cols)/l->cols; /* cursor relative row. */
    int rpos2; /* rpos after refresh. */
    int col; /* colum position, zero-based. */
    int old_rows = l->maxrows;
    int fd = l->ofd, j;
    struct abuf ab;

    /* Update maxrows if needed. */
    if (rows > (int)l->maxrows) l->maxrows = rows;

    /* First step: clear all the lines used before. To do so start by
     * going to the last row. */
    abInit(&ab);
    if (old_rows-rpos > 0) {
        lndebug("go down %d", old_rows-rpos);
        snprintf(seq,64,"\x1b[%dB", old_rows-rpos);
        abAppend(&ab,seq,strlen(seq));
    }

    /* Now for every row clear it, go up. */
    for (j = 0; j < old_rows-1; j++) {
        lndebug("clear+up");
        snprintf(seq,64,"\r\x1b[0K\x1b[1A");
        abAppend(&ab,seq,strlen(seq));
    }

    /* Clean the top line. */
    lndebug("clear");
    snprintf(seq,64,"\r\x1b[0K");
    abAppend(&ab,seq,strlen(seq));

    /* Write the prompt and the current buffer content */
    abAppend(&ab,l->prompt,strlen(l->prompt));
    if (maskmode == 1) {
        unsigned int i;
        for (i = 0; i < l->len; i++) abAppend(&ab,"*",1);
    } else {
        abAppend(&ab,l->buf,l->len);
    }

    /* Show hits if any. */
    refreshShowHints(&ab,l,plen);

    /* If we are at the very end of the screen with our prompt, we need to
     * emit a newline and move the prompt to the first column. */
    if (l->pos &&
        poscols == lencols &&
        poscols % l->cols == 0)
    {
        lndebug("<newline>");
        abAppend(&ab,"\n",1);
        snprintf(seq,64,"\r");
        abAppend(&ab,seq,strlen(seq));
        rows++;
        if (rows > (int)l->maxrows) l->maxrows = rows;
    }

    /* Move cursor to right position. */
    rpos2 = (poscols+l->cols)/l->cols; /* current cursor relative row. */
    lndebug("rpos2 %d", rpos2);

    /* Go up till we reach the expected position. */
    if (rows-rpos2 > 0) {
        lndebug("go-up %d", rows-rpos2);
        snprintf(seq,64,"\x1b[%dA", rows-rpos2);
        abAppend(&ab,seq,strlen(seq));
    }

    /* Set column. */
    col = poscols % l->cols;
    lndebug("set col %d", 1+col);
    if (col)
        snprintf(seq,64,"\r\x1b[%dC", col);
    else
        snprintf(seq,64,"\r");
    abAppend(&ab,seq,strlen(seq));

    lndebug("\n");
    l->oldpos = poscols;

    if (write(fd,ab.b,ab.len) == -1) {} /* Can't recover from write error. */
    abFree(&ab);
}

/* Calls the two low level functions refreshSingleLine() or
 * refreshMultiLine() according to the selected mode. */
static void refreshLine(struct linenoiseState *l) {
    if (mlmode)
        refreshMultiLine(l);
    else
        refreshSingleLine(l);
}

/* Return true if the byte before the cursor leaves a UTF-8 sequence incomplete.
 * The terminal doesn't show it yet, so we can't tell where its cursor is. */
static int isPartialChar(struct linenoiseState *l) {
    if (maskmode) return 0;
    for (size_t n = 1; n <= 3 && n <= l->pos; n++) {
        int partial;
        utf8CharLen(l->buf+l->pos-n,n,&partial);
        if (partial) return 1;
    }
    return 0;
}

/* Insert the character 'c' at cursor current position.
 *
 * On error writing to the terminal -1 is returned, otherwise 0. */
int linenoiseEditInsert(struct linenoiseState *l, char c) {
    if (l->len < l->buflen) {
        if (l->len == l->pos) {
            l->buf[l->pos] = c;
            l->pos++;
            l->len++;
            l->buf[l->len] = '\0';
            if ((!mlmode && l->plen+l->len < l->cols && !hintsCallback)) {
                /* Avoid a full update of the line in the
                 * trivial case. */
                char d = (maskmode==1) ? '*' : c;
                if (write(l->ofd,&d,1) == -1) return -1;
            } else if (!mlmode || !isPartialChar(l)) {
                refreshLine(l);
            }
        } else {
            memmove(l->buf+l->pos+1,l->buf+l->pos,l->len-l->pos);
            l->buf[l->pos] = c;
            l->len++;
            l->pos++;
            l->buf[l->len] = '\0';
            if (!mlmode || !isPartialChar(l)) refreshLine(l);
        }
    }
    return 0;
}

/* Move cursor on the left. */
void linenoiseEditMoveLeft(struct linenoiseState *l) {
    if (l->pos > 0) {
        l->pos -= utf8PrevCharLen(l->buf,l->pos);
        refreshLine(l);
    }
}

/* Move cursor on the right. */
void linenoiseEditMoveRight(struct linenoiseState *l) {
    if (l->pos != l->len) {
        l->pos += utf8CharLen(l->buf+l->pos,l->len-l->pos,NULL);
        refreshLine(l);
    }
}

/* People have different preferences on what is considered a word
 * when editing commandline. For example, in command
 * `set business:department:product value`,
 * some might treat the entire long key as a word, while others
 * treat it as 3 subwords and prefer granular word jumping navigation
 * to make fixing a typo (e.g. "business:deaprtment:product") easier.
 * In order to accommodate this, we treat escape sequences
 * ESC b/f (usually Alt + ←/→ on MacOS, but you might get ESC[1;3D/C) and
 * ESC[1;5D/C (usually Ctrl + ←/→) differently.
 *
 * Notice that the exact behavior of key mapping depends on your
 * terminal/keyboard setup. To see how your environment maps keys
 * to escape sequences, you can run command `cat -v` and then press
 * arbitrary keys to see how they work.
 */
static int isSubWordDelimiter(const char c) {
    return !isalnum(c);
}
static int isBigWordDelimiter(const char c) {
    return isspace(c);
}

typedef int (*isDelimiterFunc)(char c);

static void linenoiseEditMoveWordLeft(struct linenoiseState *l, const isDelimiterFunc isDelimiter) {
    if (l->pos == 0) return;
    /* Move cursor to the left over any delimiters */
    while (l->pos > 0 && isDelimiter(l->buf[l->pos - 1])) l->pos--;
    /* Then continue moving over a word */
    while (l->pos > 0 && !isDelimiter(l->buf[l->pos - 1])) l->pos--;
    refreshLine(l);
}

static void linenoiseEditMoveWordRight(struct linenoiseState *l, const isDelimiterFunc isDelimiter) {
    if (l->pos == l->len) return;
    /* Move cursor to the right over any delimiters */
    while (l->pos < l->len && isDelimiter(l->buf[l->pos])) l->pos++;
    /* Then continue moving over a word */
    while (l->pos < l->len && !isDelimiter(l->buf[l->pos])) l->pos++;
    refreshLine(l);
}


/* Move cursor to the start of the line. */
void linenoiseEditMoveHome(struct linenoiseState *l) {
    if (l->pos != 0) {
        l->pos = 0;
        refreshLine(l);
    }
}

/* Move cursor to the end of the line. */
void linenoiseEditMoveEnd(struct linenoiseState *l) {
    if (l->pos != l->len) {
        l->pos = l->len;
        refreshLine(l);
    }
}

/* Substitute the currently edited line with the next or previous history
 * entry as specified by 'dir'. */
#define LINENOISE_HISTORY_NEXT 0
#define LINENOISE_HISTORY_PREV 1
void linenoiseEditHistoryNext(struct linenoiseState *l, int dir) {
    if (history_len > 1) {
        /* Update the current history entry before to
         * overwrite it with the next one. */
        free(history[history_len - 1 - l->history_index]);
        history[history_len - 1 - l->history_index] = strdup(l->buf);
        /* Show the new entry */
        l->history_index += (dir == LINENOISE_HISTORY_PREV) ? 1 : -1;
        if (l->history_index < 0) {
            l->history_index = 0;
            return;
        } else if (l->history_index >= history_len) {
            l->history_index = history_len-1;
            return;
        }
        strncpy(l->buf,history[history_len - 1 - l->history_index],l->buflen);
        l->buf[l->buflen-1] = '\0';
        l->len = l->pos = strlen(l->buf);
        refreshLine(l);
    }
}

/* Delete the character at the right of the cursor without altering the cursor
 * position. Basically this is what happens with the "Delete" keyboard key. */
void linenoiseEditDelete(struct linenoiseState *l) {
    if (l->len > 0 && l->pos < l->len) {
        size_t n = utf8CharLen(l->buf+l->pos,l->len-l->pos,NULL);
        memmove(l->buf+l->pos,l->buf+l->pos+n,l->len-l->pos-n);
        l->len -= n;
        l->buf[l->len] = '\0';
        refreshLine(l);
    }
}

/* Backspace implementation. */
void linenoiseEditBackspace(struct linenoiseState *l) {
    if (l->pos > 0 && l->len > 0) {
        size_t n = utf8PrevCharLen(l->buf,l->pos);
        memmove(l->buf+l->pos-n,l->buf+l->pos,l->len-l->pos);
        l->pos -= n;
        l->len -= n;
        l->buf[l->len] = '\0';
        refreshLine(l);
    }
}

/* Delete the previous word, maintaining the cursor at the start of the
 * current word. */
void linenoiseEditDeletePrevWord(struct linenoiseState *l) {
    size_t old_pos = l->pos;
    size_t diff;

    while (l->pos > 0 && l->buf[l->pos-1] == ' ')
        l->pos--;
    while (l->pos > 0 && l->buf[l->pos-1] != ' ')
        l->pos--;
    diff = old_pos - l->pos;
    memmove(l->buf+l->pos,l->buf+old_pos,l->len-old_pos+1);
    l->len -= diff;
    refreshLine(l);
}

/* This function is the core of the line editing capability of linenoise.
 * It expects 'fd' to be already in "raw mode" so that every key pressed
 * will be returned ASAP to read().
 *
 * The resulting string is put into 'buf' when the user type enter, or
 * when ctrl+d is typed.
 *
 * The function returns the length of the current buffer. */
/* Max length for CSI escape sequence parameter buffer */
#define SEQ_BUFFER_MAX_LENGTH 8

static int linenoiseEdit(int stdin_fd, int stdout_fd, char *buf, size_t buflen, const char *prompt)
{
    struct linenoiseState l;

    /* Populate the linenoise state that we pass to functions implementing
     * specific editing functionalities. */
    l.ifd = stdin_fd;
    l.ofd = stdout_fd;
    l.buf = buf;
    l.buflen = buflen;
    l.prompt = prompt;
    l.plen = strlen(prompt);
    l.oldpos = l.pos = 0;
    l.len = 0;
    l.cols = getColumns(stdin_fd, stdout_fd);
    l.maxrows = 0;
    l.history_index = 0;

    /* Buffer starts empty. */
    l.buf[0] = '\0';
    l.buflen--; /* Make sure there is always space for the nulterm */

    /* The latest history entry is always our current buffer, that
     * initially is just an empty string. */
    linenoiseHistoryAdd("", 0);

    if (write(l.ofd,prompt,l.plen) == -1) return -1;
    while(1) {
        char c;
        int nread;
        char seq[3];

        nread = read(l.ifd,&c,1);
        if (nread <= 0) return l.len;

        /* Only autocomplete when the callback is set. It returns < 0 when
         * there was an error reading from fd. Otherwise it will return the
         * character that should be handled next. */
        if (c == 9 && completionCallback != NULL) {
            c = completeLine(&l);
            /* Return on errors */
            if (c < 0) return l.len;
            /* Read next character when 0 */
            if (c == 0) continue;
        }

        switch(c) {
        case NL:       /* enter, typed before raw mode was enabled */
            break;
        case ENTER:    /* enter */
            history_len--;
            free(history[history_len]);
            if (mlmode) linenoiseEditMoveEnd(&l);
            if (hintsCallback) {
                /* Force a refresh without hints to leave the previous
                 * line as the user typed it after a newline. */
                linenoiseHintsCallback *hc = hintsCallback;
                hintsCallback = NULL;
                refreshLine(&l);
                hintsCallback = hc;
            }
            return (int)l.len;
        case CTRL_C:     /* ctrl-c */
            errno = EAGAIN;
            return -1;
        case BACKSPACE:   /* backspace */
        case 8:     /* ctrl-h */
            linenoiseEditBackspace(&l);
            break;
        case CTRL_D:     /* ctrl-d, remove char at right of cursor, or if the
                            line is empty, act as end-of-file. */
            if (l.len > 0) {
                linenoiseEditDelete(&l);
            } else {
                history_len--;
                free(history[history_len]);
                return -1;
            }
            break;
        case CTRL_T:    /* ctrl-t, swaps current character with previous. */
            if (l.pos > 0 && l.pos < l.len) {
                int aux = buf[l.pos-1];
                buf[l.pos-1] = buf[l.pos];
                buf[l.pos] = aux;
                if (l.pos != l.len-1) l.pos++;
                refreshLine(&l);
            }
            break;
        case CTRL_B:     /* ctrl-b */
            linenoiseEditMoveLeft(&l);
            break;
        case CTRL_F:     /* ctrl-f */
            linenoiseEditMoveRight(&l);
            break;
        case CTRL_P:    /* ctrl-p */
            linenoiseEditHistoryNext(&l, LINENOISE_HISTORY_PREV);
            break;
        case CTRL_N:    /* ctrl-n */
            linenoiseEditHistoryNext(&l, LINENOISE_HISTORY_NEXT);
            break;
        case ESC:    /* escape sequence */
            /* Read the next two bytes representing the escape sequence.
             * Use two calls to handle slow terminals returning the two
             * chars at different times. */
            if (read(l.ifd,seq,1) == -1) break;

            /* Handle Meta-b / Meta-f directly.
             * Usually generated by Alt + ←/→ (but not always)
             */
            if (seq[0] == 'b') {                 /* ESC b → word left */
                linenoiseEditMoveWordLeft(&l, isSubWordDelimiter);
                break;
            }
            if (seq[0] == 'f') {                 /* ESC f → word right */
                linenoiseEditMoveWordRight(&l, isSubWordDelimiter);
                break;
            }

            if (read(l.ifd,seq+1,1) == -1) break;

            /* ESC [ sequences. */
            if (seq[0] == '[') {
                if (seq[1] >= '0' && seq[1] <= '9') {
                    /* Extended escape, read additional bytes.
                     * Examples: ESC [1;5C  ESC [3~ */
                    char seqBuffer[SEQ_BUFFER_MAX_LENGTH];
                    int i = 0;
                    seqBuffer[i++] = seq[1];

                    /* If first param is digit or ';', read more until we see a final in @~ */
                    char additionalChar;
                    while (i < SEQ_BUFFER_MAX_LENGTH-1 && read(l.ifd, &additionalChar, 1) != -1) {
                        seqBuffer[i++] = additionalChar;
                        if (additionalChar >= '@' && additionalChar <= '~') {    /* CSI final byte */
                            seqBuffer[i] = '\0';
                            break;
                        }
                    }

                    /* The exact key mapping behavior depends on your keyboard/terminal setup */
                    /* Usually Alt/Ctrl + ← */
                    if (!strcmp(seqBuffer, "1;5D") || !strcmp(seqBuffer, "1;3D")) {
                        linenoiseEditMoveWordLeft(&l, isBigWordDelimiter);
                        break;
                    }
                    /* Usually Alt/Ctrl + → */
                    if (!strcmp(seqBuffer, "1;5C") || !strcmp(seqBuffer, "1;3C")) {
                        linenoiseEditMoveWordRight(&l, isBigWordDelimiter);
                        break;
                    }
                    /* Usually the `delete` key */
                    if (!strcmp(seqBuffer, "3~")) {
                        linenoiseEditDelete(&l);
                        break;
                    }
                } else {
                    switch(seq[1]) {
                    case 'A': /* Up */
                        linenoiseEditHistoryNext(&l, LINENOISE_HISTORY_PREV);
                        break;
                    case 'B': /* Down */
                        linenoiseEditHistoryNext(&l, LINENOISE_HISTORY_NEXT);
                        break;
                    case 'C': /* Right */
                        linenoiseEditMoveRight(&l);
                        break;
                    case 'D': /* Left */
                        linenoiseEditMoveLeft(&l);
                        break;
                    case 'H': /* Home */
                        linenoiseEditMoveHome(&l);
                        break;
                    case 'F': /* End*/
                        linenoiseEditMoveEnd(&l);
                        break;
                    }
                }
            }

            /* ESC O sequences. */
            else if (seq[0] == 'O') {
                switch(seq[1]) {
                case 'H': /* Home */
                    linenoiseEditMoveHome(&l);
                    break;
                case 'F': /* End*/
                    linenoiseEditMoveEnd(&l);
                    break;
                }
            }
            break;
        default:
            if (linenoiseEditInsert(&l,c)) return -1;
            break;
        case CTRL_U: /* Ctrl+u, delete the whole line. */
            buf[0] = '\0';
            l.pos = l.len = 0;
            refreshLine(&l);
            break;
        case CTRL_K: /* Ctrl+k, delete from current to end of line. */
            buf[l.pos] = '\0';
            l.len = l.pos;
            refreshLine(&l);
            break;
        case CTRL_A: /* Ctrl+a, go to the start of the line */
            linenoiseEditMoveHome(&l);
            break;
        case CTRL_E: /* ctrl+e, go to the end of the line */
            linenoiseEditMoveEnd(&l);
            break;
        case CTRL_L: /* ctrl+l, clear screen */
            linenoiseClearScreen();
            refreshLine(&l);
            break;
        case CTRL_W: /* ctrl+w, delete previous word */
            linenoiseEditDeletePrevWord(&l);
            break;
        }
    }
    return l.len;
}

/* This special mode is used by linenoise in order to print scan codes
 * on screen for debugging / development purposes. It is implemented
 * by the linenoise_example program using the --keycodes option. */
void linenoisePrintKeyCodes(void) {
    char quit[4];

    printf("Linenoise key codes debugging mode.\n"
            "Press keys to see scan codes. Type 'quit' at any time to exit.\n");
    if (enableRawMode(STDIN_FILENO) == -1) return;
    memset(quit,' ',4);
    while(1) {
        char c;
        int nread;

        nread = read(STDIN_FILENO,&c,1);
        if (nread <= 0) continue;
        memmove(quit,quit+1,sizeof(quit)-1); /* shift string to left. */
        quit[sizeof(quit)-1] = c; /* Insert current char on the right. */
        if (memcmp(quit,"quit",sizeof(quit)) == 0) break;

        printf("'%c' %02x (%d) (type quit to exit)\n",
            isprint(c) ? c : '?', (int)c, (int)c);
        printf("\r"); /* Go left edge manually, we are in raw mode. */
        fflush(stdout);
    }
    disableRawMode(STDIN_FILENO);
}

/* This function calls the line editing function linenoiseEdit() using
 * the STDIN file descriptor set in raw mode. */
static int linenoiseRaw(char *buf, size_t buflen, const char *prompt) {
    int count;

    if (buflen == 0) {
        errno = EINVAL;
        return -1;
    }

    if (enableRawMode(STDIN_FILENO) == -1) return -1;
    count = linenoiseEdit(STDIN_FILENO, STDOUT_FILENO, buf, buflen, prompt);
    disableRawMode(STDIN_FILENO);
    printf("\n");
    return count;
}

/* This function is called when linenoise() is called with the standard
 * input file descriptor not attached to a TTY. So for example when the
 * program using linenoise is called in pipe or with a file redirected
 * to its standard input. In this case, we want to be able to return the
 * line regardless of its length (by default we are limited to 4k). */
static char *linenoiseNoTTY(void) {
    char *line = NULL;
    size_t len = 0, maxlen = 0;

    while(1) {
        if (len == maxlen) {
            if (maxlen == 0) maxlen = 16;
            maxlen *= 2;
            char *oldval = line;
            line = realloc(line,maxlen);
            if (line == NULL) {
                if (oldval) free(oldval);
                return NULL;
            }
        }
        int c = fgetc(stdin);
        if (c == EOF || c == '\n') {
            if (c == EOF && len == 0) {
                free(line);
                return NULL;
            } else {
                line[len] = '\0';
                return line;
            }
        } else {
            line[len] = c;
            len++;
        }
    }
}

/* The high level function that is the main API of the linenoise library.
 * This function checks if the terminal has basic capabilities, just checking
 * for a blacklist of stupid terminals, and later either calls the line
 * editing function or uses dummy fgets() so that you will be able to type
 * something even in the most desperate of the conditions. */
char *linenoise(const char *prompt) {
    char buf[LINENOISE_MAX_LINE];
    int count;

    if (!isatty(STDIN_FILENO)) {
        /* Not a tty: read from file / pipe. In this mode we don't want any
         * limit to the line size, so we call a function to handle that. */
        return linenoiseNoTTY();
    } else if (isUnsupportedTerm()) {
        size_t len;

        printf("%s",prompt);
        fflush(stdout);
        if (fgets(buf,LINENOISE_MAX_LINE,stdin) == NULL) return NULL;
        len = strlen(buf);
        while(len && (buf[len-1] == '\n' || buf[len-1] == '\r')) {
            len--;
            buf[len] = '\0';
        }
        return strdup(buf);
    } else {
        count = linenoiseRaw(buf,LINENOISE_MAX_LINE,prompt);
        if (count == -1) return NULL;
        return strdup(buf);
    }
}

/* This is just a wrapper the user may want to call in order to make sure
 * the linenoise returned buffer is freed with the same allocator it was
 * created with. Useful when the main program is using an alternative
 * allocator. */
void linenoiseFree(void *ptr) {
    free(ptr);
}

/* ================================ History ================================= */

/* Free the history, but does not reset it. Only used when we have to
 * exit() to avoid memory leaks are reported by valgrind & co. */
static void freeHistory(void) {
    if (history) {
        int j;

        for (j = 0; j < history_len; j++)
            free(history[j]);
        free(history);
        free(history_sensitive);
    }
}

/* At exit we'll try to fix the terminal to the initial conditions. */
static void linenoiseAtExit(void) {
    disableRawMode(STDIN_FILENO);
    freeHistory();
}

/* This is the API call to add a new entry in the linenoise history.
 * It uses a fixed array of char pointers that are shifted (memmoved)
 * when the history max length is reached in order to remove the older
 * entry and make room for the new one, so it is not exactly suitable for huge
 * histories, but will work well for a few hundred of entries.
 *
 * Using a circular buffer is smarter, but a bit more complex to handle. */
int linenoiseHistoryAdd(const char *line, int is_sensitive) {
    char *linecopy;

    if (history_max_len == 0) return 0;

    /* Initialization on first call. */
    if (history == NULL) {
        history = malloc(sizeof(char*)*history_max_len);
        if (history == NULL) return 0;
        history_sensitive = malloc(sizeof(int)*history_max_len);
        if (history_sensitive == NULL) {
            free(history);
            history = NULL;
            return 0;
        }
        memset(history,0,(sizeof(char*)*history_max_len));
        memset(history_sensitive,0,(sizeof(int)*history_max_len));
    }

    /* Don't add duplicated lines. */
    if (history_len && !strcmp(history[history_len-1], line)) return 0;

    /* Add an heap allocated copy of the line in the history.
     * If we reached the max length, remove the older line. */
    linecopy = strdup(line);
    if (!linecopy) return 0;
    if (history_len == history_max_len) {
        free(history[0]);
        memmove(history,history+1,sizeof(char*)*(history_max_len-1));
        memmove(history_sensitive,history_sensitive+1,sizeof(int)*(history_max_len-1));
        history_len--;
    }
    history[history_len] = linecopy;
    history_sensitive[history_len] = is_sensitive;
    history_len++;
    return 1;
}

/* Set the maximum length for the history. This function can be called even
 * if there is already some history, the function will make sure to retain
 * just the latest 'len' elements if the new history length value is smaller
 * than the amount of items already inside the history. */
int linenoiseHistorySetMaxLen(int len) {
    char **new;
    int *new_sensitive;

    if (len < 1) return 0;
    if (history) {
        int tocopy = history_len;

        new = malloc(sizeof(char*)*len);
        if (new == NULL) return 0;
        new_sensitive = malloc(sizeof(int)*len);
        if (new_sensitive == NULL) {
            free(new);
            return 0;
        }

        /* If we can't copy everything, free the elements we'll not use. */
        if (len < tocopy) {
            int j;

            for (j = 0; j < tocopy-len; j++) free(history[j]);
            tocopy = len;
        }
        memset(new,0,sizeof(char*)*len);
        memset(new_sensitive,0,sizeof(int)*len);
        memcpy(new,history+(history_len-tocopy), sizeof(char*)*tocopy);
        memcpy(new_sensitive,history_sensitive+(history_len-tocopy), sizeof(int)*tocopy);
        free(history);
        free(history_sensitive);
        history = new;
        history_sensitive = new_sensitive;
    }
    history_max_len = len;
    if (history_len > history_max_len)
        history_len = history_max_len;
    return 1;
}

/* Save the history in the specified file. On success 0 is returned
 * otherwise -1 is returned. */
int linenoiseHistorySave(const char *filename) {
    mode_t old_umask = umask(S_IXUSR|S_IRWXG|S_IRWXO);
    FILE *fp;
    int j;

    fp = fopen(filename,"w");
    umask(old_umask);
    if (fp == NULL) return -1;
    fchmod(fileno(fp),S_IRUSR|S_IWUSR);
    for (j = 0; j < history_len; j++)
        if (!history_sensitive[j]) fprintf(fp,"%s\n",history[j]);
    fclose(fp);
    return 0;
}

/* Load the history from the specified file. If the file does not exist
 * zero is returned and no operation is performed.
 *
 * If the file exists and the operation succeeded 0 is returned, otherwise
 * on error -1 is returned. */
int linenoiseHistoryLoad(const char *filename) {
    FILE *fp = fopen(filename,"r");
    char buf[LINENOISE_MAX_LINE];

    if (fp == NULL) return -1;

    while (fgets(buf,LINENOISE_MAX_LINE,fp) != NULL) {
        char *p;

        p = strchr(buf,'\r');
        if (!p) p = strchr(buf,'\n');
        if (p) *p = '\0';
        linenoiseHistoryAdd(buf, 0);
    }
    fclose(fp);
    return 0;
}
