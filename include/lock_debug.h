#ifndef ADAPTIVE_CNA_LOCK_DEBUG_H
#define ADAPTIVE_CNA_LOCK_DEBUG_H

#include "lock.h"
#include "util.h"

#include <stdbool.h>
#include <stdint.h>

#define DEBUG_MAX_LOCKS 32

enum {
    LOCK_DBG_OK      = 0,
    LOCK_DBG_CYCLE   = 1, /* Potential lock-order cycle detected before acquiring. */
    LOCK_DBG_TIMEOUT = 2, /* trylock-with-timeout expired (ETIMEDOUT semantics). */
    LOCK_DBG_ERROR   = -1,
};

typedef struct lock_debug_wrapper {
    const lock_ops_t *ops;
    void             *inner;
    const char       *name;
    int               id;
    /*
     * Wrapper busy flag used by the debug trylock-with-timeout path so a
     * timed-out waiter never blocks indefinitely inside ops->acquire().
     */
    CACHE_ALIGNED _Atomic int held_flag;
} lock_debug_t;

/* Initialize global lock-order tracker (resets graph and held stacks). */
void lock_debug_reset(void);

/* Create a debug-wrapped lock instance backed by `ops`. */
lock_debug_t *lock_debug_create(const lock_ops_t *ops, const char *name);

/* Destroy a debug-wrapped lock instance. */
void lock_debug_destroy(lock_debug_t *dbg);

/*
 * Acquire with lock-order cycle detection.
 * If acquiring `dbg` would create a cycle in the global lock-order graph,
 * prints the cycle to stderr and returns LOCK_DBG_CYCLE WITHOUT blocking.
 */
int lock_debug_acquire(lock_debug_t *dbg, int tid);

/*
 * Acquire with BOTH lock-order checking (optional: pass check_order=true)
 * AND a bounded spin timeout (in nanoseconds).
 * Returns LOCK_DBG_OK, LOCK_DBG_CYCLE, or LOCK_DBG_TIMEOUT.
 */
int lock_debug_acquire_timeout(lock_debug_t *dbg, int tid,
                               uint64_t timeout_ns, bool check_order);

/* Release a lock previously acquired with lock_debug_acquire*(). */
void lock_debug_release(lock_debug_t *dbg, int tid);

/* Total number of potential lock-order cycles reported since last reset. */
int lock_debug_cycle_count(void);

#endif /* ADAPTIVE_CNA_LOCK_DEBUG_H */
