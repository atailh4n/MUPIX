// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * Host test for the real per-task VMA list (kernel/mm/vma.c).
 *
 * kmalloc/kfree are the only kernel dependencies of vma.c; they are
 * mapped onto the host allocator here.  Object references are NOT taken
 * or dropped by the list code, so a fake object pointer is enough to
 * exercise the shm no-split rule.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>

#include <kernel/vma.h>

void *kmalloc(size_t size) { return malloc(size); }
void kfree(void *ptr) { free(ptr); }

static int failures;
static int checks;

#define CHECK(cond)                                                          \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
            failures++;                                                      \
        }                                                                    \
    } while (0)

#define PAGE 0x1000u

static int count(vma_t *l)
{
    int n = 0;
    for (; l; l = l->next)
        n++;
    return n;
}

static void test_add_merge_overlap(void)
{
    vma_t *l = NULL;

    CHECK(vma_add(&l, 0x10000, 0x12000, VMA_PROT_READ, 0, VMA_KIND_ANON, NULL) == 0);
    CHECK(vma_add(&l, 0x12000, 0x14000, VMA_PROT_READ, 0, VMA_KIND_ANON, NULL) == 0);
    /* adjacent and compatible: one merged node */
    CHECK(count(l) == 1);
    CHECK(l->start == 0x10000 && l->end == 0x14000);

    /* overlap both from the left and from the right */
    CHECK(vma_add(&l, 0x13000, 0x15000, VMA_PROT_READ, 0, VMA_KIND_ANON, NULL) == -1);
    CHECK(vma_add(&l, 0x0F000, 0x11000, VMA_PROT_READ, 0, VMA_KIND_ANON, NULL) == -1);

    /* different protection: adjacent but not merged */
    CHECK(vma_add(&l, 0x14000, 0x15000, VMA_PROT_WRITE, 0, VMA_KIND_ANON, NULL) == 0);
    CHECK(count(l) == 2);

    /* invalid ranges */
    CHECK(vma_add(&l, 0x20000, 0x20000, 0, 0, VMA_KIND_ANON, NULL) == -1);
    CHECK(vma_add(NULL, 0x20000, 0x21000, 0, 0, VMA_KIND_ANON, NULL) == -1);

    vma_destroy_all(l);
}

static void test_find(void)
{
    vma_t *l = NULL;

    CHECK(vma_add(&l, 0x10000, 0x12000, VMA_PROT_READ, 0, VMA_KIND_ANON, NULL) == 0);
    CHECK(vma_add(&l, 0x30000, 0x32000, VMA_PROT_READ, 0, VMA_KIND_ANON, NULL) == 0);

    CHECK(vma_find(l, 0x10000) != NULL);
    CHECK(vma_find(l, 0x11FFF) != NULL);
    CHECK(vma_find(l, 0x12000) == NULL); /* end is exclusive */
    CHECK(vma_find(l, 0x20000) == NULL); /* hole */
    CHECK(vma_find(l, 0x30FFF) != NULL);
    CHECK(vma_find(l, 0x33000) == NULL);

    CHECK(vma_find_overlap(l, 0x11000, 0x31000) != NULL);
    CHECK(vma_find_overlap(l, 0x12000, 0x30000) == NULL);
    CHECK(vma_find_overlap(l, 0x40000, 0x41000) == NULL);

    vma_destroy_all(l);
}

/* Remove [0x12000,0x14000) from one [0x10000,0x18000) node. */
static void test_remove_middle(void)
{
    vma_t *l = NULL, *removed = NULL;

    CHECK(vma_add(&l, 0x10000, 0x18000, VMA_PROT_READ, 0, VMA_KIND_ANON, NULL) == 0);
    CHECK(vma_remove_range(&l, 0x12000, 0x14000, &removed) == 0);

    CHECK(count(l) == 2);
    CHECK(l->start == 0x10000 && l->end == 0x12000);
    CHECK(l->next->start == 0x14000 && l->next->end == 0x18000);

    CHECK(count(removed) == 1);
    CHECK(removed->start == 0x12000 && removed->end == 0x14000);

    vma_destroy_all(removed);
    vma_destroy_all(l);
}

static void test_remove_head(void)
{
    vma_t *l = NULL, *removed = NULL;

    CHECK(vma_add(&l, 0x10000, 0x18000, VMA_PROT_READ, 0, VMA_KIND_ANON, NULL) == 0);
    CHECK(vma_remove_range(&l, 0x10000, 0x12000, &removed) == 0);

    CHECK(count(l) == 1);
    CHECK(l->start == 0x12000 && l->end == 0x18000);
    CHECK(count(removed) == 1);
    CHECK(removed->start == 0x10000 && removed->end == 0x12000);

    vma_destroy_all(removed);
    vma_destroy_all(l);
}

