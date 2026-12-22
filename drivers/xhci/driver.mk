# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# Standalone xHCI USB 3.x host controller driver package (MUPIX 0.8-B).
# Discovered automatically by mk/drivers.mk without editing the top-level
# Makefile or any kernel arch_init.c.  Compiled strictly against public SDK
# headers (libc/include, never -Ikernel/include).

DRV_NAME     := drv_xhci
DRV_DIR      := drivers/xhci
DRV_SRCS     := xhci_core.c main.c
DRV_MANIFEST := manifest.conf

$(eval $(call MUPIX_REGISTER_DRIVER,$(DRV_NAME),$(DRV_DIR),$(DRV_SRCS),$(DRV_MANIFEST)))
