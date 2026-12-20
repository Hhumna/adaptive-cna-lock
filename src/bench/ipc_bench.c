#include "bench_internal.h"
#include "ipc_locks.h"
#include "topology.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SHARED_LINES 4

enum {
    PHASE_WARMUP  = 0,
    PHASE_MEASURE = 1,
    PHASE_STOP    = 2,
};

typedef struct {
    CACHE_ALIGNED uint64_t val;
} shared_line_t;

typedef struct {
    CACHE_ALIGNED uint64_t ops;
    uint64_t wait_sum_ns;
    uint64_t wait_max_ns;
    bench_hist_t hist;
} proc_stats_t;

_Static_assert(sizeof(proc_stats_t) % CACHE_LINE_SIZE == 0,
               "proc_stats_t must be a multiple of CACHE_LINE_SIZE");

/* Entire benchmark state lives inside one POSIX shared-memory segment. */
typedef struct {
    CACHE_ALIGNED pthread_barrier_t barrier;
    CACHE_ALIGNED _Atomic int phase;
    CACHE_ALIGNED shm_lock_t lock;
    CACHE_ALIGNED shared_line_t shared[SHARED_LINES];
    CACHE_ALIGNED uint64_t verify_counter;
    CACHE_ALIGNED proc_stats_t stats[MAX_THREADS];
} shm_region_t;

typedef struct {
    const char *lock_name;
    const char *pin_policy;
    bool        pin_balanced;
    int         lock_kind;
    int         procs;
    uint64_t    cs_ns;
    uint64_t    ncs_ns;
    double      duration_s;
    double      warmup_s;
    int         runs;
    uint64_t    verify_iters;
    const char *csv_path;
} ipc_cfg_t;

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

static shm_region_t *create_shm_region(char *shm_name, size_t name_sz) {
    snprintf(shm_name, name_sz, "/adaptive_cna_ipc_%ld_%llu",
             (long)getpid(), (unsigned long long)now_ns());

    int fd = shm_open(shm_name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) {
        perror("shm_open");
        return NULL;
    }

    size_t sz = sizeof(shm_region_t);
    if (ftruncate(fd, (off_t)sz) != 0) {
        perror("ftruncate");
        close(fd);
        shm_unlink(shm_name);
        return NULL;
    }

    void *addr = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (addr == MAP_FAILED) {
        perror("mmap");
        shm_unlink(shm_name);
        return NULL;
    }

    /* Unlink immediately: mapped pages remain shared across fork() and auto-free on exit. */
    shm_unlink(shm_name);
    memset(addr, 0, sz);
    return (shm_region_t *)addr;
}

static void init_pshared_barrier(pthread_barrier_t *b, unsigned count) {
    pthread_barrierattr_t attr;
    pthread_barrierattr_init(&attr);
    pthread_barrierattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
    if (pthread_barrier_init(b, &attr, count) != 0) {
        fprintf(stderr, "ipc: pthread_barrier_init failed\n");
        abort();
    }
    pthread_barrierattr_destroy(&attr);
}

static void child_verify_main(shm_region_t *shm, int tid, bool pin_balanced, uint64_t iters) {
    pin_thread_to_cpu(select_cpu_for_tid(tid, pin_balanced));

    pthread_barrier_wait(&shm->barrier);

    for (uint64_t i = 0; i < iters; i++) {
        shm_lock_acquire(&shm->lock, tid);
        shm->verify_counter += 1; /* Non-atomic increment protected solely by shm lock. */
        shm_lock_release(&shm->lock, tid);
    }
    _exit(0);
}

static void child_bench_main(shm_region_t *shm, int tid, bool pin_balanced,
                             uint64_t cs_ns, uint64_t ncs_ns) {
    pin_thread_to_cpu(select_cpu_for_tid(tid, pin_balanced));

    proc_stats_t *st = &shm->stats[tid];
    pthread_barrier_wait(&shm->barrier);

    for (;;) {
        /* memory_order_acquire: pairs with parent's release store to `phase`. */
        int phase = atomic_load_explicit(&shm->phase, memory_order_acquire);
        if (phase == PHASE_STOP) {
            break;
        }

        uint64_t t0 = now_ns();
        shm_lock_acquire(&shm->lock, tid);
        uint64_t wait_ns = now_ns() - t0;

        for (int k = 0; k < SHARED_LINES; k++) {
            shm->shared[k].val += 1;
        }
        __asm__ __volatile__("" ::: "memory");
        busy_wait_ns(cs_ns);

        shm_lock_release(&shm->lock, tid);

        if (phase == PHASE_MEASURE) {
            hist_record(&st->hist, wait_ns);
            st->ops++;
            st->wait_sum_ns += wait_ns;
            if (wait_ns > st->wait_max_ns) {
                st->wait_max_ns = wait_ns;
            }
        }

        if (ncs_ns > 0) {
            busy_wait_ns(ncs_ns);
        }
    }
    _exit(0);
}

