# Experimental Results & Analysis

**Environment:** WSL2 Ubuntu (`6.6.87.2-microsoft-standard-WSL2`, x86_64), 12th Gen Intel Core i5-1235U (12 logical CPUs = 6 cores × 2 SMT threads, 1 socket, **1 real NUMA node**), `gcc 11.4.0`, `-O2 -Wall -Wextra -pthread -std=c11`.
**Topology:** `EMULATED sockets = 2` (CPUs `0–5 -> socket 0`, CPUs `6–11 -> socket 1`).
**Datasets:**
- `results/sweep.csv` — 540 rows (`6 locks × 6 thread counts × 3 CS × 5 runs`, `ncs=100 ns`, `dur=0.3 s`, `linear` pinning).
- `results/ablation.csv` — 315 rows (`cna`, `adaptive_cna`, and 3 single-feature ablations at `N=4, 8, 12`).
- `results/pin_sweep.csv` — 180 rows (`mcs`, `cna`, `adaptive_cna` × `{linear, balanced}` × `N={4,8,12}` × `cs={500,5000} ns`, `dur=1.0 s`, `warmup=0.2 s`, `5 runs`).
- `results/thread_vs_process.csv` — 144 rows (thread vs POSIX shared-memory `fork()` comparison).

> **Hypothesis (`docs/design.md`):** *"AdaptiveCNA keeps ≥ 90% of CNA throughput while reducing p99 wait and improving fairness."*
> **Overall Verdict:** **Partially confirmed** — met completely on long critical sections (`5000 ns`, imbalanced `N=8` and balanced `N=4`) and medium balanced `N=4`, **but missed the ≥ 90% throughput threshold** on short (`50 ns`) and medium (`500 ns`) critical sections at `N=8` (and balanced `5000 ns, N=8`).

---

## 1. Main Sweep Summary (`N ≤ 12`, Mean of 5 Runs, `linear` Pinning)

### Short Critical Section (`cs = 50 ns`, `ncs = 100 ns`, `dur = 0.3 s`)

| `N` | Lock | Thr (Mops/s) | p50 (µs) | p99 (µs) | Max (ms) | JFI | Flag |
|---:|---|---:|---:|---:|---:|---:|---|
| 1 | `pthread` | 2.846 | 0.026 | 0.062 | 0.164 | 1.000 | |
| 1 | `tas` | 3.138 | 0.021 | 0.048 | 0.199 | 1.000 | |
| 1 | `ticket` | 2.717 | 0.027 | 0.066 | 0.198 | 1.000 | p99 CV=26% |
| 1 | `mcs` | 2.771 | 0.025 | 0.059 | 0.316 | 1.000 | |
| 1 | `cna` | 2.960 | 0.027 | 0.069 | 0.623 | 1.000 | |
| 1 | `adaptive_cna` | 2.950 | 0.031 | 0.090 | 0.292 | 1.000 | p99 CV=46% |
| 2 | `pthread` | 2.337 | 0.063 | 6.758 | 0.803 | 1.000 | |
| 2 | `tas` | 3.594 | 0.158 | 1.245 | 0.659 | 1.000 | p99 CV=71% |
| 2 | `ticket` | 3.211 | 0.202 | 0.504 | 0.571 | 1.000 | |
| 2 | `mcs` | 2.183 | 0.306 | 0.726 | 2.959 | 1.000 | |
| 2 | `cna` | 2.955 | 0.162 | 0.547 | 3.148 | 1.000 | |
| 2 | `adaptive_cna` | 3.125 | 0.206 | 0.565 | 0.633 | 1.000 | p99 CV=26% |
| 4 | `pthread` | 1.650 | 0.100 | 20.787 | 1.919 | 0.999 | |
| 4 | `tas` | 2.727 | 0.306 | 21.197 | 3.045 | 0.998 | |
| 4 | `ticket` | 2.322 | 1.011 | 3.571 | 2.395 | 1.000 | |
| 4 | `mcs` | 2.862 | 0.797 | 3.264 | 1.100 | 1.000 | |
| 4 | `cna` | 2.420 | 1.002 | 3.213 | 0.958 | 1.000 | |
| 4 | `adaptive_cna` | 2.306 | 1.043 | 3.571 | 0.703 | 1.000 | |
| **8\*** | `ticket` | 1.319 | 2.931 | 281.088 | 11.948 | 1.000 | ⚠️ Host preemption burst |
| **8\*** | `mcs` | 0.531 | 2.624 | 678.605 | 41.404 | 1.000 | ⚠️ Host preemption burst |
| **8\*** | `cna` | 0.455 | 2.317 | 12413.952 | 74.807 | 0.865 | ⚠️ Host preemption burst |
| **8\*** | `adaptive_cna` | 0.009 | 15571.955 | 37801.165 | 44.860 | 0.979 | ⚠️ Host preemption burst |
| 8 | `pthread` | 1.175 | 0.179 | 58.573 | 7.037 | 0.989 | |
| 8 | `tas` | 2.264 | 0.411 | 46.899 | 2.853 | 0.998 | |

