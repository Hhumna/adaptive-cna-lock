#include "lock.h"
#include "topology.h"
#include "util.h"

#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

/*
 * Simplified Compact NUMA-Aware (CNA) lock based on Dice & Kogan (EuroSys 2019).
 *
 * State encoding of `spin`:
 *   0   => waiting (locked; keep spinning on this node's cache line)
 *   1   => lock granted, secondary queue is EMPTY
 *   >1  => lock granted, value is (uintptr_t)sec_head (64-byte aligned pointer)
 *
 * After CNA_LOCAL_THRESHOLD consecutive same-socket handovers while remote
 * waiters are queued in the secondary queue, the holder flushes the secondary
 * queue back to the head of the main queue to prevent starvation.
 */
#define CNA_LOCAL_THRESHOLD 64

typedef struct cna_node {
    CACHE_ALIGNED _Atomic(struct cna_node *) next;
    _Atomic uintptr_t spin;
    struct cna_node *sec_tail; /* Valid only when this node is sec_head. */
    int socket;                /* Set before enqueue; read only by holder. */
    char pad[CACHE_LINE_SIZE
             - sizeof(_Atomic(struct cna_node *))
             - sizeof(_Atomic uintptr_t)
             - sizeof(struct cna_node *)
             - sizeof(int)];
} cna_node_t;

_Static_assert(sizeof(cna_node_t) == CACHE_LINE_SIZE,
               "cna_node_t must be exactly 64 bytes (one cache line)");

typedef struct {
    CACHE_ALIGNED _Atomic(cna_node_t *) tail;
    CACHE_ALIGNED uint32_t local_handovers; /* Owned exclusively by lock holder. */
    CACHE_ALIGNED cna_node_t nodes[MAX_THREADS];
} cna_lock_t;

_Static_assert(sizeof(cna_lock_t) % CACHE_LINE_SIZE == 0,
               "cna_lock_t must be a multiple of CACHE_LINE_SIZE");

static void check_tid(int tid) {
    if (tid < 0 || tid >= MAX_THREADS) {
        fprintf(stderr, "cna: invalid tid %d (must be in [0, %d))\n",
                tid, MAX_THREADS);
        abort();
    }
}

static int current_socket(void) {
    int cpu = sched_getcpu();
    if (cpu < 0) {
        cpu = 0;
    }
    int sock = get_socket_of_cpu(cpu);
    return (sock >= 0) ? sock : 0;
}

static void *cna_create(void) {
    cna_lock_t *l = aligned_alloc(CACHE_LINE_SIZE, sizeof(*l));
    if (l == NULL) {
        return NULL;
    }

    /* Non-atomic initialization before the lock pointer is shared. */
    atomic_init(&l->tail, NULL);
    l->local_handovers = 0;
    for (int i = 0; i < MAX_THREADS; i++) {
        atomic_init(&l->nodes[i].next, NULL);
        atomic_init(&l->nodes[i].spin, 0);
        l->nodes[i].sec_tail = NULL;
        l->nodes[i].socket = 0;
    }
    return l;
}

/*
 * Scan the main queue starting at `first` for the first waiter on `me->socket`.
 *
 * - If `first` is already local, returns `first` (fast path; nothing skipped).
 * - If a later local waiter `curr` is found, detaches the skipped remote
 *   prefix [first .. prev] by setting `prev->next = NULL` and storing `prev`
 *   in `first->sec_tail`, then returns `curr`.
 * - If no local waiter is found, leaves the queue untouched and returns NULL.
 */
static cna_node_t *find_successor(cna_node_t *me, cna_node_t *first) {
    int my_socket = me->socket;

    if (first->socket == my_socket) {
        return first;
    }

    cna_node_t *prev = first;
    /*
     * memory_order_acquire: synchronizes-with the waiter's release store to
     * `prev->next` so reading `curr->socket` observes the value written before
     * `curr` linked itself into the queue.
     */
    cna_node_t *curr = atomic_load_explicit(&first->next, memory_order_acquire);

    while (curr != NULL) {
        if (curr->socket == my_socket) {
            /*
             * Detach the skipped remote prefix [first .. prev].
             * memory_order_relaxed: no other thread touches `prev->next` right
             * now — `prev` is spinning on `prev->spin`, and `prev` is not the
             * tail (since `curr` already linked after it). Visibility of this
             * NULL to future holders is carried by the release store that hands
             * off `sec_head` via `succ->spin`.
             */
            atomic_store_explicit(&prev->next, NULL, memory_order_relaxed);
            first->sec_tail = prev;
            return curr;
        }
        prev = curr;
        curr = atomic_load_explicit(&curr->next, memory_order_acquire);
    }

    return NULL;
}

