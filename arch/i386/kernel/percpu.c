// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/percpu.h>
#include <string.h>

/**
 * Per-CPU descriptors (see arch/percpu.h).
 *
 * The array lives in the kernel image (.bss), which is mapped by every
 * address space, so an AP can reach its descriptor as soon as it runs in
 * the higher half.
 */

struct cpu cpus[MAX_CPUS];

static uint32_t online_count = 1;

void percpu_init(void)
{
    memset(cpus, 0, sizeof(cpus));

    for (uint32_t i = 0; i < MAX_CPUS; i++)
    {
        cpus[i].self = &cpus[i];
        cpus[i].index = i;
    }

    /* The BSP is already running. */
    cpus[0].online = 1;
    online_count = 1;
}

uint32_t cpu_count(void)
{
    return online_count;
}

void percpu_set_count(uint32_t count)
{
    if (count == 0)
        count = 1;
    if (count > MAX_CPUS)
        count = MAX_CPUS;
    online_count = count;
}

struct cpu *cpu_for_index(uint32_t index)
{
    return (index < MAX_CPUS) ? &cpus[index] : 0;
}
