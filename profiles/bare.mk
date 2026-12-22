# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# Independent userspace. The built-in rescue example uses the kernel console.
# With an external INIT_ELF only the caller's files go into the image.
PROFILE_DESC = Standalone userspace without the MUPIX service manager
PROFILE_INCLUDE_DRIVERS = 0
PROFILE_INCLUDE_CONFIG = 0
ifneq ($(origin INIT_ELF),undefined)
USER_CORE_PROGS =
else
INIT_ELF = $(BARCH)/user/rescue/rescue
USER_CORE_PROGS = user/ls/ls user/ps/ps
PROFILE_INCLUDE_SHELL = 1
endif
