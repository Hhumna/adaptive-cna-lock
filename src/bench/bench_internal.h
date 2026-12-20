#ifndef ADAPTIVE_CNA_BENCH_INTERNAL_H
#define ADAPTIVE_CNA_BENCH_INTERNAL_H

#include "util.h"

#include <stdint.h>

/*
 * Log2 histogram with 16 linear sub-buckets per octave (~6.25% resolution):
 *   buckets  0..15 : 0..15 ns (exact 1 ns width)
 *   buckets 16..31 : 16..31 ns (1 ns width)
 *   buckets 32..47 : 32..63 ns (2 ns width)
 *   ...
 *   35 octaves     : covers up to ~274 seconds.
 */
#define HIST_SUB_BITS    4
#define HIST_SUB_BUCKETS (1 << HIST_SUB_BITS)
#define HIST_OCTAVES     35
#define HIST_NUM_BUCKETS (HIST_OCTAVES * HIST_SUB_BUCKETS)

typedef struct {
    uint64_t counts[HIST_NUM_BUCKETS];
    uint64_t total;
} bench_hist_t;

void     hist_reset(bench_hist_t *h);
void     hist_record(bench_hist_t *h, uint64_t ns);
void     hist_merge(bench_hist_t *dst, const bench_hist_t *src);
uint64_t hist_percentile(const bench_hist_t *h, double pct);

/* Compute Jain's fairness index: (sum x)^2 / (n * sum x^2) in [0, 1]. */
double stats_jains_fairness(const uint64_t *ops, int n);

#endif /* ADAPTIVE_CNA_BENCH_INTERNAL_H */
