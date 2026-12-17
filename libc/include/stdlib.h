/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _STDLIB_H
#define _STDLIB_H

#include "stdint.h"
#include <stddef.h>

void itoa(int n, char *s);

void *malloc(size_t size);
void free(void *ptr);

/*
 * Raw syscall wrapper.  Arguments are machine words: uintptr_t keeps
 * pointer arguments intact on LP64 while staying 32-bit on i386.
 *
 * The kernel returns a negative errno on failure; this wrapper applies
 * the standard translation: it returns -1 and stores the positive error
 * number in errno.  Success values are returned unchanged.
 */
uintptr_t syscall(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c);

int fork();
void exit(int status);
int execve(const char *path, char *const argv[], char *const envp[]);
int getpid();
void yield();
void print(const char *str);

#endif
