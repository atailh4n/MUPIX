// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for the real kernel PMM (kernel/mm/pmm.c).
 *
 * Builds the actual kernel source with fakes for the arch memory layout
 * (linker bounds), console and panic.  No allocator logic is mirrored:
 * every assertion drives pmm_alloc()/pmm_free()/pmm_alloc_contiguous()
 * or pmm_get_stats() from the kernel.
 */

#include <kernel/pmm.h>
#include <kernel/console.h>
#include <kernel/panic.h>

#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ------------------------------------------------------------------ */
/* Fake kernel environment                                             */
/* ------------------------------------------------------------------ */

static jmp_buf panic_jmp;
static int panic_expected;
static char panic_msg[160];

void panic(const char *msg)
{
    snprintf(panic_msg, sizeof(panic_msg), "%s", msg ? msg : "(null)");
    if (panic_expected)
        longjmp(panic_jmp, 1);
    fprintf(stderr, "unexpected kernel panic: %s\n", panic_msg);
    exit(1);
}

static unsigned console_warnings;

void console_puts(const char *s)
{
    (void)s;
    console_warnings++;
}

void console_putc(char c)
{
    (void)c;
}

void console_put_hex(uintptr_t value)
{
    (void)value;
}

static phys_addr_t fake_kernel_start = 0x100000;
static phys_addr_t fake_kernel_end   = 0x1F0000;

phys_addr_t arch_kernel_phys_start(void)
{
    return fake_kernel_start;
}

phys_addr_t arch_kernel_phys_end(void)
{
    return fake_kernel_end;
}

/* ------------------------------------------------------------------ */
/* Test harness                                                        */
/* ------------------------------------------------------------------ */

static int checks;
static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            failures++;                                                      \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
        }                                                                    \
    } while (0)

