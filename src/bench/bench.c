#include "bench_internal.h"
#include "lock.h"
#include "topology.h"
#include "util.h"

#include <errno.h>
#include <getopt.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SHARED_LINES 4

enum {
    PHASE_WARMUP  = 0,
    PHASE_MEASURE = 1,
    PHASE_STOP    = 2,
};

typedef struct {
    CACHE_ALIGNED uint64_t val;
} shared_line_t;

_Static_assert(sizeof(shared_line_t) % CACHE_LINE_SIZE == 0,
               "shared_line_t must fill a cache line");

/* Per-thread stats padded to a cache-line boundary to avoid false sharing. */
typedef struct {
    CACHE_ALIGNED uint64_t ops;
    uint64_t wait_sum_ns;
    uint64_t wait_max_ns;
    bench_hist_t hist;
} thread_stats_t;

_Static_assert(sizeof(thread_stats_t) % CACHE_LINE_SIZE == 0,
               "thread_stats_t must be a multiple of CACHE_LINE_SIZE");

typedef struct {
    const char *lock_name;
    const char *pin_policy;
    bool        pin_balanced;
    int         threads;
    uint64_t    cs_ns;
    uint64_t    ncs_ns;
    double      duration_s;
    double      warmup_s;
    int         runs;
    const char *csv_path;
} bench_cfg_t;

typedef struct {
    const lock_ops_t  *ops;
    void              *lock;
    pthread_barrier_t *barrier;
    _Atomic int       *phase;
    shared_line_t     *shared;
    thread_stats_t    *stats;
    uint64_t           cs_ns;
    uint64_t           ncs_ns;
    bool               pin_balanced;
} run_ctx_t;

typedef struct {
    run_ctx_t *ctx;
    int        tid;
} worker_arg_t;

static void busy_wait_ns(uint64_t ns) {
    if (ns == 0) {
        return;
    }
    uint64_t deadline = now_ns() + ns;
    while (now_ns() < deadline) {
        cpu_relax();
    }
}

static void sleep_seconds(double sec) {
    if (sec <= 0.0) {
        return;
    }
    struct timespec ts;
    ts.tv_sec = (time_t)sec;
    ts.tv_nsec = (long)((sec - (double)ts.tv_sec) * 1e9);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
    }
}

static void *worker_main(void *arg) {
    worker_arg_t *wa = (worker_arg_t *)arg;
    run_ctx_t *ctx = wa->ctx;
    int tid = wa->tid;
    thread_stats_t *st = &ctx->stats[tid];

    int cpu = select_cpu_for_tid(tid, ctx->pin_balanced);
    int rc = pin_thread_to_cpu(cpu);
    if (rc != 0) {
        fprintf(stderr, "warn: pin_thread_to_cpu(%d) failed: %d\n", cpu, rc);
    }

    /* Synchronize thread startup before entering warmup. */
    pthread_barrier_wait(ctx->barrier);

    for (;;) {
        /*
         * memory_order_acquire: pairs with the main thread's release store
         * when transitioning PHASE_WARMUP -> PHASE_MEASURE -> PHASE_STOP.
         * (Cheap plain load on x86-64; ensures phase changes are observed cleanly.)
         */
        int phase = atomic_load_explicit(ctx->phase, memory_order_acquire);
        if (phase == PHASE_STOP) {
            break;
        }

        uint64_t t0 = now_ns();
        ctx->ops->acquire(ctx->lock, tid);
        uint64_t wait_ns = now_ns() - t0;

        /* Critical section: a few shared cache-line writes + busy loop. */
        for (int k = 0; k < SHARED_LINES; k++) {
            ctx->shared[k].val += 1;
        }
        /* Prevent the compiler from hoisting/eliminating shared writes when cs=0. */
        __asm__ __volatile__("" ::: "memory");
        busy_wait_ns(ctx->cs_ns);

        ctx->ops->release(ctx->lock, tid);

        /* Record metrics outside the critical section so hold time stays pure. */
        if (phase == PHASE_MEASURE) {
            hist_record(&st->hist, wait_ns);
            st->ops++;
            st->wait_sum_ns += wait_ns;
            if (wait_ns > st->wait_max_ns) {
                st->wait_max_ns = wait_ns;
            }
        }

        if (ctx->ncs_ns > 0) {
            busy_wait_ns(ctx->ncs_ns);
        }
    }

    return NULL;
}

