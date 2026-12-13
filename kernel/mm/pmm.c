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
 * The bitmap is a static array in .bss: PMM_BOOTSTRAP_SIZE bytes cover
 * up to 1 GiB of managed span, so it never needs to be relocated.  Bit N
 * describes managed_base + N * PMM_FRAME_SIZE; managed_base is the
 * page-aligned start of the lowest usable region (0 on i386, RAM base on
 * QEMU virt riscv64).  Frames the kernel cannot reach through the direct
 * map are not managed at all: total_pages is clamped to DIRECT_MAP_LIMIT
 * (and to what the static bitmap can describe).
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
 * Worst case number of entries:
 *   1  null-pointer guard [0, 0x1000)
 *   1  kernel image
 *  32  non-usable mmap entries          (<= PMM_MAX_REGIONS)
 *  33  gaps in the mmap union           (<= PMM_MAX_REGIONS + 1)
 *  64  bootloader-owned MBI ranges      (<= PMM_MAX_RESERVED)
 *   1  the bitmap itself
 * = 132. The capacity below keeps 4 entries of headroom.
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
        if (byte_index >= bitmap_length)
            break;
        bm[byte_index] |= (uint8_t)(1u << (page % 8));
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

    // Insertion sort by start address (PMM_MAX_REGIONS is 32).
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
    static uint8_t reference[PMM_BOOTSTRAP_SIZE];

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

/**
 * bitmap_alloc_frame - Allocate a single frame from the current bitmap
 */
static phys_addr_t bitmap_alloc_frame(void)
{
    for (size_t page = 0; page < total_pages; page++)
    {
        const size_t byte_index = page / 8;
        const size_t bit_index  = page % 8;

        if ((bitmap[byte_index] & (uint8_t)(1u << bit_index)) == 0)
        {
            bitmap[byte_index] |= (uint8_t)(1u << bit_index);
            return managed_base + page * PMM_FRAME_SIZE;
        }
    }
    panic("PMM: out of memory");
    return 0;
}

void pmm_init(const boot_memmap_t *pmm_mmap)
{
    if (pmm_mmap == NULL || pmm_mmap->regions == NULL || pmm_mmap->region_count == 0)
        panic("PMM: invalid memory map");
    if (pmm_mmap->region_count > PMM_MAX_REGIONS)
        panic("PMM: too many memory map regions");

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

    /*
     * The bootstrap bitmap is static and cannot grow.  Cap the managed
     * span to what it can describe and report the rest as unmanaged
     * instead of panicking; a dynamically allocated bitmap is future
     * work.
     */
    const uint64_t bitmap_capacity =
        (uint64_t)PMM_BOOTSTRAP_SIZE * 8 * PMM_FRAME_SIZE;
    if ((uint64_t)max_phys_addr > (uint64_t)managed_base + bitmap_capacity) {
        unmanaged_bytes += max_phys_addr - (managed_base + bitmap_capacity);
        max_phys_addr = managed_base + bitmap_capacity;

        console_puts("[PMM] RAM above the bootstrap bitmap capacity is unmanaged: ");
        console_put_hex((uintptr_t)unmanaged_bytes);
        console_puts(" bytes total unmanaged\n");
    }

    if (max_phys_addr <= managed_base)
        panic("PMM: no memory inside the managed window");

    // Calculate total pages and bitmap size (relative to managed_base)
    total_pages   = (max_phys_addr - managed_base + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
    bitmap_length = (total_pages + 7) / 8;   // bytes needed

    // The static bitmap must cover the managed span.
    if (bitmap_length > PMM_BOOTSTRAP_SIZE)
        panic("PMM: bootstrap bitmap too small for physical memory");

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

#if PMM_SELF_CHECK
    pmm_self_check();
#endif

    // Pre-allocate a small pool of frames for early page table allocations
    for (int i = 0; i < PMM_POOL_SIZE; i++)
        pool[i] = bitmap_alloc_frame();
    pool_index = PMM_POOL_SIZE;
}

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

bool pmm_alloc_contiguous(size_t num_frames, phys_addr_t *out_addr)
{
    if (num_frames == 0 || out_addr == NULL)
        return false;

    uint32_t flags;
    spin_lock_irqsave(&pmm_lock, &flags);

    for (size_t i = 0; i + num_frames <= total_pages; i++) {
        size_t j;
        for (j = 0; j < num_frames; j++) {
            const size_t page = i + j;
            const size_t byte_index = page / 8;
            const size_t bit_index  = page % 8;
            if (bitmap[byte_index] & (1 << bit_index))
                break;
        }
        if (j == num_frames) {
            // Found a contiguous run
            for (size_t k = 0; k < num_frames; k++) {
                size_t page = i + k;
                size_t byte_index = page / 8;
                size_t bit_index  = page % 8;
                bitmap[byte_index] |= (1 << bit_index);
            }
            *out_addr = managed_base + i * PMM_FRAME_SIZE;
            spin_unlock_irqrestore(&pmm_lock, flags);
            return true;
        }
        i += j; // skip broken run efficiently
    }

    spin_unlock_irqrestore(&pmm_lock, flags);
    return false;
}

void pmm_free(phys_addr_t frame)
{
    uint32_t flags;
    spin_lock_irqsave(&pmm_lock, &flags);

    if (frame < managed_base) {
        spin_unlock_irqrestore(&pmm_lock, flags);
        return;
    }

    size_t page = (frame - managed_base) / PMM_FRAME_SIZE;
    if (page >= total_pages) {
        spin_unlock_irqrestore(&pmm_lock, flags);
        return;
    }

    size_t byte_index = page / 8;
    size_t bit_index  = page % 8;

    if (!(bitmap[byte_index] & (1 << bit_index))) {
        spin_unlock_irqrestore(&pmm_lock, flags);
        console_puts("DOUBLE FREE at frame: ");
        console_put_hex((uintptr_t)frame);
        console_puts("\n");
        panic("PMM: Double free detected");
    }
    bitmap[byte_index] &= ~(1 << bit_index);

    spin_unlock_irqrestore(&pmm_lock, flags);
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

/* Caller holds pmm_lock. */
static size_t pmm_free_frames_locked(void)
{
    size_t free_frames = 0;

    for (size_t page = 0; page < total_pages; page++)
    {
        if (!(bitmap[page / 8] & (uint8_t)(1u << (page % 8))))
            free_frames++;
    }
    return free_frames;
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
