/* CleverBox's fourth mode: Linux 7.3.8 compiled ahead of time, with no executable memory at all.
 *
 * The kernel's WebAssembly was turned into C by wasm2c and into ARM64 by clang (libunkernel_aot.a,
 * made outside this repository; tools/build_cleverbox.sh). This file puts that kernel in the place
 * of the JIT, below the same machine as in the other modes: jit/unkernel_host.c reaches its engine
 * only through the cw_jit_* and kw_* functions, and here they are. So this mode has the same disks,
 * display, input, network and snapshots, and a machine saved in one mode goes on in another.
 *
 * Guest programs run in the kernel's own AArch64 interpreter, which is compiled code as well: the
 * host offers it no JIT. Nothing asks for executable memory. PROT_EXEC and MAP_JIT are 0 in this
 * file, the binary is signed without the JIT entitlement, and `stats` counts what the process
 * really has mapped (exec_audit in cleverbox_linux.c). The 3D renderer is compiled ahead of time too
 * (desktop/cleverbox_virgl_aot.c).
 */
#define _DARWIN_C_SOURCE
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#undef PROT_EXEC
#undef MAP_JIT
#define PROT_EXEC 0
#define MAP_JIT 0
#define pthread_jit_write_protect_np(on) ((void)(on))

/* A task's stack: the runner plans 256 KiB for JIT code, and clang's frames are larger. Its stacks
 * are made here with 1 MiB more below what it asks for, and the guard below that. */
#define AOT_STACK_MAP (320u << 10)
#define AOT_STACK_GUARD (64u << 10)
#define AOT_STACK_MORE (1u << 20)
static void *aot_mmap(void *at, size_t n, int prot, int flags, int fd, off_t off) {
    if (n != AOT_STACK_MAP || at || fd >= 0) return mmap(at, n, prot, flags, fd, off);
    uint8_t *p = mmap(NULL, n + AOT_STACK_MORE, prot, flags, fd, off);
    if (p == MAP_FAILED) return p;
    if (mprotect(p, AOT_STACK_GUARD, PROT_NONE)) { munmap(p, n + AOT_STACK_MORE); return MAP_FAILED; }
    return p + AOT_STACK_MORE;
}
static int aot_munmap(void *at, size_t n) {
    return n == AOT_STACK_MAP ? munmap((uint8_t *)at - AOT_STACK_MORE, n + AOT_STACK_MORE) : munmap(at, n);
}
static int aot_mprotect(void *at, size_t n, int prot) {
    return n == AOT_STACK_GUARD && prot == PROT_NONE ? 0 : mprotect(at, n, prot); /* the stack's old guard */
}
#define mmap aot_mmap
#define munmap aot_munmap
#define mprotect aot_mprotect

#define CLEVERBOX_AOT 1
#include "cleverbox_linux.c"

_Static_assert(FIBER_TOTAL_SIZE == AOT_STACK_MAP && FIBER_GUARD_SIZE == AOT_STACK_GUARD, "the runner's stacks");

#include "unk.h"

extern const uint8_t cbx_bundle_initrd[], cbx_bundle_initrd_end[];
extern const char cbx_bundle_cmdline[], cbx_bundle_sha256[];

/* ---- an instance of the kernel for each virtual CPU, all on one memory ---- */
typedef struct AotCpu AotCpu;
struct w2c_env { AotCpu *cpu; };
struct w2c_unkernel { Vcpu *v; };
struct w2c_wasi__snapshot__preview1 { Vcpu *v; };
struct AotCpu {
    w2c_unk inst;
    wasm_rt_shared_memory_t mem;
    struct w2c_env env;
    struct w2c_unkernel unk;
    struct w2c_wasi__snapshot__preview1 wasi;
};
enum { AOT_START, AOT_FORK, AOT_RESUME, AOT_CPU_ENTRY, AOT_CPU_RESUME };
enum { GLOBAL_IRQS, GLOBAL_INIT_FLAG };

static _Thread_local Vcpu *aot_vcpu;

wasm_rt_shared_memory_t *w2c_env_memory(struct w2c_env *env) { return &env->cpu->mem; }

void virgl_aot_trap(int code); /* desktop/cleverbox_virgl_aot.c: returns if the renderer does not run */
void __attribute__((noreturn)) cbx_wasm_trap(wasm_rt_trap_t code) {
    virgl_aot_trap((int)code);
    if (!aot_vcpu) { log_err("the kernel trapped while it was set up (%d)", (int)code); _exit(EXIT_HOST); }
    leave(aot_vcpu, EXIT_HOST, "the kernel trapped: %s", wasm_rt_strerror(code));
}

