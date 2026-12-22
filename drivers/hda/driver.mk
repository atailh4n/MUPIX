# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# Standalone Intel HD Audio (HDA) userspace audio driver (MUPIX 0.8-D).
# Auto-discovered by mk/drivers.mk without editing the top-level Makefile or
# any kernel arch_init.c.  Compiled strictly against public SDK headers.

DRV_NAME     := drv_hda
DRV_DIR      := drivers/hda
DRV_SRCS     := hda_core.c main.c
DRV_MANIFEST := manifest.conf

$(eval $(call MUPIX_REGISTER_DRIVER,$(DRV_NAME),$(DRV_DIR),$(DRV_SRCS),$(DRV_MANIFEST)))
