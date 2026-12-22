# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# Standalone reference userspace driver package (MUPIX 0.7-F).
# Discovered automatically by mk/drivers.mk without editing the top-level Makefile.

DRV_NAME     := drv_null
DRV_DIR      := drivers/null
DRV_SRCS     := main.c
DRV_MANIFEST := manifest.conf

$(eval $(call MUPIX_REGISTER_DRIVER,$(DRV_NAME),$(DRV_DIR),$(DRV_SRCS),$(DRV_MANIFEST)))