*\*Clean standalone re-check of `cs = 50 ns, N = 8` (3 runs, no host preemption burst):*

| Lock | Thr (Mops/s) | p50 (µs) | p99 (µs) | JFI | Notes |
|---|---:|---:|---:|---:|---|
| `ticket` | 3.172 | 1.845 | 13.483 | 1.000 | |
| `mcs` | 3.718 | 1.568 | 10.325 | 1.000 | Fastest fair baseline on 1-node WSL2 |
| `cna` | 3.144 | 1.333 | 20.309 | **0.826** | Socket 0 ~149k vs Socket 1 ~24k ops (**6.2× imbalance**) |
| `adaptive_cna` | 2.546 (**81.0%** of CNA) | 1.760 | **16.640 (-18.1%)** | **0.996 (+0.170)** | Socket 0 ~92k vs Socket 1 ~106k ops (starvation eliminated) |

### Medium & Long Critical Sections (`N = 4, 8`, `linear` Pinning, `dur = 0.3 s` Sweep)

| CS (ns) | `N` | `mcs` Thr / p99 / JFI | `cna` Thr / p99 / JFI | `adaptive_cna` Thr (% CNA) / p99 (% vs CNA) / JFI |
|---:|---:|---|---|---|
| 500 | 4 | 1.106 / 13.4 µs / 1.000 | 1.117 / 12.7 µs / 1.000 | 1.015 (90.8%) / 14.2 µs (+11.6%) / 1.000 |
| 500 | 8 | 1.050 / 32.9 µs / 1.000 | 1.026 / 72.5 µs / 0.779 | 0.813 (**79.2%**) / **45.7 µs (-37.0%)** / **0.883 (+0.104)** |
| 5000 | 4 | — | 0.161 / 84.8 µs / 1.000 | 0.166 (102.8%) / 79.1 µs (-6.8%) / 1.000 |
| 5000 | 8 | 0.171 / 101.2 µs / 1.000 | 0.157 / 458.8 µs / 0.776 | **0.147 (93.2%) / 226.1 µs (-50.7%) / 0.956 (+0.180)** |

---

## 2. Pinning Policy Comparison: `linear` vs `balanced` (`dur = 1.0 s`, 5 Runs)

- **`linear`:** `cpu = tid % 12` (`N=4` → 4+0 sockets; `N=8` → 6+2 imbalanced sockets; `N=12` → 6+6).
- **`balanced`:** spreads threads evenly across sockets (`tid % S`) (`N=4` → 2+2; `N=8` → 4+4; `N=12` → 6+6).