/*
 * Append a non-empty secondary queue (or flush it) in front of `main_head`
 * and wake `sec_head` with no remaining secondary queue (`spin = 1`).
 */
static void flush_secondary_and_wake(cna_lock_t *l,
                                     cna_node_t *sec_head,
                                     cna_node_t *main_head) {
    cna_node_t *sec_tail = sec_head->sec_tail;
    l->local_handovers = 0;

    /*
     * memory_order_release: publishes the spliced link (`sec_tail->next =
     * main_head`) and any prior detached-prefix links before `sec_head`
     * (and eventually `sec_tail`) wakes and traverses `next`.
     */
    atomic_store_explicit(&sec_tail->next, main_head, memory_order_release);

    /*
     * memory_order_release: publishes all writes from our critical section
     * (plus `l->local_handovers = 0` and the secondary queue splice) before
     * `sec_head` observes `spin == 1` with memory_order_acquire.
     */
    atomic_store_explicit(&sec_head->spin, 1, memory_order_release);
}

static void cna_acquire(void *lock, int tid) {
    check_tid(tid);
    cna_lock_t *l = (cna_lock_t *)lock;
    cna_node_t *node = &l->nodes[tid];

    /*
     * memory_order_relaxed (both stores): we exclusively own `node` until the
     * atomic_exchange on `tail` publishes it. Any previous predecessor finished
     * writing `node->spin` before our prior acquire returned.
     */
    atomic_store_explicit(&node->next, NULL, memory_order_relaxed);
    atomic_store_explicit(&node->spin, 0, memory_order_relaxed);
    node->socket = current_socket();

    /*
     * memory_order_acq_rel:
     *   - release: publishes `next = NULL`, `spin = 0`, and `socket` before
     *     another thread sees `node` as `prev` or traverses `prev->next`.
     *   - acquire: in the uncontended case (prev == NULL), synchronizes-with
     *     the previous holder's release CAS(&tail, ..., NULL) in cna_release
     *     so previous critical-section writes (and `local_handovers`)
     *     happen-before ours.
     */
    cna_node_t *prev =
        atomic_exchange_explicit(&l->tail, node, memory_order_acq_rel);

    if (prev == NULL) {
        /* Uncontended fast path: `node->spin` remains 0 (no secondary queue). */
        return;
    }

    /*
     * memory_order_release: publishes `node`'s initialization (`next`, `spin`,
     * `socket`) before the holder loads `prev->next == node` with acquire and
     * inspects `node->socket` or writes `node->spin`.
     */
    atomic_store_explicit(&prev->next, node, memory_order_release);

    /*
     * memory_order_acquire: spins locally on our own cache line until `spin`
     * becomes non-zero (1 or a secondary-queue head pointer). Pairs with the
     * releasing thread's release store to `node->spin`, establishing
     * happens-before for critical-section data, `local_handovers`, and the
     * secondary queue links.
     */
    while (atomic_load_explicit(&node->spin, memory_order_acquire) == 0) {
        cpu_relax();
    }
}

