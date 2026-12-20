#ifndef ADAPTIVE_CNA_UTIL_H
#define ADAPTIVE_CNA_UTIL_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

/* Maximum number of worker threads supported by per-thread qnode arrays. */
#define MAX_THREADS 64

/* Standard cache line size (bytes) to avoid false sharing. */
#define CACHE_LINE_SIZE 64
#define CACHE_ALIGNED   _Alignas(CACHE_LINE_SIZE)

/* Architecture spin-wait hint for busy-wait loops. */
static inline void cpu_relax(void) {
#if defined(__x86_64__) || defined(_M_X64)
    __asm__ __volatile__("pause" ::: "memory");
#elif defined(__aarch64__)
    __asm__ __volatile__("yield" ::: "memory");
#else
    __asm__ __volatile__("" ::: "memory");
#endif
}

/* Monotonic timestamp in nanoseconds (userspace vDSO on Linux). */
static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

#endif /* ADAPTIVE_CNA_UTIL_H */
