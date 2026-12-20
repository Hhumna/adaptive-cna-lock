#include "lock.h"
#include "util.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>

/*
 * Keep next_ticket and now_serving on separate cache lines so threads taking
 * tickets (RMW traffic) do not false-share the line waiters poll.
 */
typedef struct {
    CACHE_ALIGNED _Atomic uint32_t next_ticket;
    CACHE_ALIGNED _Atomic uint32_t now_serving;
} ticket_lock_t;

_Static_assert(sizeof(ticket_lock_t) % CACHE_LINE_SIZE == 0,
               "ticket_lock_t must be a multiple of CACHE_LINE_SIZE");

static void *ticket_create(void) {
    ticket_lock_t *l = aligned_alloc(CACHE_LINE_SIZE, sizeof(*l));
    if (l == NULL) {
        return NULL;
    }
    /* Non-atomic init before the lock pointer is shared with any other thread. */
    atomic_init(&l->next_ticket, 0);
    atomic_init(&l->now_serving, 0);
    return l;
}

static void ticket_acquire(void *lock, int tid) {
    (void)tid;
    ticket_lock_t *l = (ticket_lock_t *)lock;

    /*
     * memory_order_relaxed: next_ticket only hands each thread a unique slot
     * number (atomicity alone ensures uniqueness). It does not guard or
     * publish critical-section data — synchronization happens below when
     * now_serving reaches my_ticket.
     */
    uint32_t my_ticket =
        atomic_fetch_add_explicit(&l->next_ticket, 1, memory_order_relaxed);

    /*
     * memory_order_acquire: when this load observes my_ticket, it
     * synchronizes-with the previous holder's release store to now_serving,
     * ensuring all writes from the previous critical section happen-before
     * ours. (Unsigned wrap-around modulo 2^32 is safe for < 2^32 waiters.)
     */
    while (atomic_load_explicit(&l->now_serving, memory_order_acquire) != my_ticket) {
        cpu_relax();
    }
}

static void ticket_release(void *lock, int tid) {
    (void)tid;
    ticket_lock_t *l = (ticket_lock_t *)lock;

    /*
     * memory_order_relaxed: only the current lock holder ever writes
     * now_serving, so there is no concurrent writer racing on this read; we
     * only need our own ticket value to advance it by 1.
     */
    uint32_t cur = atomic_load_explicit(&l->now_serving, memory_order_relaxed);

    /*
     * memory_order_release: publishes all reads/writes from our critical
     * section before the next waiter sees (cur + 1) with memory_order_acquire.
     */
    atomic_store_explicit(&l->now_serving, cur + 1, memory_order_release);
}

static void ticket_destroy(void *lock) {
    free(lock);
}

const lock_ops_t ticket_ops = {
    .name    = "ticket",
    .create  = ticket_create,
    .acquire = ticket_acquire,
    .release = ticket_release,
    .destroy = ticket_destroy,
};
