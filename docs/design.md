# Design Document

## Hypothesis

> **AdaptiveCNA keeps >=90% of CNA throughput while reducing p99 wait and improving fairness.**

## Common Lock Interface

All locks implement `lock_ops_t` from `include/lock.h`. Callers pass a dense logical thread ID (`0 <= tid < MAX_THREADS`) so queue-based locks (MCS, CNA, AdaptiveCNA) can index per-thread cache-line-aligned queue nodes without heap allocation on the fast path.

## AdaptiveCNA Design (`src/locks/adaptive_cna.c`)

Built on our simplified Dice & Kogan (EuroSys 2019) CNA lock, AdaptiveCNA adds:

1. **Contention signals**
   - `qdepth`: approximate count of holder + waiters (`atomic_fetch_add` on acquire, `atomic_fetch_sub` on release, `memory_order_relaxed` since it is a heuristic only).
   - `enqueue_ns`: monotonic timestamp recorded on the contended acquire path (before the release store to `prev->next`). Because skipped remote waiters are appended FIFO to the secondary queue, `sec_head` is always the oldest remote waiter (`O(1)` age check).
2. **Low-contention bypass (`ADAPT_LOWPATH`)**
   - When `sec_head == NULL && depth < ACNA_LOW_T`, skips secondary-queue scanning and performs direct MCS-style handover to `next`.
3. **Depth-adaptive batch limit (`ADAPT_BATCH`)**
   - Replaces CNA's fixed local handover threshold (`64`) with `clamp(depth * ACNA_BATCH_K, ACNA_BATCH_MIN, ACNA_BATCH_MAX)`.
   - When disabled (`ADAPT_BATCH=0`), falls back to `ACNA_FIXED_LIMIT` (default `64`).
4. **Age-based starvation guard (`ADAPT_STARVE`)**
   - If `now_ns() - sec_head->enqueue_ns >= ACNA_STARVE_NS`, flushes the secondary queue to the head of the main queue and hands over in FIFO order, resetting `local_handovers = 0`.

### Ablation Flags & Runtime Environment Variables

| Compile-time flag | Default | Purpose |
|---|---|---|
| `-DADAPT_LOWPATH=0\|1` | `1` | Toggle low-contention MCS bypass |
| `-DADAPT_BATCH=0\|1` | `1` | Toggle depth-adaptive batch limit |
| `-DADAPT_STARVE=0\|1` | `1` | Toggle oldest-waiter age starvation guard |

| Env variable | Default | Purpose |
|---|---|---|
| `ACNA_LOW_T` | `2` | Queue depth threshold for low-contention bypass |
| `ACNA_BATCH_K` | `1.0` | Multiplier in `depth * K` |
| `ACNA_BATCH_MIN` | `2` | Minimum local handover batch limit |
| `ACNA_BATCH_MAX` | `16` | Maximum local handover batch limit |
| `ACNA_STARVE_NS` | `50000` | Max wait age (ns) for `sec_head` before FIFO flush |
| `ACNA_FIXED_LIMIT` | `64` | Fixed threshold when `ADAPT_BATCH=0` |
