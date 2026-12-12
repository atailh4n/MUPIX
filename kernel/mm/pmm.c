#include "kernel/pmm.h"
#include <kernel/panic.h>
#include <string.h>
#include <arch/vga.h>
#include <kernel/console.h>

/**
 * PMM Implementation - Physical Memory Manager
 *
 * The PMM manages physical memory frames (4KB) with a bitmap. Bits are
 * 1 for "used/reserved" and 0 for "free/allocatable".
 *
 * Bootstrap: a small static bitmap (bootstrap_bitmap) is used until
 * pmm_bitmap_move() is called. That call allocates a proper bitmap,
 * copies everything over, and then frees the static buffer.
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

// Kernel boundaries from the linker
extern uint8_t __kernel_start;
extern uint8_t __kernel_end;

static phys_addr_t k_start = (phys_addr_t)&__kernel_start;
static phys_addr_t k_end   = (phys_addr_t)&__kernel_end;
static size_t kernel_size;

static phys_addr_t pool[PMM_POOL_SIZE];
static int pool_index = 0;

static pmm_region_t usable_regions[PMM_MAX_REGIONS];
static int usable_region_count = 0;

/* ---- Bitmap management ---- */
static uint8_t bootstrap_bitmap[PMM_BOOTSTRAP_SIZE];
static uint8_t *bitmap = bootstrap_bitmap;
static bool relocated = false;

static size_t bitmap_length = 0;   // size of the bitmap in bytes
static size_t total_pages;         // total frames managed

/* Physical address range */
static phys_addr_t min_phys_addr;
static phys_addr_t max_phys_addr;

/* Where the bootstrap bitmap was placed (exposed for later relocation). */
static phys_addr_t bitmap_phys_start = 0;
static size_t bitmap_phys_size = 0;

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
 * @bm must be a bitmap with the same layout as the live one. The range
 * is clamped to the managed physical range and the loop stops before
 * writing past bitmap_length, so an entry above max_phys_addr (e.g. the
 * reserved region ending at 4 GiB) is harmless.
 */