static void cna_release(void *lock, int tid) {
    check_tid(tid);
    cna_lock_t *l = (cna_lock_t *)lock;
    cna_node_t *node = &l->nodes[tid];

    /*
     * memory_order_relaxed: only the predecessor wrote `node->spin` before
     * our acquire load observed it non-zero; we already hold the lock and no
     * concurrent writer exists.
     */
    uintptr_t spin_val = atomic_load_explicit(&node->spin, memory_order_relaxed);
    cna_node_t *sec_head = (spin_val > 1) ? (cna_node_t *)spin_val : NULL;

    /*
     * memory_order_acquire: if a successor is linked, synchronizes-with its
     * release store to `node->next` so its `socket` and `spin = 0` writes
     * happen-before we read `next->socket` or write `next->spin`.
     */
    cna_node_t *next = atomic_load_explicit(&node->next, memory_order_acquire);

    /* Case A: main queue looks empty. */
    if (next == NULL) {
        if (sec_head == NULL) {
            /* Subcase A1: both queues look empty. Reset counter BEFORE CAS. */
            l->local_handovers = 0;
            cna_node_t *expected = node;
            /*
             * success: memory_order_release publishes critical-section writes
             *          and `local_handovers = 0` to the next uncontended
             *          acq_rel exchange on `tail`.
             * failure: memory_order_relaxed is sufficient because we simply
             *          wait for `node->next` with acquire below.
             */
            if (atomic_compare_exchange_strong_explicit(
                    &l->tail, &expected, NULL,
                    memory_order_release, memory_order_relaxed)) {
                return;
            }
        } else {
            /*
             * Subcase A2: main queue looks empty, but secondary queue is
             * non-empty. Try to swing `tail` from `node` to `sec_tail` so
             * `sec_head` becomes the sole remaining queue.
             */
            cna_node_t *sec_tail = sec_head->sec_tail;
            /*
             * Ensure `sec_tail->next` is NULL before `tail` points to it.
             * memory_order_relaxed: private to the lock holder until the
             * release CAS below publishes `sec_tail` to `tail`.
             */
            atomic_store_explicit(&sec_tail->next, NULL, memory_order_relaxed);
            l->local_handovers = 0;

            cna_node_t *expected = node;
            if (atomic_compare_exchange_strong_explicit(
                    &l->tail, &expected, sec_tail,
                    memory_order_release, memory_order_relaxed)) {
                /*
                 * memory_order_release: publishes critical-section writes and
                 * `sec_tail->next = NULL` before `sec_head` wakes up.
                 */
                atomic_store_explicit(&sec_head->spin, 1, memory_order_release);
                return;
            }

            /*
             * CAS failed: a new waiter swapped `tail` after `node`. Wait for
             * it to link `node->next`, then splice the secondary queue in
             * front of it and wake `sec_head`.
             */
            while ((next = atomic_load_explicit(&node->next, memory_order_acquire)) == NULL) {
                cpu_relax();
            }
            flush_secondary_and_wake(l, sec_head, next);
            return;
        }

        /* Subcase A1 CAS failed: wait for the arriving waiter to link. */
        while ((next = atomic_load_explicit(&node->next, memory_order_acquire)) == NULL) {
            cpu_relax();
        }
    }

    /* Case B: at least one waiter `next` is on the main queue. */

    /*
     * Starvation guard: after CNA_LOCAL_THRESHOLD local handovers while
     * remote threads wait in the secondary queue, flush the secondary queue
     * back to the front of the main queue and hand off to its head.
     */
    if (sec_head != NULL && l->local_handovers >= CNA_LOCAL_THRESHOLD) {
        flush_secondary_and_wake(l, sec_head, next);
        return;
    }

    cna_node_t *succ = find_successor(node, next);

    if (succ == next) {
        /* Fast path: immediate successor is already on the same socket. */
        if (sec_head != NULL) {
            l->local_handovers++;
        }
        uintptr_t pass = (sec_head != NULL) ? (uintptr_t)sec_head : 1;
        /*
         * memory_order_release: publishes critical-section writes, updated
         * `local_handovers`, and secondary-queue pointer before `next` wakes.
         */
        atomic_store_explicit(&next->spin, pass, memory_order_release);
        return;
    }

    if (succ != NULL) {
        /*
         * Found a later same-socket waiter `succ`. The skipped remote prefix
         * is [next .. next->sec_tail]. Append it to the secondary queue.
         */
        cna_node_t *skipped_tail = next->sec_tail;
        if (sec_head == NULL) {
            sec_head = next;
        } else {
            cna_node_t *old_tail = sec_head->sec_tail;
            /*
             * memory_order_relaxed: both nodes belong to the holder's private
             * secondary queue. Visibility is established by the release store
             * to `succ->spin` below.
             */
            atomic_store_explicit(&old_tail->next, next, memory_order_relaxed);
            sec_head->sec_tail = skipped_tail;
        }

        l->local_handovers++;
        /*
         * memory_order_release: publishes critical-section writes,
         * `local_handovers`, and the updated secondary queue to `succ`.
         */
        atomic_store_explicit(&succ->spin, (uintptr_t)sec_head, memory_order_release);
        return;
    }

    /* No same-socket waiter in the main queue. */
    if (sec_head != NULL) {
        /* Hand off to the oldest waiting remote thread in the secondary queue. */
        flush_secondary_and_wake(l, sec_head, next);
    } else {
        /* Secondary queue is empty: plain FIFO handover to `next`. */
        l->local_handovers = 0;
        /*
         * memory_order_release: publishes critical-section writes and
         * `local_handovers = 0` before `next` observes `spin == 1`.
         */
        atomic_store_explicit(&next->spin, 1, memory_order_release);
    }
}

static void cna_destroy(void *lock) {
    free(lock);
}

const lock_ops_t cna_ops = {
    .name    = "cna",
    .create  = cna_create,
    .acquire = cna_acquire,
    .release = cna_release,
    .destroy = cna_destroy,
};
