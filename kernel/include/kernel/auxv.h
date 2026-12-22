// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_AUXV_H
#define KERNEL_AUXV_H

#include <stddef.h>
#include <stdint.h>

/**
 * Auxiliary vector for the initial process stack (kernel/exec/auxv.c).
 *
 * On a successful execve the kernel puts the classic Linux-style startup
 * block on the new program's stack: argc, argv, envp and then a
 * NULL-terminated array of {type, value} pairs -- the auxiliary vector.
 * AT_NULL terminates it.
 *
 * The a_type/a_val encoding and the numbers below are Linux's, so a
 * libc or a static runtime written for Linux (musl, for one) reads the
 * vector the way it expects.  Only a subset is provided; anything else is
 * simply absent, and consumers must treat an unknown/missing type as
 * "use the default".
 *
 * Every value is one machine word (uintptr_t): 32 bits on i386, 64 on
 * riscv64.  The stack layout is documented in sdk/ABI.md section 2.4.
 */

/* Terminator of the vector (always last). */
#define AT_NULL     0
/* End of the vector that can be ignored (unused; accepted if seen). */
#define AT_IGNORE   1
/* Address of the program's ELF header in memory. */
#define AT_EXECFD   2
/* Address where the program headers are mapped (PT_PHDR equivalent). */
#define AT_PHDR     3
/* Size in bytes of one program header entry (e_phentsize). */
#define AT_PHENT    4
/* Number of program header entries (e_phnum). */
#define AT_PHNUM    5
/* System page size in bytes. */
#define AT_PAGESZ   6
/* Base address the interpreter (dynamic loader) was loaded at (0 when static). */
#define AT_BASE     7
/* File descriptor of the program (unused). */
#define AT_FLAGS    8
/* Program entry point (e_entry). */
#define AT_ENTRY    9
/* Real/effective uid and gid (u32 words in Linux; one machine word here). */
#define AT_UID      11
#define AT_EUID     12
#define AT_GID      13
#define AT_EGID     14
/* "Secure execution" flag (setuid-transition), 0 or 1. */
#define AT_SECURE   23
/* Address of 16 random bytes, filled by the kernel CSPRNG. */
#define AT_RANDOM   25
/* Address of the executed path string on the stack. */
#define AT_EXECFN   31
/* Hardware capability bits (0 when none are advertised). */
#define AT_HWCAP    16
/* Clock ticks per second (USER_HZ). */
#define AT_CLKTCK   17

/* One {type, value} pair; an array of these ends the startup block. */
typedef struct auxv_pair
{
    uintptr_t a_type;
    uintptr_t a_val;
} auxv_pair_t;

/* Number of machine words one pair occupies. */
#define AUXV_PAIR_WORDS (sizeof(auxv_pair_t) / sizeof(uintptr_t))

/* 16 random bytes for AT_RANDOM. */
#define AUXV_RANDOM_BYTES 16

/*
 * What the ELF loader hands over about the image it just mapped, so the
 * stack builder can fill AT_PHDR/AT_PHENT/AT_PHNUM/AT_ENTRY:
 *
 *   phdr   address of the program headers in the new image (0 if the
 *          image's PT_LOAD segments do not cover them),
 *   phent  e_phentsize, phnum e_phnum,
 *   entry  e_entry.
 */
typedef struct auxv_image
{
    uintptr_t phdr;
    uintptr_t phent;
    uintptr_t phnum;
    uintptr_t entry;
} auxv_image_t;

/**
 * auxv_phdr - AT_PHDR value for a loaded image
 * @phoff:          e_phoff (program header table offset in the file)
 * @phdr_seg_off:   p_offset of the first PT_LOAD segment
 * @phdr_seg_vaddr: p_vaddr of that segment
 *
 * The program headers are mapped at phdr_seg_vaddr + (phoff - phdr_seg_off)
 * when the first PT_LOAD covers e_phoff in file space (the user linker
 * scripts put the headers inside the text segment, see sdk/ABI.md).
 * Returns 0 when e_phoff is outside that segment: AT_PHDR = 0 then tells
 * a runtime that it cannot locate the headers, and a TLS-initializing
 * libc (musl reads PT_TLS through the phdrs) cannot set up thread-local
 * storage from them.
 */
static inline uintptr_t auxv_phdr(uintptr_t phoff, uintptr_t phdr_seg_off,
                                 uintptr_t phdr_seg_vaddr)
{
    if (phoff < phdr_seg_off)
        return 0;
    return phdr_seg_vaddr + (phoff - phdr_seg_off);
}

/*
 * The pair list a program sees (in this order):
 *
 *   AT_PAGESZ, AT_PHDR, AT_PHENT, AT_PHNUM, AT_ENTRY, AT_BASE,
 *   AT_RANDOM, AT_UID, AT_EUID, AT_GID, AT_EGID, AT_SECURE,
 *   AT_EXECFN, AT_HWCAP, AT_CLKTCK, AT_NULL
 *
 * The layout builder (auxv_build) emits exactly this order on both
 * architectures.
 */
#define AUXV_PAIRS 16

/*
 * auxv_build - Fill the pair array for a new process image
 * @pairs:   AUXV_PAIRS entries, written in the order documented above
 * @img:     program header information from the ELF loader
 * @path_va: address of the executed path string on the new stack
 * @random:  address of AUXV_RANDOM_BYTES of random bytes on the new stack
 * @uid/@euid/@gid/@egid: the four identity values of the process after
 *           the exec transition (Linux puts them in AT_UID..AT_EGID)
 * @secure:  non-zero when the exec changed the identity (set-uid/set-gid),
 *           i.e. AT_SECURE: a runtime must not trust the environment
 * @hwcap:   AT_HWCAP value (0 on both current ports)
 */
void auxv_build(auxv_pair_t pairs[AUXV_PAIRS], const auxv_image_t *img,
                uintptr_t path_va, uintptr_t random, uint32_t uid,
                uint32_t euid, uint32_t gid, uint32_t egid, int secure,
                uintptr_t hwcap);

#endif /* KERNEL_AUXV_H */
