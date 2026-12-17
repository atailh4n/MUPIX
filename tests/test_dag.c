// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * Host test for the pure DAG core (kernel/dag/dag.c).
 *
 * No kernel dependencies: dag.c uses only memset, and the graph API is
 * pure bookkeeping.  Every case drives the real implementation.
 */
#include <stdio.h>
#include <stdint.h>

#include <kernel/dag.h>

static int failures;
static int checks;

#define CHECK(cond)                                                          \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
            failures++;                                                      \
        }                                                                    \
    } while (0)

static void nop(void) {}

static uint32_t ready_count(struct dag *d)
{
    uint32_t out[DAG_MAX_NODES];

    return dag_ready(d, out, DAG_MAX_NODES);
}

static int ready_has(struct dag *d, uint32_t index)
{
    uint32_t out[DAG_MAX_NODES];
    uint32_t n = dag_ready(d, out, DAG_MAX_NODES);

    for (uint32_t i = 0; i < n; i++)
        if (out[i] == index)
            return 1;
    return 0;
}

static void test_empty(void)
{
    struct dag d;
    uint32_t out[DAG_MAX_NODES];

    dag_init(&d);
    CHECK(d.count == 0);
    CHECK(dag_ready(&d, out, DAG_MAX_NODES) == 0);
    CHECK(dag_add_edge(&d, 0, 0) == -1);
    CHECK(dag_mark_finished(&d, 0) == 0);
    dag_mark_started(&d, 0); /* out of range: ignored */
    CHECK(d.count == 0);
}

static void test_linear_chain(void)
{
    struct dag d;
    uint32_t out[DAG_MAX_NODES];

    dag_init(&d);
    const int a = dag_add_node(&d, "A", nop);
    const int b = dag_add_node(&d, "B", nop);
    const int c = dag_add_node(&d, "C", nop);

    CHECK(a == 0 && b == 1 && c == 2);
    CHECK(d.nodes[a].name && d.nodes[a].entry == nop);
    CHECK(dag_add_edge(&d, (uint32_t)a, (uint32_t)b) == 0);
    CHECK(dag_add_edge(&d, (uint32_t)b, (uint32_t)c) == 0);

    CHECK(d.nodes[a].pending == 0);
    CHECK(d.nodes[b].pending == 1);
    CHECK(d.nodes[c].pending == 1);
    CHECK(d.nodes[a].dependent_count == 1);
    CHECK(d.nodes[a].dependents[0] == (uint32_t)b);

    CHECK(dag_ready(&d, out, DAG_MAX_NODES) == 1 && out[0] == (uint32_t)a);

    dag_mark_started(&d, (uint32_t)a);
    CHECK(dag_ready(&d, out, DAG_MAX_NODES) == 0);

    CHECK(dag_mark_finished(&d, (uint32_t)a) == (1u << b));
    CHECK(d.nodes[b].pending == 0);
    CHECK(d.nodes[c].pending == 1);
    CHECK(ready_count(&d) == 1 && ready_has(&d, (uint32_t)b));

    dag_mark_started(&d, (uint32_t)b);
    CHECK(dag_mark_finished(&d, (uint32_t)b) == (1u << c));
    CHECK(d.nodes[c].pending == 0);
    CHECK(ready_has(&d, (uint32_t)c));

    dag_mark_started(&d, (uint32_t)c);
    CHECK(dag_mark_finished(&d, (uint32_t)c) == 0);
    CHECK(ready_count(&d) == 0);

    /* Finishing twice is a no-op. */
    CHECK(dag_mark_finished(&d, (uint32_t)a) == 0);
    CHECK(d.nodes[b].pending == 0);
}

static void test_diamond(void)
{
    struct dag d;

    dag_init(&d);
    const int a = dag_add_node(&d, "A", nop);
    const int b = dag_add_node(&d, "B", nop);
    const int c = dag_add_node(&d, "C", nop);
    const int e = dag_add_node(&d, "D", nop);

    CHECK(dag_add_edge(&d, (uint32_t)a, (uint32_t)b) == 0);
    CHECK(dag_add_edge(&d, (uint32_t)a, (uint32_t)c) == 0);
    CHECK(dag_add_edge(&d, (uint32_t)b, (uint32_t)e) == 0);
    CHECK(dag_add_edge(&d, (uint32_t)c, (uint32_t)e) == 0);

    CHECK(d.nodes[e].pending == 2);
    CHECK(d.nodes[a].dependent_count == 2);

    dag_mark_started(&d, (uint32_t)a);
    CHECK(dag_mark_finished(&d, (uint32_t)a) == ((1u << b) | (1u << c)));
    CHECK(ready_count(&d) == 2);

    /* Finish C first: D still waits for B. */
    dag_mark_started(&d, (uint32_t)c);
    CHECK(dag_mark_finished(&d, (uint32_t)c) == 0);
    CHECK(d.nodes[e].pending == 1);
    CHECK(!ready_has(&d, (uint32_t)e));

    dag_mark_started(&d, (uint32_t)b);
    CHECK(dag_mark_finished(&d, (uint32_t)b) == (1u << e));
    CHECK(d.nodes[e].pending == 0);
    CHECK(ready_has(&d, (uint32_t)e));
    CHECK(d.nodes[e].finished == 0);
}

