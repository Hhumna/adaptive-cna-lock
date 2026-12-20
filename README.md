# adaptive-cna-lock

Userspace C11 (`pthreads` + `stdatomic.h`) implementations and benchmarks of locks on Linux (WSL2 Ubuntu), studying the trade-off between **throughput**, **tail latency (p99 wait)**, and **fairness (Jain's Fairness Index)**.

## Implemented Locks

| Name | File | Description |
|---|---|---|
| `pthread` | `src/locks/pthread_lock.c` | `pthread_mutex_t` baseline wrapper (futex-backed under contention) |
| `tas` | `src/locks/spin_tas.c` | Test-and-Set spinlock with bounded exponential `pause` backoff (`1..64`) |
| `ticket` | `src/locks/ticket.c` | Strict FIFO ticket lock (`next_ticket` and `now_serving` on separate cache lines) |
| `mcs` | `src/locks/mcs.c` | Strict FIFO MCS queue lock with 64-byte per-thread `qnode`s |
| `cna` | `src/locks/cna.c` | Simplified Compact NUMA-Aware lock (Dice & Kogan, EuroSys 2019), fixed threshold `64` |
| `adaptive_cna` | `src/locks/adaptive_cna.c` | **Contribution:** queue-depth estimation, low-contention MCS bypass, depth-adaptive batch limit, and oldest-waiter age starvation guard |

Every atomic operation in `src/locks/`, `src/bench/ipc_locks.h`, and `src/lock_debug.c` includes an explicit `memory_order` justification comment.

## Additional Features

- **Topology detection (`src/topology.c`):** reads real NUMA nodes via `libnuma`, or falls back to `EMULATED sockets` (`EMU_SOCKETS=2` default on 1-node WSL2). Supports `--pin linear|balanced`.
- **Multi-process IPC mode (`src/bench/ipc_bench.c`, `ipc_locks.h`):** places the lock and benchmark state in POSIX shared memory (`shm_open` + `mmap(MAP_SHARED)`), forks worker processes, and uses **position-independent `int32_t` node indices** (`-1` for NULL) instead of raw pointers.
- **Deadlock debug mode (`src/lock_debug.c`, `tests/demo_deadlock.c`):** per-thread lock-order cycle detector (DFS before blocking) + trylock-with-timeout wrapper (`ETIMEDOUT` semantics).

## Repository Layout

```text
adaptive-cna-lock/
  Makefile
  README.md
  include/        lock.h, util.h, topology.h, lock_debug.h
  src/
    topology.c    NUMA/emulated socket detection & CPU pinning
    lock_debug.c  lock-order cycle detector & timeout wrapper
    locks/        pthread_lock.c, spin_tas.c, ticket.c, mcs.c, cna.c, adaptive_cna.c
    bench/        bench.c, histogram.c, stats.c, ipc_bench.c, ipc_locks.h
  tests/          test_topology.c, test_counter.c, test_mutex_exclusion.c, demo_deadlock.c
  scripts/        run_all.sh, plot.py
  results/        generated CSVs and PNG plots (gitignored)
  docs/           design.md, results.md, report.md, viva_qa.md, notes.md
```

## Build & Run Commands

```bash
# Build everything (strict C11: -O2 -Wall -Wextra -pthread -std=c11 -lnuma -lrt)
make clean && make all

# Correctness suite (topology, shared-counter tests, mutual-exclusion invariant across all 6 locks)
make test

# Multi-process IPC shared-memory verification (8 forked processes x 100,000 iterations)
make ipc

# Deadlock demo (plain AB-BA deadlock vs cycle detector vs timeout avoidance)
make debug-demo

# Single benchmark run (thread mode)
./build/bench --lock adaptive_cna --pin linear --threads 8 --cs 5000 --ncs 100 --duration 1.0 --warmup 0.2 --runs 5 --csv results/out.csv

# Single benchmark run (process/IPC mode)
./build/ipc_bench --lock adaptive_cna --pin balanced --procs 8 --cs 5000 --ncs 100 --duration 1.0 --warmup 0.2 --runs 5 --csv results/ipc.csv

# Full sweep (6 locks + 3 AdaptiveCNA ablations) and plots
./scripts/run_all.sh
python3 scripts/plot.py --csv results/sweep.csv --ablation-csv results/ablation.csv --outdir results

# ThreadSanitizer check (WSL2 Linux 6.6 requires ASLR disabled via setarch)
gcc -O1 -g -fsanitize=thread -Wall -Wextra -pthread -std=c11 -D_GNU_SOURCE -Iinclude \
  tests/test_counter.c src/locks/*.c src/topology.c -o build/test_counter_tsan -pthread -lnuma
setarch x86_64 -R ./build/test_counter_tsan adaptive_cna 8 20000
```

## Results Summary

**Hypothesis:** *"AdaptiveCNA keeps ≥ 90% of CNA throughput while reducing p99 wait and improving fairness."* → **Partially confirmed:**

- **Long CS (`5000 ns`, `N = 8`, imbalanced 6-vs-2 sockets) — Confirmed:** **93.2%** of CNA throughput (`0.147 vs 0.157 Mops/s`), **-50.7% p99 wait** (`226.1 vs 458.8 µs`), Jain's Fairness Index **`0.776 → 0.956` (+0.180)**.
- **Short/Medium CS (`50–500 ns`, `N = 8`) — Throughput miss:** fairness and p99 wait improve substantially (`JFI 0.826 → 0.996` on `50 ns` standalone, `0.779 → 0.883` on `500 ns`), **but throughput drops to 79–81%** of CNA due to per-operation `qdepth` RMW and `clock_gettime` overhead.
- **Ablation (`N = 8`):** `ADAPT_BATCH` drives fairness at medium CS (`500 ns`), while `ADAPT_STARVE` drives fairness at long CS (`5000 ns`).
- **Thread vs IPC process mode:** steady-state throughput matches within ~95–105% and fairness matches to 3 decimal places (`0.949 vs 0.951`).
- **Oversubscription limitation (`N = 16, 32 > 12 CPUs`):** all non-yielding spinlocks (`ticket`, `mcs`, `cna`, `adaptive_cna`) collapse from lock-holder preemption.

See [docs/report.md](docs/report.md), [docs/results.md](docs/results.md), [docs/design.md](docs/design.md), and [docs/viva_qa.md](docs/viva_qa.md) for full details.

## Hardware Note

On WSL2 with a 12th Gen Intel Core i5-1235U (12 logical CPUs, 1 socket, **1 real NUMA node**), multi-socket behavior uses **emulated sockets** (`EMU_SOCKETS=2`). Cross-socket queuing and starvation guards are exercised faithfully, though real cross-socket interconnect latency savings require a multi-socket server.

## References

1. J. M. Mellor-Crummey and M. L. Scott, *"Algorithms for Scalable Synchronization on Shared-Memory Multiprocessors,"* ACM TOCS, 1991.
2. D. Dice and A. Kogan, *"Compact NUMA-Aware Locks (CNA),"* EuroSys 2019.
3. S. Kashyap, I. Calciu, X. Cheng, C. Min, and T. Kim, *"Scalable and Practical Locking with Shuffling (ShflLock),"* SOSP 2019.
4. J.-P. Lozi, B. Lepers, J. Funston, F. Gaud, V. Quéma, and A. Fedorova, *"The Linux Scheduler: A Decade of Wasted Cores,"* EuroSys 2016.
