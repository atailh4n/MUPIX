/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _STDINT_H
#define _STDINT_H

/*
 * Exact-width integer types come from the compiler, so the same header is
 * correct for every ABI the kernel is built for: ILP32 (i386, -m32) and
 * LP64 (riscv64, -mabi=lp64).  Hard-coding "int" as 32 bits and "long
 * long" as 64 bits is only accidentally right on ILP32; uintptr_t must be
 * pointer-sized or every physical address on riscv64 is truncated.
 */
typedef __INT8_TYPE__ int8_t;
typedef __UINT8_TYPE__ uint8_t;
typedef __INT16_TYPE__ int16_t;
typedef __UINT16_TYPE__ uint16_t;
typedef __INT32_TYPE__ int32_t;
typedef __UINT32_TYPE__ uint32_t;
typedef __INT64_TYPE__ int64_t;
typedef __UINT64_TYPE__ uint64_t;

typedef __INTPTR_TYPE__ intptr_t;
typedef __UINTPTR_TYPE__ uintptr_t;

#endif
