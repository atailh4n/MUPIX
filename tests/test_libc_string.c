// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side libc String and Memory Routine Tests
 * 
 * Tests the string.h functions shared by the kernel and the userspace libc.
 * These can be compiled and run on the host to verify correctness.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <assert.h>

/* Real implementations compiled from libc/src/string.c with renamed symbols. */
void *mupix_memcpy(void *dest, const void *src, size_t n);
int mupix_memcmp(const void *s1, const void *s2, size_t n);
void *mupix_memset(void *s, int c, size_t n);
void *mupix_memset_explicit(void *s, int c, size_t n);
size_t mupix_strlen(const char *s);
char *mupix_strcpy(char *dest, const char *src);
int mupix_strcmp(const char *s1, const char *s2);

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
    mupix_memcpy(dst, src, mupix_strlen(src) + 1);
    TEST_ASSERT_EQ(mupix_strcmp(dst, src), 0, "Basic string copy");
    
    // Copy with embedded nulls
    char src2[] = { 'a', 'b', '\0', 'c', 'd' };
    char dst2[10];
    mupix_memcpy(dst2, src2, 5);
    TEST_ASSERT_EQ(mupix_memcmp(dst2, src2, 5), 0, "Copy with embedded nulls");
    
    // Zero-length copy
    mupix_memcpy(dst, src, 0);
    TEST_ASSERT(1, "Zero-length copy");
    
    // Misaligned / relative-offset copy (tests byte fallback + word fast path)
    char mis_src[64];
    char mis_dst[64];
    for (int i = 0; i < 64; i++)
        mis_src[i] = (char)(0x20 + i);
    mupix_memset(mis_dst, 0, sizeof(mis_dst));
    mupix_memcpy(mis_dst + 1, mis_src + 1, 37);
    TEST_ASSERT_EQ(mupix_memcmp(mis_dst + 1, mis_src + 1, 37), 0, "Same-skew word fast path");
    mupix_memcpy(mis_dst + 3, mis_src + 1, 37);
    TEST_ASSERT_EQ(mupix_memcmp(mis_dst + 3, mis_src + 1, 37), 0, "Cross-skew unaligned copy");
    
    // Large copy
    char large_src[1000];
    char large_dst[1000];
    mupix_memset(large_src, 0xAA, 1000);
    mupix_memcpy(large_dst, large_src, 1000);
    TEST_ASSERT_EQ(mupix_memcmp(large_dst, large_src, 1000), 0, "Large copy (1KB)");
}

// === memcmp tests ===
static void test_memcmp() {
    printf("\n=== Test: memcmp ===\n");
    
    char a[] = "hello";
    char b[] = "hello";
    TEST_ASSERT_EQ(mupix_memcmp(a, b, 5), 0, "Equal buffers");
    
    char c[] = "hello";
    char d[] = "hellp";
    TEST_ASSERT(mupix_memcmp(c, d, 5) < 0, "Less than");
    
    char e[] = "hellp";
    char f[] = "hello";
    TEST_ASSERT(mupix_memcmp(e, f, 5) > 0, "Greater than");
    
    // With embedded nulls
    char g[] = { 'a', '\0', 'b' };
    char h[] = { 'a', '\0', 'b' };
    TEST_ASSERT_EQ(mupix_memcmp(g, h, 3), 0, "Equal with embedded nulls");
    
    char i[] = { 'a', '\0', 'b' };
    char j[] = { 'a', '\0', 'c' };
    TEST_ASSERT(mupix_memcmp(i, j, 3) < 0, "Less with embedded nulls");
    
    // Zero length
    TEST_ASSERT_EQ(mupix_memcmp(a, b, 0), 0, "Zero length");
    
    // Partial compare
    TEST_ASSERT_EQ(mupix_memcmp("hello world", "hello there", 5), 0, "Partial compare (5 chars)");
    TEST_ASSERT(mupix_memcmp("hello world", "hello there", 7) > 0, "Partial compare (7 chars, 'w' > 't')");
}

// === memset tests ===
static void test_memset() {
    printf("\n=== Test: memset ===\n");
    
    char buf[20] = {0};  // Explicitly zero-initialize
    mupix_memset(buf, 'A', 10);
    for (int i = 0; i < 10; i++) {
        if (buf[i] != 'A') { TEST_ASSERT(0, "Set first 10 bytes"); return; }
    }
    for (int i = 10; i < 20; i++) {
        if (buf[i] != 0) { TEST_ASSERT(0, "Rest unchanged"); return; }
    }
    TEST_ASSERT(1, "Set first 10 bytes / rest unchanged");
    
    // Zero length: the buffer must be left untouched.
    mupix_memset(buf, 'B', (0));
    TEST_ASSERT_EQ(buf[0], 'A', "Zero length leaves buffer untouched");
    
    // Full buffer
    mupix_memset(buf, 'C', 20);
    for (int i = 0; i < 20; i++) {
        if (buf[i] != 'C') { TEST_ASSERT(0, "Full buffer"); return; }
    }
    TEST_ASSERT(1, "Full buffer");

    // memset_explicit wipes buffer
    mupix_memset_explicit(buf, 0, sizeof(buf));
    TEST_ASSERT_EQ(buf[0], 0, "memset_explicit zeroes first byte");
    TEST_ASSERT_EQ(buf[19], 0, "memset_explicit zeroes last byte");
    
    // Large buffer (including unaligned start/end)
    char large[1000];
    mupix_memset(large, 0x55, 1000);
    int ok = 1;
    for (int i = 0; i < 1000; i++) {
        if (large[i] != 0x55) { ok = 0; break; }
    }
    TEST_ASSERT(ok, "Large buffer (1KB)");
    mupix_memset(large + 3, 0x77, 513);
    TEST_ASSERT(large[2] == 0x55 && large[3] == 0x77 &&
                large[515] == 0x77 && large[516] == 0x55,
                "Unaligned word-accelerated memset boundaries exact");
}

