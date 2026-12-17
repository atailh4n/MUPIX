/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/shell/line.h - line editor with TAB completion.
 */
#ifndef SH_LINE_H
#define SH_LINE_H

/*
 * Read one line into buf (bounded by cap, NUL-terminated).
 *
 * Handles Enter, backspace (0x08/0x7F), Ctrl-U, Ctrl-D (EOF on an empty
 * line), printable characters with echo, and the arrow keys:
 * Up/Down browse a 16-entry command history, Left/Right move the
 * insertion cursor (editing happens at the cursor).  TAB completes the
 * first word against the builtins and the executables in `path`
 * (colon-separated), and any other word against the directory part of
 * the prefix; it is only accepted with the cursor at the end of the line.
 *
 * Returns the line length, or -1 on Ctrl-D at an empty line.
 */
int sh_line_read(char *buf, int cap, const char *prompt, const char *path);

#endif /* SH_LINE_H */
