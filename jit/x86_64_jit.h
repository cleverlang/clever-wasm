/* clever-wasm x86_64 JIT: host runtime interface (Linux x86_64 / AMD Zen 5).
 *
 * The machine code is produced by the formally verified, zero-trap CleverLang compiler in
 * src/ir_x86_64.clvr (+ src/jit_cfg.clvr, src/jit_x86_64_api.clvr). This host maps a W^X
 * region (RW during compilation, flipped to RX via mprotect before execution) and provides
 * four thunks into the verified CleverLang runtime (interpreter fallback, memory.grow,
 * memory.copy, memory.fill).
 *
 * Instance memory layout: one block of CW_JIT_CTX_WORDS + vm_words uint64_t. The first
 * 1024 bytes are the CwJitCtx (r15 in JIT code); the interpreter's vmBuf follows at +1024,
 * so JIT code reaches globals, the funcref table, function descriptors and memory pages
 * with single `[r15 + disp]` instructions, and the interpreter fallback shares them.
 */
#ifndef CLEVER_WASM_X86_64_JIT_H
#define CLEVER_WASM_X86_64_JIT_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CW_JIT_CTX_WORDS 128u
#define CW_JIT_MAX_PARAMS 64u
#define CW_JIT_MAX_FUNCS 32768u
#define CW_JIT_META_WORDS (8u + 3u * CW_JIT_MAX_FUNCS)
#define CW_JIT_TYPE_BASE 2293760u /* JW_WORDS in src/arm64_enc.clvr */
#define CW_JIT_MAX_TYPES 4096u    /* MAX_TYPES in src/validator.clvr */
#define CW_JIT_TYPE_STRIDE 5u     /* jTypeWord in src/arm64_fp.clvr */
#define CW_JIT_TYPE_WORDS (CW_JIT_TYPE_STRIDE * CW_JIT_MAX_TYPES)
#define CW_JIT_AVX512 (CW_JIT_TYPE_BASE + CW_JIT_TYPE_WORDS)
#define CW_JIT_AVX512VL (CW_JIT_AVX512 + 1u) /* AVX-512 VL, BW and DQ: src/jit_simd128_x86_64.clvr */
/* The layout is the ARM64 one (JW_TAIL in src/arm64_fn.clvr). CW_JIT_TAIL_WORDS per instruction of
 * the longest function follow. */
#define CW_JIT_WORK_WORDS (CW_JIT_TYPE_BASE + CW_JIT_TYPE_WORDS + 14u * CW_JIT_MAX_FUNCS + 14336u + 2u * 4194304u + 4u * 65536u + 512u)
#define CW_JIT_DEFAULT_VM_WORDS 2097152u
#define CW_JIT_DEFAULT_MEM_BYTES (4u * 1024u * 1024u)
#define CW_JIT_DEFAULT_CODE_BYTES (16u * 1024u * 1024u) /* 16 MiB of x86_64 code */

/* meta[] layout written by clever_wasm_jit_x86_64_compile */
#define CW_META_STATUS 0u
#define CW_META_BYTES 1u
#define CW_META_NFUNCS 2u
#define CW_META_NATIVE 3u
#define CW_META_TRAMPOLINE 4u
#define CW_META_BRIDGE 4u /* the same word: offset of the interpreter -> JIT bridge thunk */
#define CW_META_FUNCTAB 5u
#define CW_META_TRAP_EXIT 6u
#define CW_META_FAST_TRAMPOLINE 7u
#define CW_META_ENTRY(f) (8u + (f))
#define CW_META_FLAGS(f) (8u + CW_JIT_MAX_FUNCS + (f))
#define CW_META_WHY(f) (8u + 2u * CW_JIT_MAX_FUNCS + (f))
#define CW_FLAG_NATIVE 1u

/* Why a function of an image is not native (meta word CW_META_WHY, WHY_* in src/ir_region.clvr). */
enum {
    CW_WHY_NATIVE, CW_WHY_MOVED, CW_WHY_OPCODE, CW_WHY_SIGNATURE, CW_WHY_EXCEPTION, CW_WHY_STACK,
    CW_WHY_WORKSPACE, CW_WHY_CODE_SPACE, CW_WHY_REGION, CW_WHY_ANALYSIS, CW_WHY_LAZY
};
static inline const char *cw_jit_why_name(uint32_t why) {
    static const char *const names[] = {"native", "inlined into its only caller", "unsupported instruction",
        "more than 64 parameters or 8 results", "unsupported exception shape", "value stack", "work buffer",
        "code buffer", "region overflow", "bytecode analysis", "not compiled yet"};
    return why < sizeof names / sizeof *names ? names[why] : "unknown";
}
/* Function tables of the compiler, in words of `work` per instruction of the longest function */
#define CW_JIT_REGION_TEST (CW_JIT_TYPE_BASE + 2560u + 10u * CW_JIT_MAX_FUNCS + 4u) /* JW_REGION_TEST in src/arm64_fp.clvr */
#define CW_JIT_TAIL_WORDS 8u           /* JT_WORDS in src/arm64_fn.clvr */
#define CW_JIT_MAX_FN_INSNS (1u << 24) /* JIT_MAX_FN_INSNS in src/arm64_enc.clvr */

#define CW_HAS_HOST_CALL 1
/* Dispatch by function import ordinal. Return zero on success or a Wasm error/trap.
 * Arguments and results use the JIT's canonical representation (zero-extended i32). */
