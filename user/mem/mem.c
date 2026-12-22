// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/mem/mem.c - physical memory accounting.
 *
 * Reads the SYS_MEM information class (libc/include/query.h) and prints it
 * to fd 1, so the output shows on the GPU/display terminal exactly like on
 * the serial console.  The kernel used to print this itself through the
 * retired SYS_MEMINFO; formatting is userland policy now.
 */
#include <query.h>
#include <stdio.h>

/*
 * Divide by the page size without a 64-bit division: i386 userspace links no
 * compiler-rt __udivdi3, and the page size is a power of two by definition.
 */
static uint64_t frames_of(uint64_t bytes, uint64_t page_size)
{
    while (page_size > 1)
    {
        bytes >>= 1;
        page_size >>= 1;
    }
    return bytes;
}

/* Print the SYS_MEM snapshot to fd 1. */
int main(void)
{
    query_sys_mem_t mem;

    if (sys_query(SYS_QUERY_ALL, QUERY_SYS_MEM, &mem, sizeof(mem)) < 0)
    {
        printf("mem: SYS_MEM query failed\n");
        return 1;
    }

    printf("Memory:\n");
    printf("  total:     %llu bytes\n", (unsigned long long)mem.total_bytes);
    printf("  free:      %llu bytes\n", (unsigned long long)mem.free_bytes);
    printf("  used:      %llu bytes\n", (unsigned long long)mem.used_bytes);
    printf("  unmanaged: %llu bytes\n",
           (unsigned long long)mem.unmanaged_bytes);
    printf("  page size: %llu bytes\n", (unsigned long long)mem.page_size);
    printf("Free frames: %llu\n",
           (unsigned long long)frames_of(mem.free_bytes, mem.page_size));
    return 0;
}
