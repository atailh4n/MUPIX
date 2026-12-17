/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_VERSION_H
#define KERNEL_VERSION_H

/*
 * The one place the kernel's version and codename live.
 *
 * This is the KERNEL version, independent of the ABI version (sdk/VERSION,
 * which tracks the user-visible interface) - uname and the boot banner use
 * these, the ABI number is only for the SDK contract.
 *
 * Codenames follow a mineral theme (cf. Zircon).  Bump the version here and
 * nowhere else.
 */

#define MUPIX_VERSION_MAJOR 0
#define MUPIX_VERSION_MINOR 6
#define MUPIX_VERSION_PATCH 0

#define MUPIX_STRINGIFY_(x) #x
#define MUPIX_STRINGIFY(x) MUPIX_STRINGIFY_(x)

#define MUPIX_VERSION_STRING              \
    MUPIX_STRINGIFY(MUPIX_VERSION_MAJOR) "." \
    MUPIX_STRINGIFY(MUPIX_VERSION_MINOR) "." \
    MUPIX_STRINGIFY(MUPIX_VERSION_PATCH)

/* The release codename. */
#define MUPIX_CODENAME "Beryl"

/* "0.6.0 \"Beryl\"" - the form shown to the user. */
#define MUPIX_VERSION_FULL MUPIX_VERSION_STRING " \"" MUPIX_CODENAME "\""

#endif /* KERNEL_VERSION_H */
