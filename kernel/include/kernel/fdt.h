// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_FDT_H
#define KERNEL_FDT_H

#include <stdint.h>

/*
 * Minimal, bounds-checked flattened device-tree (FDT) reader.
 *
 * The blob is validated and remembered by fdt_init(); all other calls work
 * on that blob.  Every function returns 0 on success and -1 on error (or
 * when nothing matches), and never reads outside the structure or strings
 * block.
 */

int fdt_init(const void *blob);

/* Total size of the blob in bytes (for reserving it in the PMM). */
uint32_t fdt_totalsize(void);

/* The root node is the first token of the structure block, at offset 0. */
uint32_t fdt_root_offset(void);

/*
 * Child iteration over the structure block.  fdt_first_child() returns the
 * first child of @node; fdt_next_sibling() returns the next sibling of
 * @node (or -1 when it is the last child).  Both return 0 on success and
 * -1 on error or when there is nothing left.
 */
int fdt_first_child(uint32_t node_offset, uint32_t *child_out);
int fdt_next_sibling(uint32_t node_offset, uint32_t *sibling_out);

/*
 * Find a node by absolute path ("/cpus", "/chosen", "/cpus/cpu@0").
 * "/" or an empty path is the root.  Returns 0 and the node offset, or
 * -1 when the path does not exist.
 */
int fdt_find_path(const char *path, uint32_t *node_offset_out);

/*
 * #address-cells / #size-cells of the root node, with the DT defaults
 * (2 / 1) applied when the properties are missing or absurd.
 */
void fdt_cells(uint32_t *addr_cells, uint32_t *size_cells);

/* Read a big-endian multi-cell value (e.g. a reg entry). */
uint64_t fdt_read_cells(const void *prop, uint32_t index, uint32_t cells);

/* Find the first node whose "compatible" list contains `compat`. */
int fdt_find_compatible(const char *compat, uint32_t *node_offset_out);

/*
 * True (1) if the "compatible" property of @node_offset contains `compat`
 * as one of its NUL-separated strings, false (0) otherwise.  Lets callers
 * iterate every matching node (e.g. all virtio-mmio slots under /soc)
 * instead of stopping at the first one.
 */
int fdt_node_compatible(uint32_t node_offset, const char *compat);

/* Find the first node whose "device_type" equals `type`. */
int fdt_find_device_type(const char *type, uint32_t *node_offset_out);

/* Property value of `name` in the node at `node_offset`, or NULL. */
const void *fdt_get_prop(uint32_t node_offset, const char *name,
                         uint32_t *len_out);

/* Big-endian 32-bit cell number `index` of a property. */
uint32_t fdt_read_bits32(const void *prop, uint32_t index);

/* /chosen initrd [start, end). Returns 1 if present, 0 if absent, -1 if malformed. */
int fdt_initrd_range(uint64_t *start, uint64_t *end);

#endif /* KERNEL_FDT_H */
