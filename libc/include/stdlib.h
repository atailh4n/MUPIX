#ifndef _STDLIB_H
#define _STDLIB_H

#include "stdint.h"
#include <stddef.h>

void itoa(int n, char *s);

void *malloc(size_t size);
void free(void *ptr);

uint32_t syscall(uint32_t num, uint32_t a, uint32_t b, uint32_t c);

int fork();
void exit(int status);
int execve(const char *path, char *const argv[], char *const envp[]);
int getpid();
void yield();
void print(const char *str);

#endif
