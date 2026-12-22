// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_USER_H
#define ARCH_USER_H

#include <stddef.h>
#include <stdint.h>

uintptr_t arch_user_limit(void);
uintptr_t arch_user_access_begin(void);
void      arch_user_access_end(uintptr_t old);
int       arch_usercopy_raw(void *dest, const void *src, size_t n);
int       arch_strncpy_from_user_raw(char *dest, const char *src, size_t limit);

#endif /* ARCH_USER_H */