typedef uint32_t (*CwHostFn)(void *ud, uint32_t func_idx, const uint64_t *args, uint32_t nargs,
                             uint64_t *results, uint32_t nresults);

typedef struct CwJitCtx {
    uint8_t *mem;         /*   0  linear memory base (r14)                         */
    int64_t memlim;       /*   8  min(pages * 64 KiB, mem_len) - 8 (signed)        */
    uint64_t mem_len;     /*  16  bytes reserved for linear memory                 */
    uint64_t entry_sp;    /*  24  stack pointer saved by the trampoline (trap exit) */
    void *h_call;         /*  32  uint32_t (*)(uint32_t f, uint64_t fp, uint64_t depth, CwJitCtx *) */
    void *h_grow;         /*  40  uint64_t (*)(uint32_t delta, CwJitCtx *)          */
    void *h_copy;         /*  48  uint32_t (*)(uint32_t d, uint32_t s, uint32_t n, CwJitCtx *) */
    void *h_fill;         /*  56  uint32_t (*)(uint32_t d, uint32_t v, uint32_t n, CwJitCtx *) */
    uint64_t args[8];     /*  64  */
    uint64_t results[8];  /* 128  */
    uint64_t vm_words;    /* 192  interpreter vmBuf length (words)                  */
    uint64_t reserved[26]; /* active bytes and padding */
    uint64_t depth;       /* 408  interpreter call depth csp (exact 1024-frame cap)  */
    uint64_t vfp;         /* 416  interpreter value-stack base fp (exact 16384 cap)  */
    uint64_t padding[9];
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
_Static_assert(__builtin_offsetof(CwJitCtx, depth) == 408, "XCTX_DEPTH");
_Static_assert(__builtin_offsetof(CwJitCtx, vfp) == 416, "XCTX_VFP");

/* Position-independent, instance-independent compiled module image. */
typedef struct CwJitImage {
    uint8_t *code;        /* W^X mapping (PROT_READ | PROT_EXEC after compilation) */
    size_t code_bytes;
    uint32_t meta[CW_JIT_META_WORDS];
    uint32_t status;      /* WASM_OK or the compile error */
    uint64_t hash;
    size_t wasm_len;
    uint64_t vm_words;    /* cache key: v128 globals end at the top of the VM buffer */
    uint8_t *wasm_copy;   /* cache key */
    unsigned refs;
    uint64_t narrow[CW_JIT_MAX_TYPES]; /* i32/f32 slots by canonical type; last, because it is mostly unused */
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

int cw_jit_init(CwJit *j, uint64_t vm_words, uint64_t mem_len);
uint32_t cw_jit_load(CwJit *j, const uint8_t *wasm, size_t len);
/* Optional startup budget for modules with expensive initialization. */
uint32_t cw_jit_load_with_start_fuel(CwJit *j, const uint8_t *wasm, size_t len, uint64_t fuel);
uint32_t cw_jit_compile(CwJit *j, const uint8_t *wasm, size_t len);
/* As in arm64_jit.h. This JIT always compiles a whole module at once. */
static inline uint32_t cw_jit_finish(CwJit *j) { (void)j; return 0; }
void cw_jit_free(CwJit *j);
/* The stack this thread runs on from now, for embedders with stacks of their own (fibers): call it
 * after every switch. Without it native code uses only a little of a stack that is not the thread's. */
void cw_jit_stack_bounds(void *lo, size_t size);
void cw_jit_set_host_fn(CwJit *j, CwHostFn fn, void *ud);
void cw_jit_reset(CwJit *j);

uint32_t cw_jit_call(CwJit *j, uint32_t func, const uint64_t *args, uint32_t nargs,
                     uint64_t fuel, uint64_t *results, uint32_t *nresults);
int cw_jit_native(const CwJit *j, uint32_t func);
/* Why function f runs in the interpreter (CW_WHY_*), CW_WHY_NATIVE when it does not. */
uint32_t cw_jit_why(const CwJit *j, uint32_t f);
/* One line per reason and, of the functions the interpreter runs, the largest: for --stats. */
void cw_jit_print_interpreted(const CwJit *j, uint32_t first, FILE *out);

/* Prepared unmetered call. Preparation returns zero on success. Keep the
 * handle unchanged and use it only with the same instance until reset,
 * reload, recompilation or free. Signatures outside the native limits use the interpreter. */
typedef struct {
    uint64_t i32_mask;
    uint32_t func, nparams, nresults, native, fp_results;
    void *entry; /* NULL when there is no callable JIT entry */
    void *tramp;
    uint32_t need_csr;
    const void *direct; /* entry of a pure leaf, or NULL */
} CwJitFn;

int cw_jit_prepare(const CwJit *j, uint32_t func, CwJitFn *out);
uint32_t cw_jit_call_fn(CwJit *j, const CwJitFn *fn, const uint64_t *args, uint32_t nargs,
                        uint64_t *results, uint32_t *nresults);

const CwJitImage *cw_jit_cache_get(const uint8_t *wasm, size_t len, const uint64_t *vm, uint64_t vm_words);
void cw_jit_cache_release(const CwJitImage *img);
void cw_jit_cache_clear(void);
int cw_jit_image_build(CwJitImage *img, const uint8_t *wasm, size_t len, const uint64_t *vm, uint64_t vm_words);
void cw_jit_image_free(CwJitImage *img);

#ifdef __cplusplus
}
#endif
#endif
