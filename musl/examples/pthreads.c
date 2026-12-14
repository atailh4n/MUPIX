/*
 * musl pthreads on MUPIX: clone(2) + futex(2) + CLONE_CHILD_CLEARTID.
 *
 * Four threads increment a shared counter under a mutex, a condition
 * variable handshake holds them until main releases them, and main joins
 * every one.  Each thread also writes a thread-local variable and returns
 * it, so the join results prove the TLS blocks are distinct.
 */
#include <pthread.h>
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

/* One copy per thread (musl TLS, set up through tp on riscv64). */
static __thread int tls_value;

static void *worker(void *arg)
{
    const int id = (int)(long)arg;

    tls_value = id * 100 + 7;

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
        printf("pthreads: thread %d tls = %d\n", i, tls_seen[i]);
        if (tls_seen[i] != i * 100 + 7)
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

    printf("pthreads: %s\n", failed ? "FAIL" : "PASS");
    return failed;
}
