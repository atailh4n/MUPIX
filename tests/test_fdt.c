// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side tests for the FDT parser (kernel/fdt/fdt.c).
 *
 * Blobs are assembled by hand so the valid trees and every malformed case
 * are fully controlled.  Malformed inputs must return an error and never
 * read outside the structure or strings block.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <kernel/fdt.h>

static int tests_passed;
static int tests_failed;

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (cond) {                                                            \
            printf("  PASS: %s\n", msg);                                        \
            tests_passed++;                                                    \
        } else {                                                               \
            printf("  FAIL: %s\n", msg);                                        \
            tests_failed++;                                                    \
        }                                                                      \
    } while (0)

#define BUF_SIZE 8192

struct builder
{
    uint8_t buf[BUF_SIZE];
    uint32_t len;
    uint8_t strings[BUF_SIZE];
    uint32_t slen;
    uint32_t last_prop_len_off;
};

static void raw_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void b_put32(struct builder *b, uint32_t v)
{
    raw_put32(b->buf + b->len, v);
    b->len += 4;
}

static void b_bytes(struct builder *b, const void *p, uint32_t n)
{
    memcpy(b->buf + b->len, p, n);
    b->len += n;
}

static void b_pad(struct builder *b)
{
    while (b->len & 3u)
        b->buf[b->len++] = 0;
}

static void b_reset(struct builder *b)
{
    memset(b, 0, sizeof(*b));
    b->len = 40; /* header is filled in by b_finish() */
}

static uint32_t b_intern(struct builder *b, const char *s)
{
    uint32_t i = 0;
    size_t n = strlen(s) + 1;

    while (i < b->slen)
    {
        if (strcmp((const char *)b->strings + i, s) == 0)
            return i;
        i += (uint32_t)strlen((const char *)b->strings + i) + 1;
    }
    memcpy(b->strings + b->slen, s, n);
    b->slen += (uint32_t)n;
    return i;
}

static void b_begin(struct builder *b, const char *name)
{
    size_t n = strlen(name) + 1;

    b_put32(b, 1); /* FDT_BEGIN_NODE */
    b_bytes(b, name, (uint32_t)n);
    b_pad(b);
}

static void b_end_node(struct builder *b)
{
    b_put32(b, 2); /* FDT_END_NODE */
}

static void b_prop(struct builder *b, const char *name, const void *data,
                   uint32_t len)
{
    b_put32(b, 3); /* FDT_PROP */
    b->last_prop_len_off = b->len;
    b_put32(b, len);
    b_put32(b, b_intern(b, name));
    b_bytes(b, data, len);
    b_pad(b);
}

static void b_prop_str(struct builder *b, const char *name, const char *value)
{
    b_prop(b, name, value, (uint32_t)strlen(value) + 1);
}

static void b_prop_u32(struct builder *b, const char *name, uint32_t value)
{
    uint8_t v[4];

    raw_put32(v, value);
    b_prop(b, name, v, sizeof(v));
}

static void b_prop_cells(struct builder *b, const char *name,
                         const uint32_t *cells, uint32_t count)
{
    uint8_t v[16];
    uint32_t i;

    for (i = 0; i < count; i++)
        raw_put32(v + i * 4, cells[i]);
    b_prop(b, name, v, count * 4);
}

static uint32_t b_finish(struct builder *b)
{
    uint32_t struct_size, off_strings, total;

    b_put32(b, 9); /* FDT_END */
    struct_size = b->len - 40;
    off_strings = b->len;
    memcpy(b->buf + off_strings, b->strings, b->slen);
    total = off_strings + b->slen;

    raw_put32(b->buf + 0, 0xd00dfeed);
    raw_put32(b->buf + 4, total);
    raw_put32(b->buf + 8, 40); /* off_dt_struct */
    raw_put32(b->buf + 12, off_strings);
    raw_put32(b->buf + 16, 0); /* off_mem_rsvmap (unused) */
    raw_put32(b->buf + 20, 17);
    raw_put32(b->buf + 24, 16);
    raw_put32(b->buf + 28, 0);
    raw_put32(b->buf + 32, b->slen);
    raw_put32(b->buf + 36, struct_size);
    return total;
}

