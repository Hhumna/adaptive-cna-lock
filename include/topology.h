#ifndef ADAPTIVE_CNA_TOPOLOGY_H
#define ADAPTIVE_CNA_TOPOLOGY_H

#include <stdbool.h>

/*
 * Initialize topology detection (idempotent, thread-safe).
 * Prints once whether sockets are REAL (libnuma, >1 node) or EMULATED
 * (controlled by EMU_SOCKETS env var, default 2).
 */
void topology_init(void);

/* Total number of online CPUs detected on this machine. */
int get_num_cpus(void);

/* Number of logical sockets (real NUMA nodes or EMU_SOCKETS). */
int get_num_sockets(void);

/* True if sockets are emulated, false if backed by real multi-node NUMA. */
bool topology_is_emulated(void);

/*
 * Pin the calling thread to a specific logical CPU using pthread_setaffinity_np.
 * Returns 0 on success, or a non-zero error code (EINVAL / pthread error).
 */
int pin_thread_to_cpu(int cpu);

/*
 * Map logical thread ID `tid` to a CPU ID under policy:
 *   balanced == false ("linear")   : tid % get_num_cpus()
 *   balanced == true  ("balanced") : target socket = tid % get_num_sockets(),
 *                                    round-robin across CPUs on that socket.
 */
int select_cpu_for_tid(int tid, bool balanced);

/*
 * Map a logical CPU ID to its socket / NUMA node ID in [0, get_num_sockets()).
 * Returns -1 if cpu is out of range.
 */
int get_socket_of_cpu(int cpu);

#endif /* ADAPTIVE_CNA_TOPOLOGY_H */
