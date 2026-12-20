#ifndef ADAPTIVE_CNA_IPC_LOCKS_H
#define ADAPTIVE_CNA_IPC_LOCKS_H

#include "topology.h"
#include "util.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Position-independent shared-memory lock implementations for multi-process
 * IPC benchmarks (shm_open + mmap(MAP_SHARED) + fork).
 *
 * Why no raw pointers?
 *   Each process has its own virtual address space. Although fork() preserves
 *   mappings initially, any future exec() or independent shm_open() can map the
 *   same backing object at a different virtual address. Therefore ALL queue
 *   links (tail, next, sec_tail, secondary-queue head) are stored as relative
 *   int32_t node indices in [0, MAX_THREADS), with SHM_NULL == -1.
 *
 * Encoding of `spin` in shm_cna_node_t / shm_acna_node_t:
 *   0           => waiting (keep spinning on own node's cache line)
 *   1           => lock granted, secondary queue is EMPTY
 *   2 + sec_idx => lock granted, secondary queue head is nodes[sec_idx]
 */

#define SHM_NULL            (-1)
#define SHM_SPIN_WAIT       0
#define SHM_SPIN_GRANT      1
#define SHM_SPIN_SEC_BASE   2

#define SHM_TAS_BACKOFF_MIN 1
#define SHM_TAS_BACKOFF_MAX 64
#define SHM_CNA_THRESHOLD   64

#define SHM_ACNA_LOW_T      2
#define SHM_ACNA_BATCH_K    1.0
#define SHM_ACNA_BATCH_MIN  2
#define SHM_ACNA_BATCH_MAX  16
#define SHM_ACNA_STARVE_NS  50000ULL

static inline int shm_current_socket(void) {
    int cpu = sched_getcpu();
    if (cpu < 0) {
        cpu = 0;
    }
    int sock = get_socket_of_cpu(cpu);
    return (sock >= 0) ? sock : 0;
}

/* ---------- 1. pthread_mutex (PTHREAD_PROCESS_SHARED) ---------- */

typedef struct {
    CACHE_ALIGNED pthread_mutex_t mu;
} shm_pthread_t;

static inline void shm_pthread_init(shm_pthread_t *l) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
    if (pthread_mutex_init(&l->mu, &attr) != 0) {
        fprintf(stderr, "ipc: pthread_mutex_init failed\n");
        abort();
    }
    pthread_mutexattr_destroy(&attr);
}

static inline void shm_pthread_acquire(shm_pthread_t *l) {
    pthread_mutex_lock(&l->mu);
}

static inline void shm_pthread_release(shm_pthread_t *l) {
    pthread_mutex_unlock(&l->mu);
}

static inline void shm_pthread_destroy(shm_pthread_t *l) {
    pthread_mutex_destroy(&l->mu);
}

/* ---------- 2. Test-and-Set (TAS) spinlock ---------- */

typedef struct {
    CACHE_ALIGNED _Atomic int locked;
} shm_tas_t;

static inline void shm_tas_init(shm_tas_t *l) {
    /* Non-atomic init before any worker process is forked. */
    atomic_init(&l->locked, 0);
}

static inline void shm_tas_acquire(shm_tas_t *l) {
    int backoff = SHM_TAS_BACKOFF_MIN;
    for (;;) {
        /*
         * memory_order_acquire: when 0 -> 1 succeeds, synchronizes-with the
         * previous holder's release store of 0 in shm_tas_release.
         */
        if (atomic_exchange_explicit(&l->locked, 1, memory_order_acquire) == 0) {
            return;
        }
        /* memory_order_relaxed: hint-only poll to reduce RMW bouncing. */
        while (atomic_load_explicit(&l->locked, memory_order_relaxed) != 0) {
            for (int i = 0; i < backoff; i++) {
                cpu_relax();
            }
            if (backoff < SHM_TAS_BACKOFF_MAX) {
                backoff *= 2;
            }
        }
    }
}

static inline void shm_tas_release(shm_tas_t *l) {
    /* memory_order_release: publishes critical-section writes before unlock. */
    atomic_store_explicit(&l->locked, 0, memory_order_release);
}

/* ---------- 3. Ticket spinlock ---------- */

typedef struct {
    CACHE_ALIGNED _Atomic uint32_t next_ticket;
    CACHE_ALIGNED _Atomic uint32_t now_serving;
} shm_ticket_t;

