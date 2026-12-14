#!/bin/sh
# musl/build.sh - build musl for riscv64 MUPIX and the example programs.
#
# Layout (everything generated lives under build/):
#   build/tools/musl      musl 1.2.5 checkout (fetched on demand, patched)
#   build/musl-rv64       objects, examples, the MUPIXFS image and a kernel
#                         built against it
#
# Usage: ./musl/build.sh [--run]
#   (no option)  build libc.a, crt files and musl/examples/* into
#                build/musl-rv64/bin
#   --run        also build a kernel whose initrd carries the examples and
#                start it in QEMU
#
# Nothing outside build/ is written: the Makefile target is
#   musl:     ./musl/build.sh
#   musl-run: ./musl/build.sh --run

set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

MUSL_VERSION=1.2.5
MUSL_TAG=v$MUSL_VERSION
MUSL_REPO=https://git.musl-libc.org/git/musl
MUSL_SRC=${MUSL_SRC:-$ROOT/build/tools/musl}
LLVM_TAG=llvmorg-23.1.6
LLVM_REPO=https://github.com/llvm/llvm-project
LLVM_SRC=$ROOT/build/tools/llvm-project
OUT=$ROOT/build/musl-rv64
REL_OUT=build/musl-rv64
BIN=$OUT/bin
PATCH_DIR=$ROOT/musl/patches
MAP=$ROOT/musl/syscalls.mupix

CC_TARGET="clang --target=riscv64-unknown-elf -march=rv64gc -mabi=lp64d"
CFLAGS_TARGET="--target=riscv64-unknown-elf -march=rv64gc -mabi=lp64d"
EXAMPLES="hello printf fileio pthreads clocktime"

RUN=0
case "${1:-}" in
    --run) RUN=1 ;;
    -h|--help) sed -n '2,/^$/p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    "") ;;
    *) echo "usage: $0 [--run]" >&2; exit 2 ;;
esac

log() { printf '==> %s\n' "$*"; }

# ---------------------------------------------------------------------
# 1. fetch the pinned musl source
# ---------------------------------------------------------------------
fetch_musl() {
    if [ -f "$MUSL_SRC/src/internal/libc.h" ]; then
        return
    fi
    log "fetching musl $MUSL_VERSION into $MUSL_SRC"
    mkdir -p "$(dirname "$MUSL_SRC")"
    rm -rf "$MUSL_SRC"
    git clone -q --depth 1 --branch "$MUSL_TAG" "$MUSL_REPO" "$MUSL_SRC"
}

# ---------------------------------------------------------------------
# 2. configure (once per configuration)
# ---------------------------------------------------------------------
CONFIGURE_CMD="CC=\"$CC_TARGET\" AR=llvm-ar RANLIB=llvm-ranlib ./configure --target=riscv64-unknown-elf --disable-shared"
configure_musl() {
    stamp=$OUT/.configure
    if [ -f "$MUSL_SRC/config.mak" ] && [ -f "$stamp" ] &&
       [ "$(cat "$stamp")" = "$CONFIGURE_CMD" ]; then
        return
    fi
    log "configuring musl for riscv64 (static, clang/lld)"
    mkdir -p "$OUT"
    ( cd "$MUSL_SRC" &&
      CC="$CC_TARGET" AR=llvm-ar RANLIB=llvm-ranlib \
        ./configure --target=riscv64-unknown-elf --disable-shared >/dev/null )
    printf '%s\n' "$CONFIGURE_CMD" > "$stamp"
    # A fresh configuration invalidates the objects.
    rm -f "$OUT/.patches"
    ( cd "$MUSL_SRC" && make clean >/dev/null 2>&1 || true )
}

