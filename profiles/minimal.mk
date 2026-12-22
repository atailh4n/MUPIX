# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# profiles/minimal.mk - Minimal bootable MUPIX profile (0.7-F).
# Includes PID 1, console, Driver Manager, shell, and basic inspection tools.
# Omits display stack, storage/FS/net servers, optional tools, tests, and
# modular plug-in drivers.

PROFILE_DESC            = Minimal interactive system (PID 1 + drvmgr + shell)
PROFILE_INIT_CONF       = minimal
PROFILE_INCLUDE_SERVICES = 0
PROFILE_INCLUDE_TOOLS    = 0
PROFILE_INCLUDE_DISPLAY  = 0
PROFILE_INCLUDE_TESTS    = 0
PROFILE_INCLUDE_SHELL    = 1
PROFILE_INCLUDE_DRIVERS  = 0
