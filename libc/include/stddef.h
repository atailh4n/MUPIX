#ifndef _STDDEF_H
#define _STDDEF_H

#define NULL ((void*)0)

/*
 * Compiler-provided types: size_t/ptrdiff_t must match the target's data
 * model (32-bit on i386, 64-bit on riscv64) or pointer arithmetic and
 * every allocation size silently truncate on LP64.
 */
typedef __SIZE_TYPE__ size_t;
typedef __PTRDIFF_TYPE__ ptrdiff_t;
typedef __WCHAR_TYPE__ wchar_t;

#endif