static inline void shm_ticket_init(shm_ticket_t *l) {
    atomic_init(&l->next_ticket, 0);
    atomic_init(&l->now_serving, 0);
}

static inline void shm_ticket_acquire(shm_ticket_t *l) {
    /* memory_order_relaxed: only assigns a unique ticket number. */
    uint32_t my = atomic_fetch_add_explicit(&l->next_ticket, 1, memory_order_relaxed);
    /* memory_order_acquire: pairs with previous holder's release store. */
    while (atomic_load_explicit(&l->now_serving, memory_order_acquire) != my) {
        cpu_relax();
    }
}

static inline void shm_ticket_release(shm_ticket_t *l) {
    /* memory_order_relaxed: single-writer read by current lock holder. */
    uint32_t cur = atomic_load_explicit(&l->now_serving, memory_order_relaxed);
    /* memory_order_release: publishes critical-section writes to next holder. */
    atomic_store_explicit(&l->now_serving, cur + 1, memory_order_release);
}

/* ---------- 4. Offset/index-based MCS queue lock ---------- */

typedef struct {
    CACHE_ALIGNED _Atomic int32_t next;
    _Atomic int locked;
    char pad[CACHE_LINE_SIZE - sizeof(_Atomic int32_t) - sizeof(_Atomic int)];
} shm_mcs_node_t;

_Static_assert(sizeof(shm_mcs_node_t) == CACHE_LINE_SIZE,
               "shm_mcs_node_t must be exactly 64 bytes");

typedef struct {
    CACHE_ALIGNED _Atomic int32_t tail;
    CACHE_ALIGNED shm_mcs_node_t nodes[MAX_THREADS];
} shm_mcs_t;

static inline void shm_mcs_init(shm_mcs_t *l) {
    atomic_init(&l->tail, SHM_NULL);
    for (int i = 0; i < MAX_THREADS; i++) {
        atomic_init(&l->nodes[i].next, SHM_NULL);
        atomic_init(&l->nodes[i].locked, 0);
    }
}

static inline void shm_mcs_acquire(shm_mcs_t *l, int32_t tid) {
    shm_mcs_node_t *me = &l->nodes[tid];

    /* memory_order_relaxed: exclusive ownership until tail exchange publishes tid. */
    atomic_store_explicit(&me->next, SHM_NULL, memory_order_relaxed);
    atomic_store_explicit(&me->locked, 1, memory_order_relaxed);

    /*
     * memory_order_acq_rel: release publishes init; acquire pairs with the
     * previous holder's release CAS(&tail, ..., SHM_NULL) if uncontended.
     */
    int32_t prev = atomic_exchange_explicit(&l->tail, tid, memory_order_acq_rel);
    if (prev == SHM_NULL) {
        return;
    }

    /* memory_order_release: publishes `me->locked = 1` before linking. */
    atomic_store_explicit(&l->nodes[prev].next, tid, memory_order_release);

    /* memory_order_acquire: pairs with predecessor's release store `locked = 0`. */
    while (atomic_load_explicit(&me->locked, memory_order_acquire) != 0) {
        cpu_relax();
    }
}

static inline void shm_mcs_release(shm_mcs_t *l, int32_t tid) {
    shm_mcs_node_t *me = &l->nodes[tid];
    /* memory_order_acquire: pairs with successor's release store to `me->next`. */
    int32_t next = atomic_load_explicit(&me->next, memory_order_acquire);

    if (next == SHM_NULL) {
        int32_t expected = tid;
        /*
         * success: memory_order_release publishes critical-section writes to
         *          next uncontended acq_rel exchange on `tail`.
         * failure: memory_order_relaxed suffices since we wait on `me->next`.
         */
        if (atomic_compare_exchange_strong_explicit(
                &l->tail, &expected, SHM_NULL,
                memory_order_release, memory_order_relaxed)) {
            return;
        }
        /* memory_order_acquire: pairs with successor's release link store. */
        while ((next = atomic_load_explicit(&me->next, memory_order_acquire)) == SHM_NULL) {
            cpu_relax();
        }
    }

    /* memory_order_release: publishes critical-section writes to successor. */
    atomic_store_explicit(&l->nodes[next].locked, 0, memory_order_release);
}

/* ---------- 5 & 6. Offset/index-based CNA & AdaptiveCNA ---------- */