static void test_remove_tail(void)
{
    vma_t *l = NULL, *removed = NULL;

    CHECK(vma_add(&l, 0x10000, 0x18000, VMA_PROT_READ, 0, VMA_KIND_ANON, NULL) == 0);
    CHECK(vma_remove_range(&l, 0x16000, 0x18000, &removed) == 0);

    CHECK(count(l) == 1);
    CHECK(l->start == 0x10000 && l->end == 0x16000);
    CHECK(count(removed) == 1);
    CHECK(removed->start == 0x16000 && removed->end == 0x18000);

    vma_destroy_all(removed);
    vma_destroy_all(l);
}

static void test_remove_full(void)
{
    vma_t *l = NULL, *removed = NULL;

    CHECK(vma_add(&l, 0x10000, 0x12000, VMA_PROT_READ, 0, VMA_KIND_ANON, NULL) == 0);
    CHECK(vma_add(&l, 0x14000, 0x16000, VMA_PROT_READ, 0, VMA_KIND_ANON, NULL) == 0);
    CHECK(vma_remove_range(&l, 0x10000, 0x16000, &removed) == 0);

    CHECK(l == NULL);
    CHECK(count(removed) == 2);

    vma_destroy_all(removed);
}

/* A shm-backed node owns one object reference and may not be split. */
static void test_shm_no_split(void)
{
    vma_t *l = NULL, *removed = NULL;
    struct object_header *fake = (struct object_header *)0x1;

    CHECK(vma_add(&l, 0x10000, 0x12000, VMA_PROT_READ, 0, VMA_KIND_SHM, fake) == 0);

    CHECK(vma_remove_range(&l, 0x10000, 0x11000, &removed) == -1);
    CHECK(removed == NULL);
    CHECK(count(l) == 1);
    CHECK(l->start == 0x10000 && l->end == 0x12000);

    CHECK(vma_remove_range(&l, 0x10000, 0x12000, &removed) == 0);
    CHECK(l == NULL);
    CHECK(count(removed) == 1 && removed->object == fake);

    vma_destroy_all(removed);
}

static void test_protect(void)
{
    vma_t *l = NULL;

    CHECK(vma_add(&l, 0x10000, 0x18000, VMA_PROT_READ, 0, VMA_KIND_ANON, NULL) == 0);
    CHECK(vma_protect_range(&l, 0x12000, 0x14000, VMA_PROT_WRITE) == 0);

    /* three pieces: R / W / R */
    CHECK(count(l) == 3);
    CHECK(vma_find(l, 0x11000)->prot == VMA_PROT_READ);
    CHECK(vma_find(l, 0x13000)->prot == VMA_PROT_WRITE);
    CHECK(vma_find(l, 0x15000)->prot == VMA_PROT_READ);

    /* a gap is refused */
    CHECK(vma_protect_range(&l, 0x10000, 0x20000, VMA_PROT_READ) == -1);

    /* whole range back to READ: coalesces into one node */
    CHECK(vma_protect_range(&l, 0x10000, 0x18000, VMA_PROT_READ) == 0);
    CHECK(count(l) == 1);

    vma_destroy_all(l);
}

static void test_clone_independent(void)
{
    vma_t *src = NULL, *dst = NULL;
    struct object_header *fake = (struct object_header *)0x1;

    CHECK(vma_add(&src, 0x10000, 0x12000, VMA_PROT_READ, 0, VMA_KIND_ANON, NULL) == 0);
    CHECK(vma_add(&src, 0x14000, 0x16000, VMA_PROT_WRITE, 0, VMA_KIND_ANON, NULL) == 0);
    /* shm nodes are not inherited by fork */
    CHECK(vma_add(&src, 0x18000, 0x1A000, VMA_PROT_READ, 0, VMA_KIND_SHM, fake) == 0);

    CHECK(vma_clone(src, &dst) == 0);
    CHECK(count(dst) == 2);
    CHECK(vma_find(dst, 0x10000) != NULL);
    CHECK(vma_find(dst, 0x18000) == NULL);

    /* mutate the clone: the source must not change */
    vma_find(dst, 0x10000)->prot = VMA_PROT_EXEC;
    CHECK(vma_find(src, 0x10000)->prot == VMA_PROT_READ);

    vma_destroy_all(dst);
    CHECK(count(src) == 3);

    vma_destroy_all(src);
}

int main(void)
{
    printf("Running VMA tests...\n");

    test_add_merge_overlap();
    test_find();
    test_remove_middle();
    test_remove_head();
    test_remove_tail();
    test_remove_full();
    test_shm_no_split();
    test_protect();
    test_clone_independent();

    printf("VMA: %d checks, %d failure(s)\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
