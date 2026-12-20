#include "lock.h"
#include "topology.h"
#include "util.h"

#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

/*
 * AdaptiveCNA: extends CNA (Dice & Kogan, EuroSys 2019) with:
 *   1. Approximate queue depth (qdepth) and oldest-waiter age (enqueue_ns).
 *   2. Low-contention bypass (ADAPT_LOWPATH): plain MCS handover when
 *      depth < ACNA_LOW_T and the secondary queue is empty.
 *   3. Depth-adaptive batching (ADAPT_BATCH): same-socket handover limit =
 *      clamp(depth * ACNA_BATCH_K, ACNA_BATCH_MIN, ACNA_BATCH_MAX).
 *   4. Age-based starvation guard (ADAPT_STARVE): flush the secondary queue in
 *      FIFO order when sec_head has waited >= ACNA_STARVE_NS nanoseconds.
 *
 * Compile-time ablation flags (override with -D...):
 *   ADAPT_LOWPATH = 0|1 (default 1)
 *   ADAPT_BATCH   = 0|1 (default 1)
 *   ADAPT_STARVE  = 0|1 (default 1)
 *
 * Runtime tuning environment variables (read once in create()):
 *   ACNA_LOW_T       (int,    default 2)
 *   ACNA_BATCH_K     (double, default 1.0)
 *   ACNA_BATCH_MIN   (int,    default 2)
 *   ACNA_BATCH_MAX   (int,    default 16)
 *   ACNA_STARVE_NS   (uint64, default 50000)
 *   ACNA_FIXED_LIMIT (int,    default 64, used when ADAPT_BATCH=0)
 */

#ifndef ADAPT_LOWPATH
#define ADAPT_LOWPATH 1
#endif

#ifndef ADAPT_BATCH
#define ADAPT_BATCH 1
#endif

#ifndef ADAPT_STARVE
#define ADAPT_STARVE 1
#endif

#define DEFAULT_LOW_T       2
#define DEFAULT_BATCH_K     1.0
#define DEFAULT_BATCH_MIN   2
#define DEFAULT_BATCH_MAX   16
#define DEFAULT_STARVE_NS   50000ULL
#define DEFAULT_FIXED_LIMIT 64

typedef struct acna_node {
    CACHE_ALIGNED _Atomic(struct acna_node *) next;
    _Atomic uintptr_t spin;
    struct acna_node *sec_tail; /* Valid only when this node is sec_head. */
    uint64_t enqueue_ns;        /* Set before linking prev->next; read by holder. */
    int socket;                 /* Set before enqueue; read only by holder. */
    char pad[CACHE_LINE_SIZE
             - sizeof(_Atomic(struct acna_node *))
             - sizeof(_Atomic uintptr_t)
             - sizeof(struct acna_node *)
             - sizeof(uint64_t)
             - sizeof(int)];
} acna_node_t;

_Static_assert(sizeof(acna_node_t) == CACHE_LINE_SIZE,
               "acna_node_t must be exactly 64 bytes (one cache line)");

typedef struct {
    int      low_t;
    double   batch_k;
    uint32_t batch_min;
    uint32_t batch_max;
    uint64_t starve_ns;
    uint32_t fixed_limit;
} acna_cfg_t;

typedef struct {
    CACHE_ALIGNED _Atomic(acna_node_t *) tail;
    CACHE_ALIGNED _Atomic int32_t qdepth;    /* Approximate waiters + holder. */
    CACHE_ALIGNED uint32_t local_handovers;  /* Owned exclusively by holder. */
    acna_cfg_t cfg;                          /* Immutable after create(). */
    CACHE_ALIGNED acna_node_t nodes[MAX_THREADS];
} acna_lock_t;

_Static_assert(sizeof(acna_lock_t) % CACHE_LINE_SIZE == 0,
               "acna_lock_t must be a multiple of CACHE_LINE_SIZE");

