// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include "kernel/pmm.h"
#include <kernel/panic.h>
#include <string.h>
#include <arch/memlayout.h>
#include <arch/spinlock.h>
#include <kernel/console.h>

/**
 * PMM Implementation - Physical Memory Manager
 *
 * The PMM manages physical memory frames (4KB) with a bitmap. Bits are
 * 1 for "used/reserved" and 0 for "free/allocatable".
 *
 * Bit N describes managed_base + N * PMM_FRAME_SIZE. Use the static
 * bootstrap bitmap to find storage for a larger bitmap in already mapped
 * RAM. Replay all reservations before exposing any of the extra frames.
 *
 * Accounting is honest: total_pages is derived from the highest usable
 * frame and free_frames is counted from the live bitmap, so reserved
 * frames (kernel, Multiboot data, modules, holes) are never reported as
 * available.
 */

/* Optional boot-time consistency check (off by default). */
#ifndef PMM_SELF_CHECK
#define PMM_SELF_CHECK 0
#endif

static phys_addr_t k_start;
static phys_addr_t k_end;
static size_t kernel_size;

static phys_addr_t pool[PMM_POOL_SIZE];
static int pool_index = 0;

/*
 * One lock protects the bitmap, the early frame pool and the statistics.
 * It is a leaf lock: PMM code never calls into another subsystem while
 * holding it.  Boot-time reservations and allocation both take it, so an
 * AP allocating frames while the BSP reserves a range is safe.
 */
static spinlock_t pmm_lock;

/* ---- Bitmap management ---- */
static uint8_t bootstrap_bitmap[PMM_BOOTSTRAP_SIZE];
static uint8_t *bitmap = bootstrap_bitmap;

static size_t bitmap_length = 0;   // size of the bitmap in bytes
static size_t total_pages;         // total frames managed
static size_t free_frame_count;    // O(1) count of clear bits in bitmap

/*
 * Search hint: the frame index where the next scan for a free frame
 * starts.  Allocation advances it; freeing a frame below it pulls it
 * back so freed frames are reused immediately.  It is only a hint (both
 * scans wrap and still cover the whole bitmap), so first-fit correctness
 * does not depend on it.
 */
static size_t alloc_cursor;

/*
 * First managed physical address.  Bit N of the bitmap describes
 * managed_base + N * PMM_FRAME_SIZE, NOT physical address N*4096.  On
 * i386 the lowest usable region starts at 0, so managed_base is 0 and
 * every index is unchanged; on riscv64 RAM starts at 0x80000000 and a
 * bitmap indexed from physical 0 would waste half its capacity (and
 * overflow the static array for a 128 MiB machine).
 */
static phys_addr_t managed_base;

/* Highest managed physical address */
static phys_addr_t max_phys_addr;

/* Usable RAM above DIRECT_MAP_LIMIT that the kernel cannot address. */
static phys_addr_t unmanaged_bytes = 0;

/*
 * Reservation log. Every range that is marked used during init is kept
 * here so the optional self-check can rebuild a reference bitmap.
 *
 * At most one non-usable range and one gap per map entry, plus the
 * trailing gap, kernel, null guard, bitmap and bootloader reservations.
 */
#define PMM_RESERVED_CAPACITY (PMM_MAX_RESERVED + 2 * PMM_MAX_REGIONS + 8)
static pmm_reserved_region_t reserved_list[PMM_RESERVED_CAPACITY];
static size_t reserved_list_count = 0;

/**
 * bitmap_mark_range - Mark every frame touched by [addr, addr+len)
 *
 * @bm must be a bitmap with the same layout as the live one: bit N is
 * managed_base + N * PMM_FRAME_SIZE.  The range is clamped to the
 * managed physical range and the loop stops before writing past
 * bitmap_length, so an entry above max_phys_addr (e.g. the reserved
 * region ending at 4 GiB) is harmless.  A range entirely below
 * managed_base (the null-page guard on riscv64) is a no-op.
 */
