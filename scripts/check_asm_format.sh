#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# Simple assembly format check - verifies consistent indentation and style

set -e

FAILED=0

for file in "$@"; do
  echo "Checking $file..."

  # Check for tabs vs spaces consistency
  if grep -q $'\t' "$file" && grep -q '^[[:space:]]*[^[:space:]\t]' "$file"; then
    echo "  WARNING: Mixed tabs and spaces in $file"
  fi

  # Check for trailing whitespace
  if grep -q '[[:space:]]$' "$file"; then
    echo "  ERROR: Trailing whitespace in $file"
    FAILED=1
  fi

  # Check for consistent label format (label: at column 0)
  if grep -q '^[[:space:]]\+[a-zA-Z_][a-zA-Z0-9_]*:$' "$file"; then
    echo "  WARNING: Indented label in $file (labels should be at column 0)"
  fi

  # Check for DOS line endings
  if grep -q $'\r' "$file"; then
    echo "  ERROR: DOS line endings in $file"
    FAILED=1
  fi
done

exit $FAILED