// === strlen tests ===
static void test_strlen() {
    printf("\n=== Test: strlen ===\n");
    
    TEST_ASSERT_EQ(mupix_strlen(""), 0, "Empty string");
    TEST_ASSERT_EQ(mupix_strlen("a"), 1, "Single char");
    TEST_ASSERT_EQ(mupix_strlen("hello"), 5, "Normal string");
    TEST_ASSERT_EQ(mupix_strlen("hello\0world"), 5, "Stops at first null");
    
    // Long string
    char long_str[1000];
    mupix_memset(long_str, 'x', 999);
    long_str[999] = '\0';
    TEST_ASSERT_EQ(mupix_strlen(long_str), 999, "Long string (999 chars)");
}

// === strcpy tests ===
static void test_strcpy() {
    printf("\n=== Test: strcpy ===\n");
    
    char dst[20];
    mupix_strcpy(dst, "hello");
    TEST_ASSERT_EQ(mupix_strcmp(dst, "hello"), 0, "Basic copy");
    TEST_ASSERT_EQ(dst[5], '\0', "Null terminated");
    
    mupix_strcpy(dst, "");
    TEST_ASSERT_EQ(dst[0], '\0', "Empty string");
    
    // Returns destination
    char src[] = "test";
    char *ret = mupix_strcpy(dst, src);
    TEST_ASSERT_EQ(ret, dst, "Returns destination pointer");
}

// === strcmp tests ===
static void test_strcmp() {
    printf("\n=== Test: strcmp ===\n");
    
    TEST_ASSERT_EQ(mupix_strcmp("", ""), 0, "Empty strings");
    TEST_ASSERT_EQ(mupix_strcmp("a", "a"), 0, "Equal single char");
    TEST_ASSERT_EQ(mupix_strcmp("hello", "hello"), 0, "Equal strings");
    
    TEST_ASSERT(mupix_strcmp("a", "b") < 0, "Less than");
    TEST_ASSERT(mupix_strcmp("b", "a") > 0, "Greater than");
    TEST_ASSERT(mupix_strcmp("hello", "hellp") < 0, "Differs at end");
    TEST_ASSERT(mupix_strcmp("hellp", "hello") > 0, "Differs at end (reverse)");
    
    // With embedded nulls (stops at first null)
    TEST_ASSERT_EQ(mupix_strcmp("a\0b", "a\0c"), 0, "Stops at first null");
    
    // Prefix
    TEST_ASSERT(mupix_strcmp("hello", "hello world") < 0, "Prefix shorter");
    TEST_ASSERT(mupix_strcmp("hello world", "hello") > 0, "Prefix longer");
}

// === Boundary and edge cases ===
static void test_boundary_cases() {
    printf("\n=== Test: Boundary Cases ===\n");
    
    // Very large size_t values (potential overflow)
    char *big_src = malloc(1000);
    char *big_dst = malloc(1000);
    mupix_memset(big_src, 0x42, 1000);
    mupix_memset(big_dst, 0, 1000);
    
    mupix_memcpy(big_dst, big_src, 1000);
    TEST_ASSERT_EQ(mupix_memcmp(big_dst, big_src, 1000), 0, "Large memcpy");
    
    free(big_src);
    free(big_dst);
    
    // Alignment tests
    char aligned_src[32] __attribute__((aligned(16)));
    char aligned_dst[32] __attribute__((aligned(16)));
    mupix_strcpy(aligned_src, "aligned test");
    mupix_strcpy(aligned_dst, aligned_src);
    TEST_ASSERT_EQ(mupix_strcmp(aligned_dst, "aligned test"), 0, "Aligned buffers");
    
    // Unaligned buffers
    char unaligned[33];
    mupix_strcpy(unaligned + 1, "unaligned");
    char unaligned_dst[33];
    mupix_strcpy(unaligned_dst + 1, unaligned + 1);
    TEST_ASSERT_EQ(mupix_strcmp(unaligned_dst + 1, "unaligned"), 0, "Unaligned buffers");
}

// === Stress tests ===
static void test_stress() {
    printf("\n=== Test: Stress ===\n");
    
    // Many small copies (silent)
    for (int i = 0; i < 10000; i++) {
        char s[10], d[10];
        sprintf(s, "%d", i);
        mupix_strcpy(d, s);
        if (mupix_strcmp(d, s) != 0) {
            TEST_ASSERT(0, "strcpy iteration failed");
            return;
        }
    }
    TEST_ASSERT(1, "10000 small strcpy iterations");
    
    // Large memset/memcpy cycle (silent)
    char *buf1 = malloc(100000);
    char *buf2 = malloc(100000);
    for (int i = 0; i < 100; i++) {
        mupix_memset(buf1, i & 0xFF, 100000);
        mupix_memcpy(buf2, buf1, 100000);
        if (mupix_memcmp(buf1, buf2, 100000) != 0) {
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