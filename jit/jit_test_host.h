/* Host functions of the specialize_host differential group (CW_TEST_GLOBAL_CALLBACK=2), shared
 * by both JIT test drivers. The group's modules import, in this order:
 *
 *   0 mix32  (up to 8 values) -> i32     hash of the arguments
 *   1 mix64  (up to 8 values) -> i64
 *   2 check  (i32)                       traps with the given status, 0 continues
 *   3 poke   (i32 addr, i32 value)       writes memory and global 0
 *   4 again  (i32) -> i32                re-enters the instance through its export "again"
 *   5 many   (i64) -> (i64 i64 i32)      three results
 */
#ifndef CW_JIT_TEST_HOST_H
#define CW_JIT_TEST_HOST_H

static const uint8_t *test_wasm;
static size_t test_wasm_len;

/* The interpreter keeps the frames below a host call in the VM image. A nested call starts at
 * their base, so an embedder that re-enters an interpreted instance has to preserve them. */
enum { TEST_HDR = 12, TEST_HDR_WORDS = 12, TEST_STACK = 159264, TEST_STACK_WORDS = 450080 - 159264 };

/* Enter native code as embedders do: by a prepared handle, which takes pure leaves as plain C
 * calls, or by function index. The arguments pick one, so that a failing call replays alone. */
static uint32_t native_call(CwJit *j, uint32_t f, const uint64_t *args, uint32_t nargs,
                            uint64_t *results, uint32_t *nresults) {
    CwJitFn fn;
    if (!((nargs ? args[0] : 0) >> 1 & 1) && !cw_jit_prepare(j, f, &fn))
        return cw_jit_call_fn(j, &fn, args, nargs, results, nresults);
    return cw_jit_call(j, f, args, nargs, 0, results, nresults);
}

static uint32_t reenter(CwJit *j, uint64_t arg, uint64_t *result) {
    static const char name[] = "again";
    uint32_t f = clever_wasm_find_export(test_wasm, test_wasm_len, j->vm, j->vm_words,
                                         (const uint8_t *)name, sizeof name - 1);
    uint64_t *saved = malloc((TEST_HDR_WORDS + TEST_STACK_WORDS) * sizeof *saved);
    if (f == 0xFFFFFFFFu || !saved) { free(saved); return 24u; }
    memcpy(saved, j->vm + TEST_HDR, TEST_HDR_WORDS * sizeof *saved);
    memcpy(saved + TEST_HDR_WORDS, j->vm + TEST_STACK, TEST_STACK_WORDS * sizeof *saved);
    uint64_t out[8] = {0};
    uint32_t n = 0;
    uint32_t rc = j->image ? native_call(j, f, &arg, 1, out, &n) : cw_jit_call(j, f, &arg, 1, 10000000u, out, &n);
    memcpy(j->vm + TEST_HDR, saved, TEST_HDR_WORDS * sizeof *saved);
    memcpy(j->vm + TEST_STACK, saved + TEST_HDR_WORDS, TEST_STACK_WORDS * sizeof *saved);
    free(saved);
    *result = out[0];
    return rc;
}

static uint32_t specialize_callback(void *ud, uint32_t f, const uint64_t *args, uint32_t np,
                                    uint64_t *results, uint32_t nr) {
    CwJit *j = ud;
    uint64_t hash = UINT64_C(0x9e3779b97f4a7c15) * (np + 1u);
    if (f == 0 || f == 1 || f == 5)
        for (uint32_t k = 0; k < np; ++k) hash = ((hash << 7) | (hash >> 57)) ^ (args[k] * 31u);
    switch (f) {
    case 0: results[0] = (uint32_t)(hash ^ (hash >> 32)); return 0;
    case 1: results[0] = hash; return 0;
    case 2: return (uint32_t)args[0];
    case 3: {
        uint32_t at = (uint32_t)args[0] & 0xfffcu, v = (uint32_t)args[1];
        memcpy(j->mem + at, &v, 4);
        j->vm[OFF_GLOBALS] = j->vm[OFF_GLOBALS] * 5u + v;
        return 0;
    }
    case 4: return reenter(j, args[0], results);
    case 5:
        for (uint32_t k = 0; k < nr; ++k) results[k] = k == 2 ? (uint32_t)hash : hash + k;
        return 0;
    default: return 24u;
    }
}

#endif
