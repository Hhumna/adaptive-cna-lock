#include "lock.h"

#include <stddef.h>

/* TODO: Implement CNA lock (Dice & Kogan, EuroSys 2019). */

static void *cna_create(void) { return NULL; }
static void cna_acquire(void *lock, int tid) { (void)lock; (void)tid; }
static void cna_release(void *lock, int tid) { (void)lock; (void)tid; }
static void cna_destroy(void *lock) { (void)lock; }

const lock_ops_t cna_ops = {
    .name    = "cna",
    .create  = cna_create,
    .acquire = cna_acquire,
    .release = cna_release,
    .destroy = cna_destroy,
};
