// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_LIBTTY_TTY_H
#define MUPIX_LIBTTY_TTY_H

#include <stddef.h>
#include <stdint.h>
#include <termios.h>

/*
 * libtty - the single terminal state machine (plan 00, T1-T8).
 *
 * Every terminal consumer (consrv, dispsrv/term, the /dev/tty provider)
 * uses this library; there is no second line discipline or escape parser.
 * The kernel only carries raw bytes, so termios, line discipline, ANSI
 * interpretation and window size all live here, in userspace.
 *
 *   T1: termios ABI, tty state, raw input/output edges.
 *   T2: line discipline: canonical editing, raw VMIN/VTIME, ECHO*,
 *       IXON/IXOFF, ISIG hook, input queue overflow accounting.
 *   T3: ANSI/VT100 screen model on the output path.
 *   T4: winsize, key decoding, poll.
 *   T5: consrv/dispsrv integration.
 */

/* pid_t is not provided by an in-tree sys/types.h yet; keep the guard so a
 * future one can share the name. */
#ifndef MUPIX_PID_T_DEFINED
#define MUPIX_PID_T_DEFINED
typedef int pid_t;
#endif

/* struct winsize (T4's TIOCGWINSZ/TIOCSWINSZ payload) is defined by
 * <termios.h>, which is the shared terminal ABI header in this tree. */

/* Input ring and pending-output buffer sizes (T5: input queue is 4096). */
#define TTY_INQ_SIZE  4096
#define TTY_OUTQ_SIZE 4096

/* Canonical line buffer limit (T4: MAX_CANON = 4096). */
#define MAX_CANON 4096

/* Longest CSI parameter/intermediate string kept by the key decoder
 * (T7).  Longer sequences are still consumed as a whole, they just
 * decode as TTY_KEY_UNKNOWN. */
#define TTY_KEY_SEQ_MAX 16

/* Poll event bits (T4).  The standard bits use the POSIX poll values;
 * TTY_POLLWINCH is libtty's own "window size changed" notification,
 * delivered when a waiter asks for it. */
#define TTY_POLLIN    0x0001
#define TTY_POLLOUT   0x0004
#define TTY_POLLERR   0x0008
#define TTY_POLLHUP   0x0010
#define TTY_POLLNVAL  0x0020
#define TTY_POLLWINCH 0x0200

/* Completed canonical lines kept in the read queue (each one is at most
 * MAX_CANON bytes, so this is a record ring, not a byte budget). */
#define TTY_LINE_SLOTS 16

/* line_flags bit: a zero-length VEOF record.  Reading it returns 0 once. */
#define TTY_LINE_EOF 0x01

/* Normalized keys (T7).  Byte keys are encoded above the named range. */
typedef enum tty_key
{
    TTY_KEY_UNKNOWN = 0,
    TTY_KEY_LEFT,
    TTY_KEY_RIGHT,
    TTY_KEY_UP,
    TTY_KEY_DOWN,
    TTY_KEY_HOME,
    TTY_KEY_END,
    TTY_KEY_DELETE,
    TTY_KEY_INSERT,
    TTY_KEY_PAGE_UP,
    TTY_KEY_PAGE_DOWN,
    TTY_KEY_BACKSPACE,
    TTY_KEY_ENTER,
    TTY_KEY_TAB,
    TTY_KEY_EOF,
    TTY_KEY_ESC, /* ordinary ESC, after the 50 ms ambiguity window */
    TTY_KEY_F1,
    TTY_KEY_F2,
    TTY_KEY_F3,
    TTY_KEY_F4,
    TTY_KEY_F5,
    TTY_KEY_F6,
    TTY_KEY_F7,
    TTY_KEY_F8,
    TTY_KEY_F9,
    TTY_KEY_F10,
    TTY_KEY_F11,
    TTY_KEY_F12,
} tty_key_t;

