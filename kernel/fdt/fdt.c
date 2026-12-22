// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>
#include <stddef.h>
#include <kernel/fdt.h>

/*
 * Flattened device tree reader.
 *
 * Header layout (big-endian, FDT v17):
 *   0  magic          4  totalsize       8  off_dt_struct
 *  12  off_dt_strings 16 off_mem_rsvmap  20  version
 *  24  last_comp_version 28 boot_cpuid_phys
 *  32  size_dt_strings  36 size_dt_struct
 */

#define FDT_MAGIC      0xd00dfeedu
#define FDT_HEADER_SIZE 40u

#define FDT_BEGIN_NODE 1u
#define FDT_END_NODE   2u
#define FDT_PROP       3u
#define FDT_NOP        4u
#define FDT_END        9u

struct fdt_ctx
{
    const uint8_t *blob;
    uint32_t totalsize;
    uint32_t off_struct;
    uint32_t size_struct;
    uint32_t off_strings;
    uint32_t size_strings;
};

static struct fdt_ctx fdt;
static int fdt_valid;

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* off + len <= total, without overflowing. */
static int range_ok(uint32_t off, uint32_t len, uint32_t total)
{
    return off <= total && len <= total - off;
}

/* Round `v` up to a 4-byte boundary, refusing to overflow or pass `limit`. */
static int align4(uint32_t v, uint32_t limit, uint32_t *out)
{
    uint32_t a;

    if (v & 3u)
    {
        if (v > 0xFFFFFFFFu - 4u)
            return -1;
        a = (v + 3u) & ~3u;
    }
    else
    {
        a = v;
    }
    if (a > limit)
        return -1;
    *out = a;
    return 0;
}

static int str_eq(const char *a, const char *b)
{
    while (*a && *a == *b)
    {
        a++;
        b++;
    }
    return *a == *b;
}

/* Compare a NUL-terminated (within n bytes) value with `b`. */
static int str_eq_n(const char *a, uint32_t n, const char *b)
{
    uint32_t i = 0;

    for (; i < n; i++)
    {
        if (a[i] == '\0')
            return b[i] == '\0';
        if (b[i] == '\0' || a[i] != b[i])
            return 0;
    }
    return b[i] == '\0';
}

/* Pointer to the string at `nameoff` in the strings block, or NULL. */
static const char *str_at(uint32_t nameoff)
{
    const char *s;
    uint32_t i, max;

    if (nameoff >= fdt.size_strings)
        return NULL;
    s = (const char *)(fdt.blob + fdt.off_strings + nameoff);
    max = fdt.size_strings - nameoff;
    for (i = 0; i < max; i++)
        if (s[i] == '\0')
            return s;
    return NULL;
}

int fdt_init(const void *blob)
{
    const uint8_t *p = (const uint8_t *)blob;
    uint32_t totalsize;
    uint32_t version, last_comp;

    fdt_valid = 0;
    if (!blob)
        return -1;

    if (be32(p) != FDT_MAGIC)
        return -1;
    totalsize = be32(p + 4);
    if (totalsize < 36u)
        return -1;

    version = be32(p + 20);
    last_comp = be32(p + 24);
    if (version < 16 || last_comp > 17)
        return -1;
    if (version >= 17 && totalsize < FDT_HEADER_SIZE)
        return -1;

    fdt.blob = p;
    fdt.totalsize = totalsize;
    fdt.off_struct = be32(p + 8);
    fdt.off_strings = be32(p + 12);
    fdt.size_strings = be32(p + 32);
    fdt.size_struct = (version >= 17)
                          ? be32(p + 36)
                          : (fdt.off_struct <= totalsize
                                 ? totalsize - fdt.off_struct
                                 : 0);

    if (!range_ok(fdt.off_struct, fdt.size_struct, totalsize))
        return -1;
    if (!range_ok(fdt.off_strings, fdt.size_strings, totalsize))
        return -1;
    /* At least one FDT_END token must fit. */
    if (fdt.size_struct < 4)
        return -1;

    fdt_valid = 1;
    return 0;
}

uint32_t fdt_root_offset(void)
{
    const uint8_t *sb;
    uint32_t off = 0;

    if (!fdt_valid)
        return 0;

    sb = fdt.blob + fdt.off_struct;
    while (off <= fdt.size_struct && fdt.size_struct - off >= 4)
    {
        uint32_t token = be32(sb + off);
        if (token == FDT_NOP)
        {
            off += 4;
            continue;
        }
        return off;
    }
    return 0;
}

uint32_t fdt_totalsize(void)
{
    return fdt_valid ? fdt.totalsize : 0;
}