static void write_csv_row(const bench_cfg_t *cfg,
                          int run_idx,
                          uint64_t total_ops,
                          double throughput,
                          double avg_wait_ns,
                          uint64_t p50_ns,
                          uint64_t p99_ns,
                          uint64_t p999_ns,
                          uint64_t max_wait_ns,
                          double jains,
                          const uint64_t *per_thread_ops) {
    if (cfg->csv_path == NULL || cfg->csv_path[0] == '\0') {
        return;
    }

    bool need_header = true;
    FILE *probe = fopen(cfg->csv_path, "r");
    if (probe != NULL) {
        fseek(probe, 0, SEEK_END);
        if (ftell(probe) > 0) {
            need_header = false;
        }
        fclose(probe);
    }

    FILE *fp = fopen(cfg->csv_path, "a");
    if (fp == NULL) {
        fprintf(stderr, "error: cannot open csv '%s': %s\n",
                cfg->csv_path, strerror(errno));
        return;
    }

    if (need_header) {
        fprintf(fp,
                "lock,pin,threads,cs_ns,ncs_ns,duration_s,warmup_s,run,"
                "sockets,emulated,total_ops,throughput_ops_s,"
                "avg_wait_ns,p50_wait_ns,p99_wait_ns,p999_wait_ns,"
                "max_wait_ns,jains_fairness,per_thread_ops\n");
    }

    fprintf(fp,
            "%s,%s,%d,%llu,%llu,%.3f,%.3f,%d,%d,%d,%llu,%.2f,%.2f,%llu,%llu,%llu,%llu,%.6f,",
            cfg->lock_name,
            cfg->pin_policy,
            cfg->threads,
            (unsigned long long)cfg->cs_ns,
            (unsigned long long)cfg->ncs_ns,
            cfg->duration_s,
            cfg->warmup_s,
            run_idx,
            get_num_sockets(),
            topology_is_emulated() ? 1 : 0,
            (unsigned long long)total_ops,
            throughput,
            avg_wait_ns,
            (unsigned long long)p50_ns,
            (unsigned long long)p99_ns,
            (unsigned long long)p999_ns,
            (unsigned long long)max_wait_ns,
            jains);

    for (int i = 0; i < cfg->threads; i++) {
        fprintf(fp, "%s%llu", (i == 0) ? "" : ";",
                (unsigned long long)per_thread_ops[i]);
    }
    fprintf(fp, "\n");
    fclose(fp);
}

