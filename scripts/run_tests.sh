#!/bin/bash
# Test runner script for MUPIX host-side tests

set -e

BUILD_DIR="build/tests"
mkdir -p "$BUILD_DIR"

echo "Building host-side tests..."

# Test 1: MUPIXFS
echo "  Building test_mupixfs..."
clang -O2 -Wall -Wextra -std=c11 -I. tests/test_mupixfs.c -o "$BUILD_DIR/test_mupixfs"

# Test 2: ELF32
echo "  Building test_elf..."
clang -O2 -Wall -Wextra -std=c11 -I. tests/test_elf.c -o "$BUILD_DIR/test_elf"

# Test 3: libc string routines
echo "  Building test_libc_string..."
clang -O2 -Wall -Wextra -std=c11 -I. tests/test_libc_string.c -o "$BUILD_DIR/test_libc_string"

# Test 4: PMM allocator
echo "  Building test_pmm..."
clang -O2 -Wall -Wextra -std=c11 -I. tests/test_pmm.c -o "$BUILD_DIR/test_pmm"

echo ""
echo "Running tests..."
echo "================"

FAILED=0

run_test() {
    local name=$1
    local binary=$2
    echo ""
    echo "Running $name..."
    if "$binary"; then
        echo "$name: PASSED"
    else
        echo "$name: FAILED"
        FAILED=1
    fi
}

run_test "MUPIXFS" "$BUILD_DIR/test_mupixfs"
run_test "ELF32" "$BUILD_DIR/test_elf"
run_test "libc string" "$BUILD_DIR/test_libc_string"
run_test "PMM allocator" "$BUILD_DIR/test_pmm"

echo ""
echo "================"
if [ $FAILED -eq 0 ]; then
    echo "All tests PASSED"
    exit 0
else
    echo "Some tests FAILED"
    exit 1
fi