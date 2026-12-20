#include "lock.h"

#include <stddef.h>

/* TODO: Implement ticket spinlock baseline. */

static void *ticket_create(void) { return NULL; }
static void ticket_acquire(void *lock, int tid) { (void)lock; (void)tid; }
static void ticket_release(void *lock, int tid) { (void)lock; (void)tid; }
static void ticket_destroy(void *lock) { (void)lock; }

const lock_ops_t ticket_ops = {
    .name    = "ticket",
    .create  = ticket_create,
    .acquire = ticket_acquire,
    .release = ticket_release,
    .destroy = ticket_destroy,
};