void fdt_cells(uint32_t *addr_cells, uint32_t *size_cells)
{
    const void *prop;
    uint32_t len;

    *addr_cells = 2; /* DT spec defaults */
    *size_cells = 1;
    if (!fdt_valid)
        return;

    prop = fdt_get_prop(fdt_root_offset(), "#address-cells", &len);
    if (prop && len >= 4)
        *addr_cells = fdt_read_bits32(prop, 0);
    prop = fdt_get_prop(fdt_root_offset(), "#size-cells", &len);
    if (prop && len >= 4)
        *size_cells = fdt_read_bits32(prop, 0);

    if (*addr_cells == 0 || *addr_cells > 4)
        *addr_cells = 2;
    if (*size_cells > 4)
        *size_cells = 1;
}

uint64_t fdt_read_cells(const void *prop, uint32_t index, uint32_t cells)
{
    uint64_t value = 0;
    uint32_t i;

    for (i = 0; i < cells; i++)
        value = (value << 32) | fdt_read_bits32(prop, index + i);
    return value;
}

/* Longest supported node path, in components. */
#define FDT_MAX_DEPTH 32

static int name_eq(const uint8_t *name, uint32_t name_len, const char *seg,
                   uint32_t seg_len)
{
    uint32_t i;

    if (name_len != seg_len)
        return 0;
    for (i = 0; i < name_len; i++)
        if (name[i] != (uint8_t)seg[i])
            return 0;
    return 1;
}

int fdt_find_path(const char *path, uint32_t *out)
{
    const uint8_t *sb;
    uint32_t size, off = 0, depth = 0, nseg = 0;
    const char *seg[FDT_MAX_DEPTH];
    uint32_t seg_len[FDT_MAX_DEPTH];
    const uint8_t *chain_name[FDT_MAX_DEPTH];
    uint32_t chain_len[FDT_MAX_DEPTH];

    if (!fdt_valid || !path || !out)
        return -1;

    /* Split "/a/b" into segments, ignoring leading and repeated '/'. */
    while (*path)
    {
        const char *start;

        while (*path == '/')
            path++;
        if (!*path)
            break;
        if (nseg == FDT_MAX_DEPTH)
            return -1;
        start = path;
        while (*path && *path != '/')
            path++;
        seg[nseg] = start;
        seg_len[nseg] = (uint32_t)(path - start);
        nseg++;
    }

    if (nseg == 0)
    {
        *out = fdt_root_offset();
        return 0;
    }

    sb = fdt.blob + fdt.off_struct;
    size = fdt.size_struct;

    for (;;)
    {
        uint32_t token, token_off;

        if (off > size || size - off < 4)
            return -1;
        token_off = off;
        token = be32(sb + off);
        off += 4;

        if (token == FDT_BEGIN_NODE)
        {
            uint32_t start = off, k = 0, aligned;

            while (start + k < size && sb[start + k] != '\0')
                k++;
            if (start + k >= size)
                return -1;
            if (align4(start + k + 1, size, &aligned))
                return -1;
            off = aligned;

            if (depth >= FDT_MAX_DEPTH)
                return -1;
            chain_name[depth] = sb + start;
            chain_len[depth] = k;
            depth++;

            /* chain[0] is the root, so path segment i is chain[i+1]. */
            if (depth == nseg + 1)
            {
                uint32_t i;
                int match = 1;

                for (i = 0; i < nseg; i++)
                {
                    if (!name_eq(chain_name[i + 1], chain_len[i + 1],
                                 seg[i], seg_len[i]))
                    {
                        match = 0;
                        break;
                    }
                }
                if (match)
                {
                    *out = token_off;
                    return 0;
                }
            }
        }
        else if (token == FDT_END_NODE)
        {
            if (depth == 0)
                return -1;
            depth--;
        }
        else if (token == FDT_PROP)
        {
            uint32_t len, aligned;

            if (size - off < 8)
                return -1;
            len = be32(sb + off);
            off += 8;
            if (len > size - off)
                return -1;
            if (align4(len, size - off, &aligned))
                return -1;
            off += aligned;
        }
        else if (token == FDT_NOP)
        {
            continue;
        }
        else
        {
            /* FDT_END or a corrupt token. */
            return -1;
        }
    }
}

/*
 * kind 0: match any string of a multi-string "compatible" property.
 * kind 1: match the single "device_type" string.
 */