typedef struct {
    CACHE_ALIGNED _Atomic int32_t next;
    _Atomic int32_t spin;
    int32_t sec_tail;
    int32_t socket;
    uint64_t enqueue_ns;
    char pad[CACHE_LINE_SIZE
             - sizeof(_Atomic int32_t)
             - sizeof(_Atomic int32_t)
             - sizeof(int32_t)
             - sizeof(int32_t)
             - sizeof(uint64_t)];
} shm_cna_node_t;

_Static_assert(sizeof(shm_cna_node_t) == CACHE_LINE_SIZE,
               "shm_cna_node_t must be exactly 64 bytes");

typedef struct {
    CACHE_ALIGNED _Atomic int32_t tail;
    CACHE_ALIGNED _Atomic int32_t qdepth;   /* Used by AdaptiveCNA only. */
    CACHE_ALIGNED uint32_t local_handovers; /* Owned exclusively by holder. */
    CACHE_ALIGNED shm_cna_node_t nodes[MAX_THREADS];
} shm_cna_t;

static inline void shm_cna_init(shm_cna_t *l) {
    atomic_init(&l->tail, SHM_NULL);
    atomic_init(&l->qdepth, 0);
    l->local_handovers = 0;
    for (int i = 0; i < MAX_THREADS; i++) {
        atomic_init(&l->nodes[i].next, SHM_NULL);
        atomic_init(&l->nodes[i].spin, SHM_SPIN_WAIT);
        l->nodes[i].sec_tail = SHM_NULL;
        l->nodes[i].socket = 0;
        l->nodes[i].enqueue_ns = 0;
    }
}

static inline int32_t shm_cna_find_succ(shm_cna_t *l, int32_t my_sock, int32_t first) {
    if (l->nodes[first].socket == my_sock) {
        return first;
    }
    int32_t prev = first;
    /* memory_order_acquire: pairs with waiter's release store to `prev.next`. */
    int32_t curr = atomic_load_explicit(&l->nodes[first].next, memory_order_acquire);
    while (curr != SHM_NULL) {
        if (l->nodes[curr].socket == my_sock) {
            /* memory_order_relaxed: exclusive to holder; published via spin release. */
            atomic_store_explicit(&l->nodes[prev].next, SHM_NULL, memory_order_relaxed);
            l->nodes[first].sec_tail = prev;
            return curr;
        }
        prev = curr;
        curr = atomic_load_explicit(&l->nodes[curr].next, memory_order_acquire);
    }
    return SHM_NULL;
}

static inline void shm_cna_flush_and_wake(shm_cna_t *l, int32_t sec_head, int32_t main_head) {
    int32_t sec_tail = l->nodes[sec_head].sec_tail;
    l->local_handovers = 0;
    /* memory_order_release: publishes spliced link before `sec_head` wakes. */
    atomic_store_explicit(&l->nodes[sec_tail].next, main_head, memory_order_release);
    /* memory_order_release: publishes critical section + reset + splice. */
    atomic_store_explicit(&l->nodes[sec_head].spin, SHM_SPIN_GRANT, memory_order_release);
}

static inline void shm_cna_acquire(shm_cna_t *l, int32_t tid, bool adaptive) {
    shm_cna_node_t *me = &l->nodes[tid];

    /* memory_order_relaxed: exclusive ownership until tail exchange publishes tid. */
    atomic_store_explicit(&me->next, SHM_NULL, memory_order_relaxed);
    atomic_store_explicit(&me->spin, SHM_SPIN_WAIT, memory_order_relaxed);
    me->socket = shm_current_socket();

    if (adaptive) {
        /* memory_order_relaxed: heuristic contention estimate only. */
        atomic_fetch_add_explicit(&l->qdepth, 1, memory_order_relaxed);
    }

    /* memory_order_acq_rel: release init; acquire uncontended CAS release. */
    int32_t prev = atomic_exchange_explicit(&l->tail, tid, memory_order_acq_rel);
    if (prev == SHM_NULL) {
        return;
    }

    if (adaptive) {
        me->enqueue_ns = now_ns();
    }

    /* memory_order_release: publishes socket, enqueue_ns, spin=0 before link. */
    atomic_store_explicit(&l->nodes[prev].next, tid, memory_order_release);

    /* memory_order_acquire: synchronizes-with holder's release store to `spin`. */
    while (atomic_load_explicit(&me->spin, memory_order_acquire) == SHM_SPIN_WAIT) {
        cpu_relax();
    }
}

