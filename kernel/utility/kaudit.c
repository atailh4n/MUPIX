// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/audit.h>
#include <kernel/klog.h>

#include <stdarg.h>
#include <stdint.h>

#include <arch/spinlock.h>

#include <kernel/sched.h>
#include <kernel/time.h>

/*
 * Kernel audit records (plan 00 L12).
 *
 * The kernel ring is small (64 KiB) and shared by every CPU, so a process
 * that triggers the same denial in a loop must not be able to push the
 * useful history out.  A fixed table keys on (process, event): the first
 * record of a second is kept, later ones are counted, and the count is
 * reported on the next kept record.  The table is intentionally small and
 * allocation-free; a slot is recycled oldest-window-first.
 */

#define KAUDIT_SLOTS 16
#define KAUDIT_WINDOW_TICKS (1000000000ull / (uint64_t)MUPIX_TICK_NS)

typedef struct kaudit_slot
{
    uint32_t pid;
    uint32_t suppressed;
    uint64_t window_ticks;
    uint16_t event_id;
    uint8_t  used;
} kaudit_slot_t;

static kaudit_slot_t kaudit_slots[KAUDIT_SLOTS];
static spinlock_t kaudit_lock;

/* Returns 1 when the record may be kept; *suppressed gets the count of
 * records dropped since the previous kept one. */
static int kaudit_admit(uint32_t pid, uint16_t event_id, uint64_t now,
                        uint32_t *suppressed)
{
    kaudit_slot_t *free_slot = 0;
    kaudit_slot_t *recycle = 0;
    kaudit_slot_t *e = 0;
    uint32_t flags;

    *suppressed = 0;

    spin_lock_irqsave(&kaudit_lock, &flags);
    for (int i = 0; i < KAUDIT_SLOTS; i++)
    {
        kaudit_slot_t *slot = &kaudit_slots[i];

        if (slot->used && slot->pid == pid && slot->event_id == event_id)
        {
            e = slot;
            break;
        }
        if (!slot->used && !free_slot)
            free_slot = slot;
        if (slot->used && (!recycle || slot->window_ticks < recycle->window_ticks))
            recycle = slot;
    }

    if (!e)
    {
        e = free_slot ? free_slot : recycle;
        if (e)
        {
            e->used = 1;
            e->pid = pid;
            e->event_id = event_id;
            e->window_ticks = now;
            e->suppressed = 0;
        }
    }
    else if (now >= e->window_ticks &&
             now - e->window_ticks >= KAUDIT_WINDOW_TICKS)
    {
        e->window_ticks = now;
        *suppressed = e->suppressed;
        e->suppressed = 0;
    }
    else
    {
        e->suppressed++;
        e = 0; /* rate limited */
    }
    spin_unlock_irqrestore(&kaudit_lock, flags);
    return e != 0;
}

void klog_audit(uint16_t event_id, int32_t error, const char *component,
                const char *fmt, ...)
{
    char msg[KLOG_FORMAT_MAX];
    va_list ap;
    size_t len;
    uint32_t suppressed = 0;

    if (log_event_is_audit(event_id))
    {
        const sched_task_t *cur = sched_get_current();
        const uint32_t pid = (cur && cur->proc) ? cur->proc->pid : 0;

        if (!kaudit_admit(pid, event_id, sched_get_ticks(), &suppressed))
            return;
    }

    va_start(ap, fmt);
    len = klog_formatv(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    if (suppressed)
    {
        const size_t at = len < sizeof(msg) ? len : sizeof(msg) - 1;
        len += klog_format(msg + at, sizeof(msg) - at, " (suppressed %u)",
                           suppressed);
    }

    klog_emit(log_event_severity(event_id, error), event_id, error, component,
              "%s", msg);
}
