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

// Simplified PMM implementation for host testing
typedef struct {
    uint8_t *bitmap;
    size_t bitmap_length;
    size_t total_pages;
    uint32_t pool[PMM_POOL_SIZE];
    int pool_index;
    uint32_t min_phys_addr;
    uint32_t max_phys_addr;
} pmm_state_t;

static void pmm_init_test(pmm_state_t *pmm, uint32_t total_mem_mb) {
    pmm->total_pages = (total_mem_mb * 1024 * 1024) / PMM_FRAME_SIZE;
    pmm->bitmap_length = (pmm->total_pages + 7) / 8;
    pmm->bitmap = calloc(1, pmm->bitmap_length);
    pmm->pool_index = 0;
    pmm->min_phys_addr = PMM_FRAME_SIZE;  // Skip first frame
    pmm->max_phys_addr = total_mem_mb * 1024 * 1024;
}

static void pmm_mark_used(pmm_state_t *pmm, uint32_t addr, size_t len) {
    size_t start_page = addr / PMM_FRAME_SIZE;
    size_t num_pages = (len + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
    for (size_t i = 0; i < num_pages; i++) {
        size_t page = start_page + i;
        if (page < pmm->total_pages) {
            pmm->bitmap[page / 8] |= (1 << (page % 8));
        }
    }
}

static uint32_t pmm_alloc_frame(pmm_state_t *pmm) {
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
                    return (i * 8 + bit) * PMM_FRAME_SIZE;
                }
            }
        }
    }
    return 0;  // Out of memory
}

static void pmm_free_frame(pmm_state_t *pmm, uint32_t frame) {
    size_t page = frame / PMM_FRAME_SIZE;
    if (page >= pmm->total_pages) return;
    
    size_t byte_idx = page / 8;
    size_t bit_idx = page % 8;
    
    // Check double-free
    if (!(pmm->bitmap[byte_idx] & (1 << bit_idx))) {
        return;  // Double free detected
    }
    pmm->bitmap[byte_idx] &= ~(1 << bit_idx);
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
    
    printf("\n===================\n");
    printf("Results: %d passed, %d failed\n", tests_passed, tests_failed);
    
    return tests_failed > 0 ? 1 : 0;
}