static inline void shm_cna_release(shm_cna_t *l, int32_t tid, bool adaptive) {
    shm_cna_node_t *me = &l->nodes[tid];
    int32_t depth = 0;

    if (adaptive) {
        /* memory_order_relaxed: heuristic contention estimate only. */
        depth = atomic_fetch_sub_explicit(&l->qdepth, 1, memory_order_relaxed) - 1;
        if (depth < 0) {
            depth = 0;
        }
    }

    /* memory_order_relaxed: only predecessor wrote `me->spin` before we woke. */
    int32_t spin_val = atomic_load_explicit(&me->spin, memory_order_relaxed);
    int32_t sec_head = (spin_val >= SHM_SPIN_SEC_BASE)
                       ? (spin_val - SHM_SPIN_SEC_BASE)
                       : SHM_NULL;

    /* memory_order_acquire: pairs with successor's release link store. */
    int32_t next = atomic_load_explicit(&me->next, memory_order_acquire);

    if (next == SHM_NULL) {
        if (sec_head == SHM_NULL) {
            l->local_handovers = 0;
            int32_t expected = tid;
            if (atomic_compare_exchange_strong_explicit(
                    &l->tail, &expected, SHM_NULL,
                    memory_order_release, memory_order_relaxed)) {
                return;
            }
        } else {
            int32_t sec_tail = l->nodes[sec_head].sec_tail;
            /* memory_order_relaxed: private until release CAS swings `tail`. */
            atomic_store_explicit(&l->nodes[sec_tail].next, SHM_NULL, memory_order_relaxed);
            l->local_handovers = 0;

            int32_t expected = tid;
            if (atomic_compare_exchange_strong_explicit(
                    &l->tail, &expected, sec_tail,
                    memory_order_release, memory_order_relaxed)) {
                /* memory_order_release: publishes critical section + sec_tail.next. */
                atomic_store_explicit(&l->nodes[sec_head].spin, SHM_SPIN_GRANT, memory_order_release);
                return;
            }

            while ((next = atomic_load_explicit(&me->next, memory_order_acquire)) == SHM_NULL) {
                cpu_relax();
            }
            shm_cna_flush_and_wake(l, sec_head, next);
            return;
        }

        while ((next = atomic_load_explicit(&me->next, memory_order_acquire)) == SHM_NULL) {
            cpu_relax();
        }
    }

    if (adaptive && sec_head == SHM_NULL && depth < SHM_ACNA_LOW_T) {
        l->local_handovers = 0;
        /* memory_order_release: publishes critical section + reset to `next`. */
        atomic_store_explicit(&l->nodes[next].spin, SHM_SPIN_GRANT, memory_order_release);
        return;
    }

    if (sec_head != SHM_NULL) {
        bool should_flush = false;
        if (adaptive) {
            uint64_t age_ns = now_ns() - l->nodes[sec_head].enqueue_ns;
            if (age_ns >= SHM_ACNA_STARVE_NS) {
                should_flush = true;
            }
            double raw = (double)depth * SHM_ACNA_BATCH_K;
            uint32_t limit = (raw < SHM_ACNA_BATCH_MIN) ? SHM_ACNA_BATCH_MIN
                           : (raw > SHM_ACNA_BATCH_MAX) ? SHM_ACNA_BATCH_MAX
                           : (uint32_t)raw;
            if (l->local_handovers >= limit) {
                should_flush = true;
            }
        } else if (l->local_handovers >= SHM_CNA_THRESHOLD) {
            should_flush = true;
        }

        if (should_flush) {
            shm_cna_flush_and_wake(l, sec_head, next);
            return;
        }
    }

    int32_t succ = shm_cna_find_succ(l, me->socket, next);

    if (succ == next) {
        if (sec_head != SHM_NULL) {
            l->local_handovers++;
        }
        int32_t pass = (sec_head != SHM_NULL)
                       ? (SHM_SPIN_SEC_BASE + sec_head)
                       : SHM_SPIN_GRANT;
        /* memory_order_release: publishes critical section + secondary queue head. */
        atomic_store_explicit(&l->nodes[next].spin, pass, memory_order_release);
        return;
    }

    if (succ != SHM_NULL) {
        int32_t skipped_tail = l->nodes[next].sec_tail;
        if (sec_head == SHM_NULL) {
            sec_head = next;
        } else {
            int32_t old_tail = l->nodes[sec_head].sec_tail;
            /* memory_order_relaxed: private to holder; published via spin release. */
            atomic_store_explicit(&l->nodes[old_tail].next, next, memory_order_relaxed);
            l->nodes[sec_head].sec_tail = skipped_tail;
        }
        l->local_handovers++;
        /* memory_order_release: publishes critical section + updated secondary queue. */
        atomic_store_explicit(&l->nodes[succ].spin, SHM_SPIN_SEC_BASE + sec_head, memory_order_release);
        return;
    }

    if (sec_head != SHM_NULL) {
        shm_cna_flush_and_wake(l, sec_head, next);
    } else {
        l->local_handovers = 0;
        /* memory_order_release: publishes critical section + reset to `next`. */
        atomic_store_explicit(&l->nodes[next].spin, SHM_SPIN_GRANT, memory_order_release);
    }
}