/* CTRL(c) carries the character pressed with Ctrl (c + 0x40), so ^A is
 * TTY_KEY_CTRL('A') and ^@ is TTY_KEY_CTRL('@').  CHAR(c) is any other
 * byte.  ESC is its own key and BACKSPACE covers both 0x08 and 0x7f. */
#define TTY_KEY_CTRL_BASE 0x100
#define TTY_KEY_CHAR_BASE 0x200
#define TTY_KEY_CTRL(c) ((tty_key_t)(TTY_KEY_CTRL_BASE + ((c) & 0xff)))
#define TTY_KEY_CHAR(c) ((tty_key_t)(TTY_KEY_CHAR_BASE + ((c) & 0xff)))

/* ------------------------------------------------------------------ */
/* ANSI/VT100 screen model (T3)                                        */

/* Cell attributes.  Colors are a 5-bit field: 0 is the terminal default,
 * 1 + n is ANSI color n (0..7 normal, 8..15 bright). */
#define TTY_ATTR_BOLD      0x0001u
#define TTY_ATTR_UNDERLINE 0x0002u
#define TTY_ATTR_REVERSE   0x0004u
#define TTY_ATTR_FG_SHIFT  3
#define TTY_ATTR_FG_MASK   (0x1fu << TTY_ATTR_FG_SHIFT)
#define TTY_ATTR_BG_SHIFT  8
#define TTY_ATTR_BG_MASK   (0x1fu << TTY_ATTR_BG_SHIFT)
#define TTY_ATTR_COLOR(n)  ((unsigned)((n) + 1))

/* One character cell.  The terminal is byte-oriented: ch is one byte of
 * text and attr is the SGR pen it was written with. */
typedef struct tty_cell
{
    uint16_t ch;
    uint16_t attr;
} tty_cell_t;

/* The rows x cols cell matrix, the cursor and the current SGR pen.
 *
 * tty_init() allocates the matrix (tty_set_size() reallocates it) and
 * tty_destroy() releases it.  cells is row-major, rows * cols entries;
 * erased cells are a space with the default attributes.  wrap_pending is
 * the VT100 deferred wrap: a character was written in the last column, so
 * the next printable character wraps first (a CR/LF cancels it). */
typedef struct tty_screen
{
    tty_cell_t *cells;
    unsigned    rows;
    unsigned    cols;
    unsigned    row;            /* cursor row, 0-based */
    unsigned    col;            /* cursor column, 0-based */
    int         wrap_pending;
    int         cursor_visible; /* CSI ?25 h/l */
    uint16_t    attr;           /* current SGR pen */
    unsigned    saved_row;      /* CSI s/u */
    unsigned    saved_col;
    uint16_t    saved_attr;
} tty_screen_t;

/* The output path (tty_write) applies OPOST and then interprets:
 *
 *   CSI A B C D E F G H f   cursor movement and absolute position
 *   CSI J K                 erase in display / line (0, 1, 2)
 *   CSI m                   SGR: bold, underline, reverse, 8/16 colors
 *   CSI s u                 save / restore cursor and pen
 *   CSI ?25 h l             cursor visibility
 *   OSC ... BEL | ST        consumed (title and other payloads)
 *
 * Unknown or malformed CSI/OSC sequences are consumed, never printed;
 * \n \r \b \t and BEL are executed directly.  The same byte stream still
 * goes to the device sink, so a serial console can forward it to a host
 * terminal that interprets it again.
 */

/* Longest CSI parameter list kept by the parser; longer sequences are
 * consumed but ignored. */
#define TTY_CSI_PARAMS_MAX 16

/* Output byte sink, supplied by the device side (consrv/dispsrv or a test). */
typedef int (*tty_write_fn)(void *ctx, const void *buf, size_t len);

/* Monotonic nanosecond clock used by raw-mode VTIME.  Without one, VTIME
 * cannot expire and reads behave like the VMIN rule (see ldisc.c). */
typedef uint64_t (*tty_clock_fn)(void *ctx);

