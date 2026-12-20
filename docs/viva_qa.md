# Viva Questions & Model Answers (20 Likely Questions)

Use these to defend your memory ordering, MCS, CNA, AdaptiveCNA, IPC, deadlock, and experimental-results choices clearly and concisely.

---

## Memory Ordering & C11 Atomics

### 1. Why didn't you just use `memory_order_seq_cst` everywhere?
`seq_cst` enforces a single global total order across all atomic variables, which forces expensive full memory fences (e.g., `mfence` or locked instructions on store-load ordering on x86-64) and gives weaker architectures (ARM64) unnecessary barriers. Locks only need **pairwise happens-before** between the releasing holder and the next acquiring holder — `acquire`/`release` is both necessary and sufficient for mutual exclusion, and `relaxed` suffices for hint polls and heuristic counters.

### 2. In `spin_tas.c`, why is `memory_order_relaxed` safe on the inner spin loop load?
We never enter the critical section based on the inner load. It is only a cache-friendly hint to wait until `locked` looks `0` before issuing the next `atomic_exchange_explicit(..., memory_order_acquire)`. The actual synchronization happens solely when the `acquire` exchange transitions `0 -> 1`, pairing with the previous holder's `release` store of `0`.

### 3. In `ticket.c`, why is `fetch_add(&next_ticket, 1, memory_order_relaxed)` safe?
`next_ticket` only distributes unique integer ticket numbers; atomicity alone guarantees no two threads receive the same ticket. Critical-section memory is NOT synchronized through `next_ticket` — it is synchronized through `now_serving` (`release` store on unlock, `acquire` load when polling for `my_ticket`).

### 4. In `mcs.c`, why MUST `atomic_exchange(&tail, node)` use `memory_order_acq_rel` instead of `release` or `relaxed`?
Two distinct edges depend on it:
- **Release:** publishes our `node` initialization (`next = NULL`, `locked = 1`) before any predecessor/successor sees `node`.
- **Acquire:** on the **uncontended path** (`prev == NULL`), we never spin on `node->locked`! The handoff happens directly through `tail`, so this `acquire` must pair with the previous holder's `release` `CAS(&tail, node -> NULL)` — otherwise prior critical-section writes would NOT happen-before ours.

### 5. In `mcs.c`'s `release()`, why is the `compare_exchange_strong` failure ordering only `memory_order_relaxed`?
If `CAS(&tail, node -> NULL)` fails, another thread has already swapped `tail` after us, and we do **not** read any protected data or write `next->locked` yet. Instead, we loop on `atomic_load_explicit(&node->next, memory_order_acquire)`, which pairs with the successor's `release` store to `prev->next` before we write `next->locked = 0`.

### 6. Why did Valgrind Helgrind report 6 data-race errors on `mcs` while ThreadSanitizer reported 0?
Helgrind only tracks synchronization done through `pthread_*` primitives (`pthread_mutex_lock`, etc.) and does **not** understand C11 `stdatomic` acquire/release happens-before edges. ThreadSanitizer natively instruments C11 atomics and memory orderings, and with `setarch x86_64 -R` (disabling WSL2 ASLR incompatibility) it reported **0 races** across `mcs`, `cna`, `adaptive_cna`, and `demo_deadlock`.

---

## MCS Queue Lock

### 7. Why is MCS faster and more scalable than a ticket lock under contention?
In a ticket lock, all `N` waiting cores spin on the **same** cache line (`now_serving`). Every unlock invalidates all `N` copies, causing O(N) coherence traffic per handoff. In MCS, each thread spins only on its **own** 64-byte cache-line-aligned `qnode->locked`, so each unlock invalidates only **1** waiter's cache line — O(1) remote cache misses per handoff. (In our `test_counter` at `N=12`, `mcs` took ~`1.3 s` vs `ticket` `2.2–7.3 s`.)

### 8. Why does `mcs_release()` have to spin waiting for `node->next` when `CAS(&tail)` fails?
Because `acquire()` is two separate atomic steps: (1) `prev = exchange(&tail, node)` and (2) `prev->next = node`. There is a tiny race window between step 1 and step 2 where `tail` already points to the newcomer, so `CAS` fails, yet `node->next` is still `NULL`. The releaser cannot leave until the newcomer writes `node->next` and receives `locked = 0`.

