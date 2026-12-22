// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/auxv.h>

/*
 * The auxiliary vector is pure data: this module fills the pair array and
 * both architecture stack builders copy it to the new stack.  Keeping the
 * contents here means i386 and riscv64 cannot drift apart (the order is
 * the contract documented in sdk/ABI.md).
 */

void auxv_build(auxv_pair_t pairs[AUXV_PAIRS], const auxv_image_t *img,
                uintptr_t path_va, uintptr_t random, uint32_t uid,
                uint32_t euid, uint32_t gid, uint32_t egid, int secure,
                uintptr_t hwcap)
{
    const auxv_image_t none = {0, 0, 0, 0};

    if (!img)
        img = &none;

    int i = 0;
    pairs[i].a_type = AT_PAGESZ; pairs[i++].a_val = 4096;
    pairs[i].a_type = AT_PHDR;   pairs[i++].a_val = img->phdr;
    pairs[i].a_type = AT_PHENT;  pairs[i++].a_val = img->phent;
    pairs[i].a_type = AT_PHNUM;  pairs[i++].a_val = img->phnum;
    pairs[i].a_type = AT_ENTRY;  pairs[i++].a_val = img->entry;
    pairs[i].a_type = AT_BASE;   pairs[i++].a_val = 0; /* static image */
    pairs[i].a_type = AT_RANDOM; pairs[i++].a_val = random;
    pairs[i].a_type = AT_UID;    pairs[i++].a_val = (uintptr_t)uid;
    pairs[i].a_type = AT_EUID;   pairs[i++].a_val = (uintptr_t)euid;
    pairs[i].a_type = AT_GID;    pairs[i++].a_val = (uintptr_t)gid;
    pairs[i].a_type = AT_EGID;   pairs[i++].a_val = (uintptr_t)egid;
    pairs[i].a_type = AT_SECURE; pairs[i++].a_val = secure ? 1u : 0u;
    pairs[i].a_type = AT_EXECFN; pairs[i++].a_val = path_va;
    pairs[i].a_type = AT_HWCAP;  pairs[i++].a_val = hwcap;
    pairs[i].a_type = AT_CLKTCK; pairs[i++].a_val = 100; /* USER_HZ */
    pairs[i].a_type = AT_NULL;   pairs[i++].a_val = 0;

    /* The header promises exactly one terminator as the last pair. */
    (void)i;
}