static uint64_t aot_call(Vcpu *v, uint32_t func, const uint64_t *args, uint32_t np, uint32_t nr) {
    uint64_t res[8] = {0};
    uint32_t trap = host_call(v, func, args, np, res, nr);
    if (trap) leave(v, EXIT_HOST, "the kernel trapped in an import (%u)", trap);
    return res[0];
}
/* The futex instructions, which the AOT build lowers to imports. The other atomics are compiled. */
static uint32_t aot_futex(Vcpu *v, uint32_t op, uint32_t addr, uint64_t a, uint64_t b) {
    uint64_t res = 0;
    uint32_t trap = us_atomic_call(&v->sb->bus, v->jit.mem, v->jit.ctx->reserved[0], (const uint64_t[]){op, addr, a, b}, &res);
    if (v->sb->bus.stopping) leave(v, 0, NULL);
    if (trap) leave(v, EXIT_HOST, "the kernel trapped in an atomic wait (%u)", trap);
    return (uint32_t)res;
}

#include "aot_imports.inc"

#define AOT_IMPORTS (sizeof aot_import_names / sizeof *aot_import_names)
_Static_assert(AOT_IMPORTS <= MAX_IMPORTS, "imports");

/* ---- what the runner calls its engine ---- */
int cw_jit_init(CwJit *j, uint64_t vm_words, uint64_t mem_len) {
    memset(j, 0, sizeof *j);
    j->block_bytes = (CW_JIT_CTX_WORDS + vm_words) * 8;
    j->block = mmap(NULL, j->block_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    j->mem = mmap(NULL, (8ull << 30) + WASM_PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (j->block == MAP_FAILED || j->mem == MAP_FAILED) return -1;
    j->ctx = (CwJitCtx *)(void *)j->block;
    j->vm = j->block + CW_JIT_CTX_WORDS;
    j->vm_words = vm_words;
    j->ctx->mem = j->mem;
    j->ctx->mem_len = j->mem_len = mem_len;
    return 0;
}

int cw_jit_set_mem_pages(CwJit *j, uint32_t pages) {
    uint64_t bytes = (uint64_t)pages * WASM_PAGE;
    if (bytes > j->mem_len || mprotect(j->mem, bytes, PROT_READ | PROT_WRITE)) return -1;
    j->ctx->reserved[0] = bytes;
    j->vm[VM_MEM_PAGES] = pages;
    return 0;
}

void cw_jit_set_host_fn(CwJit *j, CwHostFn fn, void *ud) {
    j->ctx->h_host_call = fn;
    j->ctx->host_ud = ud;
}

/* The first preparation makes the instance: by then the memory is mapped, so that the kernel's start
 * function fills a new one and finds the flag that says "already filled" in a restored one. */
int cw_jit_prepare(const CwJit *j, uint32_t func, CwJitFn *out) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, wasm_rt_init);
    *out = (CwJitFn){.func = func, .nparams = func == AOT_FORK ? 2 : func == AOT_CPU_ENTRY || func == AOT_CPU_RESUME};
    if (j->ctx->reserved[1]) return 0;
    Vcpu *v = j->ctx->host_ud;
    AotCpu *a = calloc(1, sizeof *a);
    if (!a) return -1;
    const uint32_t pages = (uint32_t)(j->ctx->reserved[0] / WASM_PAGE);
    a->mem.data = (void *)j->mem;
    a->mem.data_end = (void *)(j->mem + (8ull << 30) + WASM_PAGE);
    a->mem.page_size = WASM_PAGE;
    a->mem.pages = a->mem.max_pages = pages; /* the kernel never grows its memory */
    a->mem.size = j->ctx->reserved[0];
    pthread_mutex_init(&a->mem.mem_lock, NULL);
    a->env.cpu = a;
    a->unk.v = a->wasi.v = v;
    wasm2c_unk_instantiate(&a->inst, &a->env, &a->unk, &a->wasi);
    j->vm[VM_GLOBALS + GLOBAL_IRQS] = *w2c_unk_wasm_host_irqs(&a->inst);
    j->vm[VM_GLOBALS + GLOBAL_INIT_FLAG] = *w2c_unk_0x5F_wasm_init_memory_flag(&a->inst);
    j->ctx->reserved[1] = (uint64_t)(uintptr_t)a;
    return 0;
}

uint32_t cw_jit_call_fn(CwJit *j, const CwJitFn *fn, const uint64_t *args, uint32_t nargs, uint64_t *results, uint32_t *nresults) {
    AotCpu *a = (AotCpu *)(uintptr_t)j->ctx->reserved[1];
    (void)nargs; (void)results;
    *nresults = 0;
    aot_vcpu = a->unk.v; /* a task stays on its CPU's thread */
    switch (fn->func) {
    case AOT_START: w2c_unk_0x5Fstart(&a->inst); break;
    case AOT_FORK: w2c_unk_ret_from_fork(&a->inst, args[0], args[1]); break;
    case AOT_RESUME: w2c_unk_kw_resume(&a->inst); break;
    case AOT_CPU_ENTRY: w2c_unk_kw_secondary_entry(&a->inst, args[0]); break;
    case AOT_CPU_RESUME: w2c_unk_kw_secondary_resume(&a->inst, args[0]); break;
    default: return 1;
    }
    return 0;
}

