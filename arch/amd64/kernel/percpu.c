// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <arch/percpu.h>
#include <arch/io.h>
#include <arch/tls.h>
#include <stddef.h>
#include <string.h>

struct cpu cpus[MAX_CPUS];
static uint32_t online_cpu_count = 1;

void percpu_init(void)
{
    memset(cpus, 0, sizeof(cpus));
    for (uint32_t i = 0; i < MAX_CPUS; i++)
    {
        cpus[i].self = &cpus[i];
        cpus[i].index = i;
        cpus[i].queue_lock = (spinlock_t)SPINLOCK_INIT;
    }
    cpus[0].online = 1;
    online_cpu_count = 1;
    percpu_load_cpu(&cpus[0]);
}

void percpu_load_cpu(struct cpu *c)
{
    wrmsr64(MSR_IA32_GS_BASE, (uint64_t)(uintptr_t)c);
    wrmsr64(MSR_IA32_KERNEL_GS_BASE, 0);
}

uint32_t cpu_count(void)
{
    return online_cpu_count;
}

void percpu_set_count(uint32_t count)
{
    if (count < 1)
        count = 1;
    if (count > MAX_CPUS)
        count = MAX_CPUS;
    online_cpu_count = count;
}

struct cpu *cpu_for_index(uint32_t index)
{
    if (index >= MAX_CPUS)
        return NULL;
    return &cpus[index];
}
