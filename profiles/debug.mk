# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# profiles/debug.mk - Debug profile: the standard developer userland with
# verbose kernel diagnostics and probe points compiled in.
#
# Debug output is category-gated (kernel/include/kernel/debug.h), so a
# subsystem prints only when its KDEBUG_<category> call site is enabled.
# Probe points (kernel/debug/probe.c) are controlled at runtime with the
# user/probe tool through SYS_PROBE.

PROFILE_DESC            = Debug system (default userland + kernel diagnostics and probes)
PROFILE_INIT_CONF       = default
PROFILE_INCLUDE_SERVICES = 1
PROFILE_INCLUDE_TOOLS    = 1
PROFILE_INCLUDE_DISPLAY  = 1
PROFILE_INCLUDE_TESTS    = 1
PROFILE_INCLUDE_SHELL    = 1
PROFILE_INCLUDE_DRIVERS  = 0

ENABLE_DEBUG  = 1
ENABLE_PROBES = 1
