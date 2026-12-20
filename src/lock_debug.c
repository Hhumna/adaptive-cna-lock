#include "lock_debug.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Global lock-order checker state protected by an internal pthread_mutex_t.
 * This mutex is only held during graph inspection (never across user critical
 * sections or while waiting for the underlying lock).
 */
static pthread_mutex_t g_dbg_mu = PTHREAD_MUTEX_INITIALIZER;
static int  g_next_id = 0;
static const char *g_lock_names[DEBUG_MAX_LOCKS];
static bool g_edge[DEBUG_MAX_LOCKS][DEBUG_MAX_LOCKS];

static int  g_held[MAX_THREADS][DEBUG_MAX_LOCKS];
static int  g_held_count[MAX_THREADS];
static _Atomic int g_cycle_count = 0;

void lock_debug_reset(void) {
    pthread_mutex_lock(&g_dbg_mu);
    g_next_id = 0;
    memset(g_lock_names, 0, sizeof(g_lock_names));
    memset(g_edge, 0, sizeof(g_edge));
    memset(g_held_count, 0, sizeof(g_held_count));
    /* memory_order_relaxed: guarded by g_dbg_mu and read after reset/join. */
    atomic_store_explicit(&g_cycle_count, 0, memory_order_relaxed);
    pthread_mutex_unlock(&g_dbg_mu);
}

int lock_debug_cycle_count(void) {
    /* memory_order_acquire: pairs with release increment when a cycle is logged. */
    return atomic_load_explicit(&g_cycle_count, memory_order_acquire);
}

/* DFS: is `target` reachable from `curr` in the existing lock-order graph? */
static bool find_path(int curr, int target, bool visited[DEBUG_MAX_LOCKS],
                      int path[DEBUG_MAX_LOCKS], int depth, int *out_len) {
    visited[curr] = true;
    path[depth] = curr;

    if (curr == target) {
        *out_len = depth + 1;
        return true;
    }

    for (int nxt = 0; nxt < g_next_id; nxt++) {
        if (g_edge[curr][nxt] && !visited[nxt]) {
            if (find_path(nxt, target, visited, path, depth + 1, out_len)) {
                return true;
            }
        }
    }
    return false;
}

/*
 * Check whether adding edges (held -> new_id) for all locks currently held by
 * `tid` introduces a cycle. Returns true if a cycle (or self-lock) is detected.
 */
static bool check_and_record_order(int tid, int new_id) {
    bool cycle_found = false;

    pthread_mutex_lock(&g_dbg_mu);
    int nheld = g_held_count[tid];
    for (int i = 0; i < nheld; i++) {
        int prev_id = g_held[tid][i];

        if (prev_id == new_id) {
            fprintf(stderr,
                    "[lock_debug] CYCLE DETECTED (tid=%d): self-deadlock on %s (#%d)\n",
                    tid, g_lock_names[new_id], new_id);
            cycle_found = true;
            break;
        }

        /* Would adding prev_id -> new_id close an existing path new_id ~> prev_id? */
        bool visited[DEBUG_MAX_LOCKS] = {false};
        int path[DEBUG_MAX_LOCKS];
        int path_len = 0;
        if (find_path(new_id, prev_id, visited, path, 0, &path_len)) {
            fprintf(stderr,
                    "[lock_debug] POTENTIAL DEADLOCK CYCLE DETECTED (tid=%d): ",
                    tid);
            for (int k = 0; k < path_len; k++) {
                fprintf(stderr, "%s -> ", g_lock_names[path[k]]);
            }
            fprintf(stderr, "%s\n", g_lock_names[new_id]);
            fflush(stderr);
            cycle_found = true;
            break;
        }

        g_edge[prev_id][new_id] = true;
    }

    if (cycle_found) {
        /* memory_order_release: publishes cycle count update to readers. */
        atomic_fetch_add_explicit(&g_cycle_count, 1, memory_order_release);
    }
    pthread_mutex_unlock(&g_dbg_mu);
    return cycle_found;
}

static void record_acquired(int tid, int id) {
    pthread_mutex_lock(&g_dbg_mu);
    if (g_held_count[tid] < DEBUG_MAX_LOCKS) {
        g_held[tid][g_held_count[tid]++] = id;
    }
    pthread_mutex_unlock(&g_dbg_mu);
}

