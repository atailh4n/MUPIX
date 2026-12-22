# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# profiles/headless.mk - Headless server profile (0.7-F).
# Boots core OS services and admin utilities without shell, display, or tests.

PROFILE_DESC            = Headless service system (no shell, no display)
PROFILE_INIT_CONF       = headless
PROFILE_INCLUDE_SERVICES = 1
PROFILE_INCLUDE_TOOLS    = 0
PROFILE_INCLUDE_DISPLAY  = 0
PROFILE_INCLUDE_TESTS    = 0
PROFILE_INCLUDE_SHELL    = 0
PROFILE_INCLUDE_DRIVERS  = 0
