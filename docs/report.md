# AdaptiveCNA: Contention-Adaptive, Starvation-Guarded NUMA-Aware Locking in Userspace C11

**Course Project Report — Operating Systems**
**Repository:** `adaptive-cna-lock`
**Language / Runtime:** Userspace C11 (`pthreads` + `stdatomic.h`), Linux (WSL2 Ubuntu)

---

## Abstract

Lock contention degrades throughput, tail latency, and fairness on multicore systems. Compact NUMA-Aware locks (CNA) reduce cross-socket cache-line transfers by batching same-socket waiters, but a fixed handover threshold can starve minority sockets under asymmetric load and inflate tail latency even under symmetric load. This project implements and evaluates five baseline locks (`pthread_mutex`, Test-and-Set spinlock, ticket lock, MCS queue lock, and simplified CNA) alongside **AdaptiveCNA**, which adds queue-depth estimation, low-contention MCS bypass, depth-adaptive batch limits, and an age-based FIFO starvation guard. Across thread-mode and POSIX shared-memory multi-process IPC benchmarks on a 12-CPU WSL2 system (2 emulated sockets), our hypothesis is **partially confirmed**: AdaptiveCNA meets all three targets on long critical sections (`5000 ns`, imbalanced `N=8`: **93.2–101.2%** of CNA throughput, **-50.7% to -76.5% p99 wait**, Jain's Fairness Index **0.776 → 0.950–0.956**) and balanced `N=4` (**93.1–95.4%** throughput, **-78.5% to -79.4% p99 wait**). However, throughput falls to **70.5–82.3%** of CNA on short/medium critical sections at `N=8` (and `82.4%` on balanced `5000 ns, N=8`) due to per-operation `qdepth` RMW and `clock_gettime` overhead. All non-yielding spinlocks collapse above 12 CPUs due to lock-holder preemption.

---

## 1. Problem Statement & Hypothesis

Synchronization primitives face a fundamental three-way trade-off between **throughput**, **tail latency (p99/max wait)**, and **fairness**:

- Unfair locks (`tas`) keep the lock hot in one core's cache for high throughput, but suffer poor tail latency and starvation risk.
- Strict FIFO queue locks (`ticket`, `mcs`) achieve near-perfect fairness (`JFI ≈ 1.000`) and predictable latency, but bounce the lock across sockets on NUMA servers and stall badly when oversubscribed.
- NUMA-aware cohort/shuffle locks (`cna`) favor same-socket handovers to preserve locality, but a **fixed local-handover threshold** ignores actual queue depth and waiter age. Under imbalanced socket demand, threads on a minority socket can wait far longer than necessary, spiking p99 wait and hurting fairness.

**Research Hypothesis (`docs/design.md`):**
> *AdaptiveCNA keeps ≥ 90% of CNA throughput while reducing p99 wait and improving fairness.*

**Additional OS Requirements Covered:**
- Explicit C11 `stdatomic` memory ordering with documented justification on every atomic operation.
- Multi-process **IPC** mode via POSIX shared memory (`shm_open` + `mmap(MAP_SHARED)` + `fork`) using position-independent node indices instead of raw pointers.
- Deadlock **detection & avoidance** debug mode (lock-order cycle detector + trylock-with-timeout wrapper).

---

## 2. Related Work & Background

1. **MCS Queue Lock (Mellor-Crummey & Scott, 1991):** Eliminates global cache-line spinning (as in `ticket`) by giving each thread a private cache-line-aligned queue node (`qnode`), reducing remote cache misses per handoff from O(N) to O(1) while preserving strict FIFO order.
2. **CNA — Compact NUMA-Aware Locks (Dice & Kogan, EuroSys 2019):** Extends MCS with a holder-owned secondary queue. On release, the holder scans the main queue for the first waiter on the same socket, parking skipped remote waiters in the secondary queue and passing its head pointer through the successor's `spin` word (`0` = wait, `1` = grant/empty, `>1` = grant/`sec_head`). A fixed handover limit flushes the secondary queue to bound starvation. Requires **no extra lock-level array** beyond the `qnode`s themselves.
3. **ShflLock (Kashyap et al., SOSP 2019):** Decouples policy (NUMA locality and parking/wake-up) from the critical path by having **waiting threads asynchronously reorder (shuffle) the waiter queue** without requiring extra auxiliary data structures. Unlike CNA's inline release-time scan, ShflLock moves reordering off the unlocker's critical path.
4. **The Linux Scheduler: A Decade of Wasted Cores (Lozi et al., EuroSys 2016) & Lock-Holder Preemption (LHP):** Demonstrates how scheduling decisions, load imbalance, and preemption interact violently with spinning synchronization. Directly explains the **oversubscription cliff** observed in our experiments whenever thread count (`N = 16, 32`) exceeds logical CPUs (`12`).

---

## 3. System Design

### 3.1 Common Lock Interface (`include/lock.h`)
All six thread-mode locks implement `lock_ops_t` (`name`, `create`, `acquire(lock, tid)`, `release(lock, tid)`, `destroy`). Passing a dense logical `tid ∈ [0, MAX_THREADS)` lets queue locks index pre-allocated 64-byte-aligned `qnode` arrays with zero heap allocation on the fast path.

### 3.2 Baseline Locks
| Lock | File | Key Property | Atomic Ordering Highlights |
|---|---|---|---|
| `pthread` | `src/locks/pthread_lock.c` | Adaptive kernel futex mutex | Delegated to glibc NPTL |
| `tas` | `src/locks/spin_tas.c` | Unfair; exponential `pause` backoff (`1..64`) | `acquire` on `exchange`, `relaxed` hint poll, `release` on unlock |
| `ticket` | `src/locks/ticket.c` | Strict FIFO; `next_ticket` & `now_serving` split across cache lines | `relaxed` ticket fetch, `acquire` poll, `release` advance |
| `mcs` | `src/locks/mcs.c` | Strict FIFO; local spinning on 64 B `mcs_node_t` | `acq_rel` on `exchange(tail)`, `release`/`acquire` on `next` & `locked` |
| `cna` | `src/locks/cna.c` | Dice & Kogan simplified; fixed `CNA_LOCAL_THRESHOLD = 64` | `spin` encodes `0` / `1` / `(uintptr_t)sec_head`; holder-only prefix detach |

### 3.3 AdaptiveCNA (`src/locks/adaptive_cna.c`)
Built directly on `cna.c`, adding three independently toggleable mechanisms (compile-time flags for ablation, env vars for tuning):

1. **Contention Signals:**
   - `qdepth`: `_Atomic int32_t` updated with `memory_order_relaxed` (`+1` on acquire, `-1` on release) — purely a heuristic, never synchronizing protected data.
   - `enqueue_ns`: `CLOCK_MONOTONIC` timestamp written on the **contended** acquire path before the `prev->next` release store. Because skipped remote waiters are appended FIFO, `sec_head` is always the oldest remote waiter (`O(1)` age check).
2. **Low-Contention Bypass (`ADAPT_LOWPATH`, `ACNA_LOW_T = 2`):**
   - If `sec_head == NULL && depth < ACNA_LOW_T`, skip scanning and hand off directly like MCS.
3. **Depth-Adaptive Batch Limit (`ADAPT_BATCH`, `K = 1.0`, `MIN = 2`, `MAX = 16`):**
   - Replaces fixed `64` with `limit = clamp(depth * K, MIN, MAX)`.
   - Falls back to `ACNA_FIXED_LIMIT = 64` when `ADAPT_BATCH=0`.
4. **Age-Based Starvation Guard (`ADAPT_STARVE`, `ACNA_STARVE_NS = 50000 ns`):**
   - If `now_ns() - sec_head->enqueue_ns >= ACNA_STARVE_NS`, splice `sec_tail->next = next`, reset `local_handovers = 0`, and wake `sec_head` in FIFO order.

### 3.4 Multi-Process IPC Mode (`src/bench/ipc_locks.h`, `ipc_bench.c`)
Places the lock, `PTHREAD_PROCESS_SHARED` barrier, shared cache lines, and per-worker stats inside one POSIX shared-memory segment (`shm_open` + `ftruncate` + `mmap(MAP_SHARED)`, unlinked immediately for auto-cleanup). All queue links (`tail`, `next`, `sec_tail`, and `spin = 2 + sec_idx`) use **`int32_t` node indices** (`SHM_NULL = -1`) rather than raw virtual pointers so links remain valid across independent address spaces.

### 3.5 Debug Mode (`include/lock_debug.h`, `src/lock_debug.c`)
- **Lock-order cycle detector:** per-thread stack of held lock IDs + global directed lock-order graph (`edges[prev][next]`). DFS detects self-deadlocks and AB-BA/transitive cycles *before* blocking and logs the exact path (`LockB -> LockA -> LockB`).
- **Trylock-with-timeout wrapper:** guards entry with a cache-line-aligned `_Atomic int held_flag` (`acquire`/`release`) and a `now_ns()` deadline, returning `LOCK_DBG_TIMEOUT` without blocking inside `ops->acquire()`.

---

## 4. Implementation & Verification

- **Build:** `gcc 11.4.0`, `-O2 -Wall -Wextra -pthread -std=c11 -D_GNU_SOURCE -lnuma` (plus `-lrt` for `ipc_bench`). Zero warnings across all targets.
- **Topology (`src/topology.c`):** Detects real NUMA nodes via `libnuma`. Because WSL2 exposes only 1 NUMA node, it prints `EMULATED sockets` and splits the 12 CPUs into 2 virtual sockets (`0–5 -> socket 0`, `6–11 -> socket 1`, configurable via `EMU_SOCKETS`).
- **Correctness before benchmarking:**
  - `tests/test_topology.c`: verified CPU-to-socket mapping (`EMU_SOCKETS = 2, 3, 4`) and `pthread_setaffinity_np` pinning.
  - `tests/test_counter.c`: non-atomic shared counter incremented by `N` pinned threads × `M` iterations (`actual == N * M`). All 6 locks passed across `N = 2..12` (plus `16, 32` for `cna`/`adaptive_cna` and all 4 ablation compile combos with `-Werror`).
  - `tests/test_mutex_exclusion.c`: atomic `inside` invariant (`never > 1` concurrent holder) + non-atomic counter across all 6 locks (`N=8, M=50000`, **0 violations**).
  - `make ipc`: all 6 shared-memory locks passed `P = 8` forked processes × `M = 100000` (`actual = 800000`).
  - `make debug-demo`: verified `plain` AB-BA deadlock (`timeout 1` → `exit=124`), `detect` cycle catch (`cycles_detected=1`), and `timeout` recovery (`completed=[10,10], shared=(20,20)`).
- **Data-race checking:**
  - **ThreadSanitizer (`-fsanitize=thread` with `setarch x86_64 -R`):** **0 data races** on `test_counter` (`mcs`, `cna`, `adaptive_cna`, `EMU_SOCKETS = 2, 3`), `test_mutex_exclusion` (all 6 locks, `N=8, M=20000`, `violations=0`), `bench --pin balanced` (`mcs`, `cna`, `adaptive_cna`, `N=8, cs=500 ns`), and `demo_deadlock` (`detect` & `timeout`).
  - **Valgrind Helgrind:** reported expected false positives (`6 errors from 2 contexts` on `mcs`) because Helgrind only models `pthread_*` synchronization, not C11 `stdatomic` acquire/release edges.

---

## 5. Experimental Evaluation

**Environment:** 12th Gen Intel Core i5-1235U (6 cores × 2 SMT = 12 CPUs, 12 MiB shared L3, 1 NUMA node), WSL2 Linux `6.6.87.2-microsoft-standard-WSL2`.
**Workloads:** `bench.c` pins thread `tid` to `tid % 12`, writes 4 cache-line-aligned shared lines + busy-wait `cs ∈ {50, 500, 5000} ns`, `ncs = 100 ns`, warmup `0.1 s`, duration `0.3 s`, `5` runs per point (`540` main rows + `315` ablation rows). Wait latency recorded with `CLOCK_MONOTONIC` into per-thread log2 histograms (16 sub-buckets/octave).

### 5.1 Headline Comparison: AdaptiveCNA vs CNA vs MCS (`N = 8`, 6 vs 2 Imbalanced Sockets)

| CS (ns) | Lock | Thr (Mops/s) | % of CNA | p99 Wait (µs) | p99 vs CNA | JFI | Notes |
|---:|---|---:|---:|---:|---:|---:|---|
| 50* | `mcs` | 3.718 | 118.3% | 10.3 | -49.1% | 1.000 | Best overall on 1-node WSL2 |
| 50* | `cna` | 3.144 | 100.0% | 20.3 | — | **0.826** | 6.2× socket imbalance |
| 50* | `adaptive_cna` | 2.546 | **81.0%** | **16.6** | **-18.1%** | **0.996** | Starvation eliminated |
| 500 | `mcs` | 1.050 | 102.3% | 32.9 | -54.6% | 1.000 | |
| 500 | `cna` | 1.026 | 100.0% | 72.5 | — | **0.779** | Fixed threshold=64 |
| 500 | `adaptive_cna` | 0.813 | **79.2%** | **45.7** | **-37.0%** | **0.883** | Driven by `ADAPT_BATCH` |
| **5000** | `mcs` | 0.171 | 108.9% | 101.2 | -77.9% | 1.000 | |
| **5000** | `cna` | 0.157 | 100.0% | **458.8** | — | **0.776** | Fixed threshold=64 |
| **5000** | `adaptive_cna` | **0.147** | **93.2%** | **226.1** | **-50.7%** | **0.956** | **Partially confirmed (met here!)** |

*\*Clean standalone 3-run re-check after isolating a host preemption burst in the original sweep (Section 5.4).*

### 5.1b Pinning Policy Check: `linear` vs `balanced` (`dur = 1.0 s`, 5 Runs)
Adding `--pin balanced` (`tid % S` across emulated sockets) revealed that **Jain's Fairness Index alone hides bursty tail latency**:
- At `balanced N = 4` (2+2 sockets), `cna` achieves `JFI = 1.000`, **yet its p99 wait spikes to `53.9 µs` (`500 ns`) and `375.2 µs` (`5000 ns`)** due to 64-op socket bursts. `adaptive_cna` cuts p99 to **`11.1 µs` (-79.4%)** and **`80.7 µs` (-78.5%)** while keeping **93.1–95.4%** of CNA throughput (meets all hypothesis targets).
- At `linear N = 8` (`5000 ns`, 1.0 s), `adaptive_cna` hits **101.2%** of CNA throughput (`0.172 vs 0.170`), **-76.5% p99** (`100.4 vs 427.6 µs`), and `JFI = 0.950 vs 0.776`.
- At `balanced N = 8`, `adaptive_cna` misses the ≥ 90% throughput target (**70.5%** at `500 ns`, **82.4%** at `5000 ns`), reinforcing our **partially confirmed** verdict. Full table in `docs/results.md`.

### 5.2 Ablation Study (`N = 8`, `results/ablation_bar_N8.png`)

| CS (ns) | Variant | Thr (Mops/s) | p99 (µs) | JFI | Finding |
|---:|---|---:|---:|---:|---|
| 500 | `cna` | 1.026 | 72.5 | 0.779 | Baseline |
| 500 | `adaptive_cna` (full) | 0.813 | **45.7** | **0.883** | All features active |
| 500 | `acna_no_batch` | 0.832 | 62.7 | **0.776** | Disabling adaptive batch reverts JFI to CNA |
| 500 | `acna_no_starve` | 0.777 | 54.9 | 0.883 | Wait age rarely reaches 50 µs at 500 ns CS |
| 5000 | `cna` | 0.157 | 458.8 | 0.776 | Baseline |
| 5000 | `adaptive_cna` (full) | 0.147 | 226.1 | **0.956** | All features active |
| 5000 | `acna_no_starve` | 0.170 | 130.3 | **0.881** | Disabling age guard drops JFI by -0.075 |
| 5000 | `acna_no_lowpath` | 0.146 | 225.3 | 0.964 | Neutral under high contention (as designed) |

**Insight:** `ADAPT_BATCH` and `ADAPT_STARVE` are **complementary across CS lengths**: depth-adaptive batching prevents starvation on medium CS (`500 ns`), while the `50 µs` age guard kicks in and dominates on long CS (`5000 ns`).

### 5.3 Thread vs Multi-Process IPC (`results/thread_vs_process.png`)
- Steady-state throughput parity is typically **95–105%**. Once mapped via `MAP_SHARED` and pinned, hardware cache coherency treats cross-process and cross-thread atomics identically.
- Fairness matches to **3 decimal places** (`cs=5000, N=8`: `cna` `0.775 vs 0.777`, `adaptive_cna` `0.949 vs 0.951`).
- Minor overhead differences at `cs=500, N=8` (`adaptive_cna` `75.2%` P/T) stem from separate `mm_struct` / TLB contexts on OS scheduling switches.

### 5.4 Honest Negative Results, Oversubscription & Data Anomalies
1. **Hypothesis verdict — Partially Confirmed (throughput miss on short/medium CS & balanced `N = 8`):** AdaptiveCNA achieves **81.0%** (`50 ns`), **79.2–82.3%** (`500 ns linear`), **70.5%** (`500 ns balanced`), and **82.4%** (`5000 ns balanced`) of CNA throughput — below the ≥ 90% target. Cause: global `_Atomic int32_t qdepth` RMW contention on every acquire/release + `clock_gettime` cost relative to shorter CS lengths.
2. **Oversubscription limitation (`N = 16, 32 > 12 CPUs`, non-yielding spinlocks):** Isolated in Section 5 of `docs/results.md`. Because `ticket`, `mcs`, `cna`, and `adaptive_cna` spin without yielding, lock-holder preemption (LHP) collapses throughput to `<0.001 Mops/s` (p99 `31–487 ms`). Only `pthread` (futex sleep) and `tas` (unfair bypass) sustain throughput.
3. **Host preemption burst flagged in `results/sweep.csv` (`cs = 50 ns, N = 8`):** All four strict spinlocks collapsed consecutively inside one ~15 s WSL2 scheduling spike (`adaptive_cna` thr CV = `214%`, `ticket` p99 CV = `198%`, `mcs` `187%`, `cna` `136%`). Clean standalone rerun confirmed it was host noise, not a lock defect.

*(Generated plots copied to `docs/figures/` for report rendering.)*

![AdaptiveCNA vs CNA vs MCS — Short CS (50 ns)](figures/compare_acna_cna_mcs_short.png)
*Figure 1: Short CS (50 ns, linear pinning) — AdaptiveCNA reduces p99 and restores fairness at N=8 vs CNA (with the flagged host preemption burst visible in the original sweep); all non-yielding queue locks collapse past 12 CPUs.*

![AdaptiveCNA vs CNA vs MCS — Medium CS (500 ns)](figures/compare_acna_cna_mcs_medium.png)
*Figure 2: Medium CS (500 ns, linear pinning) — AdaptiveCNA cuts p99 wait by 37% and raises JFI from 0.779 to 0.883 at N=8, at a ~21% throughput cost relative to CNA.*

![AdaptiveCNA vs CNA vs MCS — Long CS (5000 ns)](figures/compare_acna_cna_mcs_long.png)
*Figure 3: Long CS (5000 ns, linear pinning) — AdaptiveCNA keeps 93.2% of CNA throughput while cutting p99 wait by 50.7% and raising JFI from 0.776 to 0.956 at N=8.*

![AdaptiveCNA Ablation Study at N=8](figures/ablation_bar_N8.png)
*Figure 4: Single-feature ablation at N=8 (imbalanced 6-vs-2 sockets) — disabling `ADAPT_BATCH` reverts JFI to CNA at 500 ns, while disabling `ADAPT_STARVE` drops JFI from 0.956 to 0.881 at 5000 ns.*

![Thread vs Multi-Process IPC Comparison](figures/thread_vs_process.png)
*Figure 5: Thread vs POSIX shared-memory multi-process IPC mode at N=8 — throughput stays broadly comparable (95–105% on 5000 ns CS) and fairness matches to 3 decimal places across address spaces.*

---

## 6. Limitations

1. **Emulated NUMA topology:** WSL2 reports only **1 physical NUMA node** with one shared 12 MiB L3 cache. Virtual sockets (`EMU_SOCKETS = 2`) exercise CNA's queuing, skipping, and starvation policies faithfully, **but cannot produce real cross-socket interconnect latency savings** — so on this laptop `mcs` often beats both `cna` and `adaptive_cna`.
2. **No hardware PMU counters (`perf`):** Microsoft's WSL2 kernel lacks matching `linux-tools` and restricts Hyper-V PMU events, so cache-miss rates could not be measured directly.
3. **Userspace preemption:** Without kernel paravirtualization (e.g., `pvqspinlock` / MCS-on-OSQ), pure spinlocks cannot yield when a lock holder is descheduled.
4. **Short benchmark windows (0.3 s) on a laptop OS:** Subject to background Windows/WSL2 scheduling bursts, causing occasional extreme outliers.
5. **Debug wrapper vs native `trylock`:** `lock_debug_acquire_timeout` wraps `ops->acquire()` with an extra `held_flag` atomic guard; it is suitable for debug/avoidance mode rather than hot-path production use.

---

## 7. Future Work

1. **Real multi-socket NUMA evaluation:** Run the exact same repository (with `libnuma` real-node mode already implemented in `src/topology.c`) on a 2–4 socket cloud/lab server and measure `perf stat -e cache-misses,node-loads`.
2. **Eliminate `qdepth` & `clock_gettime` overhead:**
   - Replace `qdepth` global RMW with **sampled estimation** (e.g., measure queue length during `find_successor` traversal on the holder path — **zero extra atomic writes on acquire/release!**).
   - Replace `clock_gettime` with calibrated `rdtsc` (with fallback where invariant TSC isn't guaranteed) or sample every `K` handovers.
3. **Oversubscription awareness (spin-then-park / futex fallback):** Combine AdaptiveCNA with adaptive spinning or `futex` parking when `qdepth` exceeds online CPU count, closing the `N > 12` cliff.
4. **Native `trylock` on `lock_ops_t`:** Add `int (*trylock)(void *lock, int tid)` using `CAS(&tail, NULL -> node)` so timeout wrappers avoid the extra `held_flag` line.
5. **Automated statistical rigor:** Add median/IQR reporting and automatic outlier-window detection in `scripts/plot.py`.

---

## 8. References

1. J. M. Mellor-Crummey and M. L. Scott, *"Algorithms for Scalable Synchronization on Shared-Memory Multiprocessors,"* ACM Transactions on Computer Systems (TOCS), 1991.
2. D. Dice and A. Kogan, *"Compact NUMA-Aware Locks,"* Proceedings of the ACM EuroSys Conference (EuroSys '19), 2019. (Note: no second-hand headline speedup numbers are claimed in this report; CNA is cited strictly for its dual-queue design and constant-space encoding.)
3. S. Kashyap, I. Calciu, X. Cheng, C. Min, and T. Kim, *"Scalable and Practical Locking with Shuffling,"* Proceedings of the ACM Symposium on Operating Systems Principles (SOSP '19), 2019.
4. J.-P. Lozi, B. Lepers, J. Funston, F. Gaud, V. Quéma, and A. Fedorova, *"The Linux Scheduler: A Decade of Wasted Cores,"* Proceedings of the ACM EuroSys Conference (EuroSys '16), 2016.
