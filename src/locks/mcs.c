#include "lock.h"
#include "util.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

/*
 * Per-thread queue node, padded to exactly one 64-byte cache line so adjacent
 * threads' nodes never suffer false sharing when spinning on `locked` or
 * writing `next`.
 */
typedef struct mcs_node {
    CACHE_ALIGNED _Atomic(struct mcs_node *) next;
    _Atomic int locked;
    char pad[CACHE_LINE_SIZE - sizeof(_Atomic(struct mcs_node *)) - sizeof(_Atomic int)];
} mcs_node_t;

_Static_assert(sizeof(mcs_node_t) == CACHE_LINE_SIZE,
               "mcs_node_t must be exactly 64 bytes (one cache line)");

typedef struct {
    /* tail sits on its own cache line, separate from the qnode array. */
    CACHE_ALIGNED _Atomic(mcs_node_t *) tail;
    CACHE_ALIGNED mcs_node_t nodes[MAX_THREADS];
} mcs_lock_t;

_Static_assert(sizeof(mcs_lock_t) % CACHE_LINE_SIZE == 0,
               "mcs_lock_t must be a multiple of CACHE_LINE_SIZE");

static void check_tid(int tid) {
    if (tid < 0 || tid >= MAX_THREADS) {
        fprintf(stderr, "mcs: invalid tid %d (must be in [0, %d))\n",
                tid, MAX_THREADS);
        abort();
    }
}

static void *mcs_create(void) {
    mcs_lock_t *l = aligned_alloc(CACHE_LINE_SIZE, sizeof(*l));
    if (l == NULL) {
        return NULL;
    }

    /* Non-atomic init before the lock pointer is shared with any thread. */
    atomic_init(&l->tail, NULL);
    for (int i = 0; i < MAX_THREADS; i++) {
        atomic_init(&l->nodes[i].next, NULL);
        atomic_init(&l->nodes[i].locked, 0);
    }
    return l;
}

static void mcs_acquire(void *lock, int tid) {
    check_tid(tid);
    mcs_lock_t *l = (mcs_lock_t *)lock;
    mcs_node_t *node = &l->nodes[tid];

    /*
     * memory_order_relaxed (both stores): this thread exclusively owns `node`
     * until the atomic_exchange on `tail` below publishes it. No other thread
     * can read or write `node` yet (any previous predecessor finished writing
     * `node->locked = 0` before our prior acquire returned).
     */
    atomic_store_explicit(&node->next, NULL, memory_order_relaxed);
    atomic_store_explicit(&node->locked, 1, memory_order_relaxed);

    /*
     * memory_order_acq_rel:
     *   - release: publishes our initialization (`next = NULL`, `locked = 1`)
     *     so our predecessor/successor observes a clean node.
     *   - acquire: in the uncontended case (prev == NULL), synchronizes-with
     *     the previous holder's release CAS(&tail, ..., NULL) in mcs_release!
     *     Without this acquire, critical-section writes from an uncontended
     *     predecessor would NOT happen-before our critical section.
     */
    mcs_node_t *prev =
        atomic_exchange_explicit(&l->tail, node, memory_order_acq_rel);

    if (prev == NULL) {
        /* Queue was empty: we immediately own the lock. */
        return;
    }

    /*
     * memory_order_release: publishes our `node` initialization (especially
     * `locked = 1`) before `prev` observes `prev->next == node` with
     * memory_order_acquire and writes `node->locked = 0`.
     */
    atomic_store_explicit(&prev->next, node, memory_order_release);

    /*
     * memory_order_acquire: spins on our OWN cache line until `prev` hands
     * the lock off with `next->locked = 0` (release). When this observes 0,
     * all writes from `prev`'s critical section happen-before ours.
     */
    while (atomic_load_explicit(&node->locked, memory_order_acquire) != 0) {
        cpu_relax();
    }
}

static void mcs_release(void *lock, int tid) {
    check_tid(tid);
    mcs_lock_t *l = (mcs_lock_t *)lock;
    mcs_node_t *node = &l->nodes[tid];

    /*
     * memory_order_acquire: if a successor is already linked, synchronizes
     * with its release store to `node->next`, ensuring its `locked = 1` init
     * happens-before our `next->locked = 0` store below (no data race!).
     */
    mcs_node_t *next = atomic_load_explicit(&node->next, memory_order_acquire);

    if (next == NULL) {
        /*
         * No visible successor yet. Try to reset `tail` from `node` to NULL.
         *   - success: memory_order_release publishes all writes from our
         *     critical section to the next thread whose uncontended
         *     acq_rel exchange sees NULL.
         *   - failure: memory_order_relaxed is enough because we do NOT access
         *     any protected data here; we simply wait for `node->next` below
         *     with memory_order_acquire.
         */
        mcs_node_t *expected = node;
        if (atomic_compare_exchange_strong_explicit(
                &l->tail, &expected, NULL,
                memory_order_release, memory_order_relaxed)) {
            return;
        }

        /*
         * A successor already swapped `tail` but hasn't finished writing
         * `node->next`. Wait for it to appear.
         * memory_order_acquire: pairs with successor's release store to
         * `node->next` so its `locked = 1` init happens-before our handoff.
         */
        while ((next = atomic_load_explicit(&node->next, memory_order_acquire)) == NULL) {
            cpu_relax();
        }
    }

    /*
     * memory_order_release: publishes all reads/writes from our critical
     * section before the successor observes `next->locked == 0` with
     * memory_order_acquire.
     */
    atomic_store_explicit(&next->locked, 0, memory_order_release);
}

static void mcs_destroy(void *lock) {
    free(lock);
}

const lock_ops_t mcs_ops = {
    .name    = "mcs",
    .create  = mcs_create,
    .acquire = mcs_acquire,
    .release = mcs_release,
    .destroy = mcs_destroy,
};
