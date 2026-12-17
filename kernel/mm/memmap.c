// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/memmap.h>

/*
 * Boot memory-map normalization (see kernel/memmap.h).
 *
 * The firmware, the boot stub and the kernel each describe pieces of
 * reserved (and usable) physical memory, and the pieces overlap: OpenSBI
 * is covered by both /reserved-memory and the conservative span below the
 * kernel image, page tables touch the image end, the DTB sits next to the
 * page-table arena.  The PMM handles overlapping reservations correctly,
 * but the boot log is unreadable and the list can exhaust its fixed
 * capacity, so the lists are normalized first.
 *
 * A tiny insertion sort is enough: a boot map has a few dozen entries at
 * most (PMM_MAX_REGIONS / PMM_MAX_RESERVED), and this runs once at boot.
 * No libc, no allocation: it works in place.
 */

size_t memmap_range_merge(memmap_range_t *ranges, size_t count)
{
    size_t n = 0;

    if (ranges == NULL)
        return 0;

    /* Drop empty (and inverted) ranges while compacting. */
    for (size_t i = 0; i < count; i++)
    {
        if (ranges[i].end > ranges[i].start)
            ranges[n++] = ranges[i];
    }

    /* Insertion sort by start, then end, so equal starts are stable. */
    for (size_t i = 1; i < n; i++)
    {
        const memmap_range_t key = ranges[i];
        size_t j = i;

        while (j > 0 && (ranges[j - 1].start > key.start ||
                        (ranges[j - 1].start == key.start &&
                         ranges[j - 1].end > key.end)))
        {
            ranges[j] = ranges[j - 1];
            j--;
        }
        ranges[j] = key;
    }

    /* Coalesce overlaps and adjacent ranges into the minimal set. */
    size_t out = 0;
    for (size_t i = 0; i < n; i++)
    {
        if (out > 0 && ranges[i].start <= ranges[out - 1].end)
        {
            if (ranges[i].end > ranges[out - 1].end)
                ranges[out - 1].end = ranges[i].end;
        }
        else
        {
            ranges[out++] = ranges[i];
        }
    }

    return out;
}
