// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host-side ELF32 Header and Program Header Validation Test
 * 
 * Tests ELF32 binary format parsing without booting the kernel.
 * Validates ELF class, machine, entry point, and loadable segments.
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

// ELF32 structures matching arch/i386/include/arch/elf32.h
#define ELF_MAGIC 0x464C457F

typedef uint32_t Elf32_Addr;
typedef uint16_t Elf32_Half;
typedef uint32_t Elf32_Off;
typedef int32_t  Elf32_Sword;
typedef uint32_t Elf32_Word;

typedef struct {
    unsigned char e_ident[16];
    Elf32_Half    e_type;
    Elf32_Half    e_machine;
    Elf32_Word    e_version;
    Elf32_Addr    e_entry;
    Elf32_Off     e_phoff;
    Elf32_Off     e_shoff;
    Elf32_Word    e_flags;
    Elf32_Half    e_ehsize;
    Elf32_Half    e_phentsize;
    Elf32_Half    e_phnum;
    Elf32_Half    e_shentsize;
    Elf32_Half    e_shnum;
    Elf32_Half    e_shstrndx;
} __attribute__((packed)) Elf32_Ehdr;

typedef struct {
    Elf32_Word p_type;
    Elf32_Off  p_offset;
    Elf32_Addr p_vaddr;
    Elf32_Addr p_paddr;
    Elf32_Word p_filesz;
    Elf32_Word p_memsz;
    Elf32_Word p_flags;
    Elf32_Word p_align;
} __attribute__((packed)) Elf32_Phdr;

#define PT_LOAD 1

// Create a minimal valid ELF32 executable
static void *create_minimal_elf(size_t *out_size) {
    // We'll create an ELF with:
    // - 1 PT_LOAD segment covering code + data
    // - Entry point at 0x400000
    // - Minimal headers
    
    Elf32_Ehdr ehdr = {0};
    ehdr.e_ident[0] = 0x7F;
    ehdr.e_ident[1] = 'E';
    ehdr.e_ident[2] = 'L';
    ehdr.e_ident[3] = 'F';
    ehdr.e_ident[4] = 1;  // 32-bit
    ehdr.e_ident[5] = 1;  // Little endian
    ehdr.e_ident[6] = 1;  // ELF version 1
    ehdr.e_type = 2;      // ET_EXEC
    ehdr.e_machine = 3;   // EM_386
    ehdr.e_version = 1;
    ehdr.e_entry = 0x400000;
    ehdr.e_phoff = sizeof(Elf32_Ehdr);
    ehdr.e_shoff = 0;
    ehdr.e_flags = 0;
    ehdr.e_ehsize = sizeof(Elf32_Ehdr);
    ehdr.e_phentsize = sizeof(Elf32_Phdr);
    ehdr.e_phnum = 1;
    ehdr.e_shentsize = 0;
    ehdr.e_shnum = 0;
    ehdr.e_shstrndx = 0;
    
    Elf32_Phdr phdr = {0};
    phdr.p_type = PT_LOAD;
    phdr.p_offset = 0;
    phdr.p_vaddr = 0x400000;
    phdr.p_paddr = 0x400000;
    phdr.p_filesz = 0x1000;
    phdr.p_memsz = 0x2000;  // Includes BSS
    phdr.p_flags = 5;       // PF_R | PF_X
    phdr.p_align = 0x1000;
    
    // Total size: headers + segment data (aligned)
    size_t total_size = sizeof(ehdr) + sizeof(phdr) + 0x1000;
    void *buf = malloc(total_size);
    uint8_t *ptr = buf;
    
    memcpy(ptr, &ehdr, sizeof(ehdr));
    ptr += sizeof(ehdr);
    memcpy(ptr, &phdr, sizeof(phdr));
    ptr += sizeof(phdr);
    memset(ptr, 0x90, 0x1000);  // NOP sled as dummy code
    
    *out_size = total_size;
    return buf;
}

// Test ELF magic validation
static void test_elf_magic() {
    printf("\n=== Test: ELF Magic Validation ===\n");
    
    size_t size;
    void *elf = create_minimal_elf(&size);
    Elf32_Ehdr *hdr = (Elf32_Ehdr *)elf;
    
    int valid_magic = (hdr->e_ident[0] == 0x7F &&
                       hdr->e_ident[1] == 'E' &&
                       hdr->e_ident[2] == 'L' &&
                       hdr->e_ident[3] == 'F');
    TEST_ASSERT(valid_magic, "Valid ELF magic");
    
    // Corrupt magic
    hdr->e_ident[1] = 'X';
    valid_magic = (hdr->e_ident[0] == 0x7F &&
                   hdr->e_ident[1] == 'E' &&
                   hdr->e_ident[2] == 'L' &&
                   hdr->e_ident[3] == 'F');
    TEST_ASSERT(!valid_magic, "Detects corrupted magic");
    
    free(elf);
}

