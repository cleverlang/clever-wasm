#ifndef UNKERNEL_SMP_H
#define UNKERNEL_SMP_H
/* Threads for clever-unkernel: parallel sandboxes, and what an SMP Linux needs from its host
 * when every vCPU is an instance of the same module on one shared memory.
 *
 * The verified engine has neither shared memories nor the 0xFE (atomic) instructions. An SMP
 * kernel is therefore rewritten into a module the engine accepts: its memory loses the shared
 * flag, and each atomic instruction becomes a call to a function added for it. Those functions
 * call one host import, us_atomic_call(), in which the host's atomics do the work. On ARM64
 * the compiled functions are then replaced by the single instructions they stand for. */
#include <stddef.h>
#include <stdint.h>

/* ---- threads ---- */
uint32_t us_cores(uint32_t *performance);
void us_thread_setup(const char *name);
/* Run fn(arg, 0..n-1) on n threads that start together. Returns nonzero if threads are short. */
int us_parallel(uint32_t n, void (*fn)(void *arg, uint32_t i), void *arg);
/* As us_parallel(), and report the largest value `sample` returned meanwhile. */
int us_parallel_peak(uint32_t n, void (*fn)(void *arg, uint32_t i), void *arg, double (*sample)(void), double *peak);

/* ---- futexes: memory.atomic.wait and notify between the vCPUs of one machine ---- */
typedef struct UsBus {
    uint32_t *cpu0_word;      /* CPU 0 waits for this word in select(), not here */
    void (*wake_cpu0)(void *arg);
    void *arg;
    uint32_t stopping;        /* every wait ends at once */
} UsBus;
void us_bus_stop(UsBus *bus);

/* The host side of one atomic instruction: args are its opcode, its effective address and up
 * to two operands. Returns 0, or the Wasm trap. `bus` may be NULL while a module starts. */
uint32_t us_atomic_call(UsBus *bus, uint8_t *mem, uint64_t active, const uint64_t *args, uint64_t *result);

/* ---- the SMP kernel ---- */
#define US_MAX_ATOMICS 80u
typedef struct UsAtomics {
    uint32_t count, first;        /* functions added, and the index of the first */
    uint32_t import;              /* the host import they call */
    uint32_t sites;               /* instructions replaced */
    uint8_t op[US_MAX_ATOMICS];
} UsAtomics;

/* The SMP kernel a bundle carries as a patch against its uniprocessor kernel. */
int us_smp_kernel(const uint8_t *bundle, size_t len, uint8_t **out, size_t *out_len,
                  void (*sha256)(const void *, size_t, uint8_t[32]), char *why, size_t why_size);
/* Replace *module (malloc'd) by its rewritten form. */
int us_lower_atomics(uint8_t **module, size_t *len, UsAtomics *atomics, char *why, size_t why_size);
#if defined(__aarch64__)
#define US_NATIVE_WORDS 24u /* upper bound for each function */
/* Write the functions' native forms at code word `at` and send their entries there. Returns
 * the number of words used, or 0 if this CPU has no LSE atomics. */
uint32_t us_native_atomics(uint32_t *code, uint32_t at, const UsAtomics *atomics, const uint32_t *entries,
                           uint32_t trap_exit);
#endif
#endif
