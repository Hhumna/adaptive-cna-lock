#include "topology.h"

#include <assert.h>
#include <sched.h>
#include <stdio.h>

int main(void) {
    topology_init();

    int ncpus = get_num_cpus();
    int nsockets = get_num_sockets();

    printf("Mode: %s | CPUs: %d | Sockets: %d\n",
           topology_is_emulated() ? "EMULATED" : "REAL",
           ncpus, nsockets);

    for (int cpu = 0; cpu < ncpus; cpu++) {
        int sock = get_socket_of_cpu(cpu);
        assert(sock >= 0 && sock < nsockets);
        printf("  cpu %2d -> socket %d\n", cpu, sock);
    }

    /* Out-of-range check */
    assert(get_socket_of_cpu(-1) == -1);
    assert(get_socket_of_cpu(ncpus) == -1);

    /* Verify thread pinning works on first and last CPU */
    int targets[2] = {0, ncpus - 1};
    for (int i = 0; i < 2; i++) {
        int target = targets[i];
        int rc = pin_thread_to_cpu(target);
        assert(rc == 0);
        int running_on = sched_getcpu();
        assert(running_on == target);
        printf("Pin check OK: pinned to cpu %d (socket %d)\n",
               running_on, get_socket_of_cpu(running_on));
    }

    printf("test_topology: PASSED\n");
    return 0;
}