static void record_released(int tid, int id) {
    pthread_mutex_lock(&g_dbg_mu);
    for (int i = g_held_count[tid] - 1; i >= 0; i--) {
        if (g_held[tid][i] == id) {
            for (int j = i; j < g_held_count[tid] - 1; j++) {
                g_held[tid][j] = g_held[tid][j + 1];
            }
            g_held_count[tid]--;
            break;
        }
    }
    pthread_mutex_unlock(&g_dbg_mu);
}

lock_debug_t *lock_debug_create(const lock_ops_t *ops, const char *name) {
    if (ops == NULL) {
        return NULL;
    }
    lock_debug_t *dbg = aligned_alloc(CACHE_LINE_SIZE, sizeof(*dbg));
    if (dbg == NULL) {
        return NULL;
    }

    pthread_mutex_lock(&g_dbg_mu);
    if (g_next_id >= DEBUG_MAX_LOCKS) {
        pthread_mutex_unlock(&g_dbg_mu);
        free(dbg);
        fprintf(stderr, "[lock_debug] exceeded DEBUG_MAX_LOCKS (%d)\n", DEBUG_MAX_LOCKS);
        return NULL;
    }
    int id = g_next_id++;
    g_lock_names[id] = (name != NULL) ? name : ops->name;
    pthread_mutex_unlock(&g_dbg_mu);

    dbg->ops = ops;
    dbg->inner = ops->create();
    if (dbg->inner == NULL) {
        free(dbg);
        return NULL;
    }
    dbg->name = g_lock_names[id];
    dbg->id = id;
    /* Non-atomic init before wrapper pointer is shared across threads. */
    atomic_init(&dbg->held_flag, 0);
    return dbg;
}

void lock_debug_destroy(lock_debug_t *dbg) {
    if (dbg == NULL) {
        return;
    }
    if (dbg->ops != NULL && dbg->inner != NULL) {
        dbg->ops->destroy(dbg->inner);
    }
    free(dbg);
}

int lock_debug_acquire(lock_debug_t *dbg, int tid) {
    if (check_and_record_order(tid, dbg->id)) {
        return LOCK_DBG_CYCLE;
    }

    for (;;) {
        int expected = 0;
        /*
         * memory_order_acquire: synchronizes-with the previous holder's release
         * store of `held_flag = 0` in lock_debug_release(), guaranteeing that
         * the underlying `ops->acquire()` call is never contended/blocked.
         */
        if (atomic_compare_exchange_weak_explicit(
                &dbg->held_flag, &expected, 1,
                memory_order_acquire, memory_order_relaxed)) {
            break;
        }
        cpu_relax();
    }

    dbg->ops->acquire(dbg->inner, tid);
    record_acquired(tid, dbg->id);
    return LOCK_DBG_OK;
}

int lock_debug_acquire_timeout(lock_debug_t *dbg, int tid,
                               uint64_t timeout_ns, bool check_order) {
    if (check_order && check_and_record_order(tid, dbg->id)) {
        return LOCK_DBG_CYCLE;
    }

    uint64_t deadline = now_ns() + timeout_ns;
    for (;;) {
        int expected = 0;
        /*
         * memory_order_acquire on success: pairs with release store of 0 in
         * lock_debug_release().
         * memory_order_relaxed on failure: retry loop only; no data accessed.
         */
        if (atomic_compare_exchange_weak_explicit(
                &dbg->held_flag, &expected, 1,
                memory_order_acquire, memory_order_relaxed)) {
            dbg->ops->acquire(dbg->inner, tid);
            record_acquired(tid, dbg->id);
            return LOCK_DBG_OK;
        }
        if (now_ns() >= deadline) {
            return LOCK_DBG_TIMEOUT;
        }
        cpu_relax();
    }
}

void lock_debug_release(lock_debug_t *dbg, int tid) {
    record_released(tid, dbg->id);
    dbg->ops->release(dbg->inner, tid);
    /*
     * memory_order_release: publishes both critical-section writes and the
     * underlying `ops->release()` completion before another thread observes
     * `held_flag == 0` with memory_order_acquire.
     */
    atomic_store_explicit(&dbg->held_flag, 0, memory_order_release);
}