static int run_once(const bench_cfg_t *cfg, const lock_ops_t *ops, int run_idx) {
    void *lock = ops->create();
    if (lock == NULL) {
        fprintf(stderr, "error: lock '%s' returned NULL (not implemented yet?)\n",
                cfg->lock_name);
        return -1;
    }

    shared_line_t *shared = aligned_alloc(CACHE_LINE_SIZE,
                                          SHARED_LINES * sizeof(shared_line_t));
    thread_stats_t *stats = aligned_alloc(CACHE_LINE_SIZE,
                                          (size_t)cfg->threads * sizeof(thread_stats_t));
    if (shared == NULL || stats == NULL) {
        fprintf(stderr, "error: out of memory\n");
        free(shared);
        free(stats);
        ops->destroy(lock);
        return -1;
    }
    memset(shared, 0, SHARED_LINES * sizeof(shared_line_t));
    memset(stats, 0, (size_t)cfg->threads * sizeof(thread_stats_t));

    pthread_barrier_t barrier;
    pthread_barrier_init(&barrier, NULL, (unsigned)(cfg->threads + 1));

    _Atomic int phase;
    /* Non-atomic init before worker threads are spawned. */
    atomic_init(&phase, PHASE_WARMUP);

    run_ctx_t ctx = {
        .ops     = ops,
        .lock    = lock,
        .barrier = &barrier,
        .phase   = &phase,
        .shared  = shared,
        .stats   = stats,
        .cs_ns        = cfg->cs_ns,
        .ncs_ns       = cfg->ncs_ns,
        .pin_balanced = cfg->pin_balanced,
    };

    pthread_t threads[MAX_THREADS];
    worker_arg_t args[MAX_THREADS];

    for (int i = 0; i < cfg->threads; i++) {
        args[i].ctx = &ctx;
        args[i].tid = i;
        int rc = pthread_create(&threads[i], NULL, worker_main, &args[i]);
        if (rc != 0) {
            fprintf(stderr, "error: pthread_create(%d) failed: %d\n", i, rc);
            atomic_store_explicit(&phase, PHASE_STOP, memory_order_release);
            for (int j = 0; j < i; j++) {
                pthread_join(threads[j], NULL);
            }
            pthread_barrier_destroy(&barrier);
            free(shared);
            free(stats);
            ops->destroy(lock);
            return -1;
        }
    }

    /* Release all workers together for warmup. */
    pthread_barrier_wait(&barrier);
    sleep_seconds(cfg->warmup_s);

    /*
     * memory_order_release: publishes transition to PHASE_MEASURE to all
     * workers polling `phase` with memory_order_acquire.
     */
    uint64_t t_start = now_ns();
    atomic_store_explicit(&phase, PHASE_MEASURE, memory_order_release);

    sleep_seconds(cfg->duration_s);

    /*
     * memory_order_release: publishes transition to PHASE_STOP so workers
     * exit the loop cleanly.
     */
    atomic_store_explicit(&phase, PHASE_STOP, memory_order_release);
    uint64_t t_end = now_ns();

    for (int i = 0; i < cfg->threads; i++) {
        pthread_join(threads[i], NULL);
    }

    double elapsed_s = (double)(t_end - t_start) / 1e9;
    if (elapsed_s <= 0.0) {
        elapsed_s = cfg->duration_s;
    }

    bench_hist_t merged;
    hist_reset(&merged);

    uint64_t per_thread_ops[MAX_THREADS] = {0};
    uint64_t total_ops = 0;
    uint64_t total_wait_ns = 0;
    uint64_t max_wait_ns = 0;

    for (int i = 0; i < cfg->threads; i++) {
        per_thread_ops[i] = stats[i].ops;
        total_ops += stats[i].ops;
        total_wait_ns += stats[i].wait_sum_ns;
        if (stats[i].wait_max_ns > max_wait_ns) {
            max_wait_ns = stats[i].wait_max_ns;
        }
        hist_merge(&merged, &stats[i].hist);
    }

    double throughput = (double)total_ops / elapsed_s;
    double avg_wait_ns = (total_ops > 0) ? (double)total_wait_ns / (double)total_ops : 0.0;
    uint64_t p50_ns = hist_percentile(&merged, 50.0);
    uint64_t p99_ns = hist_percentile(&merged, 99.0);
    uint64_t p999_ns = hist_percentile(&merged, 99.9);
    double jains = stats_jains_fairness(per_thread_ops, cfg->threads);

    printf("[bench] lock=%-12s run=%d/%d N=%2d cs=%lluns ncs=%lluns dur=%.3fs | "
           "thr=%.0f ops/s | avg=%.0fns p50=%lluns p99=%lluns p99.9=%lluns max=%lluns | "
           "JFI=%.4f | ops=[",
           cfg->lock_name, run_idx, cfg->runs, cfg->threads,
           (unsigned long long)cfg->cs_ns,
           (unsigned long long)cfg->ncs_ns,
           elapsed_s, throughput, avg_wait_ns,
           (unsigned long long)p50_ns,
           (unsigned long long)p99_ns,
           (unsigned long long)p999_ns,
           (unsigned long long)max_wait_ns,
           jains);
    for (int i = 0; i < cfg->threads; i++) {
        printf("%s%llu", (i == 0) ? "" : ",",
               (unsigned long long)per_thread_ops[i]);
    }
    printf("]\n");
    fflush(stdout);

    write_csv_row(cfg, run_idx, total_ops, throughput, avg_wait_ns,
                  p50_ns, p99_ns, p999_ns, max_wait_ns, jains, per_thread_ops);

    pthread_barrier_destroy(&barrier);
    free(shared);
    free(stats);
    ops->destroy(lock);
    return 0;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s --lock <name> --threads N --cs <ns> --ncs <ns> "
            "--duration <sec> --runs R [--warmup <sec>] [--pin linear|balanced] [--csv out.csv]\n"
            "Locks: pthread, tas, ticket, mcs, cna, adaptive_cna\n",
            prog);
}