static void write_csv_row(const ipc_cfg_t *cfg,
                          int run_idx,
                          uint64_t total_ops,
                          double throughput,
                          double avg_wait_ns,
                          uint64_t p50_ns,
                          uint64_t p99_ns,
                          uint64_t p999_ns,
                          uint64_t max_wait_ns,
                          double jains,
                          const uint64_t *per_proc_ops) {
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
        perror("fopen csv");
        return;
    }

    if (need_header) {
        fprintf(fp,
                "mode,lock,pin,threads,cs_ns,ncs_ns,duration_s,warmup_s,run,"
                "sockets,emulated,total_ops,throughput_ops_s,"
                "avg_wait_ns,p50_wait_ns,p99_wait_ns,p999_wait_ns,"
                "max_wait_ns,jains_fairness,per_thread_ops\n");
    }

    fprintf(fp,
            "process,%s,%s,%d,%llu,%llu,%.3f,%.3f,%d,%d,%d,%llu,%.2f,%.2f,%llu,%llu,%llu,%llu,%.6f,",
            cfg->lock_name,
            cfg->pin_policy,
            cfg->procs,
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

    for (int i = 0; i < cfg->procs; i++) {
        fprintf(fp, "%s%llu", (i == 0) ? "" : ";",
                (unsigned long long)per_proc_ops[i]);
    }
    fprintf(fp, "\n");
    fclose(fp);
}

static int run_verify(const ipc_cfg_t *cfg) {
    char shm_name[128];
    shm_region_t *shm = create_shm_region(shm_name, sizeof(shm_name));
    if (shm == NULL) {
        return -1;
    }

    init_pshared_barrier(&shm->barrier, (unsigned)cfg->procs);
    shm_lock_init(&shm->lock, cfg->lock_kind);
    shm->verify_counter = 0;

    pid_t pids[MAX_THREADS];
    uint64_t t0 = now_ns();

    for (int i = 0; i < cfg->procs; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            return -1;
        }
        if (pid == 0) {
            child_verify_main(shm, i, cfg->pin_balanced, cfg->verify_iters);
        }
        pids[i] = pid;
    }

    for (int i = 0; i < cfg->procs; i++) {
        int status = 0;
        waitpid(pids[i], &status, 0);
    }
    uint64_t t1 = now_ns();

    uint64_t expected = (uint64_t)cfg->procs * cfg->verify_iters;
    uint64_t actual = shm->verify_counter;
    bool ok = (actual == expected);

    printf("[ipc_verify] lock=%-12s P=%2d M=%llu expected=%llu actual=%llu time=%.3f ms -> %s\n",
           cfg->lock_name, cfg->procs,
           (unsigned long long)cfg->verify_iters,
           (unsigned long long)expected,
           (unsigned long long)actual,
           (double)(t1 - t0) / 1e6,
           ok ? "PASS" : "FAIL");

    shm_lock_destroy(&shm->lock);
    pthread_barrier_destroy(&shm->barrier);
    munmap(shm, sizeof(*shm));
    return ok ? 0 : -1;
}

static int run_once(const ipc_cfg_t *cfg, int run_idx) {
    char shm_name[128];
    shm_region_t *shm = create_shm_region(shm_name, sizeof(shm_name));
    if (shm == NULL) {
        return -1;
    }

    init_pshared_barrier(&shm->barrier, (unsigned)(cfg->procs + 1));
    atomic_init(&shm->phase, PHASE_WARMUP);
    shm_lock_init(&shm->lock, cfg->lock_kind);

    pid_t pids[MAX_THREADS];

    for (int i = 0; i < cfg->procs; i++) {
        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            atomic_store_explicit(&shm->phase, PHASE_STOP, memory_order_release);
            for (int j = 0; j < i; j++) {
                waitpid(pids[j], NULL, 0);
            }
            shm_lock_destroy(&shm->lock);
            pthread_barrier_destroy(&shm->barrier);
            munmap(shm, sizeof(*shm));
            return -1;
        }
        if (pid == 0) {
            child_bench_main(shm, i, cfg->pin_balanced, cfg->cs_ns, cfg->ncs_ns);
        }
        pids[i] = pid;
    }

    pthread_barrier_wait(&shm->barrier);
    sleep_seconds(cfg->warmup_s);

    /* memory_order_release: publishes PHASE_MEASURE to all forked workers. */
    uint64_t t_start = now_ns();
    atomic_store_explicit(&shm->phase, PHASE_MEASURE, memory_order_release);

    sleep_seconds(cfg->duration_s);

    /* memory_order_release: publishes PHASE_STOP so workers exit cleanly. */
    atomic_store_explicit(&shm->phase, PHASE_STOP, memory_order_release);
    uint64_t t_end = now_ns();

    for (int i = 0; i < cfg->procs; i++) {
        int status = 0;
        waitpid(pids[i], &status, 0);
    }

    double elapsed_s = (double)(t_end - t_start) / 1e9;
    if (elapsed_s <= 0.0) {
        elapsed_s = cfg->duration_s;
    }

    bench_hist_t merged;
    hist_reset(&merged);

    uint64_t per_proc_ops[MAX_THREADS] = {0};
    uint64_t total_ops = 0;
    uint64_t total_wait_ns = 0;
    uint64_t max_wait_ns = 0;

    for (int i = 0; i < cfg->procs; i++) {
        per_proc_ops[i] = shm->stats[i].ops;
        total_ops += shm->stats[i].ops;
        total_wait_ns += shm->stats[i].wait_sum_ns;
        if (shm->stats[i].wait_max_ns > max_wait_ns) {
            max_wait_ns = shm->stats[i].wait_max_ns;
        }
        hist_merge(&merged, &shm->stats[i].hist);
    }

    double throughput = (double)total_ops / elapsed_s;
    double avg_wait_ns = (total_ops > 0) ? (double)total_wait_ns / (double)total_ops : 0.0;
    uint64_t p50_ns = hist_percentile(&merged, 50.0);
    uint64_t p99_ns = hist_percentile(&merged, 99.0);
    uint64_t p999_ns = hist_percentile(&merged, 99.9);
    double jains = stats_jains_fairness(per_proc_ops, cfg->procs);

    printf("[ipc_bench] lock=%-12s run=%d/%d P=%2d cs=%lluns ncs=%lluns dur=%.3fs | "
           "thr=%.0f ops/s | avg=%.0fns p50=%lluns p99=%lluns p99.9=%lluns max=%lluns | JFI=%.4f\n",
           cfg->lock_name, run_idx, cfg->runs, cfg->procs,
           (unsigned long long)cfg->cs_ns,
           (unsigned long long)cfg->ncs_ns,
           elapsed_s, throughput, avg_wait_ns,
           (unsigned long long)p50_ns,
           (unsigned long long)p99_ns,
           (unsigned long long)p999_ns,
           (unsigned long long)max_wait_ns,
           jains);
    fflush(stdout);

    write_csv_row(cfg, run_idx, total_ops, throughput, avg_wait_ns,
                  p50_ns, p99_ns, p999_ns, max_wait_ns, jains, per_proc_ops);

    shm_lock_destroy(&shm->lock);
    pthread_barrier_destroy(&shm->barrier);
    munmap(shm, sizeof(*shm));
    return 0;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s --lock <name> --procs P [--verify M] [--pin linear|balanced] "
            "[--cs ns] [--ncs ns] [--duration s] [--warmup s] [--runs R] [--csv out.csv]\n",
            prog);
}