void cw_jit_free(CwJit *j) {
    AotCpu *a = j->ctx ? (AotCpu *)(uintptr_t)j->ctx->reserved[1] : NULL;
    if (a) { wasm2c_unk_free(&a->inst); free(a); }
    if (j->mem && j->mem != MAP_FAILED) munmap(j->mem, (8ull << 30) + WASM_PAGE);
    if (j->block && j->block != MAP_FAILED) munmap(j->block, j->block_bytes);
    memset(j, 0, sizeof *j);
}

/* The kernel is part of this binary. The runner maps the first contents of some ranges from a file:
 * here that file is empty, and the kernel's start function fills its memory. */
static int aot_module_open(Module *m) {
    memset(m, 0, sizeof *m);
    CacheHeader *h = &m->h;
    double t = now_ms();
    if (strlen(cbx_bundle_sha256) != 64) return -1;
    for (int i = 0; i < 32; i++) {
        unsigned byte;
        if (sscanf(cbx_bundle_sha256 + 2 * i, "%2x", &byte) != 1) return -1;
        h->sha[i] = (uint8_t)byte;
    }
    h->smp = 1; /* the AOT kernel is the SMP one, also for one CPU */
    h->nimports = AOT_IMPORTS;
    for (uint32_t i = 0; i < AOT_IMPORTS; i++)
        h->imports[i] = (uint8_t)classify_import(aot_import_names[i][0], (uint32_t)strlen(aot_import_names[i][0]), aot_import_names[i][1],
                                                 (uint32_t)strlen(aot_import_names[i][1]));
    h->f_start = AOT_START;
    h->f_fork = AOT_FORK;
    h->f_resume = AOT_RESUME;
    h->f_cpu_entry = AOT_CPU_ENTRY;
    h->f_cpu_resume = AOT_CPU_RESUME;
    h->g_irqs = GLOBAL_IRQS;
    h->g_init_flag = GLOBAL_INIT_FLAG;
    h->init_pages = 1;
    h->max_pages = 65536;
    snprintf(h->cmdline, sizeof h->cmdline, "%s", cbx_bundle_cmdline);
    h->image_off = 0;
    h->vm_off = align_up(sizeof(CwJitImage), ALIGN_FILE);
    h->ram_off = h->vm_off + ALIGN_FILE;
    h->ram_bytes = WASM_PAGE;
    h->total = h->ram_off + h->ram_bytes;
    char name[] = "/tmp/cleverbox-aot.XXXXXX";
    if ((m->fd = mkstemp(name)) < 0) return -1;
    unlink(name);
    if (ftruncate(m->fd, (off_t)h->total)) return -1;
    m->text_fd = -1;
    m->text = (const uint8_t *)"";
    m->thunks = calloc(1, THUNKS_BYTES);
    if (!m->thunks) return -1;
    m->initrd = cbx_bundle_initrd;
    m->initrd_len = (size_t)(cbx_bundle_initrd_end - cbx_bundle_initrd);
    m->warm = 1;
    m->open_ms = now_ms() - t;
    return 0;
}

/* The rest of the engine's interface is the JIT's alone and is never reached here. */
int cw_jit_native(const CwJit *j, uint32_t func) { (void)j; (void)func; return 1; }
uint32_t cw_jit_load(CwJit *j, const uint8_t *wasm, size_t len) { (void)j; (void)wasm; (void)len; return 1; }
uint32_t cw_jit_compile(CwJit *j, const uint8_t *wasm, size_t len) { (void)j; (void)wasm; (void)len; return 1; }
void cw_jit_cache_clear(void) {}
uint32_t cw_jit_arm_features(void) { return 0; }
uint32_t clever_wasm_code_len(const uint64_t *vm, uint64_t n) { (void)vm; (void)n; return 0; }
uint32_t clever_wasm_find_export(const uint8_t *wasm, uint64_t len, const uint64_t *vm, uint64_t n, const uint8_t *name, uint64_t name_len) {
    (void)wasm; (void)len; (void)vm; (void)n; (void)name; (void)name_len;
    return UINT32_MAX;
}
/* No JIT for guest programs: kwemu hears that this host has none. */
static char aot_no_jit;
KwJit *kw_jit_create(CwJit *jit, int disabled, KwSlots slots, uint32_t start, uint32_t words) {
    (void)jit; (void)disabled; (void)slots; (void)start; (void)words;
    return (KwJit *)(void *)&aot_no_jit;
}
uint32_t kw_host_jit_caps(const KwJit *kw) { (void)kw; return 0; }
int kw_host_jit_compile(KwJit *kw, uint64_t ptr, uint64_t len, uint32_t slot, uint32_t flags) {
    (void)kw; (void)ptr; (void)len; (void)slot; (void)flags;
    return -1;
}
void kw_host_jit_free(KwJit *kw, uint32_t slot) { (void)kw; (void)slot; }
void kw_jit_destroy(KwJit *kw, int report) { (void)kw; (void)report; }
