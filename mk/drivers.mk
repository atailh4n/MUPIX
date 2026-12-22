# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# mk/drivers.mk - Auto-discovery for standalone userspace drivers (MUPIX 0.7-F).
#
# Any directory drivers/<pkg>/ containing a driver.mk file is discovered
# automatically without editing the top-level Makefile or kernel arch_init.c.
# Drivers compile strictly against public libc/SDK headers (never -Ikernel/include).
#
# Expected variables inside drivers/<pkg>/driver.mk:
#   DRV_NAME     := drv_<name>          (output binary basename packed in initrd)
#   DRV_DIR      := drivers/<pkg>       (source directory)
#   DRV_SRCS     := main.c ...          (C source files inside DRV_DIR)
#   DRV_MANIFEST := manifest.conf       (optional [driver] manifest merged into /drivers.conf)
#   $(eval $(call MUPIX_REGISTER_DRIVER,$(DRV_NAME),$(DRV_DIR),$(DRV_SRCS),$(DRV_MANIFEST)))

MODULAR_DRIVER_NAMES     :=
MODULAR_DRIVER_BINS      :=
MODULAR_DRIVER_MANIFESTS :=
MODULAR_DRIVER_DEPFILES  :=

define MUPIX_REGISTER_DRIVER
DRV_OBJS_$(1) := $$(addprefix $$(BARCH)/$(2)/,$(3:.c=.o))
DRV_BIN_$(1)  := $$(BARCH)/$(2)/$(1)

MODULAR_DRIVER_NAMES    += $(1)
MODULAR_DRIVER_BINS     += $$(DRV_BIN_$(1))
MODULAR_DRIVER_DEPFILES += $$(DRV_OBJS_$(1):.o=.d)

ifneq ($(strip $(4)),)
MODULAR_DRIVER_MANIFESTS += $(2)/$(4)
endif

$$(BARCH)/$(2)/%.o: $(2)/%.c
	@mkdir -p $$(dir $$@)
	$$(USER_CC_CMD) $$(USER_CFLAGS_EFF) $$(USER_DEPFLAGS) -c $$< -o $$@

$$(BARCH)/$(2)/$(1): $$(DRV_OBJS_$(1)) $$(BUILD_LIBC) $$(USER_LDSCRIPT)
	@mkdir -p $$(dir $$@)
	$$(LD) $$(USER_LDFLAGS) -o $$@ $$(BUILD_LIBC) $$(DRV_OBJS_$(1))
endef

DRIVER_MK_FILES := $(sort $(wildcard drivers/*/driver.mk))
$(foreach dmk,$(DRIVER_MK_FILES),$(eval include $(dmk)))

ifeq ($(PROFILE_INCLUDE_DRIVERS),1)
ACTIVE_DRIVER_BINS      = $(MODULAR_DRIVER_BINS)
ACTIVE_DRIVER_MANIFESTS = $(MODULAR_DRIVER_MANIFESTS)
else
ACTIVE_DRIVER_BINS      =
ACTIVE_DRIVER_MANIFESTS =
endif
