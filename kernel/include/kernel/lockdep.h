// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_LOCKDEP_H
#define KERNEL_LOCKDEP_H

#include <kernel/config.h>

/*
 * Lightweight debug lock validator.
 *
 * CONFIG_DEBUG builds track how many spinlocks the current CPU holds and in
 * what order.  Two invariants are enforced:
 *
 *   1. LIFO release: a lock must be released in the reverse order it was
 *      acquired.  That catches the classic "unlock the wrong one on an
 *      error path" without needing to reproduce a race.
 *   2. No usercopy under a lock: copy_to_user()/copy_from_user() and their
 *      string helpers assert the depth is zero before touching user memory.
 *
 * A normal kernel compiles every call to nothing; the arch spinlock headers
 * therefore do not depend on any debug state.
 */

struct spinlock;

#if CONFIG_DEBUG

void lockdep_acquire(struct spinlock *lock);
void lockdep_release(struct spinlock *lock);
void lockdep_assert_no_locks(const char *where);

#else

#define lockdep_acquire(lock) ((void)0)
#define lockdep_release(lock) ((void)0)
#define lockdep_assert_no_locks(where) ((void)0)

#endif /* CONFIG_DEBUG */

#endif /* KERNEL_LOCKDEP_H */
