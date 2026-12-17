// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * musl pthreads on MUPIX: clone(2) + futex(2) + CLONE_CHILD_CLEARTID.
 *
 * Four threads increment a shared counter under a mutex, a condition
 * variable handshake holds them until main releases them, and main joins
 * every one.  Each thread also writes a thread-local variable and sets a
 * distinct errno value before yielding, so the join results and the
 * errno checks prove per-thread TLS (errno lives there too).
 */
#include <pthread.h>
#include <sched.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#define NTHREADS   4
#define INCREMENTS 1000

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t done_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t release_cond = PTHREAD_COND_INITIALIZER;

static int counter;
static int done;
static int release;

/* One copy per thread (musl TLS, set up through tp on riscv64 and %gs on
 * i386). */
static __thread int tls_value;

/* Per-thread errno proof: every worker sets a distinct errno, waits until
 * all of them did, then checks that it still reads its own value.  With a
 * shared errno at least one thread would see somebody else's. */
static volatile int errno_ready;
static int errno_ok[NTHREADS];
static int tls_ok[NTHREADS];

static void *worker(void *arg)
{
    const int id = (int)(long)arg;

    tls_value = id * 100 + 7;

    errno = 1000 + id;
    __sync_fetch_and_add(&errno_ready, 1);
    while (errno_ready < NTHREADS)
        sched_yield();
    errno_ok[id] = (errno == 1000 + id);
    tls_ok[id] = (tls_value == id * 100 + 7);

    for (int i = 0; i < INCREMENTS; i++)
    {
        pthread_mutex_lock(&lock);
        counter++;
        pthread_mutex_unlock(&lock);
    }

    pthread_mutex_lock(&lock);
    done++;
    pthread_cond_signal(&done_cond);
    while (!release)
        pthread_cond_wait(&release_cond, &lock);
    pthread_mutex_unlock(&lock);

    return (void *)(long)tls_value;
}

int main(void)
{
    pthread_t threads[NTHREADS];
    int tls_seen[NTHREADS];
    int failed = 0;

    /* The console is not a tty for stdio, so force unbuffered output. */
    setvbuf(stdout, NULL, _IONBF, 0);

    /* The main thread's TLS block is its own. */
    tls_value = 999;
    errno = 777;

    for (long i = 0; i < NTHREADS; i++)
    {
        if (pthread_create(&threads[i], NULL, worker, (void *)i) != 0)
        {
            printf("pthreads: create %ld failed\n", i);
            return 1;
        }
    }

    pthread_mutex_lock(&lock);
    while (done < NTHREADS)
        pthread_cond_wait(&done_cond, &lock);
    printf("pthreads: condvar handshake: %d threads done\n", done);
    release = 1;
    pthread_cond_broadcast(&release_cond);
    pthread_mutex_unlock(&lock);

    for (int i = 0; i < NTHREADS; i++)
    {
        void *ret = NULL;

        if (pthread_join(threads[i], &ret) != 0)
        {
            printf("pthreads: join %d failed\n", i);
            failed = 1;
            continue;
        }
        tls_seen[i] = (int)(long)ret;
    }

    printf("pthreads: mutex counter = %d (expected %d)\n",
           counter, NTHREADS * INCREMENTS);
    if (counter != NTHREADS * INCREMENTS)
        failed = 1;

    for (int i = 0; i < NTHREADS; i++)
    {
        printf("pthreads: thread %d tls = %d errno-own = %d\n",
               i, tls_seen[i], errno_ok[i]);
        if (tls_seen[i] != i * 100 + 7 || !tls_ok[i] || !errno_ok[i])
            failed = 1;
        for (int j = 0; j < i; j++)
            if (tls_seen[j] == tls_seen[i])
                failed = 1;
    }

    if (tls_value != 999)
    {
        printf("pthreads: main TLS was clobbered (%d)\n", tls_value);
        failed = 1;
    }
    if (errno != 777)
    {
        printf("pthreads: main errno was clobbered (%d)\n", errno);
        failed = 1;
    }

    printf("pthreads: %s\n", failed ? "FAIL" : "PASS");
    return failed;
}
