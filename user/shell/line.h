// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/shell/line.h - line editor with kill ring, history browsing and
 * TAB completion (plan 00 H2/H4/H5/H8).
 *
 * The editor is split into a core and a thin interactive wrapper:
 *
 *   sh_line_init/set_io/reset   set the buffer, the prompt and the input
 *                               and output callbacks
 *   sh_line_feed               consume one input byte; the H4 key table
 *                               turns it into an editing command
 *   sh_line_run                loop over the input callback until a line is
 *                               accepted, cancelled or EOF
 *   sh_line_read               wire the core to fd 0/1, query the window
 *                               size (TIOCGWINSZ) and redraw on SIGWINCH
 *
 * sh_line_feed is the host-test entry: tests feed scripted key sequences
 * and inspect the buffer, the cursor and the captured output.
 *
 * History storage is history.c's (H1-H3).  The editor only reads it
 * (history_get/history_count) for Up/Down; loading, adding and saving a
 * line belong to the shell (H3).
 */
#ifndef SH_LINE_H
#define SH_LINE_H

/* Kill ring.  Consecutive kill commands merge into one entry (Ctrl-K,
 * Ctrl-U, Ctrl-W); Ctrl-Y yanks the newest entry. */
#define SH_LINE_KILL_SLOTS 4
#define SH_LINE_KILL_MAX   1024

/* Saved copy of the line being edited while browsing history.  Matches
 * the history module's per-entry limit (HIST_LEN). */
#define SH_LINE_SAVED_MAX 1024

/* Input callback sentinels, besides a plain 0..255 byte. */
#define SH_LINE_IN_EOF  (-1) /* the input is closed */
#define SH_LINE_IN_INTR (-2) /* read(2) was interrupted by a signal */

/* sh_line_run() results besides an accepted line length (>= 0). */
#define SH_LINE_RUN_EOF  (-1)
#define SH_LINE_RUN_INTR (-2)

typedef int (*sh_line_input_fn)(void *ctx);
typedef void (*sh_line_output_fn)(void *ctx, const char *s, int n);
/* Ctrl-Z sink: forward SIGTSTP to the foreground job (H4). */
typedef void (*sh_line_stop_fn)(void *ctx);

typedef struct sh_line_kill
{
    char text[SH_LINE_KILL_MAX];
    int len;
} sh_line_kill_t;

typedef struct sh_line
{
    char *buf; /* caller's edit buffer, cap bytes */
    int cap;
    int len;
    int cursor;

    const char *prompt;
    int prompt_len;

    unsigned rows;
    unsigned cols;

    int cur_row; /* cursor position relative to the prompt's first cell */
    int cur_col;
    int drawn;

    int hist_pos; /* -1 = not browsing history */
    char saved[SH_LINE_SAVED_MAX];
    int saved_len;

    sh_line_kill_t kill[SH_LINE_KILL_SLOTS];
    int kill_head;
    int kill_count;
    int last_kill;

    /* Incomplete ESC sequence from the key decoder. */
    int dec_state;
    int dec_len;
    unsigned char dec_seq[8];

    sh_line_input_fn in;
    sh_line_output_fn out;
    sh_line_stop_fn stop;
    void *io_ctx;
} sh_line_t;

/* Prepare @ln for editing into @buf (cap bytes) with @prompt.  Sizes
 * default to 24x80 until sh_line_set_winsize() says otherwise. */
int sh_line_init(sh_line_t *ln, char *buf, int cap, const char *prompt);

/* Install the byte input and output callbacks (both required before
 * sh_line_run) and the optional Ctrl-Z sink. */
void sh_line_set_io(sh_line_t *ln, sh_line_input_fn in,
                    sh_line_output_fn out, void *ctx);
void sh_line_set_stop(sh_line_t *ln, sh_line_stop_fn stop);

/* Change the window size.  When the line is already on screen it is
 * erased and redrawn for the new width; before the first draw only the
 * stored size changes.  Zero rows or columns fall back to 24x80. */
void sh_line_set_winsize(sh_line_t *ln, unsigned rows, unsigned cols);

/* Forget the edited line, the history position and the pending escape
 * sequence.  The kill ring survives, like a shell's. */
void sh_line_reset(sh_line_t *ln);

/*
 * Consume one input byte.  Returns one of:
 *   1  the line was accepted (Enter)
 *   2  Ctrl-D on an empty line (end of input)
 *   3  Ctrl-C: the line was cancelled
 *   4  Ctrl-Z: the caller should forward the stop signal
 *   5  the input callback reported an interruption (EINTR)
 *   0  keep going
 * The buffer is always NUL terminated.
 */
enum
{
    SH_LINE_MORE = 0,
    SH_LINE_ACCEPT = 1,
    SH_LINE_EOF = 2,
    SH_LINE_CANCELLED = 3,
    SH_LINE_STOP = 4,
    SH_LINE_INTERRUPTED = 5,
};

/* Consume one input byte (see the status list above). */
int sh_line_feed(sh_line_t *ln, int byte);

/* Redraw the line at the current window size. */
void sh_line_redraw(sh_line_t *ln);

/*
 * Read until a line is accepted.  Returns the line length, SH_LINE_RUN_EOF
 * on Ctrl-D at an empty line, or SH_LINE_RUN_INTR when the input callback
 * was interrupted by a signal (the caller may resize and call it again).
 */
int sh_line_run(sh_line_t *ln);

/*
 * Interactive shell entry point.  Reads fd 0, draws on fd 1 and keeps the
 * H4 key table available: Left/Right/Up/Down, Home/End, Delete, Backspace,
 * Ctrl-A/E/B/F/K/U/W/L/D/T/Y, Ctrl-C (cancel the line) and Ctrl-Z
 * (forwarded to the foreground job).  TAB still completes against the
 * builtins and PATH (cursor at the end of the line only).
 *
 * @cancel is the shell's interrupt flag: when read(2) was interrupted and
 * the flag is set (SIGINT/SIGCONT), the line is abandoned and
 * SH_LINE_RUN_INTR is returned instead of retrying; the caller prints a
 * fresh prompt.  It may be NULL.
 *
 * Returns the line length, -1 on Ctrl-D at an empty line, or 0 after a
 * cancelled line (the editor already printed "^C" and a newline, so the
 * caller just prompts again).
 */
int sh_line_read(char *buf, int cap, const char *prompt, const char *path,
                 volatile int *cancel);

#endif /* SH_LINE_H */
