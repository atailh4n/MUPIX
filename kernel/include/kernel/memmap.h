/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_MEMMAP_H
#define KERNEL_MEMMAP_H

#include <stddef.h>
#include <stdint.h>

/*
 * One physical range, half-open [start, end), used to normalize the boot
 * memory map before it is logged and handed to the PMM.
 */
typedef struct memmap_range
{
    uint64_t start;
    uint64_t end;
} memmap_range_t;

/*
 * memmap_range_merge - Sort and coalesce ranges in place
 *
 * Drops empty ranges (end <= start), sorts the rest by start (then end)
 * and merges every range that overlaps or touches the previous one, so
 * the result is the minimal set of ranges describing the same union.
 * Adjacent ranges ([a, b) followed by [b, c)) merge into [a, c).
 *
 * Returns the new count; the first @count entries of @ranges hold the
 * result in ascending order.
 */
size_t memmap_range_merge(memmap_range_t *ranges, size_t count);

#endif /* KERNEL_MEMMAP_H */