static void bitmap_mark_range(uint8_t *bm, const phys_addr_t addr, const size_t len)
{
    if (len == 0)
        return;

    const uint64_t base = (uint64_t)managed_base;
    uint64_t start = (uint64_t)addr;
    uint64_t end = start + (uint64_t)len;            // exclusive
    const uint64_t managed_end = base + (uint64_t)total_pages * PMM_FRAME_SIZE;

    if (end <= base || start >= managed_end)
        return;
    if (start < base)
        start = base;
    if (end > managed_end)
        end = managed_end;

    const size_t start_page = (size_t)((start - base) / PMM_FRAME_SIZE);
    size_t end_page = (size_t)((end - base + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE);
    if (end_page > total_pages)
        end_page = total_pages;

    for (size_t page = start_page; page < end_page; page++)
    {
        const size_t byte_index = page / 8;
        const uint8_t mask = (uint8_t)(1u << (page % 8));
        if (byte_index >= bitmap_length)
            break;
        if (bm == bitmap && (bm[byte_index] & mask) == 0 &&
            free_frame_count > 0)
            free_frame_count--;
        bm[byte_index] |= mask;
    }
}

/**
 * pmm_mark_used - Mark physical memory as allocated
 */
void pmm_mark_used(const phys_addr_t addr, const size_t len)
{
    uint32_t flags;
    spin_lock_irqsave(&pmm_lock, &flags);
    bitmap_mark_range(bitmap, addr, len);
    spin_unlock_irqrestore(&pmm_lock, flags);
}

/**
 * reserve_range - Record and reserve [start, end)
 *
 * All init-time reservations go through here so the self-check sees
 * exactly the same list that was applied to the live bitmap.
 */
static void reserve_range(const phys_addr_t start, const phys_addr_t end)
{
    if (end <= start)
        return;

    if (reserved_list_count >= PMM_RESERVED_CAPACITY)
        panic("PMM: reservation list overflow");

    reserved_list[reserved_list_count].start = start;
    reserved_list[reserved_list_count].end   = end;
    reserved_list_count++;

    pmm_mark_used(start, end - start);
}

/**
 * reserve_gaps - Reserve every address in [0, max_phys) that no mmap
 * entry describes.
 *
 * The Multiboot map is not required to be sorted or non-overlapping, and
 * firmware may omit a range entirely instead of marking it reserved
 * (SeaBIOS removes 0xA0000-0xF0000, and QEMU does not describe the PCI
 * MMIO window). "Absent from the map" therefore means "not allocatable",
 * never "free". This builds the sorted, merged union of every entry
 * (usable and non-usable alike) and reserves the complement.
 *
 * Ends are handled in 64 bits so a region ending at 4 GiB merges
 * correctly; the reservations themselves are clamped to max_phys, which
 * is always a managed address.  The scan starts at managed_base: memory
 * below it is outside the bitmap and must not be marked (on i386
 * managed_base is 0, so the pass is identical to before).
 */
static void reserve_gaps(const boot_mem_region_t *regions, const size_t count,
                         const phys_addr_t max_phys)
{
    pmm_region_t sorted[PMM_MAX_REGIONS];
    size_t sorted_count = 0;

    // Insertion sort by start address.
    for (size_t i = 0; i < count; i++)
    {
        if (regions[i].end <= regions[i].start)
            continue;

        size_t pos = sorted_count;
        while (pos > 0 && sorted[pos - 1].start > regions[i].start)
        {
            sorted[pos] = sorted[pos - 1];
            pos--;
        }
        sorted[pos].start = regions[i].start;
        sorted[pos].end   = regions[i].end;
        sorted_count++;
    }

    uint64_t cursor = (uint64_t)managed_base;
    for (size_t i = 0; i < sorted_count; i++)
    {
        // Compare in 64 bits without copying 64-bit values around: the
        // kernel runs without SSE, and clang lowers 8-byte memory-to-
        // memory copies to movsd. Region ends are 32-bit, so all
        // assignments below are zero-extensions.
        const phys_addr_t region_start = sorted[i].start;
        const phys_addr_t region_end   = sorted[i].end;

        if ((uint64_t)region_start > cursor)
        {
            uint64_t gap_end = (uint64_t)region_start;
            if (gap_end > (uint64_t)max_phys)
                gap_end = (uint64_t)max_phys;
            if (cursor < gap_end)
                reserve_range((phys_addr_t)cursor, (phys_addr_t)gap_end);
        }

        if ((uint64_t)region_end > cursor)
            cursor = (uint64_t)region_end;
        if (cursor >= (uint64_t)max_phys)
            break;
    }

    if (cursor < (uint64_t)max_phys)
        reserve_range((phys_addr_t)cursor, max_phys);
}

#if PMM_SELF_CHECK
/**
 * pmm_self_check - Rebuild a reference bitmap from the reservation log
 * and compare it with the live one. Also verifies that no reserved
 * frame is allocatable. Debug-only; not part of the normal boot.
 */
static void pmm_self_check(void)
{
    static uint8_t small_reference[PMM_BOOTSTRAP_SIZE];
    uint8_t *reference = bitmap == bootstrap_bitmap ? small_reference
                                                     : bitmap + bitmap_length;

    memset(reference, 0, bitmap_length);
    for (size_t i = 0; i < reserved_list_count; i++)
    {
        bitmap_mark_range(reference, reserved_list[i].start,
                          reserved_list[i].end - reserved_list[i].start);
    }

    size_t mismatches = 0;
    for (size_t i = 0; i < bitmap_length; i++)
    {
        uint8_t mask = 0xFF;
        if ((i + 1) * 8 > total_pages)
        {
            const size_t valid = total_pages - i * 8;
            mask = (uint8_t)((1u << valid) - 1);
        }
        if ((bitmap[i] ^ reference[i]) & mask)
            mismatches++;
    }

    if (mismatches)
    {
        console_puts("PMM: self-check bitmap mismatches: ");
        console_put_hex((uintptr_t)mismatches);
        console_putc('\n');
        panic("PMM: boot-time self-check failed");
    }

    for (size_t i = 0; i < reserved_list_count; i++)
    {
        phys_addr_t rstart = reserved_list[i].start;
        uint64_t rend = reserved_list[i].end;
        const uint64_t base = (uint64_t)managed_base;
        const uint64_t managed_end = base + (uint64_t)total_pages * PMM_FRAME_SIZE;

        if (rend <= base || rstart >= managed_end)
            continue;
        if (rstart < base)
            rstart = base;
        if (rend > managed_end)
            rend = managed_end;

        const size_t first_page = (size_t)(((uint64_t)rstart - base) / PMM_FRAME_SIZE);
        const size_t last_page  = (size_t)(((rend - base) + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE);
        for (size_t page = first_page; page < last_page && page < total_pages; page++)
        {
            if (!(bitmap[page / 8] & (uint8_t)(1u << (page % 8))))
                panic("PMM: reserved frame is allocatable");
        }
    }

    console_puts("[OK] PMM self-check\n");
}
#endif

static inline bool bitmap_test(size_t page)
{
    return (bitmap[page >> 3] & (uint8_t)(1u << (page & 7))) != 0;
}

static inline void bitmap_set(size_t page)
{
    bitmap[page >> 3] |= (uint8_t)(1u << (page & 7));
}

static inline void bitmap_clear(size_t page)
{
    bitmap[page >> 3] &= (uint8_t)~(1u << (page & 7));
}

/* Lowest clear bit at or after @from in @bits; 8 when none. */
static size_t lowest_clear_bit(uint8_t bits, unsigned from)
{
    const uint8_t masked =
        (uint8_t)((uint8_t)~bits & (uint8_t)(0xFFu << from));

    for (unsigned bit = from; bit < 8; bit++)
    {
        if (masked & (uint8_t)(1u << bit))
            return bit;
    }
    return 8;
}

/**
 * bitmap_first_free - First free frame index at/after @start, wrapping once.
 *
 * Fully used bytes are skipped as a unit, so the scan cost is proportional
 * to the number of non-empty bytes rather than to every frame.  Returns
 * (size_t)-1 when no frame is free.
 */
static size_t bitmap_first_free(size_t start)
{
    if (total_pages == 0)
        return (size_t)-1;
    if (start >= total_pages)
        start = 0;

    size_t page = start;
    size_t limit = total_pages;

    for (int pass = 0; pass < 2; pass++)
    {
        while (page < limit)
        {
            const size_t byte_index = page >> 3;

            if ((page & 7u) == 0 && bitmap[byte_index] == 0xFFu)
            {
                page = (byte_index + 1) * 8;
                continue;
            }

            const size_t bit =
                lowest_clear_bit(bitmap[byte_index], (unsigned)(page & 7u));
            if (bit < 8)
            {
                const size_t found = byte_index * 8 + bit;
                if (found < limit)
                    return found;
                break;
            }
            page = (byte_index + 1) * 8;
        }

        /* Pass 0 covered [start, total_pages); pass 1 covers [0, start). */
        if (start == 0)
            break;
        page = 0;
        limit = start;
    }

    return (size_t)-1;
}

/**
 * bitmap_alloc_frame - Allocate a single frame from the current bitmap
 *
 * Returns 0 when the bitmap has no free frame.  Physical frame 0 is
 * always reserved (null-pointer guard), so 0 is unambiguously "none".
 */
static phys_addr_t bitmap_alloc_frame(void)
{
    const size_t page = bitmap_first_free(alloc_cursor);
    if (page == (size_t)-1)
        return 0;

    bitmap_set(page);
    if (free_frame_count > 0)
        free_frame_count--;
    alloc_cursor = (page + 1 < total_pages) ? page + 1 : 0;
    return managed_base + (phys_addr_t)page * PMM_FRAME_SIZE;
}

static phys_addr_t metadata_start, metadata_end;

/*
 * Scan all usable regions in @pmm_mmap below @limit for a contiguous span of
 * @frames pages that does not overlap any entry in reserved_list[].  Used by
 * grow_bitmap() when the first 1 GiB bootstrap window is too fragmented or
 * small to hold the dynamic bitmap.
 */
static bool find_free_span_in_regions(const boot_memmap_t *pmm_mmap,
                                      size_t frames, phys_addr_t limit,
                                      phys_addr_t *out_start)
{
    const uint64_t need = (uint64_t)frames * PMM_FRAME_SIZE;
    if (need == 0 || !pmm_mmap || !out_start)
        return false;

    for (size_t i = 0; i < pmm_mmap->region_count; i++)
    {
        const boot_mem_region_t *mr = &pmm_mmap->regions[i];
        if (!mr->usable || mr->end <= mr->start)
            continue;

        uint64_t rstart =
            ((uint64_t)mr->start + PMM_FRAME_SIZE - 1) &
            ~(uint64_t)(PMM_FRAME_SIZE - 1);
        uint64_t rend = (uint64_t)mr->end & ~(uint64_t)(PMM_FRAME_SIZE - 1);
        if (rstart < (uint64_t)managed_base)
            rstart = (uint64_t)managed_base;
        if (rend > (uint64_t)limit)
            rend = (uint64_t)limit;
        if (rend <= rstart || rend - rstart < need)
            continue;

        uint64_t cand = rstart;
        while (cand <= rend - need)
        {
            const uint64_t cand_end = cand + need;
            uint64_t bump = 0;

            for (size_t j = 0; j < reserved_list_count; j++)
            {
                const uint64_t rs = (uint64_t)reserved_list[j].start;
                const uint64_t re = (uint64_t)reserved_list[j].end;
                if (re <= cand || rs >= cand_end)
                    continue;
                uint64_t next = (re + PMM_FRAME_SIZE - 1) &
                                ~(uint64_t)(PMM_FRAME_SIZE - 1);
                if (next <= cand)
                    next = cand + PMM_FRAME_SIZE;
                if (next > bump)
                    bump = next;
            }

            if (bump == 0)
            {
                *out_start = (phys_addr_t)cand;
                return true;
            }
            cand = bump;
        }
    }

    return false;
}

/* At this point the bitmap contains all low reservations. The log also
 * records holes and reservations above the bootstrap span. */
static void grow_bitmap(size_t pages, const boot_memmap_t *pmm_mmap)
{
    const size_t bytes = (pages + 7) / 8;
    const size_t storage = PMM_SELF_CHECK ? bytes * 2 : bytes;
    const size_t frames = (storage + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
    phys_addr_t start = 0;
    phys_addr_t limit = max_phys_addr;
#ifdef BOOT_DIRECT_MAP_LIMIT
    if (limit > BOOT_DIRECT_MAP_LIMIT)
        limit = BOOT_DIRECT_MAP_LIMIT;
#endif

    bool placed = pmm_alloc_contiguous(frames, &start);
    if (placed && start + (phys_addr_t)frames * PMM_FRAME_SIZE > limit)
    {
        for (size_t k = 0; k < frames; k++)
            pmm_free(start + (phys_addr_t)k * PMM_FRAME_SIZE);
        placed = false;
    }
    if (!placed)
        placed = find_free_span_in_regions(pmm_mmap, frames, limit, &start);

    if (!placed)
    {
        const phys_addr_t end = managed_base + total_pages * PMM_FRAME_SIZE;
        unmanaged_bytes += max_phys_addr - end;
        max_phys_addr = end;
        console_puts("[PMM] Insufficient contiguous bootstrap RAM for full bitmap\n");
        return;
    }

    metadata_start = start;
    metadata_end = start + (phys_addr_t)frames * PMM_FRAME_SIZE;
#ifdef BOOT_DIRECT_MAP_LIMIT
    if (metadata_end > BOOT_DIRECT_MAP_LIMIT)
        panic("PMM: bitmap outside boot direct map");
#endif
    reserve_range(metadata_start, metadata_end);
    bitmap = phys_to_virt(start);
    bitmap_length = bytes;
    total_pages = pages;
    free_frame_count = pages;
    alloc_cursor = 0;
    memset(bitmap, 0, bitmap_length);
    for (size_t i = 0; i < reserved_list_count; i++)
        bitmap_mark_range(bitmap, reserved_list[i].start,
                          reserved_list[i].end - reserved_list[i].start);
}

void pmm_init(const boot_memmap_t *pmm_mmap)
{
    if (pmm_mmap == NULL || pmm_mmap->regions == NULL || pmm_mmap->region_count == 0)
        panic("PMM: invalid memory map");
    if (pmm_mmap->region_count > PMM_MAX_REGIONS)
        panic("PMM: too many memory map regions");

    /* Make pmm_init() re-entrant for tests and future re-init paths. */
    reserved_list_count = 0;
    unmanaged_bytes = 0;
    alloc_cursor = 0;
    pool_index = 0;
    metadata_start = metadata_end = 0;
    bitmap = bootstrap_bitmap;
    memset(bootstrap_bitmap, 0, sizeof(bootstrap_bitmap));

    k_start = arch_kernel_phys_start();
    k_end   = arch_kernel_phys_end();
    kernel_size = k_end - k_start;
    max_phys_addr = k_end;

    /*
     * The bitmap is relative to the lowest usable frame, so its 32 KiB
     * cover PMM_BOOTSTRAP_SIZE*8 frames wherever RAM happens to start.
     * Align up: a frame half outside the region is not fully usable.
     */
    managed_base = 0;
    bool have_usable = false;
    for (size_t i = 0; i < pmm_mmap->region_count; i++) {
        const boot_mem_region_t *mr = &pmm_mmap->regions[i];
        if (!mr->usable || mr->end <= mr->start)
            continue;

        const phys_addr_t region_start =
            (mr->start + PMM_FRAME_SIZE - 1) & ~(phys_addr_t)(PMM_FRAME_SIZE - 1);
        if (region_start >= mr->end)
            continue;

        if (!have_usable || region_start < managed_base)
            managed_base = region_start;
        have_usable = true;

        if (mr->end > max_phys_addr)
            max_phys_addr = mr->end;
    }
    if (!have_usable)
        panic("PMM: no usable memory region");

    /*
     * The kernel can only dereference physical memory through the direct
     * map, which covers DIRECT_MAP_LIMIT bytes. Anything above it is not
     * managed: handing out such frames would fault on first use.
     */
    if (max_phys_addr > DIRECT_MAP_LIMIT) {
        unmanaged_bytes = max_phys_addr - DIRECT_MAP_LIMIT;
        max_phys_addr = DIRECT_MAP_LIMIT;

        console_puts("[PMM] RAM above the direct-map limit (0x");
        console_put_hex((uintptr_t)DIRECT_MAP_LIMIT);
        console_puts(") is unmanaged: ");
        console_put_hex((uintptr_t)unmanaged_bytes);
        console_puts(" bytes\n");
    }

    if (max_phys_addr <= managed_base)
        panic("PMM: no memory inside the managed window");

    /*
     * Calculate total whole pages (floor, never ceiling): rounding up would
     * fabricate a partial frame extending past max_phys_addr / DIRECT_MAP_LIMIT.
     */
    const size_t pages = (max_phys_addr - managed_base) / PMM_FRAME_SIZE;
    const size_t capacity = PMM_BOOTSTRAP_SIZE * 8;
    total_pages = pages < capacity ? pages : capacity;
    bitmap_length    = (total_pages + 7) / 8;
    free_frame_count = total_pages;
    if (total_pages == 0)
        panic("PMM: no whole frame inside the managed window");

    /*
     * 1. Reserve everything that must never be handed out, BEFORE the
     * frame pool is carved.
     */

    // Kernel image
    reserve_range(k_start, k_start + kernel_size);

    /*
     * Null-pointer guard. The old blanket over the whole low 1 MiB is
     * gone: conventional RAM below 0x9FC00 is genuinely usable. The
     * EBDA/BIOS ranges come from the mmap and the VGA/ROM hole comes
     * from the gap pass below.
     */
    reserve_range(0x0, PMM_FRAME_SIZE);

    // Every non-usable mmap entry (may lie above max_phys_addr; harmless)
    for (size_t i = 0; i < pmm_mmap->region_count; i++) {
        const boot_mem_region_t *mr = &pmm_mmap->regions[i];
        if (!mr->usable)
            reserve_range(mr->start, mr->end);
    }

    // Anything the firmware simply did not describe is not allocatable.
    reserve_gaps(pmm_mmap->regions, pmm_mmap->region_count, max_phys_addr);

    // Bootloader-owned ranges from Multiboot (MBI, cmdline, mmap, modules,
    // module descriptors, boot loader name, ELF section headers)
    for (size_t i = 0; i < pmm_mmap->reserved_count; i++) {
        reserve_range(pmm_mmap->reserved[i].start, pmm_mmap->reserved[i].end);
    }

    if (pages > total_pages)
        grow_bitmap(pages, pmm_mmap);

#if PMM_SELF_CHECK
    pmm_self_check();
#endif

    /* Pre-allocate up to PMM_POOL_SIZE frames (stopping cleanly if fewer exist). */
    pool_index = 0;
    for (int i = 0; i < PMM_POOL_SIZE; i++)
    {
        phys_addr_t f = bitmap_alloc_frame();
        if (f == 0)
            break;
        pool[pool_index++] = f;
    }
}

/**
 * pmm_alloc - Allocate one 4 KiB physical frame
 *
 * Returns 0 when physical memory is exhausted; callers must handle the
 * failure (or apply an explicit boot-time panic policy of their own).
 * Physical address 0 is the reserved null-pointer guard and is never
 * returned as a valid frame.
 */
phys_addr_t pmm_alloc(void)
{
    uint32_t flags;
    spin_lock_irqsave(&pmm_lock, &flags);

    phys_addr_t frame;
    if (pool_index > 0) {
        pool_index--;
        frame = pool[pool_index];
    } else {
        frame = bitmap_alloc_frame();
    }

    spin_unlock_irqrestore(&pmm_lock, flags);
    return frame;
}

/**
 * bitmap_find_run - Find @count consecutive free frames
 *
 * Two passes from the cursor (which wraps once) with byte-level skipping
 * of fully used bytes.  Caller holds pmm_lock.
 */
static bool bitmap_find_run(size_t count, size_t *out_page)
{
    if (count == 0 || count > total_pages)
        return false;

    size_t start = alloc_cursor;
    if (start >= total_pages)
        start = 0;

    size_t page = start;
    size_t limit = total_pages;

    for (int pass = 0; pass < 2; pass++)
    {
        size_t run_start = 0;
        size_t run_len = 0;

        while (page < limit)
        {
            const size_t byte_index = page >> 3;

            if ((page & 7u) == 0 && bitmap[byte_index] == 0xFFu)
            {
                page = (byte_index + 1) * 8;
                run_len = 0;
                continue;
            }

            if (bitmap_test(page))
            {
                run_len = 0;
            }
            else
            {
                if (run_len == 0)
                    run_start = page;
                run_len++;
                if (run_len == count)
                {
                    *out_page = run_start;
                    return true;
                }
            }
            page++;
        }

        if (start == 0)
            break;
        page = 0;
        limit = start;
    }

    return false;
}

bool pmm_alloc_contiguous(size_t num_frames, phys_addr_t *out_addr)
{
    if (num_frames == 0 || out_addr == NULL)
        return false;

    uint32_t flags;
    spin_lock_irqsave(&pmm_lock, &flags);

    size_t page = 0;
    if (!bitmap_find_run(num_frames, &page))
    {
        spin_unlock_irqrestore(&pmm_lock, flags);
        return false;
    }

    for (size_t k = 0; k < num_frames; k++)
        bitmap_set(page + k);
    free_frame_count -= num_frames;

    const size_t next = page + num_frames;
    alloc_cursor = (next < total_pages) ? next : 0;
    *out_addr = managed_base + (phys_addr_t)page * PMM_FRAME_SIZE;

    spin_unlock_irqrestore(&pmm_lock, flags);
    return true;
}

/*
 * Reject a free with a diagnostic instead of silently ignoring it or
 * clearing a bit the caller does not own.  The bitmap is left unchanged,
 * so a refused free cannot corrupt accounting or release a reserved frame.
 */
static bool reject_free(phys_addr_t frame, const char *why)
{
    console_puts("PMM: refusing free of 0x");
    console_put_hex((uintptr_t)frame);
    console_puts(": ");
    console_puts(why);
    console_putc('\n');
    return false;
}

bool pmm_free(phys_addr_t frame)
{
    if ((frame & (PMM_FRAME_SIZE - 1)) != 0)
        return reject_free(frame, "unaligned address");

    if (frame == 0)
        return reject_free(frame, "null-pointer guard frame");

    if (frame >= metadata_start && frame < metadata_end)
        return reject_free(frame, "PMM bitmap");

    if (frame < managed_base)
        return reject_free(frame, "outside the managed range");

    const uint64_t offset = (uint64_t)frame - (uint64_t)managed_base;
    const uint64_t page64 = offset / PMM_FRAME_SIZE;
    if (page64 >= (uint64_t)total_pages)
        return reject_free(frame, "outside the managed range");

    const size_t page = (size_t)page64;

    uint32_t flags;
    spin_lock_irqsave(&pmm_lock, &flags);

    if (!bitmap_test(page))
    {
        spin_unlock_irqrestore(&pmm_lock, flags);
        return reject_free(frame, "double free");
    }

    bitmap_clear(page);
    free_frame_count++;
    if (page < alloc_cursor)
        alloc_cursor = page;

    spin_unlock_irqrestore(&pmm_lock, flags);
    return true;
}

phys_addr_t pmm_max_phys(void)
{
    return max_phys_addr;
}

phys_addr_t pmm_managed_base(void)
{
    return managed_base;
}

size_t pmm_total_frames(void)
{
    return total_pages;
}

/* Caller holds pmm_lock.  O(1) via maintained free_frame_count. */
static size_t pmm_free_frames_locked(void)
{
    /*
     * Frames parked in the early pool were marked used in the bitmap but
     * are still handed out by pmm_alloc(), so they are allocatable free
     * frames too.
     */
    return free_frame_count + (size_t)pool_index;
}

size_t pmm_free_frames(void)
{
    uint32_t flags;
    spin_lock_irqsave(&pmm_lock, &flags);
    const size_t free_frames = pmm_free_frames_locked();
    spin_unlock_irqrestore(&pmm_lock, flags);
    return free_frames;
}

pmm_stats_t pmm_get_stats(void)
{
    pmm_stats_t stats;

    uint32_t flags;
    spin_lock_irqsave(&pmm_lock, &flags);

    stats.total_frames = total_pages;
    stats.free_frames  = pmm_free_frames_locked();
    stats.used_frames  = stats.total_frames - stats.free_frames;
    stats.unmanaged_bytes = unmanaged_bytes;

    spin_unlock_irqrestore(&pmm_lock, flags);
    return stats;
}
