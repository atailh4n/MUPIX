// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_HEAP_HOST_H
#define MUPIX_HEAP_HOST_H

extern void *test_brk(void *addr);
extern unsigned int test_sleep(unsigned int seconds);

#define brk     test_brk
#define sleep   test_sleep
#define malloc  mupix_malloc
#define free    mupix_free
#define calloc  mupix_calloc
#define realloc mupix_realloc

#endif
