#include <arch/percpu.h>
#include <string.h>

/*
 * Per-CPU descriptors (see arch/percpu.h).
 *
 * Only the boot hart runs in this bring-up: it is mapped to CPU index 0 so
 * the generic round-robin scheduler's pick_cpu() (which indexes 0..n-1)
 * agrees with this_cpu().  Secondary harts stay parked in head.S.
 */

struct cpu cpus[MAX_CPUS];

static uint32_t online_count = 1;

void percpu_init(uint32_t boot_hartid)
{
    memset(cpus, 0, sizeof(cpus));

    for (uint32_t i = 0; i < MAX_CPUS; i++)
        cpus[i].index = i;

    cpus[0].hartid = boot_hartid;
    cpus[0].online = 1;
    online_count = 1;

    /* tp is kernel-owned in S-mode: use it as the per-CPU pointer. */
    asm volatile("mv tp, %0" : : "r"(&cpus[0]) : "memory");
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
