# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# Standalone USB Mass Storage (BBB / SCSI) userspace block driver (MUPIX 0.8-C).
# Auto-discovered by mk/drivers.mk without editing the top-level Makefile or
# any kernel code.  Compiled strictly against public libc/SDK headers.

DRV_NAME     := drv_usb_msc
DRV_DIR      := drivers/usb_msc
DRV_SRCS     := usb_msc_core.c main.c
DRV_MANIFEST :=

$(eval $(call MUPIX_REGISTER_DRIVER,$(DRV_NAME),$(DRV_DIR),$(DRV_SRCS),$(DRV_MANIFEST)))
