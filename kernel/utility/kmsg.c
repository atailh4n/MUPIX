// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include "kernel/kmsg.h"
#include <arch/spinlock.h>
#include <string.h>

#define KMSG_CAPACITY 8192

typedef struct { char c; uint8_t color; } kmsg_entry_t;

static kmsg_entry_t ring[KMSG_CAPACITY];
static size_t kmsg_head = 0;
static size_t kmsg_used_count = 0;
static size_t kmsg_tail = 0;
static spinlock_t kmsg_lock;

/* Caller holds kmsg_lock. */
static void kmsg_push(char c, uint8_t color)
{
    ring[kmsg_head].c = c;
    ring[kmsg_head].color = color;
    kmsg_head = (kmsg_head + 1) % KMSG_CAPACITY;
    if (kmsg_used_count < KMSG_CAPACITY)
        kmsg_used_count++;
    else
        kmsg_tail = (kmsg_tail + 1) % KMSG_CAPACITY;
}

void kmsg_init(void)
{
    kmsg_head = 0;
    kmsg_used_count = 0;
    kmsg_tail = 0;
    memset(ring, 0, sizeof(ring));
}

void kmsg_emit_char(char c, uint8_t color)
{
    uint32_t flags;
    spin_lock_irqsave(&kmsg_lock, &flags);
    kmsg_push(c, color);
    spin_unlock_irqrestore(&kmsg_lock, flags);
}

void kmsg_emit(const char *s, uint8_t color)
{
    if (!s)
        return;

    uint32_t flags;
    spin_lock_irqsave(&kmsg_lock, &flags);
    for (size_t i = 0; s[i] != '\0'; i++)
        kmsg_push(s[i], color);
    spin_unlock_irqrestore(&kmsg_lock, flags);
}

size_t kmsg_read(char *out, size_t cap, uint8_t *colors)
{
    if (!out || cap == 0)
        return 0;

    uint32_t flags;
    spin_lock_irqsave(&kmsg_lock, &flags);

    size_t n = kmsg_used_count < cap ? kmsg_used_count : cap;
    size_t idx = kmsg_tail;
    for (size_t i = 0; i < n; i++)
    {
        out[i] = ring[idx].c;
        if (colors)
            colors[i] = ring[idx].color;
        idx = (idx + 1) % KMSG_CAPACITY;
    }
    if (n < cap)
        out[n] = '\0';

    spin_unlock_irqrestore(&kmsg_lock, flags);
    return n;
}

size_t kmsg_used(void)
{
    uint32_t flags;
    spin_lock_irqsave(&kmsg_lock, &flags);
    const size_t n = kmsg_used_count;
    spin_unlock_irqrestore(&kmsg_lock, flags);
    return n;
}