static int find_node(int kind, const char *needle, uint32_t *out)
{
    const uint8_t *sb;
    uint32_t size, off = 0;
    uint32_t node_stack[FDT_MAX_DEPTH];
    int depth = 0;

    if (!fdt_valid || !needle || !out)
        return -1;

    sb = fdt.blob + fdt.off_struct;
    size = fdt.size_struct;

    for (;;)
    {
        uint32_t token, start, k, aligned;

        if (off > size || size - off < 4)
            return -1;
        token = be32(sb + off);
        off += 4;

        if (token == FDT_BEGIN_NODE)
        {
            if (depth < FDT_MAX_DEPTH)
                node_stack[depth] = off - 4;
            start = off;
            k = 0;
            while (start + k < size && sb[start + k] != '\0')
                k++;
            if (start + k >= size)
                return -1;
            if (align4(start + k + 1, size, &aligned))
                return -1;
            off = aligned;
            depth++;
        }
        else if (token == FDT_END_NODE)
        {
            if (depth <= 0)
                return -1;
            depth--;
        }
        else if (token == FDT_PROP)
        {
            uint32_t len, nameoff, padded;
            const uint8_t *val;
            const char *pname;

            if (size - off < 8)
                return -1;
            len = be32(sb + off);
            nameoff = be32(sb + off + 4);
            off += 8;
            if (len > size - off)
                return -1;
            val = sb + off;
            pname = str_at(nameoff);
            if (!pname)
                return -1;
            if (align4(len, size - off, &padded))
                return -1;
            off += padded;

            if (depth > 0 && depth <= FDT_MAX_DEPTH)
            {
                int match = 0;

                if (kind == 0 && str_eq(pname, "compatible"))
                {
                    uint32_t i = 0;

                    while (i < len)
                    {
                        if (str_eq_n((const char *)(val + i), len - i, needle))
                        {
                            match = 1;
                            break;
                        }
                        while (i < len && val[i] != '\0')
                            i++;
                        i++; /* skip the NUL */
                    }
                }
                else if (kind == 1 && str_eq(pname, "device_type"))
                {
                    match = str_eq_n((const char *)val, len, needle);
                }

                if (match)
                {
                    *out = node_stack[depth - 1];
                    return 0;
                }
            }
        }
        else if (token == FDT_NOP)
        {
            continue;
        }
        else if (token == FDT_END)
        {
            return -1;
        }
        else
        {
            return -1;
        }
    }
}

int fdt_find_compatible(const char *compat, uint32_t *node_offset_out)
{
    return find_node(0, compat, node_offset_out);
}

int fdt_node_compatible(uint32_t node_offset, const char *compat)
{
    uint32_t len, i = 0;
    const void *prop;

    if (!compat)
        return 0;
    prop = fdt_get_prop(node_offset, "compatible", &len);
    if (!prop)
        return 0;

    while (i < len)
    {
        if (str_eq_n((const char *)prop + i, len - i, compat))
            return 1;
        while (i < len && ((const char *)prop)[i] != '\0')
            i++;
        i++; /* skip the NUL */
    }
    return 0;
}

int fdt_find_device_type(const char *type, uint32_t *node_offset_out)
{
    return find_node(1, type, node_offset_out);
}

const void *fdt_get_prop(uint32_t node_offset, const char *name,
                         uint32_t *len_out)
{
    const uint8_t *sb;
    uint32_t size, off, k, aligned;

    if (!fdt_valid || !name)
        return NULL;

    sb = fdt.blob + fdt.off_struct;
    size = fdt.size_struct;

    if (node_offset > size || size - node_offset < 4)
        return NULL;
    if (be32(sb + node_offset) != FDT_BEGIN_NODE)
        return NULL;

    off = node_offset + 4;
    k = 0;
    while (off + k < size && sb[off + k] != '\0')
        k++;
    if (off + k >= size)
        return NULL;
    if (align4(off + k + 1, size, &aligned))
        return NULL;
    off = aligned;

    for (;;)
    {
        uint32_t token;

        if (off > size || size - off < 4)
            return NULL;
        token = be32(sb + off);
        off += 4;

        if (token == FDT_PROP)
        {
            uint32_t len, nameoff, padded;
            const uint8_t *val;
            const char *pname;

            if (size - off < 8)
                return NULL;
            len = be32(sb + off);
            nameoff = be32(sb + off + 4);
            off += 8;
            if (len > size - off)
                return NULL;
            val = sb + off;
            pname = str_at(nameoff);
            if (!pname)
                return NULL;
            if (align4(len, size - off, &padded))
                return NULL;
            off += padded;

            if (str_eq(pname, name))
            {
                if (len_out)
                    *len_out = len;
                return val;
            }
        }
        else if (token == FDT_BEGIN_NODE || token == FDT_END_NODE ||
                 token == FDT_END)
        {
            return NULL;
        }
        else if (token == FDT_NOP)
        {
            continue;
        }
        else
        {
            return NULL;
        }
    }
}

