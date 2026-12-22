#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
#
# no-secret-log.sh - fail when a logging call carries secret-shaped data.
#
# A log record is diagnostic metadata, never a data dump (plan 00 L13):
# passwords, password hashes, tokens, key material and file contents must
# never reach the kernel ring or logd.  The gate scans every logging call
# line in the shipped sources and rejects secret-shaped identifiers unless
# the line redacts the value or carries an explicit opt-out marker:
#
#     /* no-secret-log: <why this is not a secret> */
#
# The marker is for names and test canaries only, never for a real value.

set -u

root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root" || exit 1

log_call='(klog_emit|klog_audit|kmsg_emit|log_write|log_audit|log_service_event|log_service_note|log_emit|log_printf)[[:space:]]*\('
secret='(password|passwd|secret|token|api[_-]?key|private[_-]?key|credential|salt|phc|hash)'
allow='(no-secret-log:|\[REDACTED\]|LOG_REDACTED|log_redact)'

hits=$(grep -rInE "$log_call" --include='*.c' --include='*.h' \
        kernel libs libc user drivers 2>/dev/null |
    grep -iE "$secret" | grep -viE "$allow")

if [ -n "$hits" ]; then
    echo "no-secret-log: logging calls that may carry secret material:"
    echo "$hits"
    exit 1
fi

echo "no-secret-log: PASS"
