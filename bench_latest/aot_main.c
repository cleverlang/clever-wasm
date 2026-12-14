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

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    uint32_t arg = (uint32_t)strtoul(argv[1], NULL, 10);
    init();
    if (trap()) return 1;
    uint32_t warm = invoke(arg);
    if (trap()) return 1;
    uint64_t start = now_ns();
    uint32_t value = invoke(arg);
    uint64_t ns = now_ns() - start;
    if (trap()) return 1;
    printf("ns=%" PRIu64 " res=%" PRIu32 " warm=%" PRIu32 "\n", ns, value, warm);
    return 0;
}