/* ISIG sink: VINTR/VQUIT/VSUSP are delivered here.  libtty never claims a
 * signal was sent; S3 binds this hook to kill(-fg_pgid, sig) in production
 * and the host test records the calls. */
typedef void (*tty_signal_fn)(void *ctx, int sig);

typedef struct tty tty_t;
typedef struct tty_waiter tty_waiter_t;

/* Poll wake callback: @revents is the subset of the waiter's events that
 * became ready (plus TTY_POLLERR/TTY_POLLHUP when those apply). */
typedef void (*tty_wake_fn)(void *ctx, short revents);

/* A one-shot poll waiter.  The caller owns the storage and registers it
 * with tty_poll_register(); it is unlinked before @wake runs, so the
 * callback may register it again. */
struct tty_waiter
{
    tty_waiter_t *next;
    short         events;  /* requested TTY_POLL* bits */
    short         revents; /* delivered bits, set before @wake runs */
    tty_wake_fn   wake;
    void         *ctx;
};

struct tty
{
    struct termios tio;     /* T2-T3 */
    struct winsize ws;      /* T8 */
    pid_t          fg_pgid; /* S5 */

    /* Device-facing edges.  Input is fed through tty_input() and output is
     * handed to write() on drain. */
    tty_write_fn  write;
    void         *write_ctx;

    /* Read queue: bytes ready for tty_read().  Canonical mode queues whole
     * lines (line_len/line_flags describe them); raw mode queues bytes. */
    unsigned char inq[TTY_INQ_SIZE];
    size_t        inq_head;
    size_t        inq_len;
    unsigned long inq_overflow; /* input bytes dropped by the queue policy */

    /* Completed canonical lines: line_len[i] bytes at the front of inq.
     * TTY_LINE_EOF marks a zero-length VEOF record. */
    size_t        line_len[TTY_LINE_SLOTS];
    unsigned char line_flags[TTY_LINE_SLOTS];
    unsigned      line_head;
    unsigned      line_count;

    /* Canonical edit buffer and pending VLNEXT. */
    unsigned char canon[MAX_CANON];
    size_t        canon_len;
    int           lnext;

    unsigned char outq[TTY_OUTQ_SIZE];
    size_t        outq_len;

    /* IXON holds output while stopped; IXOFF remembers the VSTOP it sent. */
    int stopped;
    int ixoff_stopped;

    /* Raw-mode VMIN/VTIME inter-byte timer; restarted by new input. */
    uint64_t timer_ns;
    int      timer_active;

    /* Set by tty_set_nonblock(): ignore VMIN/VTIME, return -EAGAIN if empty. */
    int nonblock;

    tty_clock_fn  clock;
    void         *clock_ctx;
    tty_signal_fn signal;
    void         *signal_ctx;

    /* T3 output path: the screen model and the CSI/OSC parser state.
     * The parser fields are private bookkeeping; use tty_get_screen() and
     * tty_get_cell() to read the model. */
    tty_screen_t   screen;
    unsigned       parse_state;
    unsigned       parse_cur;
    unsigned short parse_params[TTY_CSI_PARAMS_MAX];
    unsigned char  parse_params_n;
    unsigned char  parse_param_digits;
    unsigned char  parse_private;
    unsigned char  parse_inter;
    unsigned char  parse_overflow;
    unsigned       out_col; /* output column for ONOCR/ONLRET */

    /* T4 poll queue: one-shot waiters woken by input, output room,
     * window size changes and hangup. */
    tty_waiter_t *waiters;

    /* T4 key decoder: an incomplete escape sequence.  key_seq holds the
     * parameter/intermediate bytes seen after ESC [ or ESC O; the 50 ms
     * ambiguity timer restarts with every sequence byte. */
    unsigned      key_state;
    unsigned char key_seq[TTY_KEY_SEQ_MAX];
    unsigned      key_seq_len;
    uint64_t      key_esc_ns;
    unsigned char key_putback[4];
    unsigned      key_putback_len;

