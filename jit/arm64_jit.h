/* clever-wasm ARM64 JIT: host runtime interface (Apple Silicon macOS, Linux and Android AArch64).
 *
 * The machine code is produced by the formally verified, zero-trap CleverLang compiler in
 * src/ir_arm64.clvr (+ src/jit_cfg.clvr, src/jit_api.clvr). This host only maps the
 * W^X region (MAP_JIT + pthread_jit_write_protect_np on Darwin; RW then mprotect R-X on
 * Linux/Android, never RWX), invalidates the icache, and
 * provides four thunks into the same CleverLang runtime (interpreter fallback, memory.grow,
 * memory.copy, memory.fill).
 *
 * Instance memory layout: one block of CW_JIT_CTX_WORDS + vm_words uint64_t. The first
 * 1024 bytes are the CwJitCtx (x28 in JIT code); the interpreter's vmBuf follows, so JIT
 * code reaches globals, the funcref table, function descriptors and the memory page count
 * with single `ldr [x28, #imm]` instructions, and the interpreter fallback shares them.
 */
#ifndef CLEVER_WASM_ARM64_JIT_H
#define CLEVER_WASM_ARM64_JIT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Process-wide AArch64 capabilities. Bit 0 authorizes FEAT_SHA3. */
uint32_t cw_jit_arm_features(void);

#define CW_JIT_CTX_WORDS 128u
#define CW_JIT_MAX_PARAMS 64u
#define CW_JIT_MAX_FUNCS 32768u
#define CW_JIT_META_WORDS (8u + 2u * CW_JIT_MAX_FUNCS)
#define CW_JIT_TYPE_BASE 2293760u /* JW_WORDS in src/arm64_enc.clvr */
#define CW_JIT_WORK_WORDS (CW_JIT_TYPE_BASE + 2560u + CW_JIT_MAX_FUNCS * 10u + 4096u)
#define CW_JIT_DEFAULT_VM_WORDS 1048576u
#define CW_JIT_DEFAULT_MEM_BYTES (4u * 1024u * 1024u)
#define CW_JIT_DEFAULT_CODE_WORDS (1u << 22) /* 16 MiB default (scales to 128 MiB for >=1 MiB modules) */

/* meta[] layout written by clever_wasm_jit_compile */
#define CW_META_STATUS 0u
#define CW_META_WORDS 1u
#define CW_META_NFUNCS 2u
#define CW_META_NATIVE 3u
#define CW_META_TRAMPOLINE 4u
#define CW_META_FUNCTAB 5u
#define CW_META_TRAP_EXIT 6u
#define CW_META_FAST_TRAMPOLINE 7u
#define CW_META_ENTRY(f) (8u + (f))
#define CW_META_FLAGS(f) (8u + CW_JIT_MAX_FUNCS + (f))
#define CW_FLAG_NATIVE 1u

#define CW_HAS_HOST_CALL 1
/* Dispatch by function import ordinal. Return zero on success or a Wasm error/trap.
 * Arguments and results use the JIT's canonical representation (zero-extended i32). */
typedef uint32_t (*CwHostFn)(void *ud, uint32_t func_idx, const uint64_t *args, uint32_t nargs,
                             uint64_t *results, uint32_t nresults);

typedef struct CwJitCtx {
    uint8_t *mem;         /*   0  linear memory base (x27)                         */
    int64_t memlim;       /*   8  min(pages * 64 KiB, mem_len) - 8 (x26, signed)   */
    uint64_t mem_len;     /*  16  bytes reserved for linear memory                 */
    uint64_t entry_sp;    /*  24  stack pointer saved by the trampoline (trap exit) */
    void *h_call;         /*  32  uint32_t (*)(uint32_t f, uint64_t fp, uint64_t depth, CwJitCtx *) */
    void *h_grow;         /*  40  uint64_t (*)(uint32_t delta, CwJitCtx *)          */
    void *h_copy;         /*  48  uint32_t (*)(uint32_t d, uint32_t s, uint32_t n, CwJitCtx *) */
    void *h_fill;         /*  56  uint32_t (*)(uint32_t d, uint32_t v, uint32_t n, CwJitCtx *) */
    uint64_t args[8];     /*  64  */
    uint64_t results[8];  /* 128  */
    uint64_t vm_words;    /* 192  interpreter vmBuf length (words)                  */
    uint64_t reserved[36]; /* [0] active memory bytes; [1] the image last entered (trap routing) */
    uint8_t *interp_mem;  /* 488  writable alias for interpreter growth (Darwin: lazy mach_vm_remap; Linux: memfd view) */
    CwHostFn h_host_call;
    void *host_ud;
    uint64_t xargs[CW_JIT_MAX_PARAMS]; /* 512  overflow slots or expanded import arguments */
} CwJitCtx;

