// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/percpu.h>
#include <string.h>

/*
 * Per-CPU descriptors (see arch/percpu.h).
 *
 * The array lives in .bss, shared by every address space through the
 * kernel-half mapping, so any hart reaches it once it runs in the higher
 * half.  Indices are assigned during boot, before any AP starts; after
 * that they are read-only and the mapping tables need no lock.
 */

struct cpu cpus[MAX_CPUS];

/* Loadable by the per-hart trap entry stubs (trap_entry.S). */
struct cpu *const cpu_by_index[MAX_CPUS] = {
    &cpus[0], &cpus[1], &cpus[2], &cpus[3],
    &cpus[4], &cpus[5], &cpus[6], &cpus[7],
};

/* hartid -> CPU index, -1 when the hart is absent or disabled. */
static int32_t hart_to_cpu[MAX_HARTS];

static uint32_t online_count = 1;

void percpu_init(void)
{
    memset(cpus, 0, sizeof(cpus));

    for (uint32_t i = 0; i < MAX_CPUS; i++)
        cpus[i].index = i;

    for (uint32_t i = 0; i < MAX_HARTS; i++)
        hart_to_cpu[i] = -1;

    online_count = 1;
}

void percpu_boot_hart(uint64_t hartid)
{
    cpus[0].hartid = (uint32_t)hartid;
    cpus[0].online = 1;

    if (hartid < MAX_HARTS)
        hart_to_cpu[hartid] = 0;

    /* tp is kernel-owned in S-mode: use it as the per-CPU pointer. */
    asm volatile("mv tp, %0" : : "r"(&cpus[0]) : "memory");
}

int percpu_map_hart(uint64_t hartid, uint32_t index)
{
    if (index == 0 || index >= MAX_CPUS || hartid >= MAX_HARTS)
        return -1;
    if (hart_to_cpu[hartid] >= 0)
        return -1;

    hart_to_cpu[hartid] = (int32_t)index;
    cpus[index].hartid = (uint32_t)hartid;
    return 0;
}

struct cpu *cpu_for_hartid(uint64_t hartid)
{
    if (hartid >= MAX_HARTS || hart_to_cpu[hartid] < 0)
        return 0;
    return &cpus[hart_to_cpu[hartid]];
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