int main(int argc, char **argv) {
    bench_cfg_t cfg = {
        .lock_name    = NULL,
        .pin_policy   = "linear",
        .pin_balanced = false,
        .threads      = 4,
        .cs_ns        = 100,
        .ncs_ns       = 100,
        .duration_s   = 2.0,
        .warmup_s     = 0.5,
        .runs         = 1,
        .csv_path     = NULL,
    };

    static const struct option long_opts[] = {
        {"lock",     required_argument, NULL, 'l'},
        {"threads",  required_argument, NULL, 't'},
        {"cs",       required_argument, NULL, 'c'},
        {"ncs",      required_argument, NULL, 'n'},
        {"duration", required_argument, NULL, 'd'},
        {"warmup",   required_argument, NULL, 'w'},
        {"runs",     required_argument, NULL, 'r'},
        {"pin",      required_argument, NULL, 'p'},
        {"csv",      required_argument, NULL, 'o'},
        {"help",     no_argument,       NULL, 'h'},
        {NULL, 0, NULL, 0},
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "l:t:c:n:d:w:r:p:o:h", long_opts, NULL)) != -1) {
        switch (opt) {
            case 'l': cfg.lock_name = optarg; break;
            case 't': cfg.threads = atoi(optarg); break;
            case 'c': cfg.cs_ns = strtoull(optarg, NULL, 10); break;
            case 'n': cfg.ncs_ns = strtoull(optarg, NULL, 10); break;
            case 'd': cfg.duration_s = strtod(optarg, NULL); break;
            case 'w': cfg.warmup_s = strtod(optarg, NULL); break;
            case 'r': cfg.runs = atoi(optarg); break;
            case 'p':
                if (strcmp(optarg, "linear") == 0) {
                    cfg.pin_policy = "linear";
                    cfg.pin_balanced = false;
                } else if (strcmp(optarg, "balanced") == 0) {
                    cfg.pin_policy = "balanced";
                    cfg.pin_balanced = true;
                } else {
                    fprintf(stderr, "error: --pin must be 'linear' or 'balanced'\n");
                    return 1;
                }
                break;
            case 'o': cfg.csv_path = optarg; break;
            case 'h':
            default:
                print_usage(argv[0]);
                return (opt == 'h') ? 0 : 1;
        }
    }

    if (cfg.lock_name == NULL) {
        fprintf(stderr, "error: --lock is required\n");
        print_usage(argv[0]);
        return 1;
    }
    if (cfg.threads < 1 || cfg.threads > MAX_THREADS) {
        fprintf(stderr, "error: --threads must be in [1, %d]\n", MAX_THREADS);
        return 1;
    }
    if (cfg.duration_s <= 0.0 || cfg.warmup_s < 0.0 || cfg.runs < 1) {
        fprintf(stderr, "error: require --duration > 0, --warmup >= 0, --runs >= 1\n");
        return 1;
    }

    const lock_ops_t *ops = lock_by_name(cfg.lock_name);
    if (ops == NULL) {
        fprintf(stderr, "error: unknown lock '%s'\n", cfg.lock_name);
        print_usage(argv[0]);
        return 1;
    }

    topology_init();

    for (int r = 1; r <= cfg.runs; r++) {
        if (run_once(&cfg, ops, r) != 0) {
            return 1;
        }
    }
    return 0;
}
