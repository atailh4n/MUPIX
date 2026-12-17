/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _SYS_UTSNAME_H
#define _SYS_UTSNAME_H

/*
 * uname(2) result (MUPIX syscall 54; see sdk/ABI.md).
 *
 * Six NUL-terminated fields of _UTSNAME_LENGTH bytes each, in this order.
 * The layout mirrors kernel/include/kernel/utsname.h exactly (the kernel
 * fills it); it is the layout every Linux libc expects.
 */

#define _UTSNAME_LENGTH 65

struct utsname
{
    char sysname[_UTSNAME_LENGTH];
    char nodename[_UTSNAME_LENGTH];
    char release[_UTSNAME_LENGTH];
    char version[_UTSNAME_LENGTH];
    char machine[_UTSNAME_LENGTH];
    char domainname[_UTSNAME_LENGTH];
};

/* Returns 0 on success, -1 with errno set on a bad buffer. */
int uname(struct utsname *buf);

#endif /* _SYS_UTSNAME_H */