/* A QEMU-virt-like tree: root, /memory, an ns16550a UART and a PLIC. */
static uint32_t build_tree(struct builder *b, int one_cell, int multi_compat)
{
    static const uint32_t mem2[4] = {0, 0x80000000u, 0, 0x08000000u};
    static const uint32_t mem1[2] = {0x80000000u, 0x08000000u};
    static const uint32_t uart[4] = {0, 0x10000000u, 0, 0x100};
    static const uint32_t plic[4] = {0, 0x0c000000u, 0, 0x600000};
    static const char multi[] = "foo,bar\0ns16550a";

    b_reset(b);
    b_begin(b, "");
    b_prop_u32(b, "#address-cells", one_cell ? 1 : 2);
    b_prop_u32(b, "#size-cells", one_cell ? 1 : 2);
    b_prop_str(b, "compatible", "riscv-virtio");

    b_begin(b, "memory@80000000");
    b_prop_str(b, "device_type", "memory");
    if (one_cell)
        b_prop_cells(b, "reg", mem1, 2);
    else
        b_prop_cells(b, "reg", mem2, 4);
    b_end_node(b);

    b_begin(b, "serial@10000000");
    if (multi_compat)
        b_prop(b, "compatible", multi, (uint32_t)sizeof(multi));
    else
        b_prop_str(b, "compatible", "ns16550a");
    b_prop_cells(b, "reg", uart, 4);
    b_end_node(b);

    b_begin(b, "interrupt-controller@c000000");
    b_prop_str(b, "compatible", "sifive,plic-1.0.0");
    b_prop_cells(b, "reg", plic, 4);
    b_end_node(b);

    b_begin(b, "cpus");
    b_prop_u32(b, "timebase-frequency", 10000000);
    b_begin(b, "cpu@0");
    b_prop_str(b, "compatible", "riscv");
    b_end_node(b);
    b_end_node(b);

    b_begin(b, "chosen");
    b_prop_str(b, "bootargs", "console=ttyS0 fault");
    b_end_node(b);

    b_end_node(b);
    return b_finish(b);
}

static void test_valid_tree(void)
{
    struct builder b;
    uint32_t total = build_tree(&b, 0, 0);
    uint32_t node, len;
    const void *prop;

    printf("valid tree\n");
    CHECK(fdt_init(b.buf) == 0, "init accepts a valid blob");
    CHECK(fdt_root_offset() == 0, "root offset is 0");

    prop = fdt_get_prop(fdt_root_offset(), "#address-cells", &len);
    CHECK(prop && len == 4 && fdt_read_bits32(prop, 0) == 2, "root cells");

    CHECK(fdt_find_device_type("memory", &node) == 0, "find /memory");
    prop = fdt_get_prop(node, "reg", &len);
    CHECK(prop && len == 16, "memory reg is four cells");
    CHECK(fdt_read_bits32(prop, 1) == 0x80000000u, "memory base (BE cell)");
    CHECK(fdt_read_bits32(prop, 3) == 0x08000000u, "memory size");

    CHECK(fdt_find_compatible("ns16550a", &node) == 0, "find UART");
    prop = fdt_get_prop(node, "reg", &len);
    CHECK(prop && fdt_read_bits32(prop, 1) == 0x10000000u, "UART base");

    CHECK(fdt_find_compatible("riscv,missing", &node) == -1,
          "absent compatible returns -1");
    CHECK(fdt_find_compatible("ns16550", &node) == -1,
          "prefix does not match a compatible string");
    CHECK(fdt_get_prop(node, "nope", &len) == NULL, "missing property is NULL");
    CHECK(total == 0 || total <= BUF_SIZE, "blob fits the builder buffer");
}