static void test_fan_out_in(void)
{
    struct dag d;

    dag_init(&d);
    const int root = dag_add_node(&d, "root", nop);
    int leaves[4];
    int join;

    for (int i = 0; i < 4; i++)
        leaves[i] = dag_add_node(&d, "leaf", nop);
    join = dag_add_node(&d, "join", nop);

    for (int i = 0; i < 4; i++)
    {
        CHECK(dag_add_edge(&d, (uint32_t)root, (uint32_t)leaves[i]) == 0);
        CHECK(dag_add_edge(&d, (uint32_t)leaves[i], (uint32_t)join) == 0);
    }

    CHECK(d.nodes[join].pending == 4);
    CHECK(d.nodes[root].dependent_count == 4);

    dag_mark_started(&d, (uint32_t)root);
    CHECK(dag_mark_finished(&d, (uint32_t)root) == 0x1Eu); /* leaves 1..4 */

    uint32_t mask = 0;
    for (int i = 0; i < 4; i++)
    {
        dag_mark_started(&d, (uint32_t)leaves[i]);
        mask = dag_mark_finished(&d, (uint32_t)leaves[i]);
        CHECK((i == 3) ? (mask == (1u << join)) : (mask == 0));
    }
    CHECK(d.nodes[join].pending == 0);
    CHECK(d.nodes[join].started == 0);
}

static void test_duplicate_edge(void)
{
    struct dag d;

    dag_init(&d);
    dag_add_node(&d, "A", nop);
    dag_add_node(&d, "B", nop);

    CHECK(dag_add_edge(&d, 0, 1) == 0);
    CHECK(d.nodes[1].pending == 1);
    CHECK(d.nodes[0].dependent_count == 1);

    CHECK(dag_add_edge(&d, 0, 1) == -1);
    CHECK(d.nodes[1].pending == 1);
    CHECK(d.nodes[0].dependent_count == 1);
}

static void test_self_edge(void)
{
    struct dag d;

    dag_init(&d);
    dag_add_node(&d, "A", nop);

    CHECK(dag_add_edge(&d, 0, 0) == -1);
    CHECK(d.nodes[0].pending == 0);
    CHECK(d.nodes[0].dependent_count == 0);
}

static void test_cycle(void)
{
    struct dag d;

    dag_init(&d);
    dag_add_node(&d, "A", nop);
    dag_add_node(&d, "B", nop);
    dag_add_node(&d, "C", nop);

    CHECK(dag_add_edge(&d, 0, 1) == 0);
    CHECK(dag_add_edge(&d, 1, 2) == 0);

    /* C -> A would close A -> B -> C -> A. */
    CHECK(dag_add_edge(&d, 2, 0) == -1);
    CHECK(d.nodes[0].pending == 0);
    CHECK(d.nodes[2].dependent_count == 0);

    /* The same edge without a cycle is fine. */
    CHECK(dag_add_edge(&d, 0, 2) == 0);
    CHECK(d.nodes[2].pending == 2);

    /* A longer cycle through an existing edge is still rejected. */
    CHECK(dag_add_edge(&d, 2, 1) == -1);
}

static void test_ready_set(void)
{
    struct dag d;
    uint32_t out[DAG_MAX_NODES];

    dag_init(&d);
    for (int i = 0; i < 4; i++)
        dag_add_node(&d, "n", nop);

    dag_add_edge(&d, 0, 2);
    dag_add_edge(&d, 1, 2);
    dag_add_edge(&d, 2, 3);

    /* Roots 0 and 1 are ready; 2 waits; 3 waits. */
    CHECK(dag_ready(&d, out, DAG_MAX_NODES) == 2);
    CHECK(out[0] == 0 && out[1] == 1);

    /* Capacity limit: only the first entry is stored. */
    CHECK(dag_ready(&d, out, 1) == 1 && out[0] == 0);

    dag_mark_started(&d, 0);
    CHECK(dag_ready(&d, out, DAG_MAX_NODES) == 1 && out[0] == 1);

    dag_mark_finished(&d, 0);
    CHECK(dag_ready(&d, out, DAG_MAX_NODES) == 1 && out[0] == 1);

    dag_mark_finished(&d, 1);
    CHECK(dag_ready(&d, out, DAG_MAX_NODES) == 1 && out[0] == 2);

    dag_mark_started(&d, 2);
    dag_mark_finished(&d, 2);
    CHECK(dag_ready(&d, out, DAG_MAX_NODES) == 1 && out[0] == 3);
}

static void test_node_limit(void)
{
    struct dag d;

    dag_init(&d);
    for (int i = 0; i < DAG_MAX_NODES; i++)
        CHECK(dag_add_node(&d, "n", nop) == i);
    CHECK(dag_add_node(&d, "overflow", nop) == -1);
    CHECK(d.count == DAG_MAX_NODES);
    CHECK(dag_add_edge(&d, 0, DAG_MAX_NODES) == -1);
}

static void test_high_bit_dependent(void)
{
    struct dag d;

    dag_init(&d);
    for (int i = 0; i < 32; i++)
        dag_add_node(&d, "n", nop);

    /* Center 0 -> leaves 1..31: the ready mask must carry bit 31. */
    for (uint32_t i = 1; i < 32; i++)
        CHECK(dag_add_edge(&d, 0, i) == 0);

    dag_mark_started(&d, 0);
    CHECK(dag_mark_finished(&d, 0) == 0xFFFFFFFEu);
}

int main(void)
{
    printf("DAG core test\n");

    test_empty();
    test_linear_chain();
    test_diamond();
    test_fan_out_in();
    test_duplicate_edge();
    test_self_edge();
    test_cycle();
    test_ready_set();
    test_node_limit();
    test_high_bit_dependent();

    printf("  %d checks, %d failure(s)\n", checks, failures);
    return failures ? 1 : 0;
}
