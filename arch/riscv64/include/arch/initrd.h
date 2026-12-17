/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_RISCV64_INITRD_H
#define ARCH_RISCV64_INITRD_H

/*
 * The embedded MUPIXFS initrd.
 *
 * The Makefile packs a MUPIXFS image from the data files under
 * build/riscv64/initrd/ and embeds its bytes as a const array in
 * .rodata.embedded_initrd, which the linker script folds into .rodata (a
 * read-only, higher-half kernel mapping).  embedded_initrd is therefore a
 * kernel virtual address, which is what mupixfs_init() requires: the
 * filesystem stores pointers into the image and the VFS adapter reads
 * them directly.
 */
extern const unsigned char embedded_initrd[];
extern const unsigned int embedded_initrd_len;

#endif /* ARCH_RISCV64_INITRD_H */
