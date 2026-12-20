#ifndef ADAPTIVE_CNA_LOCK_H
#define ADAPTIVE_CNA_LOCK_H

/*
 * Common lock interface allowing tests and benchmarks to swap locks by name.
 *
 * tid convention:
 *   Callers pass a dense logical thread ID in [0, MAX_THREADS).
 *   Queue-based locks (MCS, CNA, AdaptiveCNA) use tid to index a
 *   cache-line-aligned per-thread qnode stored inside the lock instance.
 */
typedef struct lock_ops {
    const char *name;
    void *(*create)(void);
    void (*acquire)(void *lock, int tid);
    void (*release)(void *lock, int tid);
    void (*destroy)(void *lock);
} lock_ops_t;

extern const lock_ops_t pthread_lock_ops;
extern const lock_ops_t spin_tas_ops;
extern const lock_ops_t ticket_ops;
extern const lock_ops_t mcs_ops;
extern const lock_ops_t cna_ops;
extern const lock_ops_t adaptive_cna_ops;

#endif /* ADAPTIVE_CNA_LOCK_H */