### 9. Why did `mcs` and `ticket` stall catastrophically at `N = 16` and `N = 32` threads?
Our machine has **12 logical CPUs**. At `N > 12`, multiple threads share a CPU (**oversubscription**). Because strict FIFO spinlocks never yield and never allow bypassing, whenever Linux CFS preempts the lock holder or the next thread in line (**lock-holder preemption**, LHP), every other thread spins burning CPU until that thread is rescheduled (~milliseconds). `pthread` avoids this by sleeping via futex, and `tas` avoids it by letting running threads steal the lock (at the cost of fairness).

---

## CNA (Compact NUMA-Aware Lock)

### 10. How does CNA keep zero extra lock-level pointers for the secondary queue?
CNA uses the **same `spin` word** inside each `qnode` to encode three states: `0` = waiting, `1` = lock granted with empty secondary queue, `> 1` = lock granted with `(uintptr_t)sec_head` (valid because `qnode`s are 64-byte aligned, so any real pointer is strictly `> 1`). Only the `sec_head` node holds a valid `sec_tail` pointer, and only the current lock holder mutates the secondary queue.

### 11. Walk through the three cases in `cna_release()` when the main queue is non-empty.
1. **Immediate successor is same-socket (fast path):** pass the lock directly to `next` (carrying `sec_head` in `next->spin`), no scanning needed.
2. **Later same-socket waiter `succ` found:** detach skipped remote prefix `[next .. prev]` (`prev->next = NULL`, `next->sec_tail = prev`), append it FIFO to the secondary queue, increment `local_handovers`, and hand off to `succ` with `sec_head` in `succ->spin`.
3. **No same-socket waiter found:** if `sec_head != NULL`, splice `sec_tail->next = next`, reset `local_handovers = 0`, and wake `sec_head`. Otherwise do plain FIFO handoff to `next` with `spin = 1`.

### 12. Why did `cna` have a sharp fairness drop (`JFI ≈ 0.776`) specifically at `N = 8`?
With `tid % 12` pinning and `EMU_SOCKETS = 2` (`0–5 -> socket 0`, `6–11 -> socket 1`), `N = 8` places **6 threads on socket 0** and only **2 threads on socket 1** (a 3:1 imbalance with no oversubscription). Fixed `CNA_LOCAL_THRESHOLD = 64` lets socket 0 run long batches of consecutive handovers while socket 1 waits in the secondary queue — in `cs=50 ns` standalone, socket 0 executed `~149k` ops vs only `~24k` ops per socket-1 thread (**6.2× imbalance**).

### 13. What is the difference between CNA and ShflLock?
CNA performs inline release-time queue reordering using a single holder-owned secondary queue and a `spin`-word state encoding (compact, minimal metadata, easy to integrate into existing MCS locks). ShflLock (SOSP 2019) decouples reordering policy from the unlocker's critical path by letting waiting threads asynchronously shuffle the queue themselves (supporting NUMA locality and parking/wake-up without heavy auxiliary data structures).

---

## AdaptiveCNA & Starvation

### 14. How does AdaptiveCNA measure oldest-waiter age in O(1) time without scanning the secondary queue?
Waiters record `enqueue_ns = now_ns()` on the **contended** acquire path (just before the `prev->next` release store, so uncontended acquires pay zero clock cost). Because skipped remote waiters are **always appended FIFO** to the tail of the secondary queue, `sec_head` is guaranteed to be the oldest waiting remote thread — checking age is a single subtraction `now_ns() - sec_head->enqueue_ns`.

### 15. Why did your ablation show `ADAPT_BATCH` mattered at `cs = 500 ns` while `ADAPT_STARVE` mattered at `cs = 5000 ns`?
At `cs = 500 ns`, total batch wait times usually stay **below** `ACNA_STARVE_NS = 50 µs`, so the age guard rarely triggers — disabling `ADAPT_BATCH` immediately dropped JFI from **`0.883 → 0.776`** (right back to fixed-threshold CNA). At `cs = 5000 ns`, remote waiters easily wait **longer than 50 µs**, so `ADAPT_STARVE` fires regularly — disabling it dropped JFI from **`0.956 → 0.881`** even with adaptive batching enabled.

