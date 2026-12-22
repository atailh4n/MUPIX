// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/* Exercise the actual amd64 stub with valid host addresses. Page-fault
 * recovery requires the kernel exception table. */
#include <arch/user.h>
#include <assert.h>
#include <string.h>

int main(void)
{
    char dst[] = "XXXXX";
    assert(arch_strncpy_from_user_raw(dst, "xyz", 0) == -2);
    assert(!memcmp(dst, "XXXXX", 5));
    assert(arch_strncpy_from_user_raw(dst, "xyz", 1) == -2);
    assert(!memcmp(dst, "\0XXXX", 5));
    assert(arch_strncpy_from_user_raw(dst, "xyz", 4) == 4);
    assert(!memcmp(dst, "xyz\0X", 5));
    assert(arch_strncpy_from_user_raw(dst, "abcde", 4) == -2);
    assert(!memcmp(dst, "abc\0X", 5));
    assert(arch_strncpy_from_user_raw(dst, "j\0k", 4) == 2);
    assert(!memcmp(dst, "j\0c\0X", 5));
    return 0;
}
