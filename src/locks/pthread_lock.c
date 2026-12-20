#include "lock.h"

#include <stddef.h>

/* TODO: Implement pthread_mutex baseline wrapper. */

static void *pthread_lock_create(void) { return NULL; }
static void pthread_lock_acquire(void *lock, int tid) { (void)lock; (void)tid; }
static void pthread_lock_release(void *lock, int tid) { (void)lock; (void)tid; }
static void pthread_lock_destroy(void *lock) { (void)lock; }

const lock_ops_t pthread_lock_ops = {
    .name    = "pthread",
    .create  = pthread_lock_create,
    .acquire = pthread_lock_acquire,
    .release = pthread_lock_release,
    .destroy = pthread_lock_destroy,
};
