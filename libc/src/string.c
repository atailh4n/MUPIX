// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>
#include <string.h>

void *memcpy(void *dest, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dest;
    const unsigned char *s = (const unsigned char *)src;
    const size_t w = sizeof(uintptr_t);

    /*
     * Fast path: when source and destination share alignment modulo machine
     * word width, copy leading bytes to word boundary then copy word-by-word.
     */
    if (n >= w && (((uintptr_t)d ^ (uintptr_t)s) & (w - 1)) == 0)
    {
        while (((uintptr_t)d & (w - 1)) != 0)
        {
            *d++ = *s++;
            n--;
        }
        uintptr_t *dw = (uintptr_t *)d;
        const uintptr_t *sw = (const uintptr_t *)s;
        while (n >= w)
        {
            *dw++ = *sw++;
            n -= w;
        }
        d = (unsigned char *)dw;
        s = (const unsigned char *)sw;
    }

    while (n--)
        *d++ = *s++;

    return dest;
}

int memcmp(const void *s1, const void *s2, size_t n)
{
    const unsigned char *a = (const unsigned char *)s1;
    const unsigned char *b = (const unsigned char *)s2;

    for (size_t i = 0; i < n; i++)
    {
        if (a[i] != b[i])
            return a[i] - b[i];
    }

    return 0;
}

void *memset(void *s, const int c, size_t n)
{
    unsigned char *p = (unsigned char *)s;
    const unsigned char byte = (unsigned char)c;
    const size_t w = sizeof(uintptr_t);

    if (n >= w)
    {
        while (((uintptr_t)p & (w - 1)) != 0)
        {
            *p++ = byte;
            n--;
        }

        uintptr_t word = byte;
        word |= word << 8;
        word |= word << 16;
#if __SIZEOF_POINTER__ == 8
        word |= word << 32;
#endif
        uintptr_t *pw = (uintptr_t *)p;
        while (n >= w)
        {
            *pw++ = word;
            n -= w;
        }
        p = (unsigned char *)pw;
    }

    while (n--)
        *p++ = byte;

    return s;
}

void* memset_explicit(void *s, int c, size_t n) {
    volatile char *p = (volatile char *)s;
    size_t i = n;
    
    while (i-- > 0) {
        *p++ = (char)c;
    }

    __asm__ volatile("" : : "g"(s) : "memory");
    
    return s;
}

size_t strlen(const char *s)
{
    size_t len = 0;
    while (s[len])
    {
        len++;
    }
    return len;
}

char *strcpy(char *dest, const char *src)
{
    char *d = dest;
    while ((*d++ = *src++))
        ;
    return dest;
}

int strcmp(const char *s1, const char *s2)
{
    while (*s1 && (*s1 == *s2))
    {
        s1++;
        s2++;
    }
    return *(unsigned char *)s1 - *(unsigned char *)s2;
}
