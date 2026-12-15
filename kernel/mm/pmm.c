#include "kernel/pmm.h"
#include <kernel/panic.h>
#include <string.h>
#include <arch/vga.h>
#include <kernel/console.h>

/**
 * PMM Implementation - Physical Memory Manager
 *
 * The PMM manages physical memory frames (4KB). It uses a simple bump
 * allocator backed by regions discovered via Multiboot MMAP.
 *
 * Bootstrap: a small static bitmap (bootstrap_bitmap) is used until
 * pmm_bitmap_move() is called. That call allocates a proper bitmap,
 * copies everything over, and then frees the static buffer.
 */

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

/**
 * pmm_mark_used - Mark physical memory as allocated
 */
void pmm_mark_used(const phys_addr_t addr, const size_t len)
{
    const size_t start_page = addr / PMM_FRAME_SIZE;
    const size_t num_pages = (len + 0xFFF) / PMM_FRAME_SIZE;

    for (size_t i = 0; i < num_pages; i++) {
        const size_t page = start_page + i;
        const size_t byte_index = page / 8;
        const size_t bit_index  = page % 8;

        bitmap[byte_index] |= (1 << bit_index);
    }
}

/**
 * bitmap_alloc_frame - Allocate a single frame from the current bitmap
 */
static phys_addr_t bitmap_alloc_frame(void)
{
    for (size_t i = 0; i < bitmap_length; i++) {
        if (bitmap[i] != 0xFF) {
            uint8_t byte = bitmap[i];
            for (int bit = 0; bit < 8; bit++) {
                if ((byte & (1 << bit)) == 0) {
                    bitmap[i] |= (1 << bit);
                    return (i * 8 + bit) * PMM_FRAME_SIZE;
                }
            }
        }
    }
    panic("PMM: out of memory");
    return 0;
}

void pmm_init(const boot_memmap_t *pmm_mmap)
{
    if (pmm_mmap == NULL || pmm_mmap->regions == NULL || pmm_mmap->region_count == 0)
        panic("PMM: invalid memory map");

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

    // Find a region in memory where the bitmap itself can reside.
    // (The bootstrap array is already in use; we will later relocate to
    //  a dynamically allocated area via pmm_bitmap_move().)
    bool bitmap_found = false;
    for (size_t i = 0; i < pmm_mmap->region_count; i++) {
        const boot_mem_region_t *mr = &pmm_mmap->regions[i];

        phys_addr_t region_start = mr->start;
        if (region_start < min_phys_addr)
            region_start = min_phys_addr;   // clamp, don't skip

        if (region_start >= mr->end)
            continue;   // nothing left after clamping

        const size_t length = mr->end - region_start;

        if (mr->usable && length >= bitmap_length) {
            phys_addr_t bitmap_end = region_start + bitmap_length;

            // Must not overlap with the kernel
            if (region_start < k_end && bitmap_end > k_start)
                continue;

            // Here we only mark this region as used (reserved for the future
            // bitmap). The current bitmap is still bootstrap_bitmap.
            pmm_mark_used(region_start, bitmap_length);

            // Mark the kernel and the first 1 MiB as used
            pmm_mark_used(k_start, kernel_size);
            pmm_mark_used(0x0, 0x100000);

            bitmap_found = true;
            break;
        }
    }

    if (!bitmap_found)
        panic("PMM: no suitable place for PMM allocator");

    // Mark all unusable regions as occupied
    for (size_t i = 0; i < pmm_mmap->region_count; i++) {
        const boot_mem_region_t *mr = &pmm_mmap->regions[i];
        if (!mr->usable)
            pmm_mark_used(mr->start, mr->end - mr->start);
    }

    // Build the list of usable regions for future queries
    for (size_t i = 0; i < pmm_mmap->region_count; i++) {
        const boot_mem_region_t *mr = &pmm_mmap->regions[i];
        if (mr->usable) {
            usable_regions[usable_region_count].start = mr->start;
            usable_regions[usable_region_count].end   = mr->end;
            usable_region_count++;
        }
    }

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