_Static_assert(offsetof(CwJitCtx, h_host_call) == 496, "host callback");
_Static_assert(offsetof(CwJitCtx, host_ud) == 504, "host data");
_Static_assert(offsetof(CwJitCtx, xargs) == 512, "JCTX_XARGS");
_Static_assert(sizeof(CwJitCtx) == CW_JIT_CTX_WORDS * 8u, "vmBuf follows CwJitCtx");
_Static_assert(__builtin_offsetof(CwJitCtx, mem) == 0, "JCTX_MEM");
_Static_assert(__builtin_offsetof(CwJitCtx, memlim) == 8, "JCTX_MEMLIM");
_Static_assert(__builtin_offsetof(CwJitCtx, mem_len) == 16, "JCTX_MEMLEN");
_Static_assert(__builtin_offsetof(CwJitCtx, entry_sp) == 24, "JCTX_ENTRY_SP");
_Static_assert(__builtin_offsetof(CwJitCtx, h_call) == 32, "JCTX_H_CALL");
_Static_assert(__builtin_offsetof(CwJitCtx, h_grow) == 40, "JCTX_H_GROW");
_Static_assert(__builtin_offsetof(CwJitCtx, h_copy) == 48, "JCTX_H_COPY");
_Static_assert(__builtin_offsetof(CwJitCtx, h_fill) == 56, "JCTX_H_FILL");
_Static_assert(__builtin_offsetof(CwJitCtx, args) == 64, "JCTX_ARGS");
_Static_assert(__builtin_offsetof(CwJitCtx, results) == 128, "JCTX_RESULTS");

/* A compiled module image: position-independent and instance-independent (all instance
 * state is reached through x28), so one image serves every instance of the same bytes. */
typedef struct CwJitImage {
    uint32_t *code;       /* W^X mapping (R-X except while compiling) */
    size_t code_bytes;
    uint32_t meta[CW_JIT_META_WORDS];
    uint8_t fp_results[CW_JIT_MAX_FUNCS];
    uint64_t fp_params[CW_JIT_MAX_FUNCS];
    uint64_t narrow[512]; /* i32/f32 slots by canonical type */
    uint32_t status;      /* WASM_OK or the compile error */
    uint64_t hash;
    size_t wasm_len;
    uint64_t vm_words;    /* cache key: v128 globals end at the top of the VM buffer */
    uint8_t *wasm_copy;   /* cache key */
    unsigned refs;
} CwJitImage;

typedef struct CwJit {
    uint64_t *block;      /* CwJitCtx followed by the interpreter vmBuf */
    size_t block_bytes;
    uint64_t init_begin, init_end; /* linear-memory snapshot range immediately after load */
    int fresh;
    CwJitCtx *ctx;
    uint64_t *vm;
    uint64_t vm_words;
    uint8_t *mem;
    uint64_t mem_len;
    const CwJitImage *image; /* NULL: interpreter only */
} CwJit;

/* Instance lifecycle. cw_jit_load validates + instantiates (runs the start function in the
 * interpreter, exactly like clever_wasm_load); cw_jit_compile attaches a native image
 * (cached per module bytes). Both return WASM_OK (0) or a clever-wasm error code. */
int cw_jit_init(CwJit *j, uint64_t vm_words, uint64_t mem_len);
uint32_t cw_jit_load(CwJit *j, const uint8_t *wasm, size_t len);
uint32_t cw_jit_compile(CwJit *j, const uint8_t *wasm, size_t len);
void cw_jit_free(CwJit *j);
void cw_jit_set_host_fn(CwJit *j, CwHostFn fn, void *ud);
/* Expand linear memory (e.g., imported memory) to `target_pages` via demand-paged zero pages. */
int cw_jit_set_mem_pages(CwJit *j, uint32_t target_pages);
/* Return an instance to its freshly initialised state (detaches any image, zeroes the vmBuf and
 * every linear-memory byte the previous module could have reached), keeping its allocations. */
void cw_jit_reset(CwJit *j);

/* Call function `func`. Native when compiled and the arguments are in the JIT's canonical
 * form (i32 and f32 arguments zero-extended); otherwise the verified interpreter runs the call.
 * Fuel metering is an interpreter-only mode: fuel != 0 always uses the interpreter.
 * Returns WASM_OK or the exact interpreter trap / error code. */
uint32_t cw_jit_call(CwJit *j, uint32_t func, const uint64_t *args, uint32_t nargs,
                     uint64_t fuel, uint64_t *results, uint32_t *nresults);
int cw_jit_native(const CwJit *j, uint32_t func);

/* Prepared unmetered call. Preparation returns zero on success. Keep the
 * handle unchanged and use it only with the same instance until reset,
 * reload, recompilation or free. Signatures outside the native limits use the interpreter. */
typedef struct {
    uint64_t i32_mask;
    uint32_t func, nparams, nresults, native, fp_results;
    uint64_t fp_params;
    void *entry;        /* NULL when there is no callable JIT entry */
    const void *direct; /* entry of a pure leaf as a C function, or NULL */
} CwJitFn;

int cw_jit_prepare(const CwJit *j, uint32_t func, CwJitFn *out);
uint32_t cw_jit_call_fn(CwJit *j, const CwJitFn *fn, const uint64_t *args, uint32_t nargs,
                        uint64_t *results, uint32_t *nresults);

/* Image cache (jit_cache.c) and raw image build (jit_host.c). */
const CwJitImage *cw_jit_cache_get(const uint8_t *wasm, size_t len, const uint64_t *vm, uint64_t vm_words);
void cw_jit_cache_release(const CwJitImage *img);
void cw_jit_cache_clear(void);
int cw_jit_image_build(CwJitImage *img, const uint8_t *wasm, size_t len, const uint64_t *vm, uint64_t vm_words);
void cw_jit_image_free(CwJitImage *img);

#ifdef __cplusplus
}
#endif
#endif
