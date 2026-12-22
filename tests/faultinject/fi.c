// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * fi.c - deterministic host-side fault injection (see fi.h).
 *
 * The table is a flat array in first-seen order, so a replay run can arm a
 * (site, hit) pair by name without any allocation or hashing.  Names longer
 * than FI_NAME_MAX are truncated; exceeding FI_MAX_SITES simply stops
 * recording new sites (existing ones keep counting).
 */
#include "fi.h"

#include <string.h>

/*
 * Flat site table in first-seen order.  No allocation, no hashing: a replay
 * run arms one (site, hit) pair by name and every fi_hit() compares against
 * it.  Not thread-safe by design (host tests are single-threaded).
 */
typedef struct fi_site
{
    char name[FI_NAME_MAX];
    unsigned hits;
} fi_site_t;

static fi_site_t g_sites[FI_MAX_SITES];
static unsigned g_site_count;

static int g_record_only;
static int g_armed;
static char g_armed_site[FI_NAME_MAX];
static unsigned g_armed_nth;

static void fi_copy_name(char *dst, const char *src)
{
    size_t n = strlen(src);
    if (n >= FI_NAME_MAX)
        n = FI_NAME_MAX - 1u;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static fi_site_t *fi_find(const char *name)
{
    for (unsigned i = 0; i < g_site_count; i++)
    {
        if (strcmp(g_sites[i].name, name) == 0)
            return &g_sites[i];
    }
    return NULL;
}

/* Drop the armed (site, hit) pair without clearing the recorded table. */
void fi_disarm(void)
{
    g_armed = 0;
    g_armed_nth = 0;
    g_armed_site[0] = '\0';
}

/* Forget every recorded site and any armed (site, hit) pair. */
void fi_reset(void)
{
    memset(g_sites, 0, sizeof(g_sites));
    g_site_count = 0;
    g_record_only = 0;
    fi_disarm();
}

/* Record a fault site and report whether this exact hit is armed. */
int fi_hit(const char *site)
{
    if (!site || site[0] == '\0')
        return 0;

    fi_site_t *s = fi_find(site);
    if (!s)
    {
        if (g_site_count >= FI_MAX_SITES)
            return 0;
        s = &g_sites[g_site_count++];
        fi_copy_name(s->name, site);
        s->hits = 0;
    }
    s->hits++;

    if (!g_record_only && g_armed && s->hits == g_armed_nth &&
        strcmp(g_armed_site, site) == 0)
        return 1;
    return 0;
}

/* on=1 records only; on=0 lets an armed hit inject. */
void fi_record(int on)
{
    g_record_only = on ? 1 : 0;
}

/* Inject at the nth hit (1-based) of @site. */
void fi_arm(const char *site, unsigned nth)
{
    if (!site || site[0] == '\0' || nth == 0)
        return;
    fi_copy_name(g_armed_site, site);
    g_armed_nth = nth;
    g_armed = 1;
}

/* Number of distinct sites recorded so far. */
unsigned fi_site_count(void)
{
    return g_site_count;
}

/* Name of site @i ("" when out of range). */
const char *fi_site_name(unsigned i)
{
    return i < g_site_count ? g_sites[i].name : "";
}

/* Hit count of site @i (0 when out of range). */
unsigned fi_site_hits(unsigned i)
{
    return i < g_site_count ? g_sites[i].hits : 0;
}