int main(int argc, char **argv) {
    ipc_cfg_t cfg = {
        .lock_name    = NULL,
        .pin_policy   = "linear",
        .pin_balanced = false,
        .lock_kind    = -1,
        .procs        = 4,
        .cs_ns        = 500,
        .ncs_ns       = 100,
        .duration_s   = 0.3,
        .warmup_s     = 0.1,
        .runs         = 3,
        .verify_iters = 0,
        .csv_path     = NULL,
    };

    static const struct option long_opts[] = {
        {"lock",     required_argument, NULL, 'l'},
        {"procs",    required_argument, NULL, 'p'},
        {"threads",  required_argument, NULL, 'p'},
        {"cs",       required_argument, NULL, 'c'},
        {"ncs",      required_argument, NULL, 'n'},
        {"duration", required_argument, NULL, 'd'},
        {"warmup",   required_argument, NULL, 'w'},
        {"runs",     required_argument, NULL, 'r'},
        {"pin",      required_argument, NULL, 'P'},
        {"verify",   required_argument, NULL, 'v'},
        {"csv",      required_argument, NULL, 'o'},
        {"help",     no_argument,       NULL, 'h'},
        {NULL, 0, NULL, 0},
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "l:p:c:n:d:w:r:P:v:o:h", long_opts, NULL)) != -1) {
        switch (opt) {
            case 'l': cfg.lock_name = optarg; break;
            case 'p': cfg.procs = atoi(optarg); break;
            case 'c': cfg.cs_ns = strtoull(optarg, NULL, 10); break;
            case 'n': cfg.ncs_ns = strtoull(optarg, NULL, 10); break;
            case 'd': cfg.duration_s = strtod(optarg, NULL); break;
            case 'w': cfg.warmup_s = strtod(optarg, NULL); break;
            case 'r': cfg.runs = atoi(optarg); break;
            case 'P':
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
            case 'v': cfg.verify_iters = strtoull(optarg, NULL, 10); break;
            case 'o': cfg.csv_path = optarg; break;
            case 'h':
            default:
                print_usage(argv[0]);
                return (opt == 'h') ? 0 : 1;
        }
    }

    cfg.lock_kind = ipc_lock_kind(cfg.lock_name);
    if (cfg.lock_kind < 0) {
        fprintf(stderr, "error: invalid --lock '%s'\n", cfg.lock_name ? cfg.lock_name : "");
        print_usage(argv[0]);
        return 1;
    }
    if (cfg.procs < 1 || cfg.procs > MAX_THREADS) {
        fprintf(stderr, "error: --procs must be in [1, %d]\n", MAX_THREADS);
        return 1;
    }

    topology_init();

    if (cfg.verify_iters > 0) {
        return run_verify(&cfg) == 0 ? 0 : 1;
    }

    for (int r = 1; r <= cfg.runs; r++) {
        if (run_once(&cfg, r) != 0) {
            return 1;
        }
    }
    return 0;
}