### 16. Why did AdaptiveCNA miss the `≥ 90%` throughput target on short (`50 ns`) and medium (`500 ns`) critical sections?
Be honest! Two overheads sit on the critical path:
1. `qdepth` is a single shared `_Atomic int32_t` updated with `fetch_add`/`fetch_sub` on **every** acquire/release, causing an extra contended cache-line write bounce right beside `tail`.
2. `now_ns()` (`clock_gettime`) is called on every contended acquire and every release with a non-empty secondary queue.
At `cs = 5000 ns`, those costs are tiny (`~1–2%`), so AdaptiveCNA hits **93.2%** of CNA throughput. At `cs = 50–500 ns`, they are comparable to the CS itself, pulling throughput down to **79–81%**. Fix: estimate depth passively during `find_successor` scanning instead of maintaining a global atomic counter.

---

## Process Mode (IPC), Deadlock & Evaluation Rigor

### 17. Why can't you use raw C pointers (`cna_node_t *`) inside `shm_open + mmap` shared memory?
Different processes have independent virtual address spaces. Even though `fork()` initially inherits matching virtual addresses, any `exec()` or separate `shm_open()`/`mmap()` can map the same physical segment at a different base address, turning raw pointers into dangling/invalid addresses. Our `ipc_locks.h` stores all links (`tail`, `next`, `sec_tail`, and `spin = 2 + sec_idx`) as position-independent **`int32_t` node indices** (`-1` for NULL).

### 18. Why were thread-mode and process-mode throughput and fairness nearly identical?
Once workers are pinned to dedicated cores and share physical pages via `MAP_SHARED`, CPU cache-coherency hardware (MESI) executes cross-process and cross-thread atomics identically with **zero syscalls** on the spinlock fast path (and `PTHREAD_PROCESS_SHARED` mutexes use the same fast-path atomic + futex wait queue). Process startup (`fork()`) overhead is excluded via the `PTHREAD_PROCESS_SHARED` barrier and warmup period, and fairness matched to 3 decimal places (`0.775 vs 0.777` for `cna`, `0.949 vs 0.951` for `adaptive_cna`).

### 19. Can a single `AdaptiveCNA` lock deadlock by itself?
**No** (under normal use with paired acquire/release and no thread crash/infinite preemption). It manages a single queue (`tail` + holder-owned secondary queue), so no internal circular wait can form, and every spin wait targets a thread guaranteed to execute its next step (holder finishing CS, or newcomer writing `prev->next`). Caller-level AB-BA lock-order inversion *can* deadlock (demonstrated by `demo_deadlock plain`), which is why we added the lock-order cycle detector and timeout wrapper. Without `ADAPT_STARVE`, remote threads could *starve*, which is distinct from deadlock.

### 20. What is the biggest limitation of running CNA on WSL2, and how did you handle the `cs = 50 ns, N = 8` anomaly?
- **Limitation:** WSL2 exposes only **1 real NUMA node** with a single shared 12 MiB L3 cache, so virtual sockets (`EMU_SOCKETS = 2`) exercise CNA's logic and starvation behavior faithfully **without real cross-socket latency savings**. That's why plain `mcs` outperforms both `cna` and `adaptive_cna` on this laptop — testing on a real multi-socket server is essential future work.
- **Anomaly:** In `results/sweep.csv` at `cs = 50 ns, N = 8`, all four strict spinlocks collapsed consecutively inside one WSL2 host preemption window (`adaptive_cna` thr CV = `214%`, `ticket` p99 CV = `198%`). Checking per-run values and executing a clean standalone rerun (`adaptive_cna` `2.55 Mops/s`, `JFI = 0.996` vs `cna` `3.14 Mops/s`, `JFI = 0.826`) proved it was background scheduling noise rather than a lock bug.
