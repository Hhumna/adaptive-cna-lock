#include "lock.h"
#include "topology.h"
#include "util.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    const lock_ops_t  *ops;
    void              *lock;
    pthread_barrier_t *barrier;
    uint64_t           iters;
    int                ncpus;
    CACHE_ALIGNED uint64_t *shared_counter;
} worker_ctx_t;

typedef struct {
    worker_ctx_t *shared;
    int           tid;
} thread_arg_t;

static void *worker_main(void *arg) {
    thread_arg_t *ta = (thread_arg_t *)arg;
    worker_ctx_t *ctx = ta->shared;
    int tid = ta->tid;

    int cpu = tid % ctx->ncpus;
    int rc = pin_thread_to_cpu(cpu);
    if (rc != 0) {
        fprintf(stderr, "warn: pin_thread_to_cpu(%d) failed: %d\n", cpu, rc);
    }

    /* Release all threads together to maximize real contention. */
    pthread_barrier_wait(ctx->barrier);

    for (uint64_t i = 0; i < ctx->iters; i++) {
        ctx->ops->acquire(ctx->lock, tid);
        /* Deliberately non-atomic increment protected solely by the lock. */
        (*ctx->shared_counter)++;
        ctx->ops->release(ctx->lock, tid);
    }
    return NULL;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s <lock_name> <num_threads> <iters_per_thread>\n"
            "Locks: pthread, tas, ticket, mcs, cna, adaptive_cna\n",
            prog);
}

static int parse_u64(const char *s, uint64_t *out) {
    if (s == NULL || s[0] == '\0' || s[0] == '-') {
        return -1;
    }
    char *end = NULL;
    errno = 0;
    unsigned long long val = strtoull(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') {
        return -1;
    }
    *out = (uint64_t)val;
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 4) {
        print_usage(argv[0]);
        return 1;
    }

    const char *lock_name = argv[1];
    uint64_t n_u64 = 0;
    uint64_t m_iters = 0;

    if (parse_u64(argv[2], &n_u64) != 0 || n_u64 < 1 || n_u64 > MAX_THREADS) {
        fprintf(stderr, "error: num_threads must be in [1, %d]\n", MAX_THREADS);
        return 1;
    }
    if (parse_u64(argv[3], &m_iters) != 0 || m_iters < 1) {
        fprintf(stderr, "error: iters_per_thread must be >= 1\n");
        return 1;
    }

    const lock_ops_t *ops = lock_by_name(lock_name);
    if (ops == NULL) {
        fprintf(stderr, "error: unknown lock '%s'\n", lock_name);
        print_usage(argv[0]);
        return 1;
    }

    void *lock = ops->create();
    if (lock == NULL) {
        fprintf(stderr, "error: lock '%s' returned NULL (not implemented yet?)\n",
                lock_name);
        return 1;
    }

    int nthreads = (int)n_u64;
    CACHE_ALIGNED uint64_t shared_counter = 0;
    pthread_barrier_t barrier;
    pthread_barrier_init(&barrier, NULL, (unsigned)nthreads);

    worker_ctx_t ctx = {
        .ops            = ops,
        .lock           = lock,
        .barrier        = &barrier,
        .iters          = m_iters,
        .ncpus          = get_num_cpus(),
        .shared_counter = &shared_counter,
    };

    pthread_t threads[MAX_THREADS];
    thread_arg_t args[MAX_THREADS];

    uint64_t t0 = now_ns();
    for (int i = 0; i < nthreads; i++) {
        args[i].shared = &ctx;
        args[i].tid = i;
        int rc = pthread_create(&threads[i], NULL, worker_main, &args[i]);
        if (rc != 0) {
            fprintf(stderr, "error: pthread_create(%d) failed: %d\n", i, rc);
            pthread_barrier_destroy(&barrier);
            ops->destroy(lock);
            return 1;
        }
    }

    for (int i = 0; i < nthreads; i++) {
        pthread_join(threads[i], NULL);
    }
    uint64_t t1 = now_ns();

    pthread_barrier_destroy(&barrier);
    ops->destroy(lock);

    uint64_t expected = (uint64_t)nthreads * m_iters;
    double ms = (double)(t1 - t0) / 1e6;
    bool ok = (shared_counter == expected);

    printf("[test_counter] lock=%-12s N=%2d M=%llu expected=%llu actual=%llu time=%.3f ms -> %s\n",
           ops->name,
           nthreads,
           (unsigned long long)m_iters,
           (unsigned long long)expected,
           (unsigned long long)shared_counter,
           ms,
           ok ? "PASS" : "FAIL");

    return ok ? 0 : 1;
}