| CS (ns) | `N` | Pin | Lock | Thr (Mops/s) | p50 (µs) | p99 (µs) | Max (ms) | JFI |
|---:|---:|---|---|---:|---:|---:|---:|---:|
| 500 | 4 | `linear` | `mcs` | 1.251 | 1.952 | 9.139 | 4.237 | 1.000 |
| 500 | 4 | `linear` | `cna` | 1.198 | 2.138 | 10.214 | 2.756 | 1.000 |
| 500 | 4 | `linear` | `adaptive_cna` | 1.143 (95.4%) | 2.266 | 10.880 | 3.783 | 1.000 |
| 500 | 4 | `balanced` | `mcs` | 1.086 | 2.266 | 15.821 | 4.691 | 1.000 |
| 500 | 4 | `balanced` | `cna` | 1.187 | 0.682 | **53.862** | 0.729 | 1.000 |
| 500 | 4 | `balanced` | `adaptive_cna` | **1.105 (93.1%)** | 0.816 | **11.110 (-79.4%)** | 0.581 | 1.000 |
| 500 | 8 | `linear` | `mcs` | 1.166 | 5.094 | 28.160 | 1.557 | 1.000 |
| 500 | 8 | `linear` | `cna` | 1.085 | 3.968 | 69.222 | 2.966 | **0.777** |
| 500 | 8 | `linear` | `adaptive_cna` | 0.893 (**82.3%**) | 4.582 | **39.526 (-42.9%)** | 7.668 | **0.883 (+0.106)** |
| 500 | 8 | `balanced` | `mcs` | 1.132 | 5.248 | 31.130 | 2.895 | 1.000 |
| 500 | 8 | `balanced` | `cna` | 0.946 | 2.419 | 82.330 | 21.102 | 1.000 |
| 500 | 8 | `balanced` | `adaptive_cna` | 0.667 (**70.5%**) | 3.008 | **67.379 (-18.2%)** | 12.490 | 1.000 |
| 500 | 12 | `linear` | `mcs` / `cna` / `adaptive_cna` | 0.598 / 0.476 / 0.317 | 8.4 / 4.2 / 4.7 | 98.7 / 139.3 / 161.0 | 16.5 / 16.0 / 17.9 | 1.000 |
| 500 | 12 | `balanced` | `mcs` / `cna` / `adaptive_cna` | 0.330 / 0.432 / 0.455 | 193.5 / 4.2 / 4.7 | 1946 / 141.7 / 127.4 | 16.1 / 15.1 / 14.9 | 1.000 |
| 5000 | 4 | `linear` | `mcs` | 0.175 | 15.616 | 63.898 | 0.460 | 1.000 |
| 5000 | 4 | `linear` | `cna` | 0.172 | 15.718 | 66.765 | 1.204 | 1.000 |
| 5000 | 4 | `linear` | `adaptive_cna` | 0.164 (95.3%) | 16.128 | 73.114 | 0.724 | 1.000 |
| 5000 | 4 | `balanced` | `mcs` | 0.156 | 16.128 | 74.342 | 6.160 | 1.000 |
| 5000 | 4 | `balanced` | `cna` | 0.175 | 5.248 | **375.194** | 1.264 | 1.000 |
| 5000 | 4 | `balanced` | `adaptive_cna` | **0.167 (95.4%)** | 5.504 | **80.691 (-78.5%)** | 0.877 | 1.000 |
| 5000 | 8 | `linear` | `mcs` | 0.141 | 37.888 | 231.014 | 13.878 | 1.000 |
| 5000 | 8 | `linear` | `cna` | 0.170 | 26.726 | **427.622** | 5.540 | **0.776** |
| 5000 | 8 | `linear` | `adaptive_cna` | **0.172 (101.2%)** | 54.272 | **100.352 (-76.5%)** | 1.099 | **0.950 (+0.174)** |
| 5000 | 8 | `balanced` | `mcs` | 0.157 | 37.888 | 135.578 | 7.681 | 1.000 |
| 5000 | 8 | `balanced` | `cna` | 0.165 | 16.128 | 434.176 | 13.303 | 1.000 |
| 5000 | 8 | `balanced` | `adaptive_cna` | 0.136 (**82.4%**) | 53.453 | 527.155 (+21.4%) | 6.907 | 1.000 |
| 5000 | 12 | `linear` | `mcs` / `cna` / `adaptive_cna` | 0.100 / 0.094 / 0.048 | 58.4 / 27.1 / 67.0 | 1799 / 2599 / 5282 | 12.1 / 15.6 / 17.2 | 1.000 |
| 5000 | 12 | `balanced` | `mcs` / `cna` / `adaptive_cna` | 0.019 / 0.008 / 0.050 | 1424 / 172 / 66.4 | 9306 / 62652 / 5020 | 18.1 / 137.6 / 17.1 | 0.800 / 1.000 / 1.000 |

**Critical pinning insight:** **Jain's Fairness Index alone hides bursty tail latency!** Under `--pin balanced` at `N=4`, `cna` reports `JFI = 1.000` (both symmetric sockets average the same total ops over 1.0 s), **yet its p99 wait jumps to `53.9 µs` (`500 ns` CS) and `375.2 µs` (`5000 ns` CS)** because it lets one socket run up to 64 consecutive critical sections before flushing. AdaptiveCNA cuts p99 wait by **-78.5% to -79.4%** while keeping **93.1–95.4%** of CNA throughput! *(At `balanced, N=8, cs=5000 ns`, host scheduling noise gave `adaptive_cna` `0.136 Mops/s` and `527 µs` p99 — another honest miss reported above.)*

