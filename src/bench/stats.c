#include "bench_internal.h"

double stats_jains_fairness(const uint64_t *ops, int n) {
    if (ops == NULL || n <= 0) {
        return 0.0;
    }

    long double sum = 0.0L;
    long double sum_sq = 0.0L;
    for (int i = 0; i < n; i++) {
        long double x = (long double)ops[i];
        sum += x;
        sum_sq += x * x;
    }

    if (sum_sq == 0.0L) {
        return 0.0;
    }
    return (double)((sum * sum) / ((long double)n * sum_sq));
}
