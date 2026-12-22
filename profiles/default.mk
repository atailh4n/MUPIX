# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# profiles/default.mk - Standard developer profile (0.7-F).
# Keeps the exact complete userland, services, display stack, and on-target
# test binaries expected by the existing build and QEMU boot test scripts.

PROFILE_DESC            = Standard developer system (services + shell + display + tests)
PROFILE_INIT_CONF       = default
PROFILE_INCLUDE_SERVICES = 1
PROFILE_INCLUDE_TOOLS    = 1
PROFILE_INCLUDE_DISPLAY  = 1
PROFILE_INCLUDE_TESTS    = 1
PROFILE_INCLUDE_SHELL    = 1
PROFILE_INCLUDE_DRIVERS  = 0
