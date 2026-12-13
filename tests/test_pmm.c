/**
 * Host-side PMM (Physical Memory Manager) Allocator Tests
 * 
 * Tests the bitmap-based physical frame allocator invariants.
 * Uses a simplified implementation that mirrors the kernel's PMM.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <assert.h>

#define PMM_FRAME_SIZE 4096
#define PMM_POOL_SIZE 64

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST_ASSERT(cond, msg) \
    do { \
        if (cond) { \
            printf("  PASS: %s\n", msg); \
            tests_passed++; \
        } else { \
            printf("  FAIL: %s\n", msg); \
            tests_failed++; \
        } \
    } while (0)

#define TEST_ASSERT_EQ(a, b, msg) \
    TEST_ASSERT((a) == (b), msg " (expected " #a " == " #b ")")

// Simplified PMM implementation for host testing.  Mirrors the kernel's
// base-relative bitmap: bit N describes managed_base + N*PMM_FRAME_SIZE.
typedef struct {
    uint8_t *bitmap;
    size_t bitmap_length;
    size_t total_pages;
    uint64_t pool[PMM_POOL_SIZE];
    int pool_index;
    uint64_t managed_base;
    uint64_t max_phys_addr;
} pmm_state_t;

static void pmm_init_test_base(pmm_state_t *pmm, uint32_t total_mem_mb,
                               uint64_t managed_base) {
    pmm->total_pages = ((uint64_t)total_mem_mb * 1024 * 1024) / PMM_FRAME_SIZE;
    pmm->bitmap_length = (pmm->total_pages + 7) / 8;
    pmm->bitmap = calloc(1, pmm->bitmap_length);
    pmm->pool_index = 0;
    pmm->managed_base = managed_base;
    pmm->max_phys_addr = managed_base + pmm->total_pages * PMM_FRAME_SIZE;
}

static void pmm_init_test(pmm_state_t *pmm, uint32_t total_mem_mb) {
    pmm_init_test_base(pmm, total_mem_mb, 0);
}

// Mirrors the kernel's bitmap_mark_range/pmm_mark_used: clamp to the
// managed range [managed_base, managed_base + total_pages*4K), never
// write past bitmap_length, and ignore ranges entirely below the base.
static void pmm_mark_used(pmm_state_t *pmm, uint64_t addr, size_t len) {
    if (len == 0) return;

    uint64_t start = addr;
    uint64_t end = addr + (uint64_t)len;
    uint64_t managed_end = pmm->managed_base + (uint64_t)pmm->total_pages * PMM_FRAME_SIZE;

    if (end <= pmm->managed_base || start >= managed_end) return;
    if (start < pmm->managed_base) start = pmm->managed_base;
    if (end > managed_end) end = managed_end;

    size_t start_page = (size_t)((start - pmm->managed_base) / PMM_FRAME_SIZE);
    size_t end_page = (size_t)((end - pmm->managed_base + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE);
    if (end_page > pmm->total_pages) end_page = pmm->total_pages;

    for (size_t page = start_page; page < end_page; page++) {
        size_t byte_index = page / 8;
        if (byte_index >= pmm->bitmap_length) break;
        pmm->bitmap[byte_index] |= (1 << (page % 8));
    }
}

static size_t pmm_free_frames(const pmm_state_t *pmm) {
    size_t free_frames = 0;
    for (size_t page = 0; page < pmm->total_pages; page++) {
        if (!(pmm->bitmap[page / 8] & (1 << (page % 8))))
            free_frames++;
    }
    return free_frames;
}

static int pmm_is_used(const pmm_state_t *pmm, size_t page) {
    return (pmm->bitmap[page / 8] >> (page % 8)) & 1;
}

// Mirrors the kernel's reserve_gaps(): sort all mmap entries by start,
// merge overlaps, then reserve everything in [managed_base, max_phys) that
// the merged union does not describe.  Entries may be unsorted and overlap.
typedef struct {
    uint64_t start;
    uint64_t end;
    bool usable;
} test_region_t;

static void reserve_gaps_test(pmm_state_t *pmm, const test_region_t *regions,
                              size_t count, uint64_t max_phys) {
    uint64_t sorted_start[64];
    uint64_t sorted_end[64];
    size_t n = 0;

    for (size_t i = 0; i < count; i++) {
        if (regions[i].end <= regions[i].start)
            continue;

        size_t pos = n;
        while (pos > 0 && sorted_start[pos - 1] > regions[i].start) {
            sorted_start[pos] = sorted_start[pos - 1];
            sorted_end[pos] = sorted_end[pos - 1];
            pos--;
        }
        sorted_start[pos] = regions[i].start;
        sorted_end[pos] = regions[i].end;
        n++;
    }

    uint64_t cursor = pmm->managed_base;
    for (size_t i = 0; i < n; i++) {
        uint64_t start = sorted_start[i];
        uint64_t end = sorted_end[i];

        if (start > cursor) {
            uint64_t gap_end = start;
            if (gap_end > max_phys)
                gap_end = max_phys;
            if (cursor < gap_end)
                pmm_mark_used(pmm, cursor, (size_t)(gap_end - cursor));
        }
        if (end > cursor)
            cursor = end;
        if (cursor >= max_phys)
            break;
    }
    if (cursor < max_phys)
        pmm_mark_used(pmm, cursor, (size_t)(max_phys - cursor));
}

static uint64_t pmm_alloc_frame(pmm_state_t *pmm) {
    // Use pool first
    if (pmm->pool_index > 0) {
        return pmm->pool[--pmm->pool_index];
    }
    // Scan bitmap
    for (size_t i = 0; i < pmm->bitmap_length; i++) {
        if (pmm->bitmap[i] != 0xFF) {
            for (int bit = 0; bit < 8; bit++) {
                if ((pmm->bitmap[i] & (1 << bit)) == 0) {
                    pmm->bitmap[i] |= (1 << bit);
                    return pmm->managed_base + (i * 8 + bit) * PMM_FRAME_SIZE;
                }
            }
        }
    }
    return 0;  // Out of memory
}

static void pmm_free_frame(pmm_state_t *pmm, uint64_t frame) {
    if (frame < pmm->managed_base) return;
    size_t page = (size_t)((frame - pmm->managed_base) / PMM_FRAME_SIZE);
    if (page >= pmm->total_pages) return;

    size_t byte_idx = page / 8;
    size_t bit_idx = page % 8;

    // Check double-free
    if (!(pmm->bitmap[byte_idx] & (1 << bit_idx))) {
        return;  // Double free detected
    }
    pmm->bitmap[byte_idx] &= ~(1 << bit_idx);
}

// Mirrors the kernel self-check: rebuild a reference bitmap from a
// reservation log and compare it with the live one.
static int pmm_self_check(pmm_state_t *pmm, const test_region_t *reserved,
                          size_t count) {
    uint8_t *ref = calloc(1, pmm->bitmap_length);
    uint8_t *live = pmm->bitmap;

    pmm->bitmap = ref;
    for (size_t i = 0; i < count; i++)
        pmm_mark_used(pmm, reserved[i].start, (size_t)(reserved[i].end - reserved[i].start));
    pmm->bitmap = live;

    int ok = memcmp(ref, live, pmm->bitmap_length) == 0;
    free(ref);
    return ok;
}

// Find and mark @n contiguous frames, returning their physical address.
static uint64_t pmm_alloc_contiguous(pmm_state_t *pmm, size_t n) {
    for (size_t i = 0; i + n <= pmm->total_pages; i++) {
        size_t j;
        for (j = 0; j < n; j++) {
            size_t page = i + j;
            if (pmm->bitmap[page / 8] & (1 << (page % 8)))
                break;
        }
        if (j == n) {
            for (size_t k = 0; k < n; k++) {
                size_t page = i + k;
                pmm->bitmap[page / 8] |= (1 << (page % 8));
            }
            return pmm->managed_base + i * PMM_FRAME_SIZE;
        }
        i += j;
    }
    return 0;
}

static void pmm_cleanup(pmm_state_t *pmm) {
    free(pmm->bitmap);
}

// Test basic allocation
static void test_basic_allocation() {
    printf("\n=== Test: Basic Allocation ===\n");
    
    pmm_state_t pmm;
    pmm_init_test(&pmm, 16);  // 16MB
    
    // Reserve first 1MB (kernel area)
    pmm_mark_used(&pmm, 0, 1024 * 1024);
    
    // Allocate some frames
    uint32_t f1 = pmm_alloc_frame(&pmm);
    uint32_t f2 = pmm_alloc_frame(&pmm);
    uint32_t f3 = pmm_alloc_frame(&pmm);
    
    TEST_ASSERT(f1 != 0, "First allocation succeeds");
    TEST_ASSERT(f2 != 0, "Second allocation succeeds");
    TEST_ASSERT(f3 != 0, "Third allocation succeeds");
    TEST_ASSERT(f1 != f2 && f2 != f3 && f1 != f3, "All frames unique");
    TEST_ASSERT(f1 >= 1024 * 1024, "Frames above reserved area");
    
    // Free and reallocate
    pmm_free_frame(&pmm, f2);
    uint32_t f4 = pmm_alloc_frame(&pmm);
    TEST_ASSERT_EQ(f4, f2, "Freed frame reallocated");
    
    pmm_cleanup(&pmm);
}

// Test double-free detection
static void test_double_free() {
    printf("\n=== Test: Double-Free Detection ===\n");
    
    pmm_state_t pmm;
    pmm_init_test(&pmm, 8);  // 8MB
    pmm_mark_used(&pmm, 0, 1024 * 1024);  // Reserve kernel area
    
    // Pre-fill pool so alloc doesn't fail
    for (int i = 0; i < PMM_POOL_SIZE; i++) {
        pmm.pool[i] = pmm_alloc_frame(&pmm);
    }
    pmm.pool_index = PMM_POOL_SIZE;
    
    uint32_t f = pmm_alloc_frame(&pmm);
    TEST_ASSERT(f != 0, "Allocation succeeds");
    
    pmm_free_frame(&pmm, f);
    // Verify frame is free
    size_t page = f / PMM_FRAME_SIZE;
    TEST_ASSERT(!(pmm.bitmap[page / 8] & (1 << (page % 8))), "Frame marked free after first free");
    
    // Second free - in kernel this panics, here we verify idempotency (no crash)
    pmm_free_frame(&pmm, f);
    TEST_ASSERT(!(pmm.bitmap[page / 8] & (1 << (page % 8))), "Frame still free after second free (idempotent)");
    
    pmm_cleanup(&pmm);
}

// Test pool allocation
static void test_pool_allocation() {
    printf("\n=== Test: Pool Allocation ===\n");
    
    pmm_state_t pmm;
    pmm_init_test(&pmm, 8);
    pmm_mark_used(&pmm, 0, 1024 * 1024);
    
    // Pre-fill pool
    for (int i = 0; i < PMM_POOL_SIZE; i++) {
        pmm.pool[i] = pmm_alloc_frame(&pmm);
    }
    pmm.pool_index = PMM_POOL_SIZE;
    
    // Allocate from pool
    uint32_t frames[PMM_POOL_SIZE];
    for (int i = 0; i < PMM_POOL_SIZE; i++) {
        frames[i] = pmm_alloc_frame(&pmm);
        TEST_ASSERT(frames[i] != 0, "Pool allocation succeeds");
    }
    
    // Next allocation should come from bitmap
    uint32_t next = pmm_alloc_frame(&pmm);
    TEST_ASSERT(next != 0, "Bitmap allocation after pool exhausted");
    
    // All frames should be unique (suppress verbose output)
    int unique = 1;
    for (int i = 0; i < PMM_POOL_SIZE && unique; i++) {
        for (int j = i + 1; j < PMM_POOL_SIZE && unique; j++) {
            if (frames[i] == frames[j]) unique = 0;
        }
        if (frames[i] == next) unique = 0;
    }
    TEST_ASSERT(unique, "All frames unique");
    
    pmm_cleanup(&pmm);
}

// Test contiguous allocation
static void test_contiguous_allocation() {
    printf("\n=== Test: Contiguous Allocation ===\n");
    
    pmm_state_t pmm;
    pmm_init_test(&pmm, 16);
    pmm_mark_used(&pmm, 0, 1024 * 1024);
    
    // Allocate 4 contiguous frames
    uint32_t addr = 0;
    // We need to implement contiguous search
    bool found = false;
    for (size_t i = 0; i + 4 <= pmm.total_pages; i++) {
        bool free = true;
        for (int j = 0; j < 4; j++) {
            size_t page = i + j;
            if (pmm.bitmap[page / 8] & (1 << (page % 8))) {
                free = false;
                break;
            }
        }
        if (free) {
            for (int j = 0; j < 4; j++) {
                size_t page = i + j;
                pmm.bitmap[page / 8] |= (1 << (page % 8));
            }
            addr = i * PMM_FRAME_SIZE;
            found = true;
            break;
        }
    }
    
    TEST_ASSERT(found, "Found 4 contiguous frames");
    TEST_ASSERT(addr >= 1024 * 1024, "Contiguous frames above reserved area");
    TEST_ASSERT((addr % (4 * PMM_FRAME_SIZE)) == 0, "Aligned to allocation size");
    
    pmm_cleanup(&pmm);
}

// Test boundary conditions
static void test_boundary_conditions() {
    printf("\n=== Test: Boundary Conditions ===\n");
    
    // Minimal memory (just above 1MB)
    pmm_state_t pmm;
    pmm_init_test(&pmm, 2);  // 2MB total
    pmm_mark_used(&pmm, 0, 1024 * 1024);
    
    uint32_t f = pmm_alloc_frame(&pmm);
    TEST_ASSERT(f != 0, "Allocation in minimal memory");
    TEST_ASSERT(f < 2 * 1024 * 1024, "Within physical memory");
    
    // Exhaust memory
    int count = 0;
    while (pmm_alloc_frame(&pmm) != 0) count++;
    TEST_ASSERT(count > 0, "Multiple allocations possible");
    
    // Next should fail
    uint32_t fail = pmm_alloc_frame(&pmm);
    TEST_ASSERT_EQ(fail, 0, "Allocation fails when exhausted");
    
    pmm_cleanup(&pmm);
}

// Test memory fragmentation handling
static void test_fragmentation() {
    printf("\n=== Test: Fragmentation Handling ===\n");
    
    pmm_state_t pmm;
    pmm_init_test(&pmm, 16);
    pmm_mark_used(&pmm, 0, 1024 * 1024);
    
    // Allocate every other frame (create fragmentation)
    uint32_t frames[100];
    int count = 0;
    for (int i = 0; i < 100 && count < 100; i++) {
        uint32_t f = pmm_alloc_frame(&pmm);
        if (f) frames[count++] = f;
    }
    
    // Free even-indexed frames
    for (int i = 0; i < count; i += 2) {
        pmm_free_frame(&pmm, frames[i]);
    }
    
    // Allocate again - should reuse freed frames
    int reused = 0;
    for (int i = 0; i < 50; i++) {
        uint32_t f = pmm_alloc_frame(&pmm);
        if (f == 0) break;
        // Check if it's one of our freed frames
        for (int j = 0; j < count; j += 2) {
            if (f == frames[j]) { reused++; break; }
        }
    }
    
    TEST_ASSERT(reused > 0, "Freed frames reused (fragmentation handled)");
    
    pmm_cleanup(&pmm);
}

// Test bitmap size calculation
static void test_bitmap_calculation() {
    printf("\n=== Test: Bitmap Size Calculation ===\n");
    
    // 4GB = 2^32 bytes = 2^20 pages = 2^17 bytes bitmap = 128KB
    size_t total_pages_4gb = (4UL * 1024 * 1024 * 1024) / PMM_FRAME_SIZE;
    size_t bitmap_bytes_4gb = (total_pages_4gb + 7) / 8;
    TEST_ASSERT_EQ(bitmap_bytes_4gb, 128 * 1024, "4GB bitmap = 128KB");
    
    // 16MB = 4096 pages = 512 bytes bitmap
    size_t total_pages_16mb = (16 * 1024 * 1024) / PMM_FRAME_SIZE;
    size_t bitmap_bytes_16mb = (total_pages_16mb + 7) / 8;
    TEST_ASSERT_EQ(bitmap_bytes_16mb, 512, "16MB bitmap = 512 bytes");
    
    // Edge case: not multiple of 8 pages
    size_t pages_10 = 10;
    size_t bitmap_10 = (pages_10 + 7) / 8;
    TEST_ASSERT_EQ(bitmap_10, 2, "10 pages = 2 bytes bitmap");
    
    size_t pages_9 = 9;
    size_t bitmap_9 = (pages_9 + 7) / 8;
    TEST_ASSERT_EQ(bitmap_9, 2, "9 pages = 2 bytes bitmap");
}

// Test alignment
static void test_alignment() {
    printf("\n=== Test: Frame Alignment ===\n");
    
    pmm_state_t pmm;
    pmm_init_test(&pmm, 8);
    pmm_mark_used(&pmm, 0, 1024 * 1024);
    
    for (int i = 0; i < 10; i++) {
        uint32_t f = pmm_alloc_frame(&pmm);
        TEST_ASSERT(f != 0, "Allocation succeeds");
        TEST_ASSERT_EQ(f % PMM_FRAME_SIZE, 0, "Frame aligned to 4KB");
    }
    
    pmm_cleanup(&pmm);
}

// Unaligned reservation must cover every touched page, including the
// final partial page (regression: addr=0x1F00 len=0x200 ends at 0x2100).
static void test_mark_used_unaligned() {
    printf("\n=== Test: Unaligned Reservation ===\n");

    pmm_state_t pmm;
    pmm_init_test(&pmm, 16);

    pmm_mark_used(&pmm, 0x1F00, 0x200);

    TEST_ASSERT(!pmm_is_used(&pmm, 0), "Page before range untouched");
    TEST_ASSERT(pmm_is_used(&pmm, 1), "First touched page reserved");
    TEST_ASSERT(pmm_is_used(&pmm, 2), "Final partial page reserved");
    TEST_ASSERT(!pmm_is_used(&pmm, 3), "Page after range untouched");

    pmm_cleanup(&pmm);
}

// Reservations are clamped to the managed range and never corrupt memory
// beyond the bitmap (the 4 GiB reserved entry in QEMU's map).
static void test_mark_used_clamped() {
    printf("\n=== Test: Clamped Reservation ===\n");

    pmm_state_t pmm;
    pmm_init_test(&pmm, 8);  // 8MB

    uint8_t *before = malloc(pmm.bitmap_length);
    memcpy(before, pmm.bitmap, pmm.bitmap_length);

    // Entirely above managed memory: must be a no-op.
    pmm_mark_used(&pmm, 0xFFFC0000u, 0x40000u);
    TEST_ASSERT(memcmp(before, pmm.bitmap, pmm.bitmap_length) == 0,
                "Entry above max_phys corrupts nothing");

    // Straddling the top: only the final managed page is reserved.
    pmm_mark_used(&pmm, (8 * 1024 * 1024) - PMM_FRAME_SIZE, 3 * PMM_FRAME_SIZE);
    TEST_ASSERT(pmm_is_used(&pmm, pmm.total_pages - 1),
                "Last managed page reserved");
    TEST_ASSERT_EQ(pmm_free_frames(&pmm), pmm.total_pages - 1,
                   "Only one frame consumed by clamped range");

    free(before);
    pmm_cleanup(&pmm);
}

// Reserved frames must never be handed out by the allocator.
static void test_reserved_not_allocatable() {
    printf("\n=== Test: Reserved Frames Not Allocatable ===\n");

    pmm_state_t pmm;
    pmm_init_test(&pmm, 16);
    pmm_mark_used(&pmm, 0, 1024 * 1024);
    pmm_mark_used(&pmm, 2 * 1024 * 1024, 512 * 1024);

    int in_reserved = 0;
    uint32_t f;
    while ((f = pmm_alloc_frame(&pmm)) != 0) {
        if (f < 1024 * 1024 ||
            (f >= 2 * 1024 * 1024 && f < (2 * 1024 * 1024 + 512 * 1024)))
            in_reserved = 1;
    }
    TEST_ASSERT(!in_reserved, "Allocator never returned a reserved frame");
    TEST_ASSERT_EQ(pmm_free_frames(&pmm), 0, "All free frames exhausted");

    pmm_cleanup(&pmm);
}

// Free-count arithmetic against a known reservation set.
static void test_free_count() {
    printf("\n=== Test: Free Frame Accounting ===\n");

    // 128 MiB map: total 32768 frames, 1 MiB reserved = 256 frames.
    pmm_state_t pmm128;
    pmm_init_test(&pmm128, 128);
    TEST_ASSERT_EQ(pmm128.total_pages, 32768, "128 MiB = 32768 frames");
    pmm_mark_used(&pmm128, 0, 1024 * 1024);
    TEST_ASSERT_EQ(pmm_free_frames(&pmm128), 32768 - 256,
                   "128 MiB free count after 1 MiB reservation");
    pmm_cleanup(&pmm128);

    // 1 GiB map: total 262144 frames, 1 MiB low + 16 MiB high reserved.
    pmm_state_t pmm1g;
    pmm_init_test(&pmm1g, 1024);
    TEST_ASSERT_EQ(pmm1g.total_pages, 262144, "1 GiB = 262144 frames");
    pmm_mark_used(&pmm1g, 0, 1024 * 1024);
    pmm_mark_used(&pmm1g, 0x3F000000u, 16 * 1024 * 1024);
    TEST_ASSERT_EQ(pmm_free_frames(&pmm1g), 262144 - 256 - 4096,
                   "1 GiB free count after low and high reservations");
    pmm_cleanup(&pmm1g);
}

// A hole absent from the map must be non-allocatable; conventional RAM
// described as usable must stay allocatable; the null page must not.
static void test_gap_reservation() {
    printf("\n=== Test: Gap Reservation ===\n");

    pmm_state_t pmm;
    pmm_init_test(&pmm, 16);  // 16 MiB

    // QEMU/SeaBIOS-like map: 0xA0000-0xF0000 is simply absent.
    const test_region_t map[] = {
        { 0x100000, 16 * 1024 * 1024, true  },
        { 0,        0x9FC00,          true  },
        { 0xF0000,  0x100000,         false },
        { 0x9FC00,  0xA0000,          false },
    };

    // Kernel's reservation order: null guard, non-usable entries, gaps.
    pmm_mark_used(&pmm, 0, PMM_FRAME_SIZE);
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (!map[i].usable)
            pmm_mark_used(&pmm, map[i].start, map[i].end - map[i].start);
    }
    reserve_gaps_test(&pmm, map, sizeof(map) / sizeof(map[0]), 16 * 1024 * 1024);

    // Bootloader-owned pointers from the MBI.
    pmm_mark_used(&pmm, 0x10000, 16);  // module descriptor array
    pmm_mark_used(&pmm, 0x20000, 8);   // boot loader name

    TEST_ASSERT(pmm_is_used(&pmm, 0), "Null page stays reserved");
    TEST_ASSERT(!pmm_is_used(&pmm, 1), "0x1000 conventional RAM allocatable");
    TEST_ASSERT(!pmm_is_used(&pmm, 0x9E), "0x9E000 conventional RAM allocatable");
    TEST_ASSERT(pmm_is_used(&pmm, 0x9F), "EBDA reserved from the map");
    TEST_ASSERT(pmm_is_used(&pmm, 0xA0), "0xA0000 hole reserved by gap pass");
    TEST_ASSERT(pmm_is_used(&pmm, 0xEF), "0xEF000 hole reserved by gap pass");
    TEST_ASSERT(pmm_is_used(&pmm, 0xF0), "BIOS reserved from the map");
    TEST_ASSERT(pmm_is_used(&pmm, 0x10), "Module descriptor array reserved");
    TEST_ASSERT(pmm_is_used(&pmm, 0x20), "Boot loader name reserved");
    TEST_ASSERT(!pmm_is_used(&pmm, 0x100), "1 MiB and above still usable");

    // 4096 pages: null(1) + EBDA(1) + gap(80) + BIOS(16) + mods(1) + name(1).
    TEST_ASSERT_EQ(pmm_free_frames(&pmm), 4096 - 100,
                   "Free count after gap and pointer reservations");

    pmm_cleanup(&pmm);
}

// Unsorted, overlapping entries must merge into one union, never leaving
// an allocatable hole inside an overlap.
static void test_gap_union_unsorted_overlap() {
    printf("\n=== Test: Gap Union (unsorted, overlapping) ===\n");

    pmm_state_t pmm;
    pmm_init_test(&pmm, 1);  // 1 MiB managed

    const test_region_t map[] = {
        { 0x5000, 0x6000, true  },
        { 0x1000, 0x3000, false },
        { 0,      0x2000, true  },
        { 0x2000, 0x4000, false },
    };
    reserve_gaps_test(&pmm, map, sizeof(map) / sizeof(map[0]), 0x8000);

    TEST_ASSERT(!pmm_is_used(&pmm, 0), "Union covers page 0");
    TEST_ASSERT(!pmm_is_used(&pmm, 3), "Overlapping entries merge at 0x3000");
    TEST_ASSERT(pmm_is_used(&pmm, 4), "Gap 0x4000-0x5000 reserved");
    TEST_ASSERT(!pmm_is_used(&pmm, 5), "0x5000-0x6000 is described");
    TEST_ASSERT(pmm_is_used(&pmm, 6), "Gap 0x6000-0x8000 reserved");
    TEST_ASSERT(!pmm_is_used(&pmm, 8), "Above max_phys untouched");

    pmm_cleanup(&pmm);
}

// High physical base: QEMU virt riscv64 RAM starts at 0x80000000.  The
// bitmap must be indexed from managed_base, the null-page guard must be a
// no-op (it is below the managed range), and no allocation may ever fall
// below the base.
static void test_high_base() {
    printf("\n=== Test: High Managed Base (0x80000000) ===\n");

    const uint64_t base = 0x80000000ULL;
    const uint64_t mib = 1024 * 1024;
    pmm_state_t pmm;
    pmm_init_test_base(&pmm, 128, base);  // 128 MiB at 0x80000000

    TEST_ASSERT_EQ(pmm.total_pages, 32768, "128 MiB = 32768 frames");
    TEST_ASSERT_EQ(pmm.managed_base, base, "Managed base is RAM start");

    // The kernel's null-page guard is applied to the absolute range
    // [0, 4K); it lies entirely below managed_base and must change nothing.
    pmm_mark_used(&pmm, 0, PMM_FRAME_SIZE);
    TEST_ASSERT_EQ(pmm_free_frames(&pmm), 32768, "Guard below base is a no-op");

    // Kernel-ish reservation at the start of managed RAM.
    pmm_mark_used(&pmm, base, 1 * mib);
    TEST_ASSERT(pmm_is_used(&pmm, 0), "First managed frame reserved");
    TEST_ASSERT_EQ(pmm_free_frames(&pmm), 32768 - 256,
                   "128 MiB free count after 1 MiB reservation");

    // A gap absent from the map above the described region.
    const test_region_t map[] = {
        { base, base + 16 * mib, true },
    };
    reserve_gaps_test(&pmm, map, 1, base + 128 * mib);
    TEST_ASSERT(pmm_is_used(&pmm, (size_t)((base + 16 * mib - base) / PMM_FRAME_SIZE)),
                "Gap above the map is reserved");
    TEST_ASSERT(!pmm_is_used(&pmm, (size_t)((base + 8 * mib - base) / PMM_FRAME_SIZE)),
                "Described region stays allocatable");

    // Self-check against the reservation log (guard is a no-op).
    const test_region_t reserved[] = {
        { 0, PMM_FRAME_SIZE, true },
        { base, base + 1 * mib, true },
        { base + 16 * mib, base + 128 * mib, true },
    };
    TEST_ASSERT(pmm_self_check(&pmm, reserved, 3),
                "Self-check rebuilds the live bitmap");

    // Allocation: never below managed_base, and above the reserved area.
    uint64_t f1 = pmm_alloc_frame(&pmm);
    TEST_ASSERT(f1 >= base + 1 * mib, "Allocation above the reserved area");
    TEST_ASSERT(f1 >= base, "Allocation never below managed_base");
    TEST_ASSERT_EQ(f1 % PMM_FRAME_SIZE, 0, "Frame aligned to 4KB");
    TEST_ASSERT(f1 < base + 128 * mib, "Allocation inside managed RAM");

    // Free and reuse.
    pmm_free_frame(&pmm, f1);
    uint64_t f2 = pmm_alloc_frame(&pmm);
    TEST_ASSERT_EQ(f2, f1, "Freed frame reallocated");

    // Contiguous allocation is also base-relative.
    uint64_t c = pmm_alloc_contiguous(&pmm, 4);
    TEST_ASSERT(c != 0, "Found 4 contiguous frames");
    TEST_ASSERT(c >= base, "Contiguous run above managed_base");
    TEST_ASSERT_EQ(c % PMM_FRAME_SIZE, 0, "Contiguous run page aligned");

    // A frame below the base is ignored by free (never corrupts bitmap 0).
    size_t before = pmm_free_frames(&pmm);
    pmm_free_frame(&pmm, 0x1000);
    TEST_ASSERT_EQ(pmm_free_frames(&pmm), before, "Free below base is ignored");

    pmm_cleanup(&pmm);
}

int main() {
    printf("PMM Allocator Tests\n");
    printf("===================\n");
    
    test_basic_allocation();
    test_double_free();
    test_pool_allocation();
    test_contiguous_allocation();
    test_boundary_conditions();
    test_fragmentation();
    test_bitmap_calculation();
    test_alignment();
    test_mark_used_unaligned();
    test_mark_used_clamped();
    test_reserved_not_allocatable();
    test_free_count();
    test_gap_reservation();
    test_gap_union_unsorted_overlap();
    test_high_base();
    
    printf("\n===================\n");
    printf("Results: %d passed, %d failed\n", tests_passed, tests_failed);
    
    return tests_failed > 0 ? 1 : 0;
}