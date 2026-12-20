#include "lock.h"
#include "topology.h"
#include "util.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

/*
 * Mutual-exclusion invariant test across all registered locks:
 *   N threads repeatedly enter the critical section and execute:
 *     1. prev = fetch_add(&inside, 1) -> MUST be 0 (never > 1 concurrent holder)
 *     2. brief spin/pause inside the CS to widen any bug window
 *     3. fetch_sub(&inside, 1) -> MUST be 1
 * Fails immediately (non-zero exit code) if any violation is ever observed.
 */

static const lock_ops_t *const ALL_LOCKS[] = {
    &pthread_lock_ops,
    &spin_tas_ops,
    &ticket_ops,
    &mcs_ops,
    &cna_ops,
    &adaptive_cna_ops,
};

typedef struct {
    const lock_ops_t  *ops;
    void              *lock;
    pthread_barrier_t *barrier;
    uint64_t           iters;
    int                ncpus;
    CACHE_ALIGNED _Atomic int inside;
    CACHE_ALIGNED _Atomic int violations;
    CACHE_ALIGNED uint64_t non_atomic_counter;
} excl_ctx_t;

typedef struct {
    excl_ctx_t *ctx;
    int         tid;
} excl_arg_t;

static void *worker_main(void *arg) {
    excl_arg_t *wa = (excl_arg_t *)arg;
    excl_ctx_t *ctx = wa->ctx;
    int tid = wa->tid;

    pin_thread_to_cpu(tid % ctx->ncpus);
    pthread_barrier_wait(ctx->barrier);

    for (uint64_t i = 0; i < ctx->iters; i++) {
        ctx->ops->acquire(ctx->lock, tid);

        /*
         * memory_order_acq_rel: ensures the `inside` check itself is strictly
         * ordered inside the critical section (even if a broken lock failed to
         * emit acquire/release barriers).
         */
        int before = atomic_fetch_add_explicit(&ctx->inside, 1, memory_order_acq_rel);
        if (before != 0) {
            /* memory_order_relaxed: monotonic violation counter. */
            atomic_fetch_add_explicit(&ctx->violations, 1, memory_order_relaxed);
        }

        ctx->non_atomic_counter++;
        /* Tiny busy window inside CS to expose any overlapping entry. */
        for (int s = 0; s < 16; s++) {
            cpu_relax();
        }

        int after = atomic_fetch_sub_explicit(&ctx->inside, 1, memory_order_acq_rel);
        if (after != 1) {
            atomic_fetch_add_explicit(&ctx->violations, 1, memory_order_relaxed);
        }

        ctx->ops->release(ctx->lock, tid);
    }
    return NULL;
}

static bool test_one_lock(const lock_ops_t *ops, int nthreads, uint64_t iters) {
    void *lock = ops->create();
    if (lock == NULL) {
        fprintf(stderr, "[test_mutex_exclusion] lock=%-12s FAILED (create returned NULL)\n",
                ops->name);
        return false;
    }

    pthread_barrier_t barrier;
    pthread_barrier_init(&barrier, NULL, (unsigned)nthreads);

    excl_ctx_t ctx = {
        .ops                = ops,
        .lock               = lock,
        .barrier            = &barrier,
        .iters              = iters,
        .ncpus              = get_num_cpus(),
        .non_atomic_counter = 0,
    };
    atomic_init(&ctx.inside, 0);
    atomic_init(&ctx.violations, 0);

    pthread_t threads[MAX_THREADS];
    excl_arg_t args[MAX_THREADS];

    uint64_t t0 = now_ns();
    for (int i = 0; i < nthreads; i++) {
        args[i].ctx = &ctx;
        args[i].tid = i;
        if (pthread_create(&threads[i], NULL, worker_main, &args[i]) != 0) {
            fprintf(stderr, "[test_mutex_exclusion] pthread_create failed\n");
            pthread_barrier_destroy(&barrier);
            ops->destroy(lock);
            return false;
        }
    }
    for (int i = 0; i < nthreads; i++) {
        pthread_join(threads[i], NULL);
    }
    uint64_t t1 = now_ns();

    int violations = atomic_load_explicit(&ctx.violations, memory_order_acquire);
    int inside_end = atomic_load_explicit(&ctx.inside, memory_order_acquire);
    uint64_t expected = (uint64_t)nthreads * iters;
    bool ok = (violations == 0 && inside_end == 0 && ctx.non_atomic_counter == expected);

    printf("[test_mutex_exclusion] lock=%-12s N=%2d M=%llu violations=%d count=%llu/%llu time=%.2f ms -> %s\n",
           ops->name, nthreads,
           (unsigned long long)iters,
           violations,
           (unsigned long long)ctx.non_atomic_counter,
           (unsigned long long)expected,
           (double)(t1 - t0) / 1e6,
           ok ? "PASS" : "FAIL");

    pthread_barrier_destroy(&barrier);
    ops->destroy(lock);
    return ok;
}

int main(int argc, char **argv) {
    int nthreads = 8;
    uint64_t iters = 50000;

    if (argc >= 2) {
        nthreads = atoi(argv[1]);
        if (nthreads < 1 || nthreads > MAX_THREADS) {
            fprintf(stderr, "error: threads must be in [1, %d]\n", MAX_THREADS);
            return 1;
        }
    }
    if (argc >= 3) {
        iters = strtoull(argv[2], NULL, 10);
        if (iters < 1) {
            fprintf(stderr, "error: iters must be >= 1\n");
            return 1;
        }
    }

    topology_init();
    size_t nlocks = sizeof(ALL_LOCKS) / sizeof(ALL_LOCKS[0]);
    bool all_ok = true;

    for (size_t i = 0; i < nlocks; i++) {
        if (!test_one_lock(ALL_LOCKS[i], nthreads, iters)) {
            all_ok = false;
        }
    }
    return all_ok ? 0 : 1;
}
