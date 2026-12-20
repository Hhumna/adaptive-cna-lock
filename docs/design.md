# Design Document

Placeholder for lock designs, atomic `memory_order` justifications, and the AdaptiveCNA handover & starvation-guard algorithm.

## Common Lock Interface

All locks implement `lock_ops_t` from `include/lock.h`. Callers pass a dense logical thread ID (`0 <= tid < MAX_THREADS`) so queue-based locks (MCS, CNA, AdaptiveCNA) can index per-thread cache-line-aligned queue nodes without global allocation on the fast path.
