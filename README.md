# adaptive-cna-lock

Userspace C11 (pthreads + `stdatomic.h`) implementations and benchmarks of locks on Linux (WSL2 Ubuntu):

- **Baselines:** `pthread_mutex`, Test-and-Set (`spin_tas`), `ticket`, `mcs`, `cna` (Dice & Kogan, EuroSys 2019)
- **Contribution:** `adaptive_cna` — adapts handover policy from measured contention (queue depth, oldest-waiter age) with a starvation guard that falls back to FIFO.

## Layout

- `include/` — common lock interface (`lock.h`), utilities (`util.h`), topology helpers (`topology.h`)
- `src/locks/` — lock implementations
- `src/bench/` — benchmark runner, stats, and latency histogram
- `tests/` — correctness tests (run before benchmarking)
- `scripts/` — experiment runner and plotting scripts
- `results/` — generated CSV/plot outputs
- `docs/` — design doc and experiment notes

## Build & Run

```bash
make all    # build benchmark and test binaries
make test   # build and run correctness tests
make bench  # build and run benchmark runner
make clean  # remove build/
```

## Hardware Note

On WSL2 with a single-socket CPU (e.g., 1 NUMA node reported by `numactl --hardware`), `topology.h` will support emulated virtual NUMA nodes so cross-node handover and starvation guards can be exercised.