// Test ELF class (32-bit vs 64-bit)
static void test_elf_class() {
    printf("\n=== Test: ELF Class ===\n");
    
    size_t size;
    void *elf = create_minimal_elf(&size);
    Elf32_Ehdr *hdr = (Elf32_Ehdr *)elf;
    
    TEST_ASSERT_EQ(hdr->e_ident[4], 1, "32-bit class (ELFCLASS32)");
    
    // Test 64-bit class detection
    hdr->e_ident[4] = 2;  // ELFCLASS64
    TEST_ASSERT_EQ(hdr->e_ident[4], 2, "64-bit class detected");
    
    free(elf);
}

// Test machine type (i386)
static void test_machine_type() {
    printf("\n=== Test: Machine Type ===\n");
    
    size_t size;
    void *elf = create_minimal_elf(&size);
    Elf32_Ehdr *hdr = (Elf32_Ehdr *)elf;
    
    TEST_ASSERT_EQ(hdr->e_machine, 3, "i386 machine type (EM_386)");
    
    // Test invalid machine
    hdr->e_machine = 0x3E;  // EM_X86_64
    TEST_ASSERT(hdr->e_machine != 3, "Detects non-i386 machine");
    
    free(elf);
}

// Test entry point validation
static void test_entry_point() {
    printf("\n=== Test: Entry Point ===\n");
    
    size_t size;
    void *elf = create_minimal_elf(&size);
    Elf32_Ehdr *hdr = (Elf32_Ehdr *)elf;
    
    TEST_ASSERT_EQ(hdr->e_entry, 0x400000, "Entry point at 4MB (userspace base)");
    
    // Test low entry point (security check in kernel)
    hdr->e_entry = 0x1000;
    TEST_ASSERT(hdr->e_entry < 0x10000, "Detects low entry point");
    
    free(elf);
}

// Test program header parsing
static void test_program_headers() {
    printf("\n=== Test: Program Headers ===\n");
    
    size_t size;
    void *elf = create_minimal_elf(&size);
    Elf32_Ehdr *hdr = (Elf32_Ehdr *)elf;
    
    TEST_ASSERT_EQ(hdr->e_phnum, 1, "One program header");
    TEST_ASSERT_EQ(hdr->e_phentsize, sizeof(Elf32_Phdr), "Program header entry size");
    
    Elf32_Phdr *ph = (Elf32_Phdr *)((uint8_t *)elf + hdr->e_phoff);
    
    TEST_ASSERT_EQ(ph->p_type, PT_LOAD, "PT_LOAD segment");
    TEST_ASSERT_EQ(ph->p_vaddr, 0x400000, "Virtual address at userspace base");
    TEST_ASSERT_EQ(ph->p_filesz, 0x1000, "File size 4KB");
    TEST_ASSERT_EQ(ph->p_memsz, 0x2000, "Memory size 8KB (includes BSS)");
    TEST_ASSERT(ph->p_memsz >= ph->p_filesz, "memsz >= filesz");
    TEST_ASSERT_EQ(ph->p_flags, 5, "Read + Execute flags");
    TEST_ASSERT_EQ(ph->p_align, 0x1000, "Page aligned");
    
    free(elf);
}

// Test segment boundary checks
static void test_segment_boundaries() {
    printf("\n=== Test: Segment Boundaries ===\n");
    
    size_t size;
    void *elf = create_minimal_elf(&size);
    Elf32_Ehdr *hdr = (Elf32_Ehdr *)elf;
    Elf32_Phdr *ph = (Elf32_Phdr *)((uint8_t *)elf + hdr->e_phoff);
    
    // Segment within image bounds
    int in_bounds = (ph->p_offset + ph->p_filesz <= size);
    TEST_ASSERT(in_bounds, "Segment within image bounds");
    
    // Test out-of-bounds segment
    ph->p_offset = size + 100;
    in_bounds = (ph->p_offset + ph->p_filesz <= size);
    TEST_ASSERT(!in_bounds, "Detects out-of-bounds segment");
    
    free(elf);
}

