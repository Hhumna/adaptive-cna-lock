#include "lock.h"

#include <stddef.h>

/* TODO: Implement AdaptiveCNA lock with contention metrics and FIFO fallback. */

static void *adaptive_cna_create(void) { return NULL; }
static void adaptive_cna_acquire(void *lock, int tid) { (void)lock; (void)tid; }
static void adaptive_cna_release(void *lock, int tid) { (void)lock; (void)tid; }
static void adaptive_cna_destroy(void *lock) { (void)lock; }

const lock_ops_t adaptive_cna_ops = {
    .name    = "adaptive_cna",
    .create  = adaptive_cna_create,
    .acquire = adaptive_cna_acquire,
    .release = adaptive_cna_release,
    .destroy = adaptive_cna_destroy,
};
