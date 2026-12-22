// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_RISCV64_INITRD_H
#define ARCH_RISCV64_INITRD_H

/* Optional read-only fallback, delimited by the linker even when empty. */
extern const unsigned char __initrd_start[];
extern const unsigned char __initrd_end[];

#endif