static void check_tid(int tid) {
    if (tid < 0 || tid >= MAX_THREADS) {
        fprintf(stderr, "adaptive_cna: invalid tid %d (must be in [0, %d))\n",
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

static int env_int(const char *name, int def, int min_val) {
    const char *s = getenv(name);
    if (s == NULL || s[0] == '\0') {
        return def;
    }
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (end == s || *end != '\0' || v < min_val) {
        return def;
    }
    return (int)v;
}

static double env_double(const char *name, double def, double min_val) {
    const char *s = getenv(name);
    if (s == NULL || s[0] == '\0') {
        return def;
    }
    char *end = NULL;
    double v = strtod(s, &end);
    if (end == s || *end != '\0' || v < min_val) {
        return def;
    }
    return v;
}

static uint64_t env_u64(const char *name, uint64_t def) {
    const char *s = getenv(name);
    if (s == NULL || s[0] == '\0' || s[0] == '-') {
        return def;
    }
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (end == s || *end != '\0') {
        return def;
    }
    return (uint64_t)v;
}

static acna_cfg_t load_cfg(void) {
    acna_cfg_t c;
    c.low_t       = env_int("ACNA_LOW_T", DEFAULT_LOW_T, 0);
    c.batch_k     = env_double("ACNA_BATCH_K", DEFAULT_BATCH_K, 0.0);
    c.batch_min   = (uint32_t)env_int("ACNA_BATCH_MIN", DEFAULT_BATCH_MIN, 1);
    c.batch_max   = (uint32_t)env_int("ACNA_BATCH_MAX", DEFAULT_BATCH_MAX, 1);
    if (c.batch_max < c.batch_min) {
        c.batch_max = c.batch_min;
    }
    c.starve_ns   = env_u64("ACNA_STARVE_NS", DEFAULT_STARVE_NS);
    c.fixed_limit = (uint32_t)env_int("ACNA_FIXED_LIMIT", DEFAULT_FIXED_LIMIT, 1);
    return c;
}

static uint32_t compute_batch_limit(const acna_cfg_t *cfg, int depth) {
#if ADAPT_BATCH
    double raw = (double)depth * cfg->batch_k;
    if (raw < (double)cfg->batch_min) {
        return cfg->batch_min;
    }
    if (raw > (double)cfg->batch_max) {
        return cfg->batch_max;
    }
    return (uint32_t)raw;
#else
    (void)depth;
    return cfg->fixed_limit;
#endif
}

static void *acna_create(void) {
    acna_lock_t *l = aligned_alloc(CACHE_LINE_SIZE, sizeof(*l));
    if (l == NULL) {
        return NULL;
    }

    /* Non-atomic initialization before the lock pointer is shared. */
    atomic_init(&l->tail, NULL);
    atomic_init(&l->qdepth, 0);
    l->local_handovers = 0;
    l->cfg = load_cfg();

    for (int i = 0; i < MAX_THREADS; i++) {
        atomic_init(&l->nodes[i].next, NULL);
        atomic_init(&l->nodes[i].spin, 0);
        l->nodes[i].sec_tail = NULL;
        l->nodes[i].enqueue_ns = 0;
        l->nodes[i].socket = 0;
    }
    return l;
}

/*
 * Scan the main queue starting at `first` for the first waiter on `me->socket`.
 * Identical link invariants to cna.c:
 *   - returns `first` if already local (nothing skipped)
 *   - detaches [first .. prev] with `prev->next = NULL` and `first->sec_tail = prev`
 *     if a later local waiter is found
 *   - returns NULL untouched if no local waiter exists.
 */
static acna_node_t *find_successor(acna_node_t *me, acna_node_t *first) {
    int my_socket = me->socket;

    if (first->socket == my_socket) {
        return first;
    }

    acna_node_t *prev = first;
    /*
     * memory_order_acquire: synchronizes-with the waiter's release store to
     * `prev->next`, ensuring `curr->socket` and `curr->enqueue_ns` are visible.
     */
    acna_node_t *curr = atomic_load_explicit(&first->next, memory_order_acquire);

    while (curr != NULL) {
        if (curr->socket == my_socket) {
            /*
             * Detach skipped remote prefix [first .. prev].
             * memory_order_relaxed: exclusive to the lock holder (`prev` is
             * spinning and is not `tail`). Visibility is carried by the release
             * store that passes `sec_head` via `succ->spin`.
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

static void flush_secondary_and_wake(acna_lock_t *l,
                                     acna_node_t *sec_head,
                                     acna_node_t *main_head) {
    acna_node_t *sec_tail = sec_head->sec_tail;
    l->local_handovers = 0;

    /*
     * memory_order_release: publishes `sec_tail->next = main_head` and prior
     * secondary-queue links before `sec_head` wakes and later traverses `next`.
     */
    atomic_store_explicit(&sec_tail->next, main_head, memory_order_release);

    /*
     * memory_order_release: publishes critical-section writes, reset counter,
     * and spliced queue links before `sec_head` sees `spin == 1` with acquire.
     */
    atomic_store_explicit(&sec_head->spin, 1, memory_order_release);
}

static void acna_acquire(void *lock, int tid) {
    check_tid(tid);
    acna_lock_t *l = (acna_lock_t *)lock;
    acna_node_t *node = &l->nodes[tid];

    /*
     * memory_order_relaxed (both stores): this thread exclusively owns `node`
     * until `tail` exchange publishes it.
     */
    atomic_store_explicit(&node->next, NULL, memory_order_relaxed);
    atomic_store_explicit(&node->spin, 0, memory_order_relaxed);
    node->socket = current_socket();

    /*
     * memory_order_relaxed: `qdepth` is a purely heuristic contention estimate
     * and never guards critical-section memory or queue links.
     */
    atomic_fetch_add_explicit(&l->qdepth, 1, memory_order_relaxed);

    /*
     * memory_order_acq_rel:
     *   - release: publishes `next`, `spin`, and `socket` before anyone sees
     *     `node` as `prev`.
     *   - acquire: in the uncontended case (prev == NULL), pairs with the
     *     previous holder's release CAS(&tail, ..., NULL) so prior
     *     critical-section writes and `local_handovers` happen-before ours.
     */
    acna_node_t *prev =
        atomic_exchange_explicit(&l->tail, node, memory_order_acq_rel);

    if (prev == NULL) {
        return;
    }

#if ADAPT_STARVE
    /*
     * Record waiter arrival time only on the contended path (zero clock
     * overhead when uncontended). Safe as a plain write because it precedes
     * the release store to `prev->next` below.
     */
    node->enqueue_ns = now_ns();
#endif

    /*
     * memory_order_release: publishes `node`'s initialization (including
     * `socket` and `enqueue_ns`) before the holder observes `prev->next == node`
     * with memory_order_acquire.
     */
    atomic_store_explicit(&prev->next, node, memory_order_release);

    /*
     * memory_order_acquire: spins locally on our own cache line until `spin`
     * becomes non-zero (1 or secondary-queue head pointer), synchronizing-with
     * the releasing thread's release store to `node->spin`.
     */
    while (atomic_load_explicit(&node->spin, memory_order_acquire) == 0) {
        cpu_relax();
    }
}

static void acna_release(void *lock, int tid) {
    check_tid(tid);
    acna_lock_t *l = (acna_lock_t *)lock;
    acna_node_t *node = &l->nodes[tid];

    /*
     * Decrement approximate queue depth once per release.
     * memory_order_relaxed: heuristic only; never synchronizes protected data.
     */
    int depth = atomic_fetch_sub_explicit(&l->qdepth, 1, memory_order_relaxed) - 1;
    if (depth < 0) {
        depth = 0;
    }

    /*
     * memory_order_relaxed: only the predecessor wrote `node->spin` before
     * our acquire load returned; no concurrent writer exists.
     */
    uintptr_t spin_val = atomic_load_explicit(&node->spin, memory_order_relaxed);
    acna_node_t *sec_head = (spin_val > 1) ? (acna_node_t *)spin_val : NULL;

    /*
     * memory_order_acquire: synchronizes-with the successor's release store to
     * `node->next` so its `socket`, `enqueue_ns`, and `spin = 0` are visible.
     */
    acna_node_t *next = atomic_load_explicit(&node->next, memory_order_acquire);

    /* Case A: main queue looks empty. */
    if (next == NULL) {
        if (sec_head == NULL) {
            l->local_handovers = 0;
            acna_node_t *expected = node;
            /*
             * success: memory_order_release publishes critical-section writes
             *          and `local_handovers = 0` to the next uncontended
             *          acq_rel exchange on `tail`.
             * failure: memory_order_relaxed suffices since we wait for
             *          `node->next` with acquire below.
             */
            if (atomic_compare_exchange_strong_explicit(
                    &l->tail, &expected, NULL,
                    memory_order_release, memory_order_relaxed)) {
                return;
            }
        } else {
            acna_node_t *sec_tail = sec_head->sec_tail;
            /*
             * memory_order_relaxed: private to the lock holder until the
             * release CAS below swings `tail` to `sec_tail`.
             */
            atomic_store_explicit(&sec_tail->next, NULL, memory_order_relaxed);
            l->local_handovers = 0;

            acna_node_t *expected = node;
            if (atomic_compare_exchange_strong_explicit(
                    &l->tail, &expected, sec_tail,
                    memory_order_release, memory_order_relaxed)) {
                /*
                 * memory_order_release: publishes critical-section writes and
                 * `sec_tail->next = NULL` before `sec_head` wakes.
                 */
                atomic_store_explicit(&sec_head->spin, 1, memory_order_release);
                return;
            }

            while ((next = atomic_load_explicit(&node->next, memory_order_acquire)) == NULL) {
                cpu_relax();
            }
            flush_secondary_and_wake(l, sec_head, next);
            return;
        }

        while ((next = atomic_load_explicit(&node->next, memory_order_acquire)) == NULL) {
            cpu_relax();
        }
    }

    /* Case B: at least one waiter `next` is on the main queue. */

#if ADAPT_LOWPATH
    /*
     * Low-contention bypass: when queue depth is below LOW_T and no remote
     * waiters are parked, skip secondary-queue scanning and hand off like MCS.
     */
    if (sec_head == NULL && depth < l->cfg.low_t) {
        l->local_handovers = 0;
        /*
         * memory_order_release: publishes critical-section writes and reset
         * counter before `next` observes `spin == 1` with acquire.
         */
        atomic_store_explicit(&next->spin, 1, memory_order_release);
        return;
    }
#endif

    if (sec_head != NULL) {
        bool should_flush = false;

#if ADAPT_STARVE
        /*
         * Because skipped remote waiters are always appended FIFO to the tail
         * of the secondary queue, `sec_head` is the oldest remote waiter.
         */
        uint64_t age_ns = now_ns() - sec_head->enqueue_ns;
        if (age_ns >= l->cfg.starve_ns) {
            should_flush = true;
        }
#endif

        uint32_t batch_limit = compute_batch_limit(&l->cfg, depth);
        if (l->local_handovers >= batch_limit) {
            should_flush = true;
        }

        if (should_flush) {
            flush_secondary_and_wake(l, sec_head, next);
            return;
        }
    }

    acna_node_t *succ = find_successor(node, next);

    if (succ == next) {
        /* Fast path: immediate successor is already on the same socket. */
        if (sec_head != NULL) {
            l->local_handovers++;
        }
        uintptr_t pass = (sec_head != NULL) ? (uintptr_t)sec_head : 1;
        /*
         * memory_order_release: publishes critical-section writes, updated
         * `local_handovers`, and secondary-queue pointer to `next`.
         */
        atomic_store_explicit(&next->spin, pass, memory_order_release);
        return;
    }

    if (succ != NULL) {
        /* Append skipped remote prefix [next .. next->sec_tail] FIFO. */
        acna_node_t *skipped_tail = next->sec_tail;
        if (sec_head == NULL) {
            sec_head = next;
        } else {
            acna_node_t *old_tail = sec_head->sec_tail;
            /*
             * memory_order_relaxed: both nodes belong to the holder's private
             * secondary queue; visibility is carried by the release store to
             * `succ->spin` below.
             */
            atomic_store_explicit(&old_tail->next, next, memory_order_relaxed);
            sec_head->sec_tail = skipped_tail;
        }

        l->local_handovers++;
        /*
         * memory_order_release: publishes critical-section writes, updated
         * `local_handovers`, and secondary queue links to `succ`.
         */
        atomic_store_explicit(&succ->spin, (uintptr_t)sec_head, memory_order_release);
        return;
    }

    /* No same-socket waiter in the main queue. */
    if (sec_head != NULL) {
        flush_secondary_and_wake(l, sec_head, next);
    } else {
        l->local_handovers = 0;
        /*
         * memory_order_release: publishes critical-section writes and reset
         * counter before `next` observes `spin == 1` with acquire.
         */
        atomic_store_explicit(&next->spin, 1, memory_order_release);
    }
}

static void acna_destroy(void *lock) {
    free(lock);
}

const lock_ops_t adaptive_cna_ops = {
    .name    = "adaptive_cna",
    .create  = acna_create,
    .acquire = acna_acquire,
    .release = acna_release,
    .destroy = acna_destroy,
};
