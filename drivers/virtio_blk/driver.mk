# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# Standalone VirtIO Block userspace driver package (MUPIX 0.7-H).
# Discovered automatically by mk/drivers.mk without editing the top-level
# Makefile or any kernel arch_init.c.  Compiled strictly against public SDK
# headers (libc/include, never -Ikernel/include).

DRV_NAME     := drv_virtio_blk
DRV_DIR      := drivers/virtio_blk
DRV_SRCS     := virtio_blk_core.c main.c
DRV_MANIFEST := manifest.conf

$(eval $(call MUPIX_REGISTER_DRIVER,$(DRV_NAME),$(DRV_DIR),$(DRV_SRCS),$(DRV_MANIFEST)))
