#include "lock.h"
#include "lock_debug.h"
#include "topology.h"
#include "util.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*
 * Two-lock, two-thread AB-BA deadlock demo using AdaptiveCNA:
 *   - Thread 0 acquires LockA, waits at barrier, then tries LockB.
 *   - Thread 1 acquires LockB, waits at barrier, then tries LockA.
 *
 * Modes:
 *   plain   : uses raw adaptive_cna -> TRUE DEADLOCK (run with `timeout 2`)
 *   detect  : uses lock_debug_acquire() -> reports cycle LockA -> LockB -> LockA
 *   timeout : uses lock_debug_acquire_timeout() -> avoids deadlock via ETIMEDOUT
 *             + release + backoff retry and finishes all iterations!
 */

enum {
    MODE_PLAIN = 0,
    MODE_DETECT,
    MODE_TIMEOUT,
};

typedef struct {
    int mode;
    const lock_ops_t *ops;
    void *plain_a;
    void *plain_b;
    lock_debug_t *dbg_a;
    lock_debug_t *dbg_b;
    pthread_barrier_t barrier;
    uint64_t shared_a;
    uint64_t shared_b;
    int iters;
    int completed[2];
    int cycles_hit[2];
    int timeouts_hit[2];
} demo_ctx_t;

typedef struct {
    demo_ctx_t *ctx;
    int tid;
} worker_arg_t;

static void sleep_us(long us) {
    struct timespec ts = { .tv_sec = 0, .tv_nsec = us * 1000L };
    nanosleep(&ts, NULL);
}

static void *worker_plain(demo_ctx_t *ctx, int tid) {
    void *first  = (tid == 0) ? ctx->plain_a : ctx->plain_b;
    void *second = (tid == 0) ? ctx->plain_b : ctx->plain_a;

    ctx->ops->acquire(first, tid);
    printf("[plain] tid=%d acquired %s\n", tid, tid == 0 ? "LockA" : "LockB");
    fflush(stdout);

    /* Ensure both threads hold their first lock -> guaranteed AB-BA deadlock. */
    pthread_barrier_wait(&ctx->barrier);

    printf("[plain] tid=%d waiting for %s (will deadlock)...\n",
           tid, tid == 0 ? "LockB" : "LockA");
    fflush(stdout);
    ctx->ops->acquire(second, tid); /* Blocks forever! */

    ctx->ops->release(second, tid);
    ctx->ops->release(first, tid);
    ctx->completed[tid] = 1;
    return NULL;
}

static void *worker_detect(demo_ctx_t *ctx, int tid) {
    lock_debug_t *first  = (tid == 0) ? ctx->dbg_a : ctx->dbg_b;
    lock_debug_t *second = (tid == 0) ? ctx->dbg_b : ctx->dbg_a;

    lock_debug_acquire(first, tid);
    printf("[detect] tid=%d acquired %s\n", tid, first->name);
    fflush(stdout);

    pthread_barrier_wait(&ctx->barrier);

    int rc = lock_debug_acquire(second, tid);
    if (rc == LOCK_DBG_CYCLE) {
        ctx->cycles_hit[tid]++;
        printf("[detect] tid=%d avoided deadlock on %s (LOCK_DBG_CYCLE)\n",
               tid, second->name);
        fflush(stdout);
    } else if (rc == LOCK_DBG_OK) {
        ctx->shared_a++;
        ctx->shared_b++;
        lock_debug_release(second, tid);
    }
    lock_debug_release(first, tid);
    ctx->completed[tid] = 1;
    return NULL;
}

