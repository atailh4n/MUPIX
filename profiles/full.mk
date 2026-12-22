# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# profiles/full.mk - Extended profile with modular standalone drivers (0.7-F).
# Includes everything in default plus every standalone driver package under
# drivers/*/driver.mk and merges their manifests into /drivers.conf.

PROFILE_DESC            = Extended system (default + all modular drivers/*)
PROFILE_INIT_CONF       = default
PROFILE_INCLUDE_SERVICES = 1
PROFILE_INCLUDE_TOOLS    = 1
PROFILE_INCLUDE_DISPLAY  = 1
PROFILE_INCLUDE_TESTS    = 1
PROFILE_INCLUDE_SHELL    = 1
PROFILE_INCLUDE_DRIVERS  = 1