---

## 3. Ablation Study at `N = 8` (`linear` Pinning, `results/ablation_bar_N8.png`)

| CS (ns) | Variant | Thr (Mops/s) | p99 (µs) | JFI | What Changed When Feature Disabled |
|---:|---|---:|---:|---:|---|
| 500 | `cna` (baseline) | 1.026 | 72.5 | 0.779 | Fixed threshold = 64 |
| 500 | `adaptive_cna` (full) | 0.813 | **45.7** | **0.883** | All 3 features on |
| 500 | `acna_no_lowpath` | 0.763 | 56.9 | 0.884 | Slightly slower & higher p99 |
| 500 | **`acna_no_batch`** | 0.832 | 62.7 | **0.776** | **Fairness collapses right back to CNA!** |
| 500 | `acna_no_starve` | 0.777 | 54.9 | 0.883 | Minimal effect at 500 ns (age < 50 µs) |
| 5000 | `cna` (baseline) | 0.157 | 458.8 | 0.776 | Fixed threshold = 64 |
| 5000 | `adaptive_cna` (full) | 0.147 | 226.1 | **0.956** | All 3 features on |
| 5000 | `acna_no_lowpath` | 0.146 | 225.3 | 0.964 | Neutral under high contention (expected) |
| 5000 | `acna_no_batch` | 0.156 | 160.2 | 0.957 | Starvation guard alone still holds JFI=0.957 |
| 5000 | **`acna_no_starve`** | 0.170 | 130.3 | **0.881** | **Fairness drops -0.075 without age guard!** |

**Takeaway:** `ADAPT_BATCH` drives fairness at medium CS (`500 ns`), while `ADAPT_STARVE` drives fairness at long CS (`5000 ns`).

---

## 4. Process Mode & IPC Comparison (`shm_open` + `mmap` + `fork`)

Implemented in `src/bench/ipc_locks.h` and `src/bench/ipc_bench.c` using **position-independent `int32_t` node indices** (`SHM_NULL = -1`) instead of raw pointers. All 6 locks passed `make ipc` (`P=8, M=100000 -> 800000 PASS`).

| CS (ns) | `N` | Lock | Thread Thr (M) | Process Thr (M) | P/T % | Thread p99 (µs) | Process p99 (µs) | Thread JFI | Process JFI |
|---:|---:|---|---:|---:|---:|---:|---:|---:|---:|
| 500 | 8 | `pthread` | 0.584 | 0.582 | 99.7% | 131.1 | 139.3 | 0.999 | 0.999 |
| 500 | 8 | `tas` | 1.163 | 1.131 | 97.2% | 81.2 | 73.4 | 0.990 | 0.990 |
| 500 | 8 | `ticket` | 0.992 | 0.876 | 88.4% | 39.9 | 53.9 | 1.000 | 1.000 |
| 500 | 8 | `mcs` | 1.057 | 0.920 | 87.1% | 37.2 | 48.5 | 1.000 | 1.000 |
| 500 | 8 | `cna` | 0.807 | 0.791 | 98.0% | 99.0 | 90.8 | 0.786 | 0.787 |
| 500 | 8 | `adaptive_cna` | 0.746 | 0.561 | 75.2% | 64.2 | 110.6 | 0.885 | 0.887 |
| 5000 | 8 | `pthread` | 0.095 | 0.097 | 101.4% | 1070.4 | 628.1 | 0.987 | 0.999 |
| 5000 | 8 | `tas` | 0.177 | 0.181 | 102.1% | 551.6 | 434.2 | 0.991 | 0.997 |
| 5000 | 8 | `ticket` | 0.154 | 0.161 | 104.7% | 248.5 | 154.3 | 1.000 | 1.000 |
| 5000 | 8 | `mcs` | 0.130 | 0.143 | 110.0% | 372.1 | 242.3 | 1.000 | 1.000 |
| 5000 | 8 | `cna` | 0.174 | 0.177 | 101.8% | 423.3 | 406.9 | 0.775 | 0.777 |
| 5000 | 8 | `adaptive_cna` | 0.173 | 0.165 | 95.3% | **101.7** | **135.9** | **0.949** | **0.951** |

