#include "lock.h"

#include <stddef.h>

/* TODO: Implement MCS queue lock baseline. */

static void *mcs_create(void) { return NULL; }
static void mcs_acquire(void *lock, int tid) { (void)lock; (void)tid; }
static void mcs_release(void *lock, int tid) { (void)lock; (void)tid; }
static void mcs_destroy(void *lock) { (void)lock; }

const lock_ops_t mcs_ops = {
    .name    = "mcs",
    .create  = mcs_create,
    .acquire = mcs_acquire,
    .release = mcs_release,
    .destroy = mcs_destroy,
};
