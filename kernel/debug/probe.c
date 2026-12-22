// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * kernel/debug/probe.c - Probe-point registry and event ring.
 *
 * Compiled only when CONFIG_PROBES is on (the debug profile).  The registry
 * is intentionally small: a fixed table of named points, one enabled flag
 * and one hit counter each, plus a bounded ring of recent events.  Nothing
 * here is on the normal kernel's fast path: without CONFIG_PROBES the
 * probe_emit() call sites are empty inline functions (kernel/probe.h).
 */
#include <kernel/probe.h>

#include <kernel/time.h>

#include <arch/percpu.h>
#include <arch/spinlock.h>

#define PROBE_RING_CAP 256

typedef struct
{
    const char      *name;
    volatile uint32_t enabled;
    volatile uint64_t count;
} probe_entry_t;

static probe_entry_t probe_table[PROBE_COUNT] = {
    [PROBE_KMALLOC_BAD_FREE] = { .name = "kmalloc_bad_free" },
    [PROBE_PAGE_FAULT]      = { .name = "page_fault" },
    [PROBE_SYSCALL_UNKNOWN] = { .name = "syscall_unknown" },
};

static mupix_probe_event_t probe_ring[PROBE_RING_CAP];
static uint32_t probe_head;
static uint32_t probe_tail;
static spinlock_t probe_lock = SPINLOCK_INIT;

void probe_emit(probe_id_t id, uintptr_t arg)
{
    if ((unsigned)id >= (unsigned)PROBE_COUNT)
        return;

    uint32_t flags;
    spin_lock_irqsave(&probe_lock, &flags);

    probe_entry_t *entry = &probe_table[id];
    if (entry->enabled)
    {
        entry->count++;

        const uint32_t next = (probe_head + 1u) % PROBE_RING_CAP;
        if (next != probe_tail)
        {
            probe_ring[probe_head].id = (uint32_t)id;
            probe_ring[probe_head].cpu = this_cpu()->index;
            probe_ring[probe_head].arg = (uint64_t)arg;
            probe_ring[probe_head].timestamp_ns = time_monotonic_ns();
            probe_head = next;
        }
    }

    spin_unlock_irqrestore(&probe_lock, flags);
}

size_t probe_info(mupix_probe_info_t *out, size_t max)
{
    if (!out)
        return 0;

    size_t n = 0;
    uint32_t flags;
    spin_lock_irqsave(&probe_lock, &flags);
    for (size_t i = 0; i < (size_t)PROBE_COUNT && n < max; i++)
    {
        out[n].id = (uint32_t)i;
        out[n].enabled = probe_table[i].enabled;
        out[n].count = probe_table[i].count;
        for (size_t c = 0; c < MUPIX_PROBE_NAME_MAX; c++)
        {
            out[n].name[c] = probe_table[i].name[c];
            if (probe_table[i].name[c] == '\0')
                break;
        }
        out[n].name[MUPIX_PROBE_NAME_MAX - 1] = '\0';
        n++;
    }
    spin_unlock_irqrestore(&probe_lock, flags);
    return n;
}

size_t probe_read(mupix_probe_event_t *out, size_t max)
{
    if (!out)
        return 0;

    size_t n = 0;
    uint32_t flags;
    spin_lock_irqsave(&probe_lock, &flags);
    while (probe_tail != probe_head && n < max)
    {
        out[n++] = probe_ring[probe_tail];
        probe_tail = (probe_tail + 1u) % PROBE_RING_CAP;
    }
    spin_unlock_irqrestore(&probe_lock, flags);
    return n;
}

int probe_set(uint32_t id, int enabled)
{
    if (id >= (uint32_t)PROBE_COUNT || (enabled != 0 && enabled != 1))
        return -1;

    uint32_t flags;
    spin_lock_irqsave(&probe_lock, &flags);
    probe_table[id].enabled = (uint32_t)enabled;
    spin_unlock_irqrestore(&probe_lock, flags);
    return 0;
}

int probe_clear(void)
{
    uint32_t flags;
    spin_lock_irqsave(&probe_lock, &flags);
    for (size_t i = 0; i < (size_t)PROBE_COUNT; i++)
        probe_table[i].count = 0;
    probe_head = 0;
    probe_tail = 0;
    spin_unlock_irqrestore(&probe_lock, flags);
    return 0;
}