/* Offset just after a node's NUL-terminated name, or -1 on error. */
static int node_content_start(uint32_t node, uint32_t *out)
{
    const uint8_t *sb;
    uint32_t size, off, k, aligned;

    if (!fdt_valid)
        return -1;
    sb = fdt.blob + fdt.off_struct;
    size = fdt.size_struct;
    if (node > size || size - node < 4)
        return -1;
    if (be32(sb + node) != FDT_BEGIN_NODE)
        return -1;

    off = node + 4;
    k = 0;
    while (off + k < size && sb[off + k] != '\0')
        k++;
    if (off + k >= size)
        return -1;
    if (align4(off + k + 1, size, &aligned))
        return -1;
    *out = aligned;
    return 0;
}

/*
 * Scan forward from @off (inside a node) for the next FDT_BEGIN_NODE.
 * Returns -1 at the enclosing FDT_END_NODE or on a malformed blob.
 */
static int next_child_at(uint32_t off, uint32_t *out)
{
    const uint8_t *sb = fdt.blob + fdt.off_struct;
    uint32_t size = fdt.size_struct;

    for (;;)
    {
        uint32_t token, token_off;

        if (off > size || size - off < 4)
            return -1;
        token_off = off;
        token = be32(sb + off);
        off += 4;

        if (token == FDT_BEGIN_NODE)
        {
            *out = token_off;
            return 0;
        }
        else if (token == FDT_PROP)
        {
            uint32_t len, aligned;

            if (size - off < 8)
                return -1;
            len = be32(sb + off);
            off += 8;
            if (len > size - off)
                return -1;
            if (align4(len, size - off, &aligned))
                return -1;
            off += aligned;
        }
        else if (token == FDT_NOP)
        {
            continue;
        }
        else
        {
            /* FDT_END_NODE (no more children) or FDT_END. */
            return -1;
        }
    }
}

int fdt_first_child(uint32_t node_offset, uint32_t *child_out)
{
    uint32_t off;

    if (!child_out || node_content_start(node_offset, &off) != 0)
        return -1;
    return next_child_at(off, child_out);
}

int fdt_next_sibling(uint32_t node_offset, uint32_t *sibling_out)
{
    const uint8_t *sb;
    uint32_t size, off;
    int depth = 1;

    if (!sibling_out || node_content_start(node_offset, &off) != 0)
        return -1;

    sb = fdt.blob + fdt.off_struct;
    size = fdt.size_struct;

    /* Skip this node's whole subtree. */
    while (depth > 0)
    {
        uint32_t token;

        if (off > size || size - off < 4)
            return -1;
        token = be32(sb + off);
        off += 4;

        if (token == FDT_BEGIN_NODE)
        {
            uint32_t k = 0, aligned;

            while (off + k < size && sb[off + k] != '\0')
                k++;
            if (off + k >= size)
                return -1;
            if (align4(off + k + 1, size, &aligned))
                return -1;
            off = aligned;
            depth++;
        }
        else if (token == FDT_END_NODE)
        {
            depth--;
        }
        else if (token == FDT_PROP)
        {
            uint32_t len, aligned;

            if (size - off < 8)
                return -1;
            len = be32(sb + off);
            off += 8;
            if (len > size - off)
                return -1;
            if (align4(len, size - off, &aligned))
                return -1;
            off += aligned;
        }
        else if (token == FDT_NOP)
        {
            continue;
        }
        else
        {
            return -1;
        }
    }

    return next_child_at(off, sibling_out);
}

uint32_t fdt_read_bits32(const void *prop, uint32_t index)
{
    const uint8_t *p;

    if (!prop)
        return 0;
    p = (const uint8_t *)prop + (uint64_t)index * 4u;
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* Bootloaders use either one or two big-endian cells per address. */
int fdt_initrd_range(uint64_t *start, uint64_t *end)
{
    uint32_t node, start_len, end_len;
    if (!start || !end)
        return -1;
    *start = *end = 0;
    if (fdt_find_path("/chosen", &node) != 0)
        return 0;

    const void *lo = fdt_get_prop(node, "linux,initrd-start", &start_len);
    const void *hi = fdt_get_prop(node, "linux,initrd-end", &end_len);
    if (!lo && !hi)
        return 0;
    if (!lo || !hi || (start_len != 4 && start_len != 8) || start_len != end_len)
        return -1;
    const uint64_t first = fdt_read_cells(lo, 0, start_len / 4);
    const uint64_t limit = fdt_read_cells(hi, 0, end_len / 4);
    if (first >= limit)
        return -1;
    *start = first;
    *end = limit;
    return 1;
}
