#include "lock.h"
#include "util.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    CACHE_ALIGNED pthread_mutex_t mu;
} pthread_lock_t;

_Static_assert(sizeof(pthread_lock_t) % CACHE_LINE_SIZE == 0,
               "pthread_lock_t must be a multiple of CACHE_LINE_SIZE");

static void *pthread_lock_create(void) {
    pthread_lock_t *l = aligned_alloc(CACHE_LINE_SIZE, sizeof(*l));
    if (l == NULL) {
        return NULL;
    }
    int rc = pthread_mutex_init(&l->mu, NULL);
    if (rc != 0) {
        fprintf(stderr, "pthread_mutex_init failed: %d\n", rc);
        free(l);
        return NULL;
    }
    return l;
}

static void pthread_lock_acquire(void *lock, int tid) {
    (void)tid;
    pthread_lock_t *l = (pthread_lock_t *)lock;
    int rc = pthread_mutex_lock(&l->mu);
    if (rc != 0) {
        fprintf(stderr, "pthread_mutex_lock failed: %d\n", rc);
        abort();
    }
}

static void pthread_lock_release(void *lock, int tid) {
    (void)tid;
    pthread_lock_t *l = (pthread_lock_t *)lock;
    int rc = pthread_mutex_unlock(&l->mu);
    if (rc != 0) {
        fprintf(stderr, "pthread_mutex_unlock failed: %d\n", rc);
        abort();
    }
}

static void pthread_lock_destroy(void *lock) {
    pthread_lock_t *l = (pthread_lock_t *)lock;
    if (l == NULL) {
        return;
    }
    pthread_mutex_destroy(&l->mu);
    free(l);
}

const lock_ops_t pthread_lock_ops = {
    .name    = "pthread",
    .create  = pthread_lock_create,
    .acquire = pthread_lock_acquire,
    .release = pthread_lock_release,
    .destroy = pthread_lock_destroy,
};
