#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
#
# no-second-ldisc.sh - fail when terminal interpretation is implemented
# outside the one terminal state machine.
#
# Ownership rule (plan 00 T1): libs/libtty owns termios processing, the
# input line discipline, the ANSI/VT100 screen model and key decoding;
# libc/include owns the shared ABI declarations (termios.h, console.h,
# signal.h, log.h).  Every other program is a client: it may configure
# termios, emit ANSI sequences (the shell clearing the screen) and decode
# keys for its own line editor, but it must not interpret a terminal
# stream or keep terminal state of its own.
#
# The gate scans the shipped C sources for:
#   1. a second termios line discipline: dispatching on c_cc[] control
#      characters outside libtty,
#   2. a second ANSI screen interpreter: handling screen-affecting CSI
#      finals (SGR m, erase J/K, cursor addressing f, save/restore s/u,
#      private ?) while parsing escape bytes outside libtty,
#   3. a terminal service that does not route its bytes through libtty,
#   4. a second copy of the terminal implementation or ABI structures.
#
# Emission-only ANSI is not a violation: a file that writes escape
# sequences as string literals but never examines an incoming ESC byte is
# never reported.

set -u

root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root" || exit 1

fail=0
sources="kernel libs libc user drivers"

report() {
    echo "no-second-ldisc: $1"
    shift
    printf '%s\n' "$@"
    fail=1
}

# ---------------------------------------------------------------------
# 1. Termios control-character dispatch (a second line discipline).
#    Configuration code (stty setting flags, a program filling c_cc) is
#    not a dispatcher: only comparisons/switches on the control characters
#    count.
# ---------------------------------------------------------------------
cc='(VINTR|VQUIT|VERASE|VKILL|VEOF|VTIME|VMIN|VSTART|VSTOP|VSUSP|VEOL|'
cc+='VREPRINT|VDISCARD|VWERASE|VLNEXT|VEOL2)'
termios_logic="c_cc\[[[:space:]]*${cc}[[:space:]]*\][[:space:]]*"
termios_logic+="(==|!=|<|>|&&|\|\|)|"
termios_logic+="(==|!=|&&|\|\|)[^;]*c_cc\[[[:space:]]*${cc}[[:space:]]*\]|"
termios_logic+="case[[:space:]]+${cc}[[:space:]]*:"
hits=$(grep -rnE "$termios_logic" --include='*.c' --include='*.h' \
    $sources 2>/dev/null |
    grep -v '^libs/libtty/' | grep -v '^libc/include/termios.h')
if [ -n "$hits" ]; then
    report "termios control-character dispatch outside libs/libtty:" "$hits"
fi

# ---------------------------------------------------------------------
# 2. ANSI screen interpretation (a second terminal emulator).
#    A file is a screen interpreter when it both examines an incoming ESC
#    byte and handles a CSI final that changes screen state.  Key
#    decoders (the shell line editor maps arrows to editing commands) and
#    pure emitters do not match both halves.
# ---------------------------------------------------------------------
esc_byte="(==|!=|case)[[:space:]]*"
esc_byte+="(0x1[bB]|'\\\\x1b'|'\\\\033'|27|ESC)([^0-9a-zA-Z_]|$)"
screen_final="case[[:space:]]+'[mJKfgsu?]'"
while IFS= read -r f; do
    [ -n "$f" ] || continue
    hits=$(grep -nE "$screen_final" "$f")
    if [ -n "$hits" ]; then
        report "ANSI screen interpretation outside libs/libtty in $f:" "$hits"
    else
        echo "no-second-ldisc: note: $f decodes escape sequences but owns no screen state"
    fi
done <<EOF
$(grep -rlE "$esc_byte" --include='*.c' $sources 2>/dev/null |
    grep -v '^libs/libtty/')
EOF

# ---------------------------------------------------------------------
# 3. Terminal services must own a libtty instance and never look at raw
#    escape bytes themselves.
# ---------------------------------------------------------------------
for f in user/consrv/consrv.c user/dispsrv/dispsrv.c; do
    if ! grep -q '#include <tty.h>' "$f"; then
        report "$f does not include <tty.h> (the terminal must be a \
libtty instance)"
    fi
    hits=$(grep -nE "$esc_byte" "$f")
    if [ -n "$hits" ]; then
        report "$f examines raw escape bytes instead of going through \
libtty:" "$hits"
    fi
done

# ---------------------------------------------------------------------
# 4. One implementation, one ABI: no second tty_* implementation, no
#    libtty internals outside libtty and no duplicate terminal structs.
# ---------------------------------------------------------------------
tty_api='(tty_init|tty_destroy|tty_read|tty_write|tty_ioctl|tty_poll|'
tty_api+='tty_poll_register|tty_poll_cancel|tty_key_read|tty_key_flush|'
tty_api+='tty_set_size|tty_set_foreground|tty_hangup|tty_getattr|'
tty_api+='tty_setattr|tty_set_output|tty_input|tty_drain|tty_set_clock|'
tty_api+='tty_set_signal|tty_set_nonblock|tty_signal|tty_get_screen|'
tty_api+='tty_get_cell)'
tty_def="^(static[[:space:]]+)?(int|void|unsigned|size_t|ssize_t|long|"
tty_def+="const[[:space:]]+tty_screen_t[[:space:]]*\*)[[:space:]]*\**"
tty_def+="${tty_api}\("
hits=$(grep -rnE "$tty_def" --include='*.c' $sources 2>/dev/null |
    grep -v '^libs/libtty/')
if [ -n "$hits" ]; then
    report "tty_* API defined outside libs/libtty:" "$hits"
fi

while IFS=: read -r file _rest; do
    [ -n "$file" ] || continue
    case "$file" in
    libs/libtty/*) continue ;;
    esac
    dir=$(dirname "$file")
    if [ "$dir/internal.h" = "libs/libtty/src/internal.h" ]; then
        report "libtty internals included outside libs/libtty:" "$file"
    fi
done <<EOF
$(grep -rn '#include[[:space:]]*"internal.h"' --include='*.c' \
    --include='*.h' $sources 2>/dev/null)
EOF

hits=$(grep -rnE '^struct (termios|winsize)[[:space:]]*$' --include='*.h' \
    $sources arch 2>/dev/null | grep -v '^libc/include/termios.h')
if [ -n "$hits" ]; then
    report "terminal ABI structure defined outside libc/include/termios.h:" \
        "$hits"
fi

if [ $fail -ne 0 ]; then
    echo "no-second-ldisc: FAIL"
    exit 1
fi

echo "no-second-ldisc: PASS"