static void test_paths_and_cells(void)
{
    struct builder b;
    uint32_t node, len, addr_cells, size_cells;
    const void *prop;

    printf("path lookup and multi-cell values\n");
    build_tree(&b, 0, 0);
    CHECK(fdt_init(b.buf) == 0, "init accepts the blob");

    CHECK(fdt_find_path("/", &node) == 0 && node == 0, "root path");
    CHECK(fdt_find_path("/cpus", &node) == 0, "find /cpus");
    prop = fdt_get_prop(node, "timebase-frequency", &len);
    CHECK(prop && len == 4 && fdt_read_bits32(prop, 0) == 10000000,
          "timebase-frequency from /cpus");
    CHECK(fdt_find_path("/cpus/cpu@0", &node) == 0, "find nested /cpus/cpu@0");
    CHECK(fdt_find_path("/chosen", &node) == 0, "find /chosen");
    CHECK(fdt_find_path("/missing", &node) == -1, "missing path");
    CHECK(fdt_find_path("/cpus/missing", &node) == -1, "missing child path");
    CHECK(fdt_find_path("//cpus//", &node) == 0, "repeated slashes ignored");
    CHECK(fdt_find_path(NULL, &node) == -1, "NULL path");

    fdt_cells(&addr_cells, &size_cells);
    CHECK(addr_cells == 2 && size_cells == 2, "root cells are 2/2");

    CHECK(fdt_find_device_type("memory", &node) == 0, "find /memory");
    prop = fdt_get_prop(node, "reg", &len);
    CHECK(prop && len == 16, "memory reg is four cells");
    CHECK(fdt_read_cells(prop, 0, addr_cells) == 0x80000000u, "reg base");
    CHECK(fdt_read_cells(prop, addr_cells, size_cells) == 0x08000000u,
          "reg size");
}

static void test_multi_compatible(void)
{
    struct builder b;
    uint32_t node;

    printf("multi-string compatible\n");
    build_tree(&b, 0, 1);
    CHECK(fdt_init(b.buf) == 0, "init accepts the blob");
    CHECK(fdt_find_compatible("foo,bar", &node) == 0, "matches first string");
    CHECK(fdt_find_compatible("ns16550a", &node) == 0, "matches second string");
    CHECK(fdt_find_compatible("ns16", &node) == -1, "no partial match");

    CHECK(fdt_find_compatible("foo,bar", &node) == 0, "node found for per-node check");
    CHECK(fdt_node_compatible(node, "foo,bar") == 1, "node matches first string");
    CHECK(fdt_node_compatible(node, "ns16550a") == 1, "node matches second string");
    CHECK(fdt_node_compatible(node, "ns16") == 0, "node rejects a prefix");
    CHECK(fdt_node_compatible(node, "riscv") == 0, "node rejects an absent string");
}

static void test_cells_other_than_two(void)
{
    struct builder b;
    uint32_t node, len;
    const void *prop;

    printf("address-cells/size-cells = 1\n");
    build_tree(&b, 1, 0);
    CHECK(fdt_init(b.buf) == 0, "init accepts the blob");
    CHECK(fdt_find_device_type("memory", &node) == 0, "find /memory");
    prop = fdt_get_prop(node, "reg", &len);
    CHECK(prop && len == 8, "reg is two cells");
    CHECK(fdt_read_bits32(prop, 0) == 0x80000000u, "base");
    CHECK(fdt_read_bits32(prop, 1) == 0x08000000u, "size");
    CHECK(fdt_get_prop(fdt_root_offset(), "#address-cells", &len) != NULL &&
              len == 4,
          "root cells readable");
}

