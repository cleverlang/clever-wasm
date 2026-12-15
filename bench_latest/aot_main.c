// Compile independently of the emitted module, as a host calling its exports.
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

void init(void);
uint32_t invoke(uint32_t arg);
uint32_t trap(void);

static uint64_t now_ns(void) {
#ifdef __APPLE__
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) exit(2);
    return (uint64_t)ts.tv_sec * 1000000000u + (unsigned long)ts.tv_nsec;
#endif
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv) {
    if (argc < 2 || argc > 4) return 2;
    uint32_t arg = (uint32_t)strtoul(argv[1], NULL, 10);
    unsigned iters = argc >= 3 ? (unsigned)strtoul(argv[2], NULL, 10) : 21u;
    uint64_t warmup_ns = (argc >= 4 ? strtoull(argv[3], NULL, 10) : 50ull) * 1000000ull;
    if (!iters) iters = 1;
    init();
    if (trap()) return 1;
    uint32_t warm = 0;
    uint64_t w0 = now_ns();
    for (unsigned w = 0; w < 3 || now_ns() - w0 < warmup_ns; w++) {
        warm = invoke(arg);
        if (trap()) return 1;
    }
    uint64_t *samples = calloc(iters, sizeof(uint64_t));
    if (!samples) return 2;
    volatile uint32_t sink = 0;
    uint32_t value = 0;
    for (unsigned i = 0; i < iters; i++) {
        uint64_t start = now_ns();
        value = invoke(arg);
        samples[i] = now_ns() - start;
        sink ^= value;
        if (trap()) { free(samples); return 1; }
    }
    qsort(samples, iters, sizeof(uint64_t), cmp_u64);
    printf("ns=%" PRIu64 " res=%" PRIu32 " warm=%" PRIu32 "\n", samples[iters / 2], value, warm);
    free(samples);
    return 0;
}
