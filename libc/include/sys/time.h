/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _SYS_TIME_H
#define _SYS_TIME_H

/*
 * gettimeofday(2) is declared with the other clock calls in <time.h>.
 * This header exists so programs that follow the traditional
 * <sys/time.h> include keep compiling; the timeval layout is the same
 * 16-byte int64 pair on both architectures.
 */

#include <time.h>

#endif /* _SYS_TIME_H */
