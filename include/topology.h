#ifndef ADAPTIVE_CNA_TOPOLOGY_H
#define ADAPTIVE_CNA_TOPOLOGY_H

/*
 * Placeholder NUMA / virtual-socket topology interface.
 *
 * On single-node WSL2 systems, this will allow assigning threads to emulated
 * NUMA nodes so CNA and AdaptiveCNA handover policies can be tested.
 *
 * TODO: Implement real libnuma detection + virtual node mapping when building
 *       the CNA lock step.
 */

int topology_node_count(void);
int topology_thread_node(int tid);

#endif /* ADAPTIVE_CNA_TOPOLOGY_H */