# ---------------------------------------------------------------------
# 3. apply the port patches (idempotent)
# ---------------------------------------------------------------------
apply_patches() {
    list=$(ls "$PATCH_DIR"/*.patch 2>/dev/null || true)
    if [ -n "$list" ]; then sum=$(cat $list | cksum); else sum=none; fi
    if [ -f "$OUT/.patches" ] && [ "$(cat "$OUT/.patches")" = "$sum" ]; then
        return
    fi
    log "applying the musl port patches"
    ( cd "$MUSL_SRC"
      git checkout -- . 2>/dev/null || true
      # A patch may create files under src; -- src keeps obj/, lib/ and
      # config.mak (build products and the configure output) alive.
      git clean -fdq -- src 2>/dev/null || true )
    for p in $list; do
        log "  $(basename "$p")"
        git -C "$MUSL_SRC" apply "$p"
    done
    mkdir -p "$OUT"
    printf '%s\n' "$sum" > "$OUT/.patches"
    # Patched sources invalidate the objects.
    ( cd "$MUSL_SRC" && make clean >/dev/null 2>&1 || true )
}

# ---------------------------------------------------------------------
# 4. generate musl's bits/syscall.h from our mapping
# ---------------------------------------------------------------------
generate_syscall_h() {
    tmp=$OUT/syscall.h.new
    mkdir -p "$OUT"
    awk '
        BEGIN { print "/* Generated from musl/syscalls.mupix - do not edit. */" }
        /^[ \t]*#/ || NF == 0 { next }
        { name = $1; val = $2;
          if (val == "STUB")
              printf "#define SYS_%s 0 /* stub: no MUPIX call, kernel returns -ENOSYS */\n", name;
          else
              printf "#define SYS_%s %s\n", name, val; }
    ' "$MAP" > "$tmp"

    if [ -f "$MUSL_SRC/obj/include/bits/syscall.h" ] &&
       cmp -s "$tmp" "$MUSL_SRC/obj/include/bits/syscall.h"; then
        rm -f "$tmp"
        return
    fi
    log "generating bits/syscall.h from musl/syscalls.mupix"
    # The header is compiled into every object: start from clean.
    ( cd "$MUSL_SRC" && make clean >/dev/null 2>&1 || true )
    mkdir -p "$MUSL_SRC/obj/include/bits"
    cp "$tmp" "$MUSL_SRC/obj/include/bits/syscall.h"
    touch "$MUSL_SRC/obj/include/bits/syscall.h"
    rm -f "$tmp"
}

# ---------------------------------------------------------------------
# 5. build libc.a and the crt files
# ---------------------------------------------------------------------
build_musl() {
    log "building musl (libc.a, crt1.o, crti.o, crtn.o)"
    ( cd "$MUSL_SRC" && make -j"$(nproc 2>/dev/null || echo 4)" >/dev/null )
}

# ---------------------------------------------------------------------
# 5b. compiler runtime (quad-precision soft float)
# ---------------------------------------------------------------------
# musl's printf does its float formatting in `long double`, which is
# binary128 on riscv64, so clang emits calls to __addtf3, __multf3,
# __divtf3, ... -- the compiler runtime.  The installed clang has no
# riscv64 builtins archive, so build just the needed functions from the
# compiler-rt sources (fetched into build/tools, never vendored).
# compiler-rt/lib/builtins is sparse-checked-out from a pinned LLVM tag.
BUILTINS_SRCS="addtf3.c subtf3.c multf3.c divtf3.c comparetf2.c \
    extenddftf2.c extendsftf2.c trunctfdf2.c trunctfsf2.c \
    fixtfsi.c fixtfdi.c fixunstfsi.c floatsitf.c floatditf.c \
    floatunsitf.c fp_mode.c"

fetch_llvm() {
    if [ -d "$LLVM_SRC/compiler-rt/lib/builtins" ]; then
        return
    fi
    log "fetching compiler-rt builtins sources ($LLVM_TAG)"
    mkdir -p "$(dirname "$LLVM_SRC")"
    rm -rf "$LLVM_SRC"
    git clone -q --depth 1 --filter=blob:none --sparse --branch "$LLVM_TAG" \
        "$LLVM_REPO" "$LLVM_SRC"
    git -C "$LLVM_SRC" sparse-checkout set compiler-rt/lib/builtins
}

build_builtins() {
    B=$LLVM_SRC/compiler-rt/lib/builtins
    stamp=$OUT/.builtins
    if [ -f "$OUT/libbuiltins.a" ] && [ -f "$stamp" ] &&
       [ "$(cat "$stamp")" = "$BUILTINS_SRCS" ]; then
        return
    fi
    log "building the riscv64 compiler runtime (quad soft-float)"
    mkdir -p "$OUT/builtins"
    rm -f "$OUT/builtins"/*.o "$OUT/libbuiltins.a"
    for s in $BUILTINS_SRCS; do
        # shellcheck disable=SC2086
        clang $CFLAGS_TARGET -O2 -fno-builtin -I"$B" \
            -c "$B/$s" -o "$OUT/builtins/${s%.c}.o"
    done
    llvm-ar rcs "$OUT/libbuiltins.a" "$OUT/builtins"/*.o
    printf '%s\n' "$BUILTINS_SRCS" > "$stamp"
}

# ---------------------------------------------------------------------
# 6. examples
# ---------------------------------------------------------------------
build_examples() {
    M=$MUSL_SRC
    inc="-I$M/arch/riscv64 -I$M/arch/generic -I$M/obj/src/internal \
         -I$M/src/include -I$M/src/internal -I$M/obj/include -I$M/include"

    mkdir -p "$BIN"
    for ex in $EXAMPLES; do
        log "building musl/examples/$ex.c"
        # shellcheck disable=SC2086
        clang $CFLAGS_TARGET -O2 -fno-pie $inc \
            -c musl/examples/$ex.c -o "$OUT/$ex.o"
        # shellcheck disable=SC2086
        ld.lld -m elf64lriscv -T user/user64.ld -o "$BIN/$ex" \
            "$M/lib/crt1.o" "$M/lib/crti.o" "$OUT/$ex.o" \
            "$M/lib/libc.a" "$OUT/libbuiltins.a" "$M/lib/crtn.o"
    done
}

# ---------------------------------------------------------------------
# main
# ---------------------------------------------------------------------
fetch_musl
mkdir -p "$OUT"
configure_musl
apply_patches
generate_syscall_h
build_musl
fetch_llvm
build_builtins
build_examples

log "musl $MUSL_VERSION for riscv64 built: $BIN/{$(echo $EXAMPLES | tr ' ' ',')}"

if [ "$RUN" = 1 ]; then
    log "building a riscv64 kernel with the musl examples in its initrd"
    INITRD_EXTRAS=
    for ex in $EXAMPLES; do
        INITRD_EXTRAS="$INITRD_EXTRAS $BIN/$ex"
    done
    make -C "$ROOT" ARCH=riscv64 BUILD_DIR=$REL_OUT \
        R64_EXTRA_INITRD="$INITRD_EXTRAS" \
        "$REL_OUT/riscv64/kernel.bin"

    log "starting QEMU (Ctrl-A x quits)"
    exec qemu-system-riscv64 -M virt -m 128M -nographic \
        -kernel "$OUT/riscv64/kernel.bin"
fi
