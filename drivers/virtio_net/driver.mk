# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# Standalone VirtIO-Net userspace driver package (MUPIX 0.9-D).
# Auto-discovered by mk/drivers.mk; compiles strictly against public SDK headers.

DRV_NAME     := drv_virtio_net
DRV_DIR      := drivers/virtio_net
DRV_SRCS     := virtio_net_core.c main.c
DRV_MANIFEST := manifest.conf

$(eval $(call MUPIX_REGISTER_DRIVER,$(DRV_NAME),$(DRV_DIR),$(DRV_SRCS),$(DRV_MANIFEST)))