#define CHECK_EQ(a, b)                                                       \
    do {                                                                     \
        const unsigned long long _a = (unsigned long long)(a);               \
        const unsigned long long _b = (unsigned long long)(b);               \
        checks++;                                                            \
        if (_a != _b) {                                                      \
            failures++;                                                      \
            printf("  FAIL %s:%d: %s == %llu, expected %s == %llu\n",        \
                   __FILE__, __LINE__, #a, _a, #b, _b);                      \
        }                                                                    \
    } while (0)

#define PAGE PMM_FRAME_SIZE

static bool in_range(phys_addr_t addr, phys_addr_t lo, phys_addr_t hi)
{
    return addr >= lo && addr < hi;
}

/* ------------------------------------------------------------------ */
/* Main fixture: low RAM + hole + 7 MiB + reserved hole + 16 MiB       */
/* ------------------------------------------------------------------ */

static boot_mem_region_t main_regions[] = {
    { 0x000000, 0x0A0000, true  }, /* conventional low RAM */
    { 0x0A0000, 0x100000, false }, /* VGA / option ROM hole */
    { 0x100000, 0x800000, true  }, /* kernel image lives here */
    { 0x800000, 0x1000000, false }, /* firmware-reserved hole */
    { 0x1000000, 0x2000000, true }, /* 16 MiB usable */
};

static pmm_reserved_region_t main_reserved[] = {
    { 0x200000, 0x210000 }, /* bootloader-owned module range */
};

static const boot_memmap_t main_map = {
    .regions = main_regions,
    .region_count = sizeof(main_regions) / sizeof(main_regions[0]),
    .reserved = main_reserved,
    .reserved_count = sizeof(main_reserved) / sizeof(main_reserved[0]),
};

#define MAIN_TOTAL_FRAMES   8192u /* 32 MiB */
#define MAIN_KERNEL_FRAMES  240u  /* 0x100000..0x1F0000 */
#define MAIN_BOOT_RESERVED  16u   /* 0x200000..0x210000 */
/*
 * Frames that can never be handed out: null guard, VGA hole, kernel
 * image, firmware hole and the bootloader module range.  The early
 * page-table pool is subtracted from the bitmap as used, but its frames
 * are still allocatable through pmm_alloc(), so pmm_free_frames() counts
 * them as free.
 */
#define MAIN_UNAVAILABLE_FRAMES                                               \
    (1u /* null guard */ + 96u /* 0xA0000..0x100000 */ +                     \
     MAIN_KERNEL_FRAMES + 2048u /* 0x800000..0x1000000 */ +                   \
     MAIN_BOOT_RESERVED)
#define MAIN_FREE_AFTER_INIT (MAIN_TOTAL_FRAMES - MAIN_UNAVAILABLE_FRAMES)

static bool main_reserved_frame(phys_addr_t addr)
{
    return addr == 0
        || in_range(addr, 0x0A0000, 0x100000)
        || in_range(addr, 0x100000, 0x1F0000)
        || in_range(addr, 0x200000, 0x210000)
        || in_range(addr, 0x800000, 0x1000000);
}

static void init_main(void)
{
    fake_kernel_start = 0x100000;
    fake_kernel_end   = 0x1F0000;
    memset(panic_msg, 0, sizeof(panic_msg));
    panic_expected = 0;
    pmm_init(&main_map);
}

static void test_boot_accounting(void)
{
    printf("test: boot accounting and reserved ranges\n");
    init_main();

    const pmm_stats_t stats = pmm_get_stats();
    CHECK_EQ(pmm_managed_base(), 0);
    CHECK_EQ(pmm_total_frames(), MAIN_TOTAL_FRAMES);
    CHECK_EQ(stats.total_frames, MAIN_TOTAL_FRAMES);
    CHECK_EQ(stats.free_frames, MAIN_FREE_AFTER_INIT);
    CHECK_EQ(stats.used_frames, MAIN_UNAVAILABLE_FRAMES);
    CHECK_EQ(stats.used_frames + stats.free_frames, stats.total_frames);
    CHECK_EQ(stats.unmanaged_bytes, 0);
    CHECK_EQ(pmm_max_phys(), 0x2000000);
    CHECK_EQ(pmm_free_frames(), MAIN_FREE_AFTER_INIT);
}

static void test_exhaust_and_oom(void)
{
    printf("test: full allocation sweep, reserved frames and OOM\n");
    init_main();

    static phys_addr_t allocated[MAIN_TOTAL_FRAMES];
    static uint8_t seen[MAIN_TOTAL_FRAMES / 8];
    memset(seen, 0, sizeof(seen));

    size_t count = 0;
    bool all_valid = true;
    bool all_unique = true;
    bool none_reserved = true;

    for (;;)
    {
        const phys_addr_t frame = pmm_alloc();
        if (frame == 0)
            break;

        if (count >= MAIN_TOTAL_FRAMES)
        {
            all_valid = false;
            break;
        }
        allocated[count++] = frame;

        if ((frame & (PAGE - 1)) != 0 || frame >= pmm_max_phys())
            all_valid = false;
        if (main_reserved_frame(frame))
            none_reserved = false;

        const size_t page = (size_t)((frame - pmm_managed_base()) / PAGE);
        if (page >= MAIN_TOTAL_FRAMES ||
            (seen[page / 8] & (uint8_t)(1u << (page % 8))))
            all_unique = false;
        else
            seen[page / 8] |= (uint8_t)(1u << (page % 8));
    }

    CHECK(all_valid);
    CHECK(all_unique);
    CHECK(none_reserved);
    CHECK_EQ(count, MAIN_FREE_AFTER_INIT);

    /* Exhaustion is a NULL/0 result, never a panic. */
    CHECK_EQ(pmm_alloc(), 0);
    CHECK_EQ(pmm_alloc_contiguous(1, &(phys_addr_t){ 0 }), false);
    CHECK_EQ(pmm_free_frames(), 0);
    CHECK_EQ(pmm_get_stats().free_frames, 0);

    /* Freeing every frame restores the exact initial accounting. */
    bool freed_all = true;
    for (size_t i = 0; i < count; i++)
        if (!pmm_free(allocated[i]))
            freed_all = false;

    CHECK(freed_all);
    CHECK_EQ(pmm_free_frames(), MAIN_FREE_AFTER_INIT);
    CHECK_EQ(pmm_get_stats().used_frames, MAIN_UNAVAILABLE_FRAMES);

    /* A freed frame is reused immediately rather than re-scanning. */
    const phys_addr_t a = pmm_alloc();
    const phys_addr_t b = pmm_alloc();
    const phys_addr_t c = pmm_alloc();
    CHECK(a != 0 && b != 0 && c != 0);
    CHECK(pmm_free(b));
    CHECK_EQ(pmm_free_frames(), MAIN_FREE_AFTER_INIT - 2);
    CHECK_EQ(pmm_alloc(), b);
    CHECK(pmm_free(a));
    CHECK(pmm_free(b));
    CHECK(pmm_free(c));
    CHECK_EQ(pmm_free_frames(), MAIN_FREE_AFTER_INIT);
}

static void test_free_validation(void)
{
    printf("test: free validation (unaligned / out of range / double)\n");
    init_main();

    const size_t baseline = pmm_free_frames();

    /* Null attractor and out-of-range addresses are refused. */
    CHECK(!pmm_free(0));
    CHECK(!pmm_free(pmm_max_phys()));
    CHECK(!pmm_free(pmm_max_phys() + PAGE));

    const phys_addr_t frame = pmm_alloc();
    CHECK(frame != 0);
    CHECK_EQ(pmm_free_frames(), baseline - 1);

    /* Misaligned frees inside a valid frame are refused, bitmap unchanged. */
    const unsigned warnings_before = console_warnings;
    CHECK(!pmm_free(frame + 1));
    CHECK(!pmm_free(frame + 2048));
    CHECK(!pmm_free(frame + PAGE - 1));
    CHECK_EQ(pmm_free_frames(), baseline - 1);
    CHECK(console_warnings > warnings_before);

    /* Correct free succeeds once; a second free is refused and leaves the
     * bitmap untouched. */
    CHECK(pmm_free(frame));
    CHECK_EQ(pmm_free_frames(), baseline);
    CHECK(!pmm_free(frame));
    CHECK_EQ(pmm_free_frames(), baseline);
}

static void test_contiguous(void)
{
    printf("test: contiguous allocation\n");
    init_main();

    const size_t baseline = pmm_free_frames();
    phys_addr_t addr = 1;

    CHECK(!pmm_alloc_contiguous(0, &addr));
    CHECK(!pmm_alloc_contiguous(4, NULL));
    CHECK(!pmm_alloc_contiguous(pmm_total_frames() + 1, &addr));

    CHECK(pmm_alloc_contiguous(16, &addr));
    CHECK_EQ(addr % PAGE, 0);
    CHECK(addr >= pmm_managed_base() && addr < pmm_max_phys());
    CHECK_EQ(pmm_free_frames(), baseline - 16);

    for (size_t i = 0; i < 16; i++)
    {
        const phys_addr_t frame = addr + (phys_addr_t)i * PAGE;
        CHECK(!main_reserved_frame(frame));
        CHECK(pmm_free(frame));
    }
    CHECK_EQ(pmm_free_frames(), baseline);

    /* Largest run in this map is the 16 MiB region: 4096 frames. */
    CHECK(!pmm_alloc_contiguous(4097, &addr));
    CHECK(pmm_alloc_contiguous(4096, &addr));
    CHECK_EQ(addr, 0x1000000);
    CHECK_EQ(pmm_free_frames(), baseline - 4096);
    for (size_t i = 0; i < 4096; i++)
        CHECK(pmm_free(addr + (phys_addr_t)i * PAGE));
    CHECK_EQ(pmm_free_frames(), baseline);
}

static void test_mark_used(void)
{
    printf("test: runtime pmm_mark_used\n");
    init_main();

    static phys_addr_t allocated[MAIN_TOTAL_FRAMES];
    const phys_addr_t marked = 0x210000;

    pmm_mark_used(marked, 2 * PAGE);
    CHECK_EQ(pmm_free_frames(), MAIN_FREE_AFTER_INIT - 2);

    size_t count = 0;
    bool hit_marked = false;
    for (;;)
    {
        const phys_addr_t frame = pmm_alloc();
        if (frame == 0)
            break;
        if (frame == marked || frame == marked + PAGE)
            hit_marked = true;
        allocated[count++] = frame;
    }
    CHECK(!hit_marked);
    CHECK_EQ(count, MAIN_FREE_AFTER_INIT - 2);
}

/* ------------------------------------------------------------------ */
/* Offset managed_base (riscv64-style RAM starting above zero)         */
/* ------------------------------------------------------------------ */

static void test_offset_base(void)
{
    printf("test: managed_base offset (riscv64-style)\n");

    boot_mem_region_t regions[] = {
        { 0x10000000, 0x10800000, true }, /* 8 MiB at 256 MiB */
    };
    const boot_memmap_t map = {
        .regions = regions,
        .region_count = 1,
        .reserved = NULL,
        .reserved_count = 0,
    };

    fake_kernel_start = 0x10000000;
    fake_kernel_end   = 0x10200000; /* 2 MiB image */
    pmm_init(&map);

    CHECK_EQ(pmm_managed_base(), 0x10000000);
    CHECK_EQ(pmm_total_frames(), 2048);
    CHECK_EQ(pmm_get_stats().used_frames, 512);
    CHECK_EQ(pmm_free_frames(), 2048 - 512);

    const phys_addr_t frame = pmm_alloc();
    CHECK(frame >= 0x10000000 && frame < 0x10800000);
    CHECK_EQ(frame % PAGE, 0);

    /* Below managed_base, outside the managed end, unaligned, zero. */
    CHECK(!pmm_free(0x0FFFF000));
    CHECK(!pmm_free(0));
    CHECK(!pmm_free(0x10800000));
    CHECK(!pmm_free(frame + 1));
    CHECK(pmm_free(frame));
}

/* ------------------------------------------------------------------ */
/* Clamping above the direct-map window                                */
/* ------------------------------------------------------------------ */

#ifdef TEST_WIDE_PMM
static phys_addr_t bitmap_start;

void *test_phys_to_virt(phys_addr_t p)
{
    /* Only the bitmap and the self-check copy need actual backing. */
    static _Alignas(4096) unsigned char backing[2 << 20];
    bitmap_start = p;
    return backing;
}

static void test_wide_map(void)
{
    printf("test: sparse RAM, bitmap growth, high reservations and fallback\n");
    const phys_addr_t end = 24ULL << 30;
    boot_mem_region_t regions[] = {
        { 0, 4 << 20, true },
        { end - 8 * PAGE, end, true },
    };
    const pmm_reserved_region_t reserved[] = {
        { 0, 1 << 20 },
        { end - 2 * PAGE, end - PAGE },
    };
    const boot_memmap_t map = { regions, 2, reserved, 2 };
    fake_kernel_start = 1 << 20;
    fake_kernel_end = 2 << 20;
    pmm_init(&map);
    CHECK_EQ(pmm_max_phys(), end);
    CHECK_EQ(bitmap_start, 2 << 20);
    CHECK_EQ(pmm_get_stats().unmanaged_bytes, 0);
    /* 192 pages per bitmap for 24 GiB, plus 192 for the self-check copy. */
    CHECK_EQ(pmm_free_frames(), 512 - 2 * 192 + 7);
    CHECK(!pmm_free(bitmap_start));
    CHECK(!pmm_free(bitmap_start + 383 * PAGE));
    unsigned low = 0, high = 0;
    for (phys_addr_t f; (f = pmm_alloc()) != 0; )
    {
        if (in_range(f, bitmap_start + 384 * PAGE, 4 << 20))
            low++;
        else if (in_range(f, end - 8 * PAGE, end) && f != end - 2 * PAGE)
            high++;
        else
            CHECK(false);
    }
    CHECK_EQ(low, 128);
    CHECK_EQ(high, 7);

    regions[0].end = fake_kernel_end + 4 * PAGE;
    bitmap_start = 0;
    pmm_init(&map);
    CHECK_EQ(bitmap_start, 0);
    CHECK_EQ(pmm_free_frames(), 4);
    CHECK_EQ(pmm_max_phys(), 1ULL << 30);
    CHECK_EQ(pmm_get_stats().unmanaged_bytes, end - (1ULL << 30));

    /* Multi-region fallback: first region (<1 GiB) has only 4 free pages,
     * second region at 2 GiB has 512 free pages -> dynamic bitmap lands at
     * 2 GiB and all 24 GiB stay managed with zero unmanaged RAM. */
    boot_mem_region_t multi_regions[] = {
        { 0, fake_kernel_end + 4 * PAGE, true },
        { 2ULL << 30, (2ULL << 30) + (2ULL << 20), true },
        { end - 8 * PAGE, end, true },
    };
    const boot_memmap_t multi_map = { multi_regions, 3, reserved, 2 };
    bitmap_start = 0;
    pmm_init(&multi_map);
    CHECK_EQ(pmm_max_phys(), end);
    CHECK_EQ(bitmap_start, 2ULL << 30);
    CHECK_EQ(pmm_get_stats().unmanaged_bytes, 0);
    CHECK_EQ(pmm_free_frames(), 4 + (512 - 2 * 192) + 7);
}
#else
static void test_direct_map_clamp(void)
{
    printf("test: RAM above the direct-map window is unmanaged\n");

    boot_mem_region_t regions[] = {
        { 0x00000000, 0x50000000, true }, /* 1.25 GiB */
    };
    const boot_memmap_t map = {
        .regions = regions,
        .region_count = 1,
        .reserved = NULL,
        .reserved_count = 0,
    };

    fake_kernel_start = 0x100000;
    fake_kernel_end   = 0x200000;
    pmm_init(&map);

    const pmm_stats_t stats = pmm_get_stats();
    const phys_addr_t direct_limit = 0x38000000u;
    CHECK_EQ(pmm_max_phys(), direct_limit);
    CHECK_EQ(stats.total_frames, direct_limit / PAGE);
    CHECK_EQ(stats.unmanaged_bytes, 0x50000000u - direct_limit);

    const phys_addr_t frame = pmm_alloc();
    CHECK(frame != 0 && frame < direct_limit);
    CHECK(pmm_free(frame));
}

#endif

static void test_invalid_init_panics(void)
{
    printf("test: invalid memory maps panic\n");

    panic_expected = 1;

    if (setjmp(panic_jmp) == 0)
    {
        pmm_init(NULL);
        CHECK(false);
    }
    else
    {
        CHECK(strlen(panic_msg) != 0);
    }

    boot_mem_region_t regions[PMM_MAX_REGIONS + 1];
    memset(regions, 0, sizeof(regions));
    const boot_memmap_t too_many = {
        .regions = regions,
        .region_count = PMM_MAX_REGIONS + 1,
        .reserved = NULL,
        .reserved_count = 0,
    };

    if (setjmp(panic_jmp) == 0)
    {
        pmm_init(&too_many);
        CHECK(false);
    }
    else
    {
        CHECK(strlen(panic_msg) != 0);
    }

    panic_expected = 0;
}

/* ------------------------------------------------------------------ */
/* Allocation performance measurement                                  */
/* ------------------------------------------------------------------ */

static void bench_alloc_free(void)
{
    printf("test: allocation/free performance measurement\n");
    init_main();

    static phys_addr_t frames[MAIN_TOTAL_FRAMES];
    const size_t baseline = pmm_free_frames();
    const int cycles = 10;
    size_t total_ops = 0;

    const clock_t t0 = clock();

    for (int c = 0; c < cycles; c++)
    {
        size_t n = 0;
        for (;;)
        {
            const phys_addr_t f = pmm_alloc();
            if (f == 0)
                break;
            frames[n++] = f;
        }
        total_ops += n;
        for (size_t i = 0; i < n; i++)
            pmm_free(frames[i]);
        CHECK_EQ(pmm_free_frames(), baseline);
    }

    const clock_t t1 = clock();

    const double sec = (double)(t1 - t0) / (double)CLOCKS_PER_SEC;
    const double ns_per_pair = sec * 1e9 / (double)total_ops;

    printf("  %d cycles x %zu frames = %zu alloc+free pairs in %.3f ms "
           "(%.0f ns/pair)\n",
           cycles, baseline, total_ops, sec * 1e3, ns_per_pair);
}

int main(void)
{
    test_boot_accounting();
    test_exhaust_and_oom();
    test_free_validation();
    test_contiguous();
    test_mark_used();
    test_offset_base();
#ifdef TEST_WIDE_PMM
    test_wide_map();
#else
    test_direct_map_clamp();
#endif
    test_invalid_init_panics();
    bench_alloc_free();

    printf("\n%d checks, %d failures\n", checks, failures);
    if (failures != 0)
    {
        printf("PMM tests FAILED\n");
        return 1;
    }
    printf("PMM tests PASSED\n");
    return 0;
}
