#include "lock.h"

#include <stddef.h>

/* TODO: Implement test-and-set (TAS) spinlock baseline. */

static void *spin_tas_create(void) { return NULL; }
static void spin_tas_acquire(void *lock, int tid) { (void)lock; (void)tid; }
static void spin_tas_release(void *lock, int tid) { (void)lock; (void)tid; }
static void spin_tas_destroy(void *lock) { (void)lock; }

const lock_ops_t spin_tas_ops = {
    .name    = "tas",
    .create  = spin_tas_create,
    .acquire = spin_tas_acquire,
    .release = spin_tas_release,
    .destroy = spin_tas_destroy,
};
