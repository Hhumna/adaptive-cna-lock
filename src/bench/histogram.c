#include "bench_internal.h"

#include <string.h>

static size_t value_to_bucket(uint64_t ns) {
    if (ns < HIST_SUB_BUCKETS) {
        return (size_t)ns;
    }

    int msb = 63 - __builtin_clzll(ns);
    int octave = msb - (HIST_SUB_BITS - 1);
    if (octave >= HIST_OCTAVES) {
        return HIST_NUM_BUCKETS - 1;
    }

    uint64_t sub = (ns >> (msb - HIST_SUB_BITS)) & (HIST_SUB_BUCKETS - 1);
    return (size_t)octave * HIST_SUB_BUCKETS + (size_t)sub;
}

static uint64_t bucket_midpoint(size_t b) {
    if (b < HIST_SUB_BUCKETS) {
        return (uint64_t)b;
    }

    int octave = (int)(b / HIST_SUB_BUCKETS);
    int sub = (int)(b % HIST_SUB_BUCKETS);
    int shift = octave - 1;
    uint64_t lo = ((uint64_t)HIST_SUB_BUCKETS + (uint64_t)sub) << shift;
    uint64_t width = 1ULL << shift;
    return lo + (width / 2);
}

void hist_reset(bench_hist_t *h) {
    memset(h, 0, sizeof(*h));
}

void hist_record(bench_hist_t *h, uint64_t ns) {
    size_t b = value_to_bucket(ns);
    h->counts[b]++;
    h->total++;
}

void hist_merge(bench_hist_t *dst, const bench_hist_t *src) {
    for (size_t i = 0; i < HIST_NUM_BUCKETS; i++) {
        dst->counts[i] += src->counts[i];
    }
    dst->total += src->total;
}

uint64_t hist_percentile(const bench_hist_t *h, double pct) {
    if (h->total == 0) {
        return 0;
    }
    if (pct <= 0.0) {
        for (size_t i = 0; i < HIST_NUM_BUCKETS; i++) {
            if (h->counts[i] > 0) {
                return bucket_midpoint(i);
            }
        }
        return 0;
    }
    if (pct >= 100.0) {
        for (size_t i = HIST_NUM_BUCKETS; i-- > 0;) {
            if (h->counts[i] > 0) {
                return bucket_midpoint(i);
            }
        }
        return 0;
    }

    uint64_t target = (uint64_t)((pct / 100.0) * (double)h->total);
    if (target == 0) {
        target = 1;
    }

    uint64_t cum = 0;
    for (size_t i = 0; i < HIST_NUM_BUCKETS; i++) {
        cum += h->counts[i];
        if (cum >= target) {
            return bucket_midpoint(i);
        }
    }
    return bucket_midpoint(HIST_NUM_BUCKETS - 1);
}
