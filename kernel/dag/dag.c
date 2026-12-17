// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/dag.h>
#include <string.h>

/*
 * Pure fixed-size DAG core (kernel/include/kernel/dag.h).
 *
 * No scheduler, no allocation, no output: this file is also compiled into
 * the host test.  All arrays are bounded by DAG_MAX_NODES, so every walk
 * here is O(nodes + edges) and cannot overflow a stack buffer.
 */

void dag_init(struct dag *d)
{
    if (!d)
        return;

    memset(d, 0, sizeof(*d));
}

int dag_add_node(struct dag *d, const char *name, void (*entry)(void))
{
    if (!d || d->count >= DAG_MAX_NODES)
        return -1;

    const uint32_t index = d->count++;
    struct dag_node *node = &d->nodes[index];

    memset(node, 0, sizeof(*node));
    node->name = name;
    node->entry = entry;
    return (int)index;
}

/*
 * has_path - Can @from reach @target through dependents?
 *
 * Bounded iterative DFS: a node is marked seen when it is PUSHED, so the
 * stack holds at most DAG_MAX_NODES entries even in a dense graph.
 */
static int has_path(const struct dag *d, uint32_t from, uint32_t target)
{
    uint32_t stack[DAG_MAX_NODES];
    uint8_t seen[DAG_MAX_NODES] = { 0 };
    uint32_t sp = 0;

    seen[from] = 1;
    stack[sp++] = from;

    while (sp > 0)
    {
        const uint32_t n = stack[--sp];

        if (n == target)
            return 1;

        const struct dag_node *node = &d->nodes[n];
        for (uint32_t i = 0; i < node->dependent_count; i++)
        {
            const uint32_t next = node->dependents[i];

            if (!seen[next])
            {
                seen[next] = 1;
                stack[sp++] = next;
            }
        }
    }

    return 0;
}

int dag_add_edge(struct dag *d, uint32_t from, uint32_t to)
{
    if (!d || from >= d->count || to >= d->count)
        return -1;

    struct dag_node *src = &d->nodes[from];

    for (uint32_t i = 0; i < src->dependent_count; i++)
    {
        if (src->dependents[i] == to)
            return -1; /* duplicate */
    }

    /*
     * from -> to closes a cycle exactly when to already reaches from.
     * This also rejects a self edge (from == to reaches itself).
     */
    if (has_path(d, to, from))
        return -1;

    if (src->dependent_count >= DAG_MAX_NODES)
        return -1;

    src->dependents[src->dependent_count++] = to;
    d->nodes[to].pending++;
    return 0;
}

uint32_t dag_ready(struct dag *d, uint32_t out[], uint32_t max)
{
    uint32_t n = 0;

    if (!d || !out)
        return 0;

    for (uint32_t i = 0; i < d->count; i++)
    {
        const struct dag_node *node = &d->nodes[i];

        if (node->pending != 0 || node->finished || node->started)
            continue;
        if (n >= max)
            break;

        out[n++] = i;
    }

    return n;
}

void dag_mark_started(struct dag *d, uint32_t i)
{
    if (!d || i >= d->count)
        return;

    d->nodes[i].started = 1;
}

uint32_t dag_mark_finished(struct dag *d, uint32_t i)
{
    uint32_t ready = 0;

    if (!d || i >= d->count)
        return 0;

    struct dag_node *node = &d->nodes[i];

    if (node->finished)
        return 0;

    node->finished = 1;

    for (uint32_t k = 0; k < node->dependent_count; k++)
    {
        const uint32_t j = node->dependents[k];
        struct dag_node *dep = &d->nodes[j];

        if (dep->pending > 0)
            dep->pending--;

        if (dep->pending == 0 && !dep->finished && !dep->started)
            ready |= 1u << j;
    }

    return ready;
}
