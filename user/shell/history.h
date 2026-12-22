// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/shell/history.h - persistent command history and "!" expansion.
 *
 * The history is a bounded ring of command lines in memory backed by a
 * plain text file, one command per line.  See history.c for the file
 * format and the concurrency rules (plan 00 H1-H3).
 */
#ifndef SH_HISTORY_H
#define SH_HISTORY_H

/* Limits (plan 00 H2). */
#define HISTSIZE      256                    /* entries kept in memory */
#define HISTFILESIZE  1024                   /* entries read from the file end */
#define HIST_LEN      1024                   /* bytes per entry, NUL included */
#define HIST_FILE_MAX (1024 * 1024)          /* rotate past this many bytes */

/*
 * Build the default history path "$HOME/.mupix_history", or
 * "/.mupix_history" when @home is NULL or empty.  Returns 0, or -1 when
 * @cap is too small.
 */
int history_path(char *buf, int cap, const char *home);

/*
 * Load @path into memory: the last HISTFILESIZE records of the file are
 * read and the last HISTSIZE of them stay in the ring.  A missing file
 * is not an error (the path is still remembered for history_save).
 * @path == NULL means memory-only history.  Returns 0, or -1 when the
 * file exists but cannot be read.
 */
int history_load(const char *path);

/*
 * Add one command line to the in-memory history.  Empty lines and a
 * repeat of the previous entry are ignored; lines longer than HIST_LEN
 * - 1 bytes are truncated.  Returns 1 when added, 0 when ignored.
 */
int history_add(const char *line);

/* Entry @back steps into the past (0 = most recent), or NULL. */
const char *history_get(int back);

/* Number of entries currently in memory. */
int history_count(void);

/*
 * Append the entries added since the last save to the history file,
 * one line per record and one O_APPEND write per record.  The file is
 * rotated to "<path>.1" once it grows past HIST_FILE_MAX.  Returns 0
 * (also when there is no file) or -1 on I/O error.
 */
int history_save(void);

/*
 * Expand ! references in @line into @out (@cap bytes, NUL terminated).
 * Supported forms: !! !n !-n !prefix !?substring? !$ !* !^.
 * Single quotes and backslash suppress expansion, double quotes do not,
 * and "! " stays literal.  Returns 0 on success and sets *changed to 1
 * when at least one reference expanded, or -1 when a reference names no
 * event, a word designator has no word, or the result does not fit.
 * After -1 the caller must execute nothing.
 */
int history_expand(const char *line, char *out, int cap, int *changed);

/* Forget the in-memory entries, the file path and pending saves. */
void history_clear(void);

#endif /* SH_HISTORY_H */