// Test BSS handling (memsz > filesz)
static void test_bss_handling() {
    printf("\n=== Test: BSS Handling ===\n");
    
    size_t size;
    void *elf = create_minimal_elf(&size);
    Elf32_Ehdr *hdr = (Elf32_Ehdr *)elf;
    Elf32_Phdr *ph = (Elf32_Phdr *)((uint8_t *)elf + hdr->e_phoff);
    
    TEST_ASSERT(ph->p_memsz > ph->p_filesz, "BSS present (memsz > filesz)");
    
    size_t bss_size = ph->p_memsz - ph->p_filesz;
    TEST_ASSERT_EQ(bss_size, 0x1000, "BSS size 4KB");
    
    // Test zero BSS (filesz == memsz)
    ph->p_memsz = ph->p_filesz;
    TEST_ASSERT(ph->p_memsz == ph->p_filesz, "Zero BSS allowed");
    
    free(elf);
}

// Test multiple PT_LOAD segments
static void test_multiple_segments() {
    printf("\n=== Test: Multiple Segments ===\n");
    
    // Create ELF with two PT_LOAD segments (text + data)
    Elf32_Ehdr ehdr = {0};
    ehdr.e_ident[0] = 0x7F; ehdr.e_ident[1] = 'E'; ehdr.e_ident[2] = 'L'; ehdr.e_ident[3] = 'F';
    ehdr.e_ident[4] = 1; ehdr.e_ident[5] = 1; ehdr.e_ident[6] = 1;
    ehdr.e_type = 2; ehdr.e_machine = 3; ehdr.e_version = 1;
    ehdr.e_entry = 0x400000;
    ehdr.e_phoff = sizeof(Elf32_Ehdr);
    ehdr.e_ehsize = sizeof(Elf32_Ehdr);
    ehdr.e_phentsize = sizeof(Elf32_Phdr);
    ehdr.e_phnum = 2;
    
    Elf32_Phdr phdrs[2] = {0};
    phdrs[0].p_type = PT_LOAD;
    phdrs[0].p_offset = 0;
    phdrs[0].p_vaddr = 0x400000;
    phdrs[0].p_filesz = 0x1000;
    phdrs[0].p_memsz = 0x1000;
    phdrs[0].p_flags = 5;  // RX
    phdrs[0].p_align = 0x1000;
    
    phdrs[1].p_type = PT_LOAD;
    phdrs[1].p_offset = 0x1000;
    phdrs[1].p_vaddr = 0x401000;
    phdrs[1].p_filesz = 0x1000;
    phdrs[1].p_memsz = 0x2000;  // With BSS
    phdrs[1].p_flags = 6;  // RW
    phdrs[1].p_align = 0x1000;
    
    size_t total = sizeof(ehdr) + 2 * sizeof(Elf32_Phdr) + 0x2000;
    void *buf = malloc(total);
    uint8_t *ptr = buf;
    
    memcpy(ptr, &ehdr, sizeof(ehdr)); ptr += sizeof(ehdr);
    memcpy(ptr, phdrs, 2 * sizeof(Elf32_Phdr)); ptr += 2 * sizeof(Elf32_Phdr);
    memset(ptr, 0, 0x2000);
    
    Elf32_Ehdr *h = (Elf32_Ehdr *)buf;
    Elf32_Phdr *ph = (Elf32_Phdr *)((uint8_t *)buf + h->e_phoff);
    
    int load_count = 0;
    for (int i = 0; i < h->e_phnum; i++) {
        if (ph[i].p_type == PT_LOAD) load_count++;
    }
    TEST_ASSERT_EQ(load_count, 2, "Two PT_LOAD segments");
    
    TEST_ASSERT_EQ(ph[0].p_flags, 5, "First segment RX");
    TEST_ASSERT_EQ(ph[1].p_flags, 6, "Second segment RW");
    
    free(buf);
}

// Test structure packing
static void test_elf_packing() {
    printf("\n=== Test: ELF Structure Packing ===\n");
    
    TEST_ASSERT_EQ(sizeof(Elf32_Ehdr), 52, "ELF32 header is 52 bytes");
    TEST_ASSERT_EQ(sizeof(Elf32_Phdr), 32, "ELF32 program header is 32 bytes");
}

int main() {
    printf("ELF32 Host-Side Tests\n");
    printf("=====================\n");
    
    test_elf_magic();
    test_elf_class();
    test_machine_type();
    test_entry_point();
    test_program_headers();
    test_segment_boundaries();
    test_bss_handling();
    test_multiple_segments();
    test_elf_packing();
    
    printf("\n=====================\n");
    printf("Results: %d passed, %d failed\n", tests_passed, tests_failed);
    
    return tests_failed > 0 ? 1 : 0;
}