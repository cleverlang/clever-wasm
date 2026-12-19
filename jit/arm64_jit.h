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
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Process-wide AArch64 capabilities. Bit 0 authorizes FEAT_SHA3. */
uint32_t cw_jit_arm_features(void);

#define CW_JIT_CTX_WORDS 128u
#define CW_JIT_MAX_PARAMS 64u
#define CW_JIT_MAX_FUNCS 32768u
#define CW_JIT_META_WORDS (8u + 3u * CW_JIT_MAX_FUNCS)
#define CW_JIT_TYPE_BASE 2293760u /* JW_WORDS in src/arm64_enc.clvr */
#define CW_JIT_MAX_TYPES 4096u    /* MAX_TYPES in src/validator.clvr */
#define CW_JIT_TYPE_STRIDE 5u     /* jTypeWord in src/arm64_fp.clvr */
#define CW_JIT_TYPE_WORDS (CW_JIT_TYPE_STRIDE * CW_JIT_MAX_TYPES)
#define CW_JW_COLD (CW_JIT_TYPE_BASE + CW_JIT_TYPE_WORDS + CW_JIT_MAX_FUNCS * 10u)
/* Module state between the calls of the lazy and the parallel driver (JW_SAVE in src/arm64_fn.clvr) */
#define CW_JW_SAVE (CW_JW_COLD + 4096u)
#define CW_JW_POS CW_JW_SAVE
#define CW_JW_CALLS (CW_JW_SAVE + 1u)
#define CW_JW_RUN (CW_JW_SAVE + 7232u) /* bit set: the functions of the current wave */
#define CW_JW_ENTRY (CW_JW_SAVE + 10240u)
#define CW_JW_WAITING (CW_JW_ENTRY + 2u * CW_JIT_MAX_FUNCS)
#define CW_JW_LINKS (CW_JW_WAITING + CW_JIT_MAX_FUNCS) /* (code word, callee) per unbound call */
#define CW_JW_LINKS_CAP 4194304u
/* Then the reason of each function, four tables of 65536 frame slots and 512 region variables
 * (JW_WHY..JW_TAIL). CW_JIT_TAIL_WORDS per instruction of the longest function follow. */
#define CW_JIT_WORK_WORDS (CW_JW_LINKS + 2u * CW_JW_LINKS_CAP + CW_JIT_MAX_FUNCS + 4u * 65536u + 512u)
#define CW_JIT_DEFAULT_VM_WORDS 2097152u
#define CW_JIT_DEFAULT_MEM_BYTES (4u * 1024u * 1024u)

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
#define CW_META_WHY(f) (8u + 2u * CW_JIT_MAX_FUNCS + (f))
#define CW_FLAG_NATIVE 1u
#define CW_FLAG_LAZY 32u /* not compiled yet: the entry is a stub that compiles it */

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
#define CW_JIT_REGION_TEST (CW_JW_COLD + 4u) /* JW_REGION_TEST in src/arm64_fp.clvr */
#define CW_JIT_TAIL_WORDS 8u           /* JT_WORDS in src/arm64_fn.clvr */
#define CW_JIT_MAX_FN_INSNS (1u << 24) /* JIT_MAX_FN_INSNS in src/arm64_enc.clvr */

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
    uint64_t reserved[36]; /* [0] active memory bytes; [1] the image last entered (trap routing, lazy
                              compilation); [2] uint64_t (*)(CwJitCtx *, uint32_t f), called by a lazy stub;
                              [3..16] exception handling (src/jit_eh.clvr and jit_host.c);
                              [17] extended-layout memory.grow helper (h_growx) and [19], [23], [24]
                              registers an atomic LL/SC loop saves (src/jit_w3_mem.clvr);
                              [18] gc and stack-switching helper (h_gc, src/jit_w3_gc.clvr);
                              [20..22] the re-entry bridge; [25] the native stack limit;
                              [27..34] floating-point arguments and results */
    uint8_t *interp_mem;  /* 488  writable alias for interpreter growth (Darwin: lazy mach_vm_remap; Linux: memfd view) */
    CwHostFn h_host_call;
    void *host_ud;
    uint64_t xargs[CW_JIT_MAX_PARAMS]; /* 512  overflow slots or expanded import arguments */
} CwJitCtx;

_Static_assert(offsetof(CwJitCtx, h_host_call) == 496, "host callback");
_Static_assert(offsetof(CwJitCtx, host_ud) == 504, "host data");
_Static_assert(offsetof(CwJitCtx, reserved) + 16 == 216, "JCTX_H_LAZY");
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

/* A compiled module image: instance-independent (all instance state is reached through x28), so
 * one image serves every instance of the same bytes, and position-independent at any address that
 * is a multiple of 4 KiB. The code of each function depends on the module and the CPU features
 * only: not on the number of threads or on timing. Those change where a function is placed. */
