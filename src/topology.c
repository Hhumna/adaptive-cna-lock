#include "topology.h"

#include <errno.h>
#include <numa.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define DEFAULT_EMU_SOCKETS 2

static pthread_once_t g_topo_once = PTHREAD_ONCE_INIT;
static int  g_num_cpus    = 1;
static int  g_num_sockets = 1;
static int  g_real_nodes  = 0;
static bool g_emulated    = true;

static int parse_emu_sockets(int num_cpus) {
    const char *env = getenv("EMU_SOCKETS");
    int s = DEFAULT_EMU_SOCKETS;

    if (env != NULL && env[0] != '\0') {
        char *end = NULL;
        long val = strtol(env, &end, 10);
        if (end != env && *end == '\0' && val >= 1) {
            s = (int)val;
        } else {
            fprintf(stderr,
                    "[topology] invalid EMU_SOCKETS='%s', falling back to %d\n",
                    env, DEFAULT_EMU_SOCKETS);
        }
    }

    if (s > num_cpus) {
        s = num_cpus;
    }
    return s;
}

static void init_topology_impl(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    g_num_cpus = (n > 0) ? (int)n : 1;

    if (numa_available() >= 0) {
        g_real_nodes = numa_num_configured_nodes();
    } else {
        g_real_nodes = 0;
    }

    if (g_real_nodes > 1) {
        g_emulated = false;
        g_num_sockets = g_real_nodes;
        printf("[topology] REAL sockets: %d NUMA nodes across %d CPUs\n",
               g_num_sockets, g_num_cpus);
    } else {
        g_emulated = true;
        g_num_sockets = parse_emu_sockets(g_num_cpus);
        printf("[topology] EMULATED sockets: %d virtual sockets across %d CPUs (real NUMA nodes: %d)\n",
               g_num_sockets, g_num_cpus, g_real_nodes);
    }
    fflush(stdout);
}

void topology_init(void) {
    pthread_once(&g_topo_once, init_topology_impl);
}

int get_num_cpus(void) {
    topology_init();
    return g_num_cpus;
}

int get_num_sockets(void) {
    topology_init();
    return g_num_sockets;
}

bool topology_is_emulated(void) {
    topology_init();
    return g_emulated;
}

int pin_thread_to_cpu(int cpu) {
    topology_init();
    if (cpu < 0 || cpu >= g_num_cpus) {
        return EINVAL;
    }

    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(cpu, &cpuset);

    return pthread_setaffinity_np(pthread_self(), sizeof(cpuset), &cpuset);
}

int select_cpu_for_tid(int tid, bool balanced) {
    topology_init();
    if (tid < 0) {
        tid = 0;
    }
    if (!balanced || g_num_sockets <= 1) {
        return tid % g_num_cpus;
    }

    int target_sock = tid % g_num_sockets;
    int ordinal = tid / g_num_sockets;
    int count = 0;
    int match = -1;

    for (int cpu = 0; cpu < g_num_cpus; cpu++) {
        if (get_socket_of_cpu(cpu) == target_sock) {
            count++;
        }
    }
    if (count == 0) {
        return tid % g_num_cpus;
    }

    int wanted = ordinal % count;
    int idx = 0;
    for (int cpu = 0; cpu < g_num_cpus; cpu++) {
        if (get_socket_of_cpu(cpu) == target_sock) {
            if (idx == wanted) {
                match = cpu;
                break;
            }
            idx++;
        }
    }
    return (match >= 0) ? match : (tid % g_num_cpus);
}

int get_socket_of_cpu(int cpu) {
    topology_init();
    if (cpu < 0 || cpu >= g_num_cpus) {
        return -1;
    }

    if (!g_emulated) {
        int node = numa_node_of_cpu(cpu);
        return (node >= 0) ? node : 0;
    }

    /*
     * Balanced contiguous partitioning across g_num_sockets.
     * For 12 CPUs and EMU_SOCKETS=2: 0-5 -> socket 0, 6-11 -> socket 1.
     */
    return (cpu * g_num_sockets) / g_num_cpus;
}