    int hung_up;
};

int tty_init(tty_t *t, unsigned rows, unsigned cols);
int tty_read(tty_t *t, void *buf, size_t n);
int tty_write(tty_t *t, const void *buf, size_t n);
int tty_ioctl(tty_t *t, unsigned cmd, void *arg);

/* Readiness check (T4).  Returns the subset of @events ready right now
 * (plus TTY_POLLERR/TTY_POLLHUP), 0 if none, or a negative errno.
 * @timeout_ms is the caller's waiting budget: libtty has no sleep
 * primitive, so the call never blocks and the consumer's event loop does
 * the waiting through the waiter queue below.  A negative timeout means
 * "wait indefinitely" at the caller's level. */
int tty_poll(tty_t *t, short events, int timeout_ms);

/* Waiter queue (T4): register a one-shot waiter for @w->events; it is
 * woken with the matching TTY_POLL* bits when input arrives, output room
 * opens up, the window size changes or the terminal hangs up.  Returns
 * -EBUSY if @w is already queued and -ENOENT from cancel when it is
 * not.  The caller must cancel a waiter it no longer wants. */
int tty_poll_register(tty_t *t, tty_waiter_t *w);
int tty_poll_cancel(tty_t *t, tty_waiter_t *w);

/* Normalized key decoding (T7).  Returns 0 with @k set, -EAGAIN when no
 * complete key is available yet, or another negative errno.  An
 * incomplete ESC sequence stays pending; a lone ESC is only reported as
 * TTY_KEY_ESC once 50 ms passed without a continuation byte (the clock
 * hook from tty_set_clock() measures it). */
int tty_key_read(tty_t *t, tty_key_t *k);

/* Resize the window and the screen model (T8).  A real rows/cols change
 * wakes poll waiters and delivers SIGWINCH to the foreground group
 * through the signal hook; an unchanged size is a no-op. */
int tty_set_size(tty_t *t, unsigned rows, unsigned cols);

/* Foreground process group (S3), the target of ISIG signals and
 * SIGWINCH.  0 clears it (nothing is signalled).  libtty stores the number
 * only: the tty owner validates it against the live process groups
 * before calling this (consrv answers TIOCSPGRP that way). */
int tty_set_foreground(tty_t *t, pid_t pgid);
void tty_hangup(tty_t *t);

/* tty_ioctl also speaks TIOCGPGRP/TIOCSPGRP (an int payload) on top of
 * the termios and winsize requests. */

/* termios core (T1). */
int tty_getattr(tty_t *t, struct termios *out);
int tty_setattr(tty_t *t, const struct termios *in, int action);

/* Device-facing edges (T1).  tty_set_output() installs the byte sink,
 * tty_input() feeds raw bytes from the console/input path and tty_drain()
 * pushes pending output to the sink. */
void tty_set_output(tty_t *t, tty_write_fn fn, void *ctx);
int tty_input(tty_t *t, const void *buf, size_t n);
int tty_drain(tty_t *t);

/* Line discipline configuration (T2). */
void tty_set_clock(tty_t *t, tty_clock_fn fn, void *ctx);
void tty_set_signal(tty_t *t, tty_signal_fn fn, void *ctx);
void tty_set_nonblock(tty_t *t, int on);
/* Deliver @sig on behalf of the line discipline (no-op until a hook is
 * installed; S3 installs the real one). */
void tty_signal(tty_t *t, int sig);

/* ANSI/VT100 screen model (T3).  tty_write() applies OPOST and feeds the
 * parser; these give consumers read access to the resulting model.
 * tty_destroy() releases the screen matrix allocated by tty_init(). */
const tty_screen_t *tty_get_screen(const tty_t *t);
int tty_get_cell(const tty_t *t, unsigned row, unsigned col, tty_cell_t *out);
void tty_destroy(tty_t *t);

#endif /* MUPIX_LIBTTY_TTY_H */