static void bitmap_mark_range(uint8_t *bm, const phys_addr_t addr, const size_t len)
{
    if (len == 0)
        return;

    const uint64_t start = (uint64_t)addr;
    uint64_t end = (uint64_t)addr + (uint64_t)len;   // exclusive
    const uint64_t managed_end = (uint64_t)total_pages * PMM_FRAME_SIZE;

    if (start >= managed_end)
        return;
    if (end > managed_end)
        end = managed_end;

    const size_t start_page = (size_t)(start / PMM_FRAME_SIZE);
    size_t end_page = (size_t)((end + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE);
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
    bitmap_mark_range(bitmap, addr, len);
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
 * is always a 32-bit managed address.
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

    uint64_t cursor = 0;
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

/**
 * range_is_free - True if every frame in [start, start+len) is free
 */
static bool range_is_free(const phys_addr_t start, const size_t len)
{
    if (len == 0)
        return false;

    const uint64_t end = (uint64_t)start + (uint64_t)len;
    const uint64_t managed_end = (uint64_t)total_pages * PMM_FRAME_SIZE;
    if (start >= managed_end || end > managed_end)
        return false;

    const size_t first_page = start / PMM_FRAME_SIZE;
    const size_t last_page  = (size_t)((end + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE);

    for (size_t page = first_page; page < last_page; page++)
    {
        if (bitmap[page / 8] & (uint8_t)(1u << (page % 8)))
            return false;
    }
    return true;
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
        console_put_hex((uint32_t)mismatches);
        console_putc('\n');
        panic("PMM: boot-time self-check failed");
    }

    for (size_t i = 0; i < reserved_list_count; i++)
    {
        const phys_addr_t rstart = reserved_list[i].start;
        uint64_t rend = reserved_list[i].end;
        const uint64_t managed_end = (uint64_t)total_pages * PMM_FRAME_SIZE;

        if (rstart >= managed_end)
            continue;
        if (rend > managed_end)
            rend = managed_end;

        const size_t first_page = rstart / PMM_FRAME_SIZE;
        const size_t last_page  = (size_t)((rend + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE);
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
            return page * PMM_FRAME_SIZE;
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

    kernel_size = k_end - k_start;
    min_phys_addr = k_end;
    max_phys_addr = k_end;

    // Find the highest usable physical address
    for (size_t i = 0; i < pmm_mmap->region_count; i++) {
        const boot_mem_region_t *mr = &pmm_mmap->regions[i];
        if (mr->usable && mr->end > max_phys_addr)
            max_phys_addr = mr->end;
    }

    // Calculate total pages and bitmap size
    total_pages   = (max_phys_addr + 0xFFF) / PMM_FRAME_SIZE;
    bitmap_length = (total_pages + 7) / 8;   // bytes needed

    // Ensure the static bootstrap array is large enough
    if (bitmap_length > PMM_BOOTSTRAP_SIZE)
        panic("PMM: bootstrap bitmap too small for physical memory");

    /*
     * 1. Reserve everything that must never be handed out, BEFORE the
     * bitmap is placed or the frame pool is carved.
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

    /*
     * 2. Place the bitmap inside a usable region, entirely above the
     * reservations already applied. Testing the live bitmap guarantees
     * we never collide with the kernel, modules, Multiboot data or a
     * non-usable entry.
     */
    bool bitmap_found = false;
    for (size_t i = 0; i < pmm_mmap->region_count && !bitmap_found; i++) {
        const boot_mem_region_t *mr = &pmm_mmap->regions[i];
        if (!mr->usable)
            continue;

        phys_addr_t region_start = mr->start;
        if (region_start < min_phys_addr)
            region_start = min_phys_addr;   // clamp, don't skip
        if (region_start >= mr->end)
            continue;   // nothing left after clamping

        // Page-align the candidate start upwards.
        region_start = (region_start + PMM_FRAME_SIZE - 1) & ~(phys_addr_t)(PMM_FRAME_SIZE - 1);

        // First-fit scan inside the region: the first frame after the
        // kernel may be taken by a module, so try every page-aligned
        // candidate until one has bitmap_length free bytes.
        for (phys_addr_t cand = region_start;
             cand < mr->end && (mr->end - cand) >= bitmap_length;
             cand += PMM_FRAME_SIZE) {
            if (!range_is_free(cand, bitmap_length))
                continue;

            bitmap_phys_start = cand;
            bitmap_phys_size  = bitmap_length;
            reserve_range(cand, cand + bitmap_length);
            bitmap_found = true;
            break;
        }
    }

    if (!bitmap_found)
        panic("PMM: no suitable place for PMM allocator");

    // Build the list of usable regions for future queries
    for (size_t i = 0; i < pmm_mmap->region_count; i++) {
        const boot_mem_region_t *mr = &pmm_mmap->regions[i];
        if (mr->usable) {
            usable_regions[usable_region_count].start = mr->start;
            usable_regions[usable_region_count].end   = mr->end;
            usable_region_count++;
        }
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
    if (pool_index > 0) {
        pool_index--;
        return pool[pool_index];
    }
    return bitmap_alloc_frame();
}

bool pmm_alloc_contiguous(size_t num_frames, phys_addr_t *out_addr)
{
    if (num_frames == 0 || out_addr == NULL)
        return false;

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
            *out_addr = i * PMM_FRAME_SIZE;
            return true;
        }
        i += j; // skip broken run efficiently
    }
    return false;
}

/**
 * pmm_bitmap_move - Replace the bootstrap bitmap with a dynamically
 * allocated one and release the old static buffer.
 *
 * Call this once the system is ready (e.g., after paging is enabled).
 * After the call the old bootstrap_bitmap is freed and may be reused.
 */
void pmm_bitmap_move(void)
{
    if (relocated)
        return;

    // How many pages are needed to hold the full bitmap?
    const size_t pages_needed = (bitmap_length + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
    phys_addr_t new_addr;

    // Allocate contiguous physical memory for the new bitmap
    if (!pmm_alloc_contiguous(pages_needed, &new_addr))
        panic("PMM: cannot allocate memory for bitmap relocation");

    // Copy the old bitmap contents to the new location
    memcpy((void*)new_addr, bitmap, bitmap_length);

    // Switch to the new bitmap
    bitmap = (uint8_t*)new_addr;
    relocated = true;

    // Now free every physical page that was occupied by the old static array.
    // Because the static array is part of the kernel image, its physical address
    // equals its virtual address (identity mapped).
    phys_addr_t old_start = (phys_addr_t)bootstrap_bitmap;
    size_t old_pages = (PMM_BOOTSTRAP_SIZE + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;

    for (size_t i = 0; i < old_pages; i++) {
        // pmm_free uses the *new* bitmap, so the old pages become free.
        pmm_free(old_start + i * PMM_FRAME_SIZE);
    }
}

void pmm_free(phys_addr_t frame)
{
    size_t page = frame / PMM_FRAME_SIZE;
    if (page >= total_pages)
        return;

    size_t byte_index = page / 8;
    size_t bit_index  = page % 8;

    if (!(bitmap[byte_index] & (1 << bit_index))) {
        console_puts("DOUBLE FREE at frame: ");
        console_put_hex((uint32_t)frame);
        console_puts("\n");
        panic("PMM: Double free detected");
    }
    bitmap[byte_index] &= ~(1 << bit_index);
}

phys_addr_t pmm_max_phys(void)
{
    return max_phys_addr;
}

size_t pmm_total_frames(void)
{
    return total_pages;
}

size_t pmm_free_frames(void)
{
    size_t free_frames = 0;

    for (size_t page = 0; page < total_pages; page++)
    {
        if (!(bitmap[page / 8] & (uint8_t)(1u << (page % 8))))
            free_frames++;
    }
    return free_frames;
}

pmm_stats_t pmm_get_stats(void)
{
    pmm_stats_t stats;

    stats.total_frames = total_pages;
    stats.free_frames  = pmm_free_frames();
    stats.used_frames  = stats.total_frames - stats.free_frames;
    return stats;
}

phys_addr_t pmm_bitmap_phys(void)
{
    return bitmap_phys_start;
}

size_t pmm_bitmap_size(void)
{
    return bitmap_phys_size;
}