typedef struct CwJitImage {
    uint32_t *code;       /* W^X mapping (R-X except while compiling) */
    size_t code_bytes;
    uint32_t meta[CW_JIT_META_WORDS];
    uint8_t fp_results[CW_JIT_MAX_FUNCS];
    uint64_t fp_params[CW_JIT_MAX_FUNCS];
    uint32_t status;      /* WASM_OK or the compile error */
    uint64_t hash;
    size_t wasm_len;
    uint64_t vm_words;    /* cache key: v128 globals end at the top of the VM buffer */
    uint8_t *wasm_copy;   /* cache key */
    unsigned refs;
    uint32_t *work;       /* compiler state of a lazy image, NULL once every function is compiled */
    size_t work_words;
    uint64_t narrow[CW_JIT_MAX_TYPES]; /* i32/f32 slots by canonical type; last, because it is mostly unused */
} CwJitImage;

/* How an image is compiled. One compiler and one kind of code; only the moment and the thread differ.
 *
 *   CW_JIT_LAZY=1      compile each function on its first call (Darwin; elsewhere the code mapping
 *                      is never writable again once it is executable, so this is ignored)
 *   CW_JIT_EAGER=1     compile everything up front. This is the default and overrides CW_JIT_LAZY
 *   CW_JIT_THREADS=N   threads for eager compilation, 1..16. Default min(8, CPUs), and fewer for
 *                      small modules; 1 compiles serially on the calling thread
 *   CW_JIT_FORCE_THREADS=1  use them (at least two) for any module: for tests, whose modules
 *                      are too small to be worth a thread
 *   CW_JIT_NO_LSE=1    compile Wasm atomics to ARMv8.0 LDAXR / STLXR loops even when the CPU has
 *                      FEAT_LSE (LDADDAL / CASAL / SWPAL); read once per process */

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
    const uint8_t *loaded;   /* module bytes validated by the last cw_jit_load, or NULL */
    size_t loaded_len;
} CwJit;

/* Instance lifecycle. cw_jit_load validates + instantiates (runs the start function in the
 * interpreter, exactly like clever_wasm_load); cw_jit_compile attaches a native image
 * (cached per module bytes). Both return WASM_OK (0) or a clever-wasm error code.
 * cw_jit_compile does not validate again when it gets the buffer cw_jit_load has just
 * validated, which therefore must not change in between. */
int cw_jit_init(CwJit *j, uint64_t vm_words, uint64_t mem_len);
uint32_t cw_jit_load(CwJit *j, const uint8_t *wasm, size_t len);
uint32_t cw_jit_compile(CwJit *j, const uint8_t *wasm, size_t len);
void cw_jit_free(CwJit *j);
/* The stack this thread runs on from now, for embedders with stacks of their own (fibers): call it
 * after every switch. Without it native code uses only a little of a stack that is not the thread's. */
void cw_jit_stack_bounds(void *lo, size_t size);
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
/* Whether `func` has native code. Yes for a lazy function until its first call has shown otherwise. */
int cw_jit_native(const CwJit *j, uint32_t func);
/* Why function f runs in the interpreter (CW_WHY_*), CW_WHY_NATIVE when it does not. */
uint32_t cw_jit_why(const CwJit *j, uint32_t f);
/* One line per reason and, of the functions the interpreter runs, the largest: for --stats. */
void cw_jit_print_interpreted(const CwJit *j, uint32_t first, FILE *out);
/* Compile whatever is still lazy, for a host that copies or inspects the code. */
uint32_t cw_jit_finish(CwJit *j);

/* Prepared unmetered call. Preparation returns zero on success. Keep the
 * handle unchanged and use it only with the same instance until reset,
 * reload, recompilation or free. Signatures outside the native limits use the interpreter.
 * Preparation compiles nothing: the first call of a lazy function does, and updates the handle. */
typedef struct {
    uint64_t i32_mask;
    uint32_t func, nparams, nresults, native, fp_results, lazy;
    uint64_t fp_params;
    void *entry;        /* NULL when there is no callable JIT entry */
    const void *direct; /* entry of a pure leaf as a C function, or NULL */
} CwJitFn;

int cw_jit_prepare(const CwJit *j, uint32_t func, CwJitFn *out);
uint32_t cw_jit_call_fn(CwJit *j, CwJitFn *fn, const uint64_t *args, uint32_t nargs,
                        uint64_t *results, uint32_t *nresults);

/* Image cache (jit_cache.c) and raw image build (jit_host.c). */
const CwJitImage *cw_jit_cache_get(const uint8_t *wasm, size_t len, const uint64_t *vm, uint64_t vm_words);
const CwJitImage *cw_jit_cache_get_loaded(const uint8_t *wasm, size_t len, const uint64_t *vm, uint64_t vm_words);
void cw_jit_cache_release(const CwJitImage *img);
void cw_jit_cache_clear(void);
int cw_jit_image_build(CwJitImage *img, const uint8_t *wasm, size_t len, const uint64_t *vm, uint64_t vm_words);
/* The same two for bytes that clever_wasm_load validated when it filled `vm`. */
int cw_jit_image_build_loaded(CwJitImage *img, const uint8_t *wasm, size_t len, const uint64_t *vm, uint64_t vm_words);
void cw_jit_image_free(CwJitImage *img);

#ifdef __cplusplus
}
#endif
#endif
