#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# Exercise sys_query, the process server kill path and repeated logouts.
set -euo pipefail

# These runners boot test images: pack the profile test binaries.
export TEST_MODE=1
cd "$(dirname "$0")/.."
arch=${1:-i386}
out="${BUILD_DIR:-build}/querytest-$arch"
MUPIX_TEST_PROCESSES=1 make ARCH="$arch" BUILD_DIR="$out" PROFILE=default \
    INITRD_EXTRA="$out/$arch/user/querytest/querytest" test-boot