static void test_truncated_struct(void)
{
    struct builder b;
    uint32_t total = build_tree(&b, 0, 0);
    uint32_t node;

    (void)total;
    printf("truncated structure block\n");
    raw_put32(b.buf + 36, 8); /* size_dt_struct: root token + partial name */
    CHECK(fdt_init(b.buf) == 0, "header still bounds-valid");
    CHECK(fdt_find_compatible("ns16550a", &node) == -1,
          "walk stops at the block end");
    CHECK(fdt_find_device_type("memory", &node) == -1,
          "device_type walk stops too");

    raw_put32(b.buf + 36, 0); /* below one token */
    CHECK(fdt_init(b.buf) == -1, "zero-sized structure block rejected");
}

static void test_bad_magic(void)
{
    struct builder b;
    uint32_t node;

    printf("bad magic\n");
    build_tree(&b, 0, 0);
    b.buf[0] ^= 0xFF;
    CHECK(fdt_init(b.buf) == -1, "init rejects the blob");
    CHECK(fdt_find_compatible("ns16550a", &node) == -1,
          "find fails after a rejected blob");
    CHECK(fdt_get_prop(0, "compatible", NULL) == NULL,
          "get_prop fails after a rejected blob");
}

static void test_bad_totalsize(void)
{
    struct builder b;

    printf("bad totalsize\n");
    build_tree(&b, 0, 0);
    raw_put32(b.buf + 4, 8);
    CHECK(fdt_init(b.buf) == -1, "smaller than the header is rejected");

    build_tree(&b, 0, 0);
    raw_put32(b.buf + 4, 40);
    CHECK(fdt_init(b.buf) == -1, "structure block outside the blob");

    build_tree(&b, 0, 0);
    raw_put32(b.buf + 12, 0xFFFFFFF0u);
    CHECK(fdt_init(b.buf) == -1, "strings offset outside the blob");
}

static void test_bad_version(void)
{
    struct builder b;

    printf("bad version\n");
    build_tree(&b, 0, 0);
    raw_put32(b.buf + 20, 15);
    CHECK(fdt_init(b.buf) == -1, "version < 16 rejected");

    build_tree(&b, 0, 0);
    raw_put32(b.buf + 24, 18);
    CHECK(fdt_init(b.buf) == -1, "last_comp_version > 17 rejected");
}

static void test_prop_past_block(void)
{
    struct builder b;
    uint32_t node, total;
    const void *prop;

    printf("property length past the structure block\n");
    b_reset(&b);
    b_begin(&b, "");
    b_prop_u32(&b, "#address-cells", 2);
    b_prop_u32(&b, "#size-cells", 2);
    b_begin(&b, "dev");
    b_prop_str(&b, "compatible", "test,dev");
    b_prop_u32(&b, "reg", 0x12345678);
    b_end_node(&b);
    b_end_node(&b);
    total = b_finish(&b);
    (void)total;

    CHECK(fdt_init(b.buf) == 0, "init accepts the blob");
    CHECK(fdt_find_compatible("test,dev", &node) == 0, "find the node first");

    raw_put32(b.buf + b.last_prop_len_off, 0x0000FF00u);
    prop = fdt_get_prop(node, "reg", NULL);
    CHECK(prop == NULL, "oversized property is rejected");
    CHECK(fdt_find_compatible("other,dev", &node) == -1,
          "walk rejects the oversized property");
}

static void test_deep_nesting(void)
{
    struct builder b;
    uint32_t node;
    int i;

    printf("deep nesting\n");
    b_reset(&b);
    b_begin(&b, "");
    b_prop_u32(&b, "#address-cells", 2);
    b_prop_u32(&b, "#size-cells", 2);
    for (i = 0; i < 300; i++)
        b_begin(&b, "n");
    for (i = 0; i < 300; i++)
        b_end_node(&b);
    b_end_node(&b);
    b_finish(&b);

    CHECK(fdt_init(b.buf) == 0, "init accepts the blob");
    CHECK(fdt_find_compatible("anything", &node) == -1,
          "no crash, no match at depth 300");
}