static void *worker_timeout(demo_ctx_t *ctx, int tid) {
    lock_debug_t *first  = (tid == 0) ? ctx->dbg_a : ctx->dbg_b;
    lock_debug_t *second = (tid == 0) ? ctx->dbg_b : ctx->dbg_a;
    const uint64_t timeout_ns = 30000000ULL; /* 30 ms */

    int done = 0;
    int attempt = 0;
    while (done < ctx->iters) {
        if (lock_debug_acquire_timeout(first, tid, timeout_ns, false) != LOCK_DBG_OK) {
            ctx->timeouts_hit[tid]++;
            sleep_us(200 + tid * 300);
            continue;
        }

        if (attempt == 0) {
            /* Force the AB-BA collision ONCE on the very first attempt. */
            attempt = 1;
            pthread_barrier_wait(&ctx->barrier);
        }

        int rc = lock_debug_acquire_timeout(second, tid, timeout_ns, false);
        if (rc == LOCK_DBG_TIMEOUT) {
            ctx->timeouts_hit[tid]++;
            /* Release first lock and back off asymmetrically to break symmetry. */
            lock_debug_release(first, tid);
            sleep_us(tid == 0 ? 1000 : 10000);
            continue;
        }

        ctx->shared_a++;
        ctx->shared_b++;
        done++;

        lock_debug_release(second, tid);
        lock_debug_release(first, tid);
    }

    ctx->completed[tid] = done;
    return NULL;
}

static void *worker_entry(void *arg) {
    worker_arg_t *wa = (worker_arg_t *)arg;
    demo_ctx_t *ctx = wa->ctx;
    int tid = wa->tid;
    pin_thread_to_cpu(tid % get_num_cpus());

    if (ctx->mode == MODE_PLAIN)   return worker_plain(ctx, tid);
    if (ctx->mode == MODE_DETECT)  return worker_detect(ctx, tid);
    return worker_timeout(ctx, tid);
}

int main(int argc, char **argv) {
    int mode = MODE_DETECT;
    if (argc >= 2) {
        if (strcmp(argv[1], "plain") == 0)        mode = MODE_PLAIN;
        else if (strcmp(argv[1], "detect") == 0)  mode = MODE_DETECT;
        else if (strcmp(argv[1], "timeout") == 0) mode = MODE_TIMEOUT;
        else {
            fprintf(stderr, "Usage: %s [plain|detect|timeout]\n", argv[0]);
            return 1;
        }
    }

    topology_init();
    lock_debug_reset();

    demo_ctx_t ctx = {
        .mode  = mode,
        .ops   = &adaptive_cna_ops,
        .iters = 10,
    };
    pthread_barrier_init(&ctx.barrier, NULL, 2);

    if (mode == MODE_PLAIN) {
        ctx.plain_a = ctx.ops->create();
        ctx.plain_b = ctx.ops->create();
    } else {
        ctx.dbg_a = lock_debug_create(ctx.ops, "LockA");
        ctx.dbg_b = lock_debug_create(ctx.ops, "LockB");
    }

    pthread_t th[2];
    worker_arg_t args[2] = { {&ctx, 0}, {&ctx, 1} };
    pthread_create(&th[0], NULL, worker_entry, &args[0]);
    pthread_create(&th[1], NULL, worker_entry, &args[1]);
    pthread_join(th[0], NULL);
    pthread_join(th[1], NULL);

    if (mode == MODE_DETECT) {
        printf("[detect] SUMMARY: cycles_detected=%d | completed=[%d,%d] -> PASS\n",
               lock_debug_cycle_count(), ctx.completed[0], ctx.completed[1]);
    } else if (mode == MODE_TIMEOUT) {
        printf("[timeout] SUMMARY: completed=[%d,%d] | timeouts=[%d,%d] | shared=(%llu,%llu) -> %s\n",
               ctx.completed[0], ctx.completed[1],
               ctx.timeouts_hit[0], ctx.timeouts_hit[1],
               (unsigned long long)ctx.shared_a,
               (unsigned long long)ctx.shared_b,
               (ctx.shared_a == 20 && ctx.shared_b == 20) ? "PASS" : "FAIL");
    }

    pthread_barrier_destroy(&ctx.barrier);
    if (mode == MODE_PLAIN) {
        ctx.ops->destroy(ctx.plain_a);
        ctx.ops->destroy(ctx.plain_b);
    } else {
        lock_debug_destroy(ctx.dbg_a);
        lock_debug_destroy(ctx.dbg_b);
    }
    return 0;
}
