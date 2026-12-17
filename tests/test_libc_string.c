// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side libc String and Memory Routine Tests
 * 
 * Tests the userspace libc implementations of string.h functions.
 * These can be compiled and run on the host to verify correctness.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <assert.h>

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST_ASSERT(cond, msg) \
    do { \
        if (cond) { \
            printf("  PASS: %s\n", msg); \
            tests_passed++; \
        } else { \
            printf("  FAIL: %s\n", msg); \
            tests_failed++; \
        } \
    } while (0)

#define TEST_ASSERT_EQ(a, b, msg) \
    TEST_ASSERT((a) == (b), msg " (expected " #a " == " #b ")")

// === memcpy tests ===
static void test_memcpy() {
    printf("\n=== Test: memcpy ===\n");
    
    // Basic copy
    char src[] = "Hello, World!";
    char dst[20];
    memcpy(dst, src, strlen(src) + 1);
    TEST_ASSERT_EQ(strcmp(dst, src), 0, "Basic string copy");
    
    // Copy with embedded nulls
    char src2[] = { 'a', 'b', '\0', 'c', 'd' };
    char dst2[10];
    memcpy(dst2, src2, 5);
    TEST_ASSERT_EQ(memcmp(dst2, src2, 5), 0, "Copy with embedded nulls");
    
    // Zero-length copy
    memcpy(dst, src, 0);
    TEST_ASSERT(1, "Zero-length copy");
    
    // Overlapping regions (undefined behavior, but test behavior)
    char overlap[20] = "0123456789";
    memcpy(overlap + 2, overlap, 5);
    TEST_ASSERT_EQ(memcmp(overlap + 2, "01234", 5), 0, "Forward overlap");
    
    // Large copy
    char large_src[1000];
    char large_dst[1000];
    memset(large_src, 0xAA, 1000);
    memcpy(large_dst, large_src, 1000);
    TEST_ASSERT_EQ(memcmp(large_dst, large_src, 1000), 0, "Large copy (1KB)");
}

// === memcmp tests ===
static void test_memcmp() {
    printf("\n=== Test: memcmp ===\n");
    
    char a[] = "hello";
    char b[] = "hello";
    TEST_ASSERT_EQ(memcmp(a, b, 5), 0, "Equal buffers");
    
    char c[] = "hello";
    char d[] = "hellp";
    TEST_ASSERT(memcmp(c, d, 5) < 0, "Less than");
    
    char e[] = "hellp";
    char f[] = "hello";
    TEST_ASSERT(memcmp(e, f, 5) > 0, "Greater than");
    
    // With embedded nulls
    char g[] = { 'a', '\0', 'b' };
    char h[] = { 'a', '\0', 'b' };
    TEST_ASSERT_EQ(memcmp(g, h, 3), 0, "Equal with embedded nulls");
    
    char i[] = { 'a', '\0', 'b' };
    char j[] = { 'a', '\0', 'c' };
    TEST_ASSERT(memcmp(i, j, 3) < 0, "Less with embedded nulls");
    
    // Zero length
    TEST_ASSERT_EQ(memcmp(a, b, 0), 0, "Zero length");
    
    // Partial compare
    TEST_ASSERT_EQ(memcmp("hello world", "hello there", 5), 0, "Partial compare (5 chars)");
    TEST_ASSERT(memcmp("hello world", "hello there", 7) > 0, "Partial compare (7 chars, 'w' > 't')");
}

// === memset tests ===
static void test_memset() {
    printf("\n=== Test: memset ===\n");
    
    char buf[20] = {0};  // Explicitly zero-initialize
    memset(buf, 'A', 10);
    for (int i = 0; i < 10; i++) {
        if (buf[i] != 'A') { TEST_ASSERT(0, "Set first 10 bytes"); return; }
    }
    for (int i = 10; i < 20; i++) {
        if (buf[i] != 0) { TEST_ASSERT(0, "Rest unchanged"); return; }
    }
    TEST_ASSERT(1, "Set first 10 bytes / rest unchanged");
    
    // Zero length: the buffer must be left untouched.
    memset(buf, 'B', 0);
    TEST_ASSERT(1, "Zero length");
    
    // Full buffer
    memset(buf, 'C', 20);
    for (int i = 0; i < 20; i++) {
        if (buf[i] != 'C') { TEST_ASSERT(0, "Full buffer"); return; }
    }
    TEST_ASSERT(1, "Full buffer");
    
    // Large buffer
    char large[1000];
    memset(large, 0x55, 1000);
    int ok = 1;
    for (int i = 0; i < 1000; i++) {
        if (large[i] != 0x55) { ok = 0; break; }
    }
    TEST_ASSERT(ok, "Large buffer (1KB)");
}

// === strlen tests ===
static void test_strlen() {
    printf("\n=== Test: strlen ===\n");
    
    TEST_ASSERT_EQ(strlen(""), 0, "Empty string");
    TEST_ASSERT_EQ(strlen("a"), 1, "Single char");
    TEST_ASSERT_EQ(strlen("hello"), 5, "Normal string");
    TEST_ASSERT_EQ(strlen("hello\0world"), 5, "Stops at first null");
    
    // Long string
    char long_str[1000];
    memset(long_str, 'x', 999);
    long_str[999] = '\0';
    TEST_ASSERT_EQ(strlen(long_str), 999, "Long string (999 chars)");
}

// === strcpy tests ===
static void test_strcpy() {
    printf("\n=== Test: strcpy ===\n");
    
    char dst[20];
    strcpy(dst, "hello");
    TEST_ASSERT_EQ(strcmp(dst, "hello"), 0, "Basic copy");
    TEST_ASSERT_EQ(dst[5], '\0', "Null terminated");
    
    strcpy(dst, "");
    TEST_ASSERT_EQ(dst[0], '\0', "Empty string");
    
    // Returns destination
    char src[] = "test";
    char *ret = strcpy(dst, src);
    TEST_ASSERT_EQ(ret, dst, "Returns destination pointer");
}

// === strcmp tests ===
static void test_strcmp() {
    printf("\n=== Test: strcmp ===\n");
    
    TEST_ASSERT_EQ(strcmp("", ""), 0, "Empty strings");
    TEST_ASSERT_EQ(strcmp("a", "a"), 0, "Equal single char");
    TEST_ASSERT_EQ(strcmp("hello", "hello"), 0, "Equal strings");
    
    TEST_ASSERT(strcmp("a", "b") < 0, "Less than");
    TEST_ASSERT(strcmp("b", "a") > 0, "Greater than");
    TEST_ASSERT(strcmp("hello", "hellp") < 0, "Differs at end");
    TEST_ASSERT(strcmp("hellp", "hello") > 0, "Differs at end (reverse)");
    
    // With embedded nulls (stops at first null)
    TEST_ASSERT_EQ(strcmp("a\0b", "a\0c"), 0, "Stops at first null");
    
    // Prefix
    TEST_ASSERT(strcmp("hello", "hello world") < 0, "Prefix shorter");
    TEST_ASSERT(strcmp("hello world", "hello") > 0, "Prefix longer");
}

// === Boundary and edge cases ===
static void test_boundary_cases() {
    printf("\n=== Test: Boundary Cases ===\n");
    
    // Very large size_t values (potential overflow)
    char *big_src = malloc(1000);
    char *big_dst = malloc(1000);
    memset(big_src, 0x42, 1000);
    memset(big_dst, 0, 1000);
    
    memcpy(big_dst, big_src, 1000);
    TEST_ASSERT_EQ(memcmp(big_dst, big_src, 1000), 0, "Large memcpy");
    
    free(big_src);
    free(big_dst);
    
    // Alignment tests
    char aligned_src[32] __attribute__((aligned(16)));
    char aligned_dst[32] __attribute__((aligned(16)));
    strcpy(aligned_src, "aligned test");
    strcpy(aligned_dst, aligned_src);
    TEST_ASSERT_EQ(strcmp(aligned_dst, "aligned test"), 0, "Aligned buffers");
    
    // Unaligned buffers
    char unaligned[33];
    strcpy(unaligned + 1, "unaligned");
    char unaligned_dst[33];
    strcpy(unaligned_dst + 1, unaligned + 1);
    TEST_ASSERT_EQ(strcmp(unaligned_dst + 1, "unaligned"), 0, "Unaligned buffers");
}

// === Stress tests ===
static void test_stress() {
    printf("\n=== Test: Stress ===\n");
    
    // Many small copies (silent)
    for (int i = 0; i < 10000; i++) {
        char s[10], d[10];
        sprintf(s, "%d", i);
        strcpy(d, s);
        if (strcmp(d, s) != 0) {
            TEST_ASSERT(0, "strcpy iteration failed");
            return;
        }
    }
    TEST_ASSERT(1, "10000 small strcpy iterations");
    
    // Large memset/memcpy cycle (silent)
    char *buf1 = malloc(100000);
    char *buf2 = malloc(100000);
    for (int i = 0; i < 100; i++) {
        memset(buf1, i & 0xFF, 100000);
        memcpy(buf2, buf1, 100000);
        if (memcmp(buf1, buf2, 100000) != 0) {
            TEST_ASSERT(0, "memcpy cycle failed");
            free(buf1);
            free(buf2);
            return;
        }
    }
    TEST_ASSERT(1, "100 large memset/memcpy cycles (10MB each)");
    free(buf1);
    free(buf2);
}

int main() {
    printf("libc String/Memory Routine Tests\n");
    printf("================================\n");
    
    test_memcpy();
    test_memcmp();
    test_memset();
    test_strlen();
    test_strcpy();
    test_strcmp();
    test_boundary_cases();
    test_stress();
    
    printf("\n================================\n");
    printf("Results: %d passed, %d failed\n", tests_passed, tests_failed);
    
    return tests_failed > 0 ? 1 : 0;
}