/* ---------- Unified shared-memory lock union ---------- */

enum {
    IPC_LOCK_PTHREAD = 0,
    IPC_LOCK_TAS,
    IPC_LOCK_TICKET,
    IPC_LOCK_MCS,
    IPC_LOCK_CNA,
    IPC_LOCK_ADAPTIVE_CNA,
};

typedef struct {
    int kind;
    union {
        shm_pthread_t pthread;
        shm_tas_t     tas;
        shm_ticket_t  ticket;
        shm_mcs_t     mcs;
        shm_cna_t     cna;
    } u;
} shm_lock_t;

static inline int ipc_lock_kind(const char *name) {
    if (name == NULL) return -1;
    if (strcmp(name, "pthread") == 0)      return IPC_LOCK_PTHREAD;
    if (strcmp(name, "tas") == 0)          return IPC_LOCK_TAS;
    if (strcmp(name, "ticket") == 0)       return IPC_LOCK_TICKET;
    if (strcmp(name, "mcs") == 0)          return IPC_LOCK_MCS;
    if (strcmp(name, "cna") == 0)          return IPC_LOCK_CNA;
    if (strcmp(name, "adaptive_cna") == 0) return IPC_LOCK_ADAPTIVE_CNA;
    return -1;
}

static inline void shm_lock_init(shm_lock_t *l, int kind) {
    l->kind = kind;
    switch (kind) {
        case IPC_LOCK_PTHREAD:      shm_pthread_init(&l->u.pthread); break;
        case IPC_LOCK_TAS:          shm_tas_init(&l->u.tas); break;
        case IPC_LOCK_TICKET:       shm_ticket_init(&l->u.ticket); break;
        case IPC_LOCK_MCS:          shm_mcs_init(&l->u.mcs); break;
        case IPC_LOCK_CNA:          shm_cna_init(&l->u.cna); break;
        case IPC_LOCK_ADAPTIVE_CNA: shm_cna_init(&l->u.cna); break;
        default: abort();
    }
}

static inline void shm_lock_acquire(shm_lock_t *l, int32_t tid) {
    switch (l->kind) {
        case IPC_LOCK_PTHREAD:      shm_pthread_acquire(&l->u.pthread); break;
        case IPC_LOCK_TAS:          shm_tas_acquire(&l->u.tas); break;
        case IPC_LOCK_TICKET:       shm_ticket_acquire(&l->u.ticket); break;
        case IPC_LOCK_MCS:          shm_mcs_acquire(&l->u.mcs, tid); break;
        case IPC_LOCK_CNA:          shm_cna_acquire(&l->u.cna, tid, false); break;
        case IPC_LOCK_ADAPTIVE_CNA: shm_cna_acquire(&l->u.cna, tid, true); break;
        default: abort();
    }
}

static inline void shm_lock_release(shm_lock_t *l, int32_t tid) {
    switch (l->kind) {
        case IPC_LOCK_PTHREAD:      shm_pthread_release(&l->u.pthread); break;
        case IPC_LOCK_TAS:          shm_tas_release(&l->u.tas); break;
        case IPC_LOCK_TICKET:       shm_ticket_release(&l->u.ticket); break;
        case IPC_LOCK_MCS:          shm_mcs_release(&l->u.mcs, tid); break;
        case IPC_LOCK_CNA:          shm_cna_release(&l->u.cna, tid, false); break;
        case IPC_LOCK_ADAPTIVE_CNA: shm_cna_release(&l->u.cna, tid, true); break;
        default: abort();
    }
}

static inline void shm_lock_destroy(shm_lock_t *l) {
    if (l->kind == IPC_LOCK_PTHREAD) {
        shm_pthread_destroy(&l->u.pthread);
    }
}

#endif /* ADAPTIVE_CNA_IPC_LOCKS_H */
