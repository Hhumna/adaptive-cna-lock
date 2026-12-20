#ifndef ADAPTIVE_CNA_LOCK_H
#define ADAPTIVE_CNA_LOCK_H

#include <stddef.h>
#include <string.h>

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

/* Look up a registered lock implementation by its CLI name (NULL if unknown). */
static inline const lock_ops_t *lock_by_name(const char *name) {
    static const lock_ops_t *const ALL_LOCKS[] = {
        &pthread_lock_ops,
        &spin_tas_ops,
        &ticket_ops,
        &mcs_ops,
        &cna_ops,
        &adaptive_cna_ops,
    };
    const size_t n = sizeof(ALL_LOCKS) / sizeof(ALL_LOCKS[0]);

    if (name == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < n; i++) {
        if (strcmp(ALL_LOCKS[i]->name, name) == 0) {
            return ALL_LOCKS[i];
        }
    }
    return NULL;
}

#endif /* ADAPTIVE_CNA_LOCK_H */
