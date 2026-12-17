// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdio.h>
#include <string.h>

#include <kernel/pipe.h>

/*
 * Host test for the pure pipe ring helpers (kernel/include/kernel/pipe.h).
 *
 * The ring is the core of the pipe's data path: push/pop must wrap at
 * PIPE_BUF_SIZE, never overwrite unread data and never return more than
 * asked or stored.  This suite compiles the real header; the blocking and
 * handle accounting lives in kernel/ipc/pipe.c and is exercised end to end
 * by the in-kernel test instead.
 */

static int failures;

static void check(int condition, const char *what)
{
    if (!condition)
    {
        printf("FAIL: %s\n", what);
        failures++;
    }
    else
    {
        printf("PASS: %s\n", what);
    }
}

static void test_empty(void)
{
    pipe_ring_t ring;

    pipe_ring_init(&ring);
    check(pipe_ring_count(&ring) == 0, "new ring is empty");
    check(pipe_ring_space(&ring) == PIPE_BUF_SIZE, "new ring is fully free");
}

static void test_push_pop(void)
{
    pipe_ring_t ring;
    uint8_t out[16];
    const uint8_t in[] = "hello, pipe";

    pipe_ring_init(&ring);
    check(pipe_ring_push(&ring, in, 11) == 11, "push stores all 11 bytes");
    check(pipe_ring_count(&ring) == 11, "count is 11 after push");
    check(pipe_ring_pop(&ring, out, sizeof(out)) == 11, "pop returns 11");
    check(memcmp(out, in, 11) == 0, "popped bytes match pushed bytes");
    check(pipe_ring_count(&ring) == 0, "ring empty after pop");
}

static void test_partial_fill(void)
{
    static uint8_t big[PIPE_BUF_SIZE + 100];
    pipe_ring_t ring;

    memset(big, 0xA5, sizeof(big));
    pipe_ring_init(&ring);

    check(pipe_ring_push(&ring, big, sizeof(big)) == PIPE_BUF_SIZE,
          "push is capped at capacity");
    check(pipe_ring_space(&ring) == 0, "ring is full");
    check(pipe_ring_pop(&ring, big, PIPE_BUF_SIZE + 100) == PIPE_BUF_SIZE,
          "pop is capped at stored bytes");
}

static void test_wrap(void)
{
    pipe_ring_t ring;
    int ok = 1;

    pipe_ring_init(&ring);

    /*
     * Push and pop one byte many times: the indices cross the end of the
     * buffer several times, and every byte must come back unchanged.
     */
    for (uint32_t i = 0; i < 2u * PIPE_BUF_SIZE + 50u; i++)
    {
        const uint8_t value = (uint8_t)(i * 13u + 1u);
        uint8_t out = 0;

        if (pipe_ring_push(&ring, &value, 1) != 1 ||
            pipe_ring_pop(&ring, &out, 1) != 1 || out != value)
            ok = 0;
    }
    check(ok, "single-byte push/pop survives wrap-around");
}

static void test_fifo_order(void)
{
    pipe_ring_t ring;
    uint8_t in[PIPE_BUF_SIZE];
    uint8_t out[PIPE_BUF_SIZE];

    for (uint32_t i = 0; i < PIPE_BUF_SIZE; i++)
        in[i] = (uint8_t)(i * 7u + 3u);

    pipe_ring_init(&ring);
    (void)pipe_ring_push(&ring, in, PIPE_BUF_SIZE);
    (void)pipe_ring_pop(&ring, out, 100);
    (void)pipe_ring_push(&ring, in, 100);
    const uint32_t got = pipe_ring_pop(&ring, out, PIPE_BUF_SIZE);

    check(got == PIPE_BUF_SIZE, "full cycle returns every byte");

    /* The first 100 bytes were dropped: out[i] is in[(i + 100) % 4096]. */
    int in_order = 1;
    for (uint32_t i = 0; i < got; i++)
    {
        if (out[i] != in[(i + 100) % PIPE_BUF_SIZE])
            in_order = 0;
    }
    check(in_order, "bytes pushed after a wrap-around pop come out in order");
}

int main(void)
{
    printf("test_pipe: ring buffer helpers\n");
    test_empty();
    test_push_pop();
    test_partial_fill();
    test_wrap();
    test_fifo_order();

    if (failures)
    {
        printf("test_pipe: %d check(s) FAILED\n", failures);
        return 1;
    }
    printf("test_pipe: all checks passed\n");
    return 0;
}
