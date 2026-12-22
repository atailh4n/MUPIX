// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_TOKEN_H
#define KERNEL_TOKEN_H

#include <stdint.h>

#include <cred.h>

struct object_header;

/*
 * Credential tokens (Auth-A §3.7, K8).
 *
 * A token is an unnamed object carrying one immutable cred_t.  Holding a
 * handle with TOKEN_ACCESS_APPLY is the authority: token_apply() replaces
 * the calling process's credential with the token's (all threads) and,
 * for a TOKEN_ONE_SHOT token, consumes it.  Tokens are how a privileged
 * parent hands a narrower identity to a child without the child ever
 * seeing the parent's full credential.
 *
 * Handles are ordinary descriptors, so the existing dup/restrict/IPC
 * transfer paths can only narrow their rights.  A token is freed with its
 * last handle reference; closing every handle is the revocation.
 */

/* Create a token from @spec; returns a descriptor or a negative errno. */
int token_create(const cred_spec_t *spec, unsigned flags, uint64_t expires_ns);

/* Apply the token behind @fd to the caller's process. */
int token_apply(int fd);

/* The token object type descriptor (kernel/security/token.c). */
struct object_type *token_object_type(void);

/* kstat/test helpers: live token count is KSTAT_TOKEN_LIVE. */

#endif /* KERNEL_TOKEN_H */