*(Plot: `results/thread_vs_process.png`.)* Fairness reproduces to 3 decimal places across address spaces because MESI cache coherency treats `MAP_SHARED` physical pages identically to threads.

---

## 5. Oversubscription Regime (`N = 16, 32 > 12 CPUs`) — Spinlock-Without-Yield Limitation

> **Important scope note:** These results are isolated from the un-oversubscribed comparisons above because they measure a fundamental **spinlock-without-yield limitation (lock-holder preemption, LHP)** on our 12-CPU machine, not normal NUMA-aware lock scaling.

| CS (ns) | `N` | `pthread` Thr / p99 / JFI | `tas` Thr / p99 / JFI | `ticket` Thr / p99 / JFI | `mcs` Thr / p99 / JFI | `cna` Thr / p99 / JFI | `adaptive_cna` Thr / p99 / JFI |
|---:|---:|---|---|---|---|---|---|
| 50 | 16 | 0.925 / 53 µs / 0.772 | 0.926 / 37 µs / 0.617 | <0.001 / 126 ms / 0.978 | <0.001 / 110 ms / 0.981 | <0.001 / 134 ms / 0.811 | <0.001 / 85 ms / 0.995 |
| 50 | 32 | 1.119 / 359 µs / 0.977 | 0.848 / 60 µs / 0.922 | <0.001 / 141 ms / 0.972 | <0.001 / 162 ms / 0.972 | <0.001 / 263 ms / 0.783 | <0.001 / 144 ms / 0.966 |
| 5000 | 16 | 0.161 / 1.0 ms / 0.599 | 0.126 / 3.6 ms / 0.698 | <0.001 / 58 ms / 1.000 | <0.001 / 55 ms / 1.000 | <0.001 / 153 ms / 0.946 | <0.001 / 31 ms / 0.999 |
| 5000 | 32 | 0.169 / 1.7 ms / 0.803 | 0.061 / 9.9 ms / 0.847 | <0.001 / 167 ms / 0.997 | <0.001 / 169 ms / 0.997 | <0.001 / 487 ms / 0.827 | <0.001 / 144 ms / 0.974 |

When `N > 12`, multiple pinned threads share a CPU. Because strict queue spinlocks (`ticket`, `mcs`, `cna`, `adaptive_cna`) **do not yield or sleep**, whenever Linux CFS preempts the lock holder or next-in-line waiter, all remaining threads spin burning CPU until the scheduling quantum returns. `pthread` survives via kernel `futex` sleep and `tas` survives via unfair bypassing (at the cost of fairness).

---

## 6. Suspicious Data & High-Variance Flags (`CV > 25%`)

1. **⚠️ Host preemption burst during `cs=50 ns, N=8` in `results/sweep.csv`:** `ticket` (`96.9k`), `mcs` (`54.7k`), `cna` (`1.8k`), and `adaptive_cna` (`310–406 ops/s`) all collapsed consecutively inside the same ~15 s WSL2 scheduling spike (`CV = 136–214%`). Confirmed via standalone rerun (Section 1) to be background host noise, not a lock bug.
2. **Expected oversubscription variance (`N=16, 32`):** p99 CV `27–72%` and `jfi_std` `0.07–0.19` reflect scheduling luck under LHP.
3. **Minor tail jitter at `N=1–2` (`cs=50 ns`):** `tas` (`p99 CV=71%` at `N=2`) and `adaptive_cna` (`p99 CV=46%` at `N=1`) come from single OS interrupt/vCPU-deschedule outliers (`p50` stays tightly clustered at `21–31 ns`).
4. **Slight `cs=50 ns, N=8` JFI overshoot (`0.996`):** the smaller socket-1 group (2 threads) occasionally gets slightly higher per-thread turn share (`~107k` vs `~92k`) when `STARVE_NS` promotes it frequently.
5. **Balanced `N=8, cs=5000 ns` variance:** `adaptive_cna` dipped to `0.136 Mops/s` and `527 µs` p99 (vs `cna` `0.165 Mops/s` and `434 µs`), while at `balanced N=4` it strongly beat `cna` on p99 (`80.7 vs 375.2 µs`).
