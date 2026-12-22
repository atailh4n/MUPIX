// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * fi.h - deterministic host-side fault injection for error-path tests.
 *
 * A fault "site" is a named call point (for example "sdk.mmio_map").
 * fi_hit() records every site it sees and returns 1 exactly once when the
 * current hit matches the armed (site, nth-hit) pair.  Tests first run the
 * whole path with fi_record(1) to learn the site/hit layout, then replay it
 * once per (site, hit) with fi_arm() to force each error branch.
 *
 * Not thread-safe: the host tests that use this are single-threaded.
 */
#ifndef TESTS_FAULTINJECT_FI_H
#define TESTS_FAULTINJECT_FI_H

#define FI_MAX_SITES 64
#define FI_NAME_MAX  48

/* Forget every recorded site and any armed (site, hit) pair. */
void fi_reset(void);

/* Called at a fault site.  Records the site, bumps its hit counter and
 * returns 1 when this exact hit is armed, 0 otherwise. */
int fi_hit(const char *site);

/* on=1: only record hits, never inject.  on=0: armed hits inject. */
void fi_record(int on);

/* Inject at the nth hit (1-based) of @site. */
void fi_arm(const char *site, unsigned nth);

/* Drop the armed (site, hit) pair without clearing the recorded table. */
void fi_disarm(void);

/* Introspection over the recorded site table, in first-seen order. */
unsigned fi_site_count(void);
const char *fi_site_name(unsigned i);
unsigned fi_site_hits(unsigned i);

#endif /* TESTS_FAULTINJECT_FI_H */
