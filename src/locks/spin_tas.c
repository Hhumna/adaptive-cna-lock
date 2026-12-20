#include "lock.h"
#include "util.h"

#include <stdatomic.h>
#include <stdlib.h>

#define TAS_BACKOFF_MIN 1
#define TAS_BACKOFF_MAX 64

typedef struct {
    CACHE_ALIGNED _Atomic int locked;
} spin_tas_t;

_Static_assert(sizeof(spin_tas_t) % CACHE_LINE_SIZE == 0,
               "spin_tas_t must be a multiple of CACHE_LINE_SIZE");

static void *spin_tas_create(void) {
    spin_tas_t *l = aligned_alloc(CACHE_LINE_SIZE, sizeof(*l));
    if (l == NULL) {
        return NULL;
    }
    /* Non-atomic init before the lock pointer is shared with any other thread. */
    atomic_init(&l->locked, 0);
    return l;
}

static void spin_tas_acquire(void *lock, int tid) {
    (void)tid;
    spin_tas_t *l = (spin_tas_t *)lock;
    int backoff = TAS_BACKOFF_MIN;

    for (;;) {
        /*
         * memory_order_acquire: when this exchange transitions 0 -> 1, it
         * synchronizes-with the previous holder's release store of 0, so all
         * writes from the previous critical section happen-before ours.
         * (acq_rel / seq_cst would be stronger than needed because we do not
         * publish any data when attempting to acquire.)
         */
        if (atomic_exchange_explicit(&l->locked, 1, memory_order_acquire) == 0) {
            return;
        }

        /*
         * Contended path: spin locally with bounded exponential pause backoff.
         * memory_order_relaxed: this load is only a hint to avoid hammering
         * the cache line with invalidating RMWs while the lock is held. We
         * never enter the critical section based on this load alone.
         */
        while (atomic_load_explicit(&l->locked, memory_order_relaxed) != 0) {
            for (int i = 0; i < backoff; i++) {
                cpu_relax();
            }
            if (backoff < TAS_BACKOFF_MAX) {
                backoff *= 2;
            }
        }
    }
}

static void spin_tas_release(void *lock, int tid) {
    (void)tid;
    spin_tas_t *l = (spin_tas_t *)lock;

    /*
     * memory_order_release: guarantees all reads/writes performed inside our
     * critical section are ordered before the lock becomes 0, so the next
     * thread whose acquire exchange returns 0 observes them.
     * (seq_cst is unnecessary because no total order across multiple locks is
     * required for mutual exclusion.)
     */
    atomic_store_explicit(&l->locked, 0, memory_order_release);
}

static void spin_tas_destroy(void *lock) {
    free(lock);
}

const lock_ops_t spin_tas_ops = {
    .name    = "tas",
    .create  = spin_tas_create,
    .acquire = spin_tas_acquire,
    .release = spin_tas_release,
    .destroy = spin_tas_destroy,
};