static void test_bad_arguments(void)
{
    printf("bad arguments\n");
    CHECK(fdt_init(NULL) == -1, "NULL blob");
    CHECK(fdt_find_compatible(NULL, NULL) == -1, "NULL compatible");
    CHECK(fdt_get_prop(0, NULL, NULL) == NULL, "NULL property name");
}

static void test_nop_and_parent_stack(void)
{
    struct builder b;
    uint32_t node, addr_cells = 99, size_cells = 99;

    printf("leading FDT_NOP, depth stack, and size-cells=0\n");
    b_reset(&b);
    b_put32(&b, 4); /* leading FDT_NOP before root */
    b_begin(&b, "");
    b_prop_u32(&b, "#address-cells", 1);
    b_prop_u32(&b, "#size-cells", 0);
    b_begin(&b, "parent");
    b_begin(&b, "child");
    b_prop_str(&b, "compatible", "child,dev");
    b_end_node(&b);
    /* Property on parent AFTER a closed child must resolve to parent, not child. */
    b_prop_str(&b, "compatible", "parent,dev");
    b_end_node(&b);
    b_end_node(&b);
    b_finish(&b);

    CHECK(fdt_init(b.buf) == 0, "init accepts blob with leading NOP");
    CHECK(fdt_root_offset() == 4, "fdt_root_offset skips leading FDT_NOP");
    fdt_cells(&addr_cells, &size_cells);
    CHECK(addr_cells == 1 && size_cells == 0, "size-cells=0 preserved");
    CHECK(fdt_find_compatible("parent,dev", &node) == 0,
          "finds parent property after closed child");
    uint32_t parent_by_path = 0;
    CHECK(fdt_find_path("/parent", &parent_by_path) == 0 &&
              node == parent_by_path,
          "returned offset is parent node, not closed child");
}

static void test_initrd_range(void)
{
    struct builder b;
    uint64_t lo, hi;
    const struct {
        uint32_t lo[2], hi[2];
        unsigned lo_count, hi_count;
        int expected;
        const char *label;
    } cases[] = {
        {{0}, {0}, 0, 0, 0, "no initrd"},
        {{0x84000000}, {0x84100000}, 1, 1, 1, "32-bit initrd"},
        {{1, 0x84000000}, {1, 0x84100000}, 2, 2, 1, "64-bit initrd"},
        {{1}, {0}, 1, 0, -1, "missing end"},
        {{0}, {1}, 0, 1, -1, "missing start"},
        {{2}, {1}, 1, 1, -1, "reversed range"},
        {{1}, {1}, 1, 1, -1, "empty range"},
        {{1}, {0, 2}, 1, 2, -1, "inconsistent address sizes"},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        b_reset(&b);
        b_begin(&b, "");
        b_begin(&b, "chosen");
        if (cases[i].lo_count)
            b_prop_cells(&b, "linux,initrd-start", cases[i].lo, cases[i].lo_count);
        if (cases[i].hi_count)
            b_prop_cells(&b, "linux,initrd-end", cases[i].hi, cases[i].hi_count);
        b_end_node(&b);
        b_end_node(&b);
        b_finish(&b);
        CHECK(fdt_init(b.buf) == 0, "parse chosen node");
        CHECK(fdt_initrd_range(&lo, &hi) == cases[i].expected, cases[i].label);
        if (cases[i].expected == 1) {
            uint64_t base = cases[i].lo_count == 2 ? 0x100000000ULL : 0;
            CHECK(lo == base + 0x84000000 && hi == base + 0x84100000, "decoded range");
        } else {
            CHECK(!lo && !hi, "no stale range");
        }
    }
}

int main(void)
{
    test_initrd_range();
    test_valid_tree();
    test_paths_and_cells();
    test_multi_compatible();
    test_cells_other_than_two();
    test_truncated_struct();
    test_bad_magic();
    test_bad_totalsize();
    test_bad_version();
    test_prop_past_block();
    test_deep_nesting();
    test_bad_arguments();
    test_nop_and_parent_stack();

    printf("\n%d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed == 0 ? 0 : 1;
}
