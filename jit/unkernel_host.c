/* clever-wasm native Linux (unkernel.wasm) host runner.
 *
 * Boots a real Linux 7.3.8 kernel + kwemu AArch64 emulator + BusyBox initramfs
 * (unkernel.wasm) directly on cleverWASM's formally verified JIT with native fiber
 * context switching (256 KiB mmap stacks + guard page):
 *
 *   Apple Silicon macOS   ARM64 JIT + jit/fiber_arm64.S + kwemu host-JIT bridge
 *   Linux AArch64         ARM64 JIT + jit/fiber_arm64.S (kwemu bridge reports caps=0)
 *   Linux x86_64 (Zen 5)  x86_64 JIT + jit/fiber_x86_64.S (kwemu bridge reports caps=0)
 *
 * kwemu probes kw_host_jit_caps(); with caps=0 the guest's own AArch64 interpreter runs,
 * exactly as with --no-kwemu-jit on macOS. The bridge emits ARM64 code into the Darwin
 * MAP_JIT image and is therefore only built for Apple Silicon.
 */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#elif !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__x86_64__)
#include "x86_64_jit.h"
#define CW_UNK_ARCH "x86_64"
#elif defined(__aarch64__)
#include "arm64_jit.h"
#define CW_UNK_ARCH "ARM64"
#else
#error "unkernel_host supports AArch64 (macOS, Linux) and x86_64 (Linux) hosts"
#endif
#if defined(__APPLE__) && defined(__aarch64__)
#define CW_UNK_KWEMU_JIT 1
#include "unkernel_kwemu_jit.h"
#endif
#include "cw_interp.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#if defined(__linux__) && !defined(__ANDROID__)
#include <sys/syscall.h>
#endif
#include <time.h>
#include <unistd.h>

/* ---- Fiber assembly helpers (jit/fiber_arm64.S, jit/fiber_x86_64.S) ----
 * fiber_arm64.S spells its symbols the Mach-O way (leading underscore); ELF C symbols have
 * none, so bind to those names explicitly on Linux AArch64. */
#if defined(__aarch64__) && !defined(__APPLE__)
extern void cw_fiber_switch(void **save_sp, void *new_sp) __asm__("_cw_fiber_switch");
extern void cw_fiber_trampoline(void) __asm__("_cw_fiber_trampoline");
#else
extern void cw_fiber_switch(void **save_sp, void *new_sp);
extern void cw_fiber_trampoline(void);
#endif

/* Per-fiber interpreter call depth and value-stack base saved across switch_to. */
#if defined(__x86_64__)
#define CTX_DEPTH(c) ((c)->depth)
#define CTX_VFP(c) ((c)->vfp)
#define CW_CODE_BYTES(img) ((double)(img)->meta[CW_META_BYTES])
#else
#define CTX_DEPTH(c) ((c)->reserved[25])
#define CTX_VFP(c) ((c)->reserved[26])
#define CW_CODE_BYTES(img) ((double)(img)->meta[CW_META_WORDS] * 4.0)
#endif

#if !CW_UNK_KWEMU_JIT
/* No host JIT for guest AArch64 blocks on this host: kwemu keeps interpreting them. */
typedef struct KwJit { int unused; } KwJit;
static KwJit kw_unavailable;
static KwJit *kw_jit_create(CwJit *jit, int disabled) { (void)jit; (void)disabled; return &kw_unavailable; }
static uint32_t kw_host_jit_caps(const KwJit *kw) { (void)kw; return 0; }
static int kw_host_jit_compile(KwJit *kw, uint64_t ptr, uint64_t len, uint32_t slot, uint32_t flags) {
    (void)kw; (void)ptr; (void)len; (void)slot; (void)flags;
    return -1;
}
static void kw_host_jit_free(KwJit *kw, uint32_t slot) { (void)kw; (void)slot; }
static void kw_jit_destroy(KwJit *kw) {
    (void)kw;
    fprintf(stderr, "  kwemu JIT:      caps=0 (host JIT bridge is Apple Silicon only; guest interpreter)\n");
}
#endif

#define FIBER_STACK_SIZE  (256u * 1024u)
#define FIBER_GUARD_SIZE  (16u * 1024u)
#define FIBER_TOTAL_SIZE  (FIBER_GUARD_SIZE + FIBER_STACK_SIZE)
#define FIBER_POOL_MAX    64
#define FIBER_MAP_CAP     1024 /* open-addressed hash table of parked tasks */

#define WASI_ESUCCESS 0u
#define WASI_EAGAIN   6u
#define WASI_EBADF    8u
#define WASI_EFAULT   21u
#define WASI_EINVAL   28u
#define WASI_ENOENT   44u
#define WASI_ENOSYS   52u

#define ENODEV_VAL    19

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static uint64_t clock_ns(clockid_t clk) {
    struct timespec ts;
    clock_gettime(clk, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ---- Fiber pool & task map ---- */
typedef struct Fiber {
    void *base;       /* mmap base (includes guard page) */
    void *sp;         /* saved stack pointer when parked */
    struct Fiber *next_free;
} Fiber;

typedef struct {
    uint64_t key;     /* Linux task_struct pointer (0 = empty, 1 = tombstone) */
    Fiber *fiber;
} FiberEntry;

/* ---- Import dispatch table (parsed dynamically from Wasm Import section) ---- */
typedef enum {
    IMP_UNKNOWN = 0,
    IMP_KW_CAPS,
    IMP_KW_COMPILE,
    IMP_KW_FREE,
    IMP_SWITCH_TO,
    IMP_SNAPSHOT_POINT,
    IMP_DUMP_STACKTRACE,
    IMP_RANDOM_GET,
    IMP_CLOCK_TIME_GET,
    IMP_PROC_EXIT,
    IMP_FD_WRITE,
    IMP_FD_READ,
    IMP_POLL_ONE_OFF,
    IMP_SCHED_YIELD,
    IMP_ARGS_SIZES_GET,
    IMP_ARGS_GET,
    IMP_FD_PRESTAT_GET,
    IMP_FD_PRESTAT_DIR_NAME,
    IMP_PATH_OPEN,
    IMP_FD_CLOSE,
    IMP_FD_FILESTAT_GET,
    IMP_RET_ZERO,
    IMP_RET_ENODEV_I32,
    IMP_RET_ENODEV_I64,
} ImpKind;

typedef struct UnkernelHost {
    CwJit *jit;
    KwJit *kw;
    CwJitFn fn_start;
    CwJitFn fn_ret_from_fork;

    ImpKind imports[256];
    uint32_t num_imports;

    /* Embedded or overridden initrd & cmdline */
    const uint8_t *initrd;
    size_t initrd_len;
    int initrd_open;
    size_t initrd_pos;
    char cmdline[1024];

    /* Console input queue (for --cmd automated execution) */
    char *script_cmd;
    const char *prompt_match;
    int prompt_seen;
    double t_boot_start;
    double t_prompt_ms;
    double t_cmd_inject_ms;

    char in_buf[65536];
    size_t in_head;
    size_t in_tail;
    int use_stdin;
    int stdin_eof;

    /* Rolling tail of console output for prompt detection */
    char out_tail[256];
    size_t out_tail_len;

    /* Fiber scheduler state */
    void *main_sp;
    Fiber *cur_fiber;
    Fiber *dead_fiber;
    Fiber *free_pool;
    int free_count;
    FiberEntry map[FIBER_MAP_CAP];

    /* Handoff registers across fiber_switch */
    uint64_t switch_from_task;
    uint64_t fork_prev;
    uint64_t fork_next;
    uint64_t switch_count;
    uint64_t fork_count;

    /* Exit / error state */
    int exited;
    uint32_t exit_code;
    uint32_t trap_rc;
    char trap_msg[256];

    /* Timeout */
    double deadline_ms;
} UnkernelHost;


/* ---- Fiber allocation & map ---- */
static Fiber *fiber_alloc(UnkernelHost *h) {
    if (h->free_pool) {
        Fiber *f = h->free_pool;
        h->free_pool = f->next_free;
        h->free_count--;
        f->next_free = NULL;
        f->sp = NULL;
        return f;
    }
    void *mem = mmap(NULL, FIBER_TOTAL_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mem == MAP_FAILED) return NULL;
    mprotect(mem, FIBER_GUARD_SIZE, PROT_NONE);
    Fiber *f = (Fiber *)calloc(1, sizeof *f);
    if (!f) {
        munmap(mem, FIBER_TOTAL_SIZE);
        return NULL;
    }
    f->base = mem;
    return f;
}

static void fiber_recycle(UnkernelHost *h, Fiber *f) {
    if (!f) return;
    if (h->free_count < FIBER_POOL_MAX) {
        f->next_free = h->free_pool;
        h->free_pool = f;
        h->free_count++;
    } else {
        munmap(f->base, FIBER_TOTAL_SIZE);
        free(f);
    }
}

static void fiber_reap_dead(UnkernelHost *h) {
    if (h->dead_fiber) {
        Fiber *d = h->dead_fiber;
        h->dead_fiber = NULL;
        fiber_recycle(h, d);
    }
}

static void fiber_init_stack(Fiber *f, void (*entry)(void *), void *arg) {
    uint8_t *top = (uint8_t *)f->base + FIBER_TOTAL_SIZE;
#if defined(__x86_64__)
    /* Frame popped by cw_fiber_switch (jit/fiber_x86_64.S), lowest address first:
     * [mxcsr | x87 cw], r15, r14, r13, r12, rbx, rbp, return address. The trampoline then
     * runs with rsp = top (16-byte aligned) and calls entry(arg) from r12 / rbx. */
    uint64_t *frame = (uint64_t *)(top - 64u);
    memset(frame, 0, 64u);
    frame[0] = 0x1F80ull | (0x037Full << 32);             /* SysV default MXCSR, x87 CW */
    frame[4] = (uint64_t)(uintptr_t)arg;                  /* r12 */
    frame[5] = (uint64_t)(uintptr_t)entry;                /* rbx */
    frame[6] = 0;                                         /* rbp: end of frame chain */
    frame[7] = (uint64_t)(uintptr_t)cw_fiber_trampoline;  /* ret */
    f->sp = frame;
#else
    uint64_t *frame = (uint64_t *)(top - 160u);
    memset(frame, 0, 160u);
    frame[0] = (uint64_t)(uintptr_t)entry;               /* x19 */
    frame[1] = (uint64_t)(uintptr_t)arg;                 /* x20 */
    frame[10] = 0;                                       /* x29 */
    frame[11] = (uint64_t)(uintptr_t)cw_fiber_trampoline;/* x30 */
    f->sp = frame;
#endif
}

static inline uint32_t task_hash(uint64_t k) {
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    return (uint32_t)k & (FIBER_MAP_CAP - 1u);
}

static void map_put(UnkernelHost *h, uint64_t task, Fiber *f) {
    uint32_t idx = task_hash(task);
    uint32_t tomb = FIBER_MAP_CAP;
    for (uint32_t step = 0; step < FIBER_MAP_CAP; step++) {
        uint32_t i = (idx + step) & (FIBER_MAP_CAP - 1u);
        uint64_t k = h->map[i].key;
        if (k == task) {
            if (h->map[i].fiber && h->map[i].fiber != f) fiber_recycle(h, h->map[i].fiber);
            h->map[i].fiber = f;
            return;
        }
        if (k == 1u && tomb == FIBER_MAP_CAP) tomb = i;
        if (k == 0u) {
            uint32_t dst = (tomb != FIBER_MAP_CAP) ? tomb : i;
            h->map[dst].key = task;
            h->map[dst].fiber = f;
            return;
        }
    }
    fprintf(stderr, "[unkernel_host] fiber map full!\n");
    abort();
}

static Fiber *map_take(UnkernelHost *h, uint64_t task) {
    uint32_t idx = task_hash(task);
    for (uint32_t step = 0; step < FIBER_MAP_CAP; step++) {
        uint32_t i = (idx + step) & (FIBER_MAP_CAP - 1u);
        uint64_t k = h->map[i].key;
        if (k == 0u) return NULL;
        if (k == task) {
            Fiber *f = h->map[i].fiber;
            h->map[i].key = 1u; /* tombstone */
            h->map[i].fiber = NULL;
            return f;
        }
    }
    return NULL;
}

static void map_delete_and_recycle(UnkernelHost *h, uint64_t task) {
    Fiber *old = map_take(h, task);
    if (old) fiber_recycle(h, old);
}

static void host_abort_to_main(UnkernelHost *h, uint32_t exit_code, uint32_t trap_rc, const char *msg) {
    h->exited = 1;
    h->exit_code = exit_code;
    h->trap_rc = trap_rc;
    if (msg) snprintf(h->trap_msg, sizeof h->trap_msg, "%s", msg);
    cw_fiber_switch(NULL, h->main_sp);
}

/* ---- Fiber entry points ---- */
static void fiber_entry_start(void *arg) {
    UnkernelHost *h = (UnkernelHost *)arg;
    uint64_t res[8] = {0};
    uint32_t nres = 0;
    uint32_t rc = cw_jit_call_fn(h->jit, &h->fn_start, NULL, 0, res, &nres);
    char buf[128];
    snprintf(buf, sizeof buf, "_start returned unexpectedly (rc=%u)", rc);
    host_abort_to_main(h, 255, rc, buf);
}

static void fiber_entry_fork(void *arg) {
    UnkernelHost *h = (UnkernelHost *)arg;
    fiber_reap_dead(h);
    uint64_t args[2] = { h->fork_prev, h->fork_next };
    uint64_t res[8] = {0};
    uint32_t nres = 0;
#if defined(__x86_64__)
    /* x86_64 JIT code counts call depth / value-stack use in the context itself, so a new
     * task would otherwise inherit (and keep stacking on) its creator's depth. A fresh fiber
     * has an empty Wasm stack; switch_to restores every parked fiber's own values. */
    CTX_DEPTH(h->jit->ctx) = 0;
    CTX_VFP(h->jit->ctx) = 0;
#endif
    /* Fresh fiber starts with clean depth/vfp inside nested_call -> trampoline */
    uint32_t rc = cw_jit_call_fn(h->jit, &h->fn_ret_from_fork, args, 2, res, &nres);
    char buf[128];
    snprintf(buf, sizeof buf, "ret_from_fork returned unexpectedly (rc=%u)", rc);
    host_abort_to_main(h, 255, rc, buf);
}

/* ---- Host entropy for WASI random_get ---- */
static int host_random(uint8_t *buf, size_t len) {
#if defined(__APPLE__) || defined(__ANDROID__) || defined(__FreeBSD__) || defined(__OpenBSD__)
    arc4random_buf(buf, len);
    return 0;
#else
    /* glibc < 2.36 and musl have no arc4random_buf: use the getrandom(2) syscall directly. */
    while (len) {
        long n = syscall(SYS_getrandom, buf, len < 33554431u ? len : 33554431u, 0u);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        buf += n;
        len -= (size_t)n;
    }
    return 0;
#endif
}

/* ---- Linear memory helpers ---- */
static inline int mem_ok(CwJit *j, uint64_t off, uint64_t len) {
    uint64_t active = j->ctx->reserved[0];
    return off <= active && len <= active - off;
}

static inline void put_u16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static inline void put_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static inline void put_u64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static inline uint16_t get_u16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t get_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t get_u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

/* ---- Console script queue ---- */
static void queue_input_str(UnkernelHost *h, const char *s) {
    size_t n = strlen(s);
    for (size_t i = 0; i < n; i++) {
        if (h->in_tail < sizeof(h->in_buf)) h->in_buf[h->in_tail++] = s[i];
    }
}

static size_t queue_available(const UnkernelHost *h) {
    return h->in_tail - h->in_head;
}

static void check_prompt_output(UnkernelHost *h, const uint8_t *data, size_t len) {
    if (h->prompt_seen || !h->prompt_match || !h->prompt_match[0]) return;
    for (size_t i = 0; i < len; i++) {
        if (h->out_tail_len < sizeof(h->out_tail) - 1) {
            h->out_tail[h->out_tail_len++] = (char)data[i];
        } else {
            memmove(h->out_tail, h->out_tail + 1, sizeof(h->out_tail) - 2);
            h->out_tail[sizeof(h->out_tail) - 2] = (char)data[i];
        }
        h->out_tail[h->out_tail_len] = '\0';
        if (strstr(h->out_tail, h->prompt_match)) {
            h->prompt_seen = 1;
            h->t_prompt_ms = now_ms() - h->t_boot_start;
            if (h->script_cmd) {
                h->t_cmd_inject_ms = now_ms();
                queue_input_str(h, h->script_cmd);
                queue_input_str(h, "\npoweroff -f\n");
            }
            break;
        }
    }
}

static int stdin_is_ready(UnkernelHost *h, int timeout_ms) {
    if (queue_available(h) > 0) return 1;
    if (!h->use_stdin || h->stdin_eof) return 0;
    struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
    int r = poll(&pfd, 1, timeout_ms);
    if (r > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) return 1;
    return 0;
}

/* ---- Host import dispatcher ---- */
static uint32_t unkernel_host_call(void *ud, uint32_t func_idx, const uint64_t *args,
                                   uint32_t nargs, uint64_t *results, uint32_t nresults) {
    UnkernelHost *h = (UnkernelHost *)ud;
    CwJit *j = h->jit;
    uint8_t *mem = j->mem;

    if (h->deadline_ms > 0.0 && now_ms() >= h->deadline_ms) {
        host_abort_to_main(h, 124, 0, "timeout reached");
    }

    ImpKind kind = (func_idx < h->num_imports) ? h->imports[func_idx] : IMP_UNKNOWN;
    switch (kind) {
    case IMP_KW_CAPS:
        if (nargs || nresults != 1) return 21;
        results[0] = kw_host_jit_caps(h->kw);
        return 0;
    case IMP_KW_COMPILE:
        if (nargs != 4 || nresults != 1) return 21;
        results[0] = (uint32_t)kw_host_jit_compile(h->kw, args[0], args[1], args[2], args[3]);
        return 0;
    case IMP_KW_FREE:
        if (nargs != 1 || nresults) return 21;
        kw_host_jit_free(h->kw, args[0]);
        return 0;
    case IMP_SWITCH_TO: {
        uint64_t prev = args[0];
        uint64_t next = args[1];
        uint32_t is_new = (uint32_t)args[2];
        uint32_t prev_dead = (uint32_t)args[3];

        CwJitCtx *ctx = j->ctx;
        uint64_t saved_entry_sp = ctx->entry_sp;
        uint64_t saved_depth    = CTX_DEPTH(ctx);
        uint64_t saved_vfp      = CTX_VFP(ctx);

        Fiber *prev_f = h->cur_fiber;
        Fiber *next_f = NULL;

        if (is_new) {
            /* A parked task resumes on a fresh stack (park.c). */
            map_delete_and_recycle(h, next);
            next_f = fiber_alloc(h);
            if (!next_f) host_abort_to_main(h, 255, 22, "fiber_alloc failed");
            fiber_init_stack(next_f, fiber_entry_fork, h);
            h->fork_prev = prev;
            h->fork_next = next;
            h->fork_count++;
        } else {
            next_f = map_take(h, next);
            if (!next_f) {
                char msg[128];
                snprintf(msg, sizeof msg, "switch to unknown task 0x%llx", (unsigned long long)next);
                host_abort_to_main(h, 255, 22, msg);
            }
        }

        if (prev_dead) {
            h->dead_fiber = prev_f;
        } else {
            map_put(h, prev, prev_f);
        }

        h->switch_from_task = prev;
        h->cur_fiber = next_f;
        h->switch_count++;

        cw_fiber_switch(prev_dead ? NULL : &prev_f->sp, next_f->sp);

        /* Resumed back on prev_f! */
        fiber_reap_dead(h);
        ctx->entry_sp     = saved_entry_sp;
        CTX_DEPTH(ctx)    = saved_depth;
        CTX_VFP(ctx)      = saved_vfp;
        results[0] = h->switch_from_task;
        return 0;
    }

    case IMP_CLOCK_TIME_GET: {
        uint32_t clk_id = (uint32_t)args[0];
        uint32_t out_ptr = (uint32_t)args[2];
        if (!mem_ok(j, out_ptr, 8)) { results[0] = WASI_EFAULT; return 0; }
        uint64_t ns = (clk_id == 0u) ? clock_ns(CLOCK_REALTIME) : clock_ns(CLOCK_MONOTONIC);
        put_u64(mem + out_ptr, ns);
        results[0] = WASI_ESUCCESS;
        return 0;
    }

    case IMP_RANDOM_GET: {
        uint32_t buf_ptr = (uint32_t)args[0];
        uint32_t buf_len = (uint32_t)args[1];
        if (!mem_ok(j, buf_ptr, buf_len)) { results[0] = WASI_EFAULT; return 0; }
        results[0] = host_random(mem + buf_ptr, buf_len) ? WASI_EFAULT : WASI_ESUCCESS;
        return 0;
    }

    case IMP_PROC_EXIT: {
        uint32_t code = (uint32_t)args[0];
        host_abort_to_main(h, code, 0, NULL);
        return 0;
    }

    case IMP_FD_WRITE: {
        uint32_t fd = (uint32_t)args[0];
        uint32_t iovs = (uint32_t)args[1];
        uint32_t iovs_len = (uint32_t)args[2];
        uint32_t nwritten_ptr = (uint32_t)args[3];
        if (fd != 1u && fd != 2u) { results[0] = WASI_EBADF; return 0; }
        if (!mem_ok(j, iovs, (uint64_t)iovs_len * 8u) || !mem_ok(j, nwritten_ptr, 4)) {
            results[0] = WASI_EFAULT; return 0;
        }
        FILE *out = (fd == 2u) ? stderr : stdout;
        uint32_t total = 0;
        for (uint32_t i = 0; i < iovs_len; i++) {
            uint32_t ptr = get_u32(mem + iovs + i * 8u);
            uint32_t len = get_u32(mem + iovs + i * 8u + 4u);
            if (!mem_ok(j, ptr, len)) { results[0] = WASI_EFAULT; return 0; }
            if (len > 0) {
                fwrite(mem + ptr, 1, len, out);
                if (fd == 1u) check_prompt_output(h, mem + ptr, len);
                total += len;
            }
        }
        fflush(out);
        put_u32(mem + nwritten_ptr, total);
        results[0] = WASI_ESUCCESS;
        return 0;
    }

    case IMP_FD_READ: {
        uint32_t fd = (uint32_t)args[0];
        uint32_t iovs = (uint32_t)args[1];
        uint32_t iovs_len = (uint32_t)args[2];
        uint32_t nread_ptr = (uint32_t)args[3];
        if (!mem_ok(j, iovs, (uint64_t)iovs_len * 8u) || !mem_ok(j, nread_ptr, 4)) {
            results[0] = WASI_EFAULT; return 0;
        }
        if (fd == 4u && h->initrd_open) {
            uint32_t total = 0;
            for (uint32_t i = 0; i < iovs_len && h->initrd_pos < h->initrd_len; i++) {
                uint32_t ptr = get_u32(mem + iovs + i * 8u);
                uint32_t len = get_u32(mem + iovs + i * 8u + 4u);
                if (!mem_ok(j, ptr, len)) { results[0] = WASI_EFAULT; return 0; }
                size_t rem = h->initrd_len - h->initrd_pos;
                size_t take = len < rem ? len : rem;
                if (take > 0) {
                    memcpy(mem + ptr, h->initrd + h->initrd_pos, take);
                    h->initrd_pos += take;
                    total += (uint32_t)take;
                }
            }
            put_u32(mem + nread_ptr, total);
            results[0] = WASI_ESUCCESS;
            return 0;
        }
        if (fd == 0u) {
            uint32_t total = 0;
            if (queue_available(h) > 0) {
                for (uint32_t i = 0; i < iovs_len && queue_available(h) > 0; i++) {
                    uint32_t ptr = get_u32(mem + iovs + i * 8u);
                    uint32_t len = get_u32(mem + iovs + i * 8u + 4u);
                    if (!mem_ok(j, ptr, len)) { results[0] = WASI_EFAULT; return 0; }
                    size_t avail = queue_available(h);
                    size_t take = len < avail ? len : avail;
                    memcpy(mem + ptr, h->in_buf + h->in_head, take);
                    h->in_head += take;
                    total += (uint32_t)take;
                }
                if (h->in_head == h->in_tail) h->in_head = h->in_tail = 0;
                put_u32(mem + nread_ptr, total);
                results[0] = WASI_ESUCCESS;
                return 0;
            }
            if (h->use_stdin && !h->stdin_eof) {
                for (uint32_t i = 0; i < iovs_len; i++) {
                    uint32_t ptr = get_u32(mem + iovs + i * 8u);
                    uint32_t len = get_u32(mem + iovs + i * 8u + 4u);
                    if (!mem_ok(j, ptr, len)) { results[0] = WASI_EFAULT; return 0; }
                    if (len == 0) continue;
                    ssize_t r = read(STDIN_FILENO, mem + ptr, len);
                    if (r > 0) {
                        total += (uint32_t)r;
                        break;
                    } else if (r == 0) {
                        h->stdin_eof = 1;
                        break;
                    } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        results[0] = WASI_EAGAIN;
                        return 0;
                    } else {
                        h->stdin_eof = 1;
                        break;
                    }
                }
                put_u32(mem + nread_ptr, total);
                results[0] = WASI_ESUCCESS;
                return 0;
            }
            results[0] = WASI_EAGAIN;
            return 0;
        }
        results[0] = WASI_EBADF;
        return 0;
    }

    case IMP_POLL_ONE_OFF: {
        uint32_t in_ptr = (uint32_t)args[0];
        uint32_t out_ptr = (uint32_t)args[1];
        uint32_t nsubs = (uint32_t)args[2];
        uint32_t nevents_ptr = (uint32_t)args[3];
        if (nsubs == 0) { results[0] = WASI_EINVAL; return 0; }
        if (!mem_ok(j, in_ptr, (uint64_t)nsubs * 48u) ||
            !mem_ok(j, out_ptr, (uint64_t)nsubs * 32u) ||
            !mem_ok(j, nevents_ptr, 4)) {
            results[0] = WASI_EFAULT; return 0;
        }
        int has_stdin = 0, has_clock = 0;
        uint64_t stdin_ud = 0, clock_ud = 0;
        uint64_t sleep_ns = UINT64_MAX;
        for (uint32_t i = 0; i < nsubs; i++) {
            const uint8_t *s = mem + in_ptr + i * 48u;
            uint64_t ud = get_u64(s + 0);
            uint8_t tag = s[8];
            if (tag == 1u) { /* FD_READ */
                uint32_t fd = get_u32(s + 16);
                if (fd == 0u) { has_stdin = 1; stdin_ud = ud; }
            } else if (tag == 0u) { /* CLOCK */
                uint32_t cid = get_u32(s + 16);
                uint64_t timeout = get_u64(s + 24);
                uint16_t flags = get_u16(s + 40);
                uint64_t rel = timeout;
                if (flags & 1u) {
                    uint64_t now = (cid == 0u) ? clock_ns(CLOCK_REALTIME) : clock_ns(CLOCK_MONOTONIC);
                    rel = (timeout > now) ? (timeout - now) : 0;
                }
                if (!has_clock || rel < sleep_ns) {
                    has_clock = 1;
                    clock_ud = ud;
                    sleep_ns = rel;
                }
            }
        }

        uint32_t nev = 0;
        /* Check stdin / script buffer first (zero-timeout poll MUST report ready stdin!) */
        if (has_stdin && stdin_is_ready(h, 0)) {
            uint8_t *ev = mem + out_ptr + nev * 32u;
            memset(ev, 0, 32);
            put_u64(ev + 0, stdin_ud);
            put_u16(ev + 8, WASI_ESUCCESS);
            ev[10] = 1u; /* FD_READ */
            put_u64(ev + 16, queue_available(h) ? queue_available(h) : 1u);
            nev++;
        } else if (has_clock && sleep_ns == 0) {
            uint8_t *ev = mem + out_ptr + nev * 32u;
            memset(ev, 0, 32);
            put_u64(ev + 0, clock_ud);
            put_u16(ev + 8, WASI_ESUCCESS);
            ev[10] = 0u; /* CLOCK */
            nev++;
        } else {
            /* Blocking wait up to sleep_ns (or poll stdin) */
            if (h->deadline_ms > 0.0) {
                double rem_ms = h->deadline_ms - now_ms();
                if (rem_ms <= 0.0) host_abort_to_main(h, 124, 0, "timeout reached");
                uint64_t cap_ns = (uint64_t)(rem_ms * 1e6);
                if (sleep_ns > cap_ns) sleep_ns = cap_ns;
            }
            if (has_stdin && h->use_stdin && !h->stdin_eof) {
                int ms = (sleep_ns == UINT64_MAX) ? -1 : (int)(sleep_ns / 1000000ull);
                if (ms == 0 && sleep_ns > 0) ms = 1;
                if (stdin_is_ready(h, ms)) {
                    uint8_t *ev = mem + out_ptr + nev * 32u;
                    memset(ev, 0, 32);
                    put_u64(ev + 0, stdin_ud);
                    put_u16(ev + 8, WASI_ESUCCESS);
                    ev[10] = 1u;
                    put_u64(ev + 16, 1u);
                    nev++;
                } else if (has_clock) {
                    uint8_t *ev = mem + out_ptr + nev * 32u;
                    memset(ev, 0, 32);
                    put_u64(ev + 0, clock_ud);
                    put_u16(ev + 8, WASI_ESUCCESS);
                    ev[10] = 0u;
                    nev++;
                }
            } else if (has_clock) {
                if (sleep_ns > 0) {
                    struct timespec req;
                    req.tv_sec = (time_t)(sleep_ns / 1000000000ull);
                    req.tv_nsec = (long)(sleep_ns % 1000000000ull);
                    nanosleep(&req, NULL);
                }
                uint8_t *ev = mem + out_ptr + nev * 32u;
                memset(ev, 0, 32);
                put_u64(ev + 0, clock_ud);
                put_u16(ev + 8, WASI_ESUCCESS);
                ev[10] = 0u;
                nev++;
            }
        }
        put_u32(mem + nevents_ptr, nev);
        results[0] = WASI_ESUCCESS;
        return 0;
    }

    case IMP_SCHED_YIELD:
        results[0] = WASI_ESUCCESS;
        return 0;

    case IMP_ARGS_SIZES_GET: {
        uint32_t argc_ptr = (uint32_t)args[0];
        uint32_t buf_sz_ptr = (uint32_t)args[1];
        if (!mem_ok(j, argc_ptr, 4) || !mem_ok(j, buf_sz_ptr, 4)) {
            results[0] = WASI_EFAULT; return 0;
        }
        const char *a0 = "vmlinux";
        uint32_t argc = h->cmdline[0] ? 2u : 1u;
        uint32_t sz = (uint32_t)(strlen(a0) + 1u) + (h->cmdline[0] ? (uint32_t)(strlen(h->cmdline) + 1u) : 0u);
        put_u32(mem + argc_ptr, argc);
        put_u32(mem + buf_sz_ptr, sz);
        results[0] = WASI_ESUCCESS;
        return 0;
    }

    case IMP_ARGS_GET: {
        uint32_t argv_ptr = (uint32_t)args[0];
        uint32_t buf_ptr = (uint32_t)args[1];
        const char *a0 = "vmlinux";
        size_t l0 = strlen(a0) + 1u;
        size_t l1 = h->cmdline[0] ? strlen(h->cmdline) + 1u : 0u;
        uint32_t argc = h->cmdline[0] ? 2u : 1u;
        if (!mem_ok(j, argv_ptr, argc * 4u) || !mem_ok(j, buf_ptr, l0 + l1)) {
            results[0] = WASI_EFAULT; return 0;
        }
        put_u32(mem + argv_ptr, buf_ptr);
        memcpy(mem + buf_ptr, a0, l0);
        if (l1) {
            put_u32(mem + argv_ptr + 4u, buf_ptr + (uint32_t)l0);
            memcpy(mem + buf_ptr + l0, h->cmdline, l1);
        }
        results[0] = WASI_ESUCCESS;
        return 0;
    }

    case IMP_FD_PRESTAT_GET: {
        uint32_t fd = (uint32_t)args[0];
        uint32_t buf_ptr = (uint32_t)args[1];
        if (fd != 3u) { results[0] = WASI_EBADF; return 0; }
        if (!mem_ok(j, buf_ptr, 8)) { results[0] = WASI_EFAULT; return 0; }
        memset(mem + buf_ptr, 0, 8);
        mem[buf_ptr] = 0u; /* PREOPENTYPE_DIR */
        put_u32(mem + buf_ptr + 4u, 1u); /* "/" */
        results[0] = WASI_ESUCCESS;
        return 0;
    }

    case IMP_FD_PRESTAT_DIR_NAME: {
        uint32_t fd = (uint32_t)args[0];
        uint32_t path_ptr = (uint32_t)args[1];
        uint32_t path_len = (uint32_t)args[2];
        if (fd != 3u) { results[0] = WASI_EBADF; return 0; }
        if (path_len < 1u || !mem_ok(j, path_ptr, path_len)) { results[0] = WASI_EFAULT; return 0; }
        mem[path_ptr] = '/';
        results[0] = WASI_ESUCCESS;
        return 0;
    }

    case IMP_PATH_OPEN: {
        uint32_t dirfd = (uint32_t)args[0];
        uint32_t path_ptr = (uint32_t)args[2];
        uint32_t path_len = (uint32_t)args[3];
        uint32_t opened_fd_ptr = (uint32_t)args[8];
        if (dirfd != 3u) { results[0] = WASI_EBADF; return 0; }
        if (!mem_ok(j, path_ptr, path_len) || !mem_ok(j, opened_fd_ptr, 4)) {
            results[0] = WASI_EFAULT; return 0;
        }
        if (h->initrd && path_len == 6u && memcmp(mem + path_ptr, "initrd", 6) == 0) {
            h->initrd_open = 1;
            h->initrd_pos = 0;
            put_u32(mem + opened_fd_ptr, 4u);
            results[0] = WASI_ESUCCESS;
            return 0;
        }
        results[0] = WASI_ENOENT;
        return 0;
    }

    case IMP_FD_FILESTAT_GET: {
        uint32_t fd = (uint32_t)args[0];
        uint32_t buf_ptr = (uint32_t)args[1];
        if (fd != 4u || !h->initrd_open) { results[0] = WASI_EBADF; return 0; }
        if (!mem_ok(j, buf_ptr, 64)) { results[0] = WASI_EFAULT; return 0; }
        memset(mem + buf_ptr, 0, 64);
        mem[buf_ptr + 16u] = 4u; /* WASI_FILETYPE_REGULAR_FILE */
        put_u64(mem + buf_ptr + 24u, 1u); /* nlink */
        put_u64(mem + buf_ptr + 32u, (uint64_t)h->initrd_len);
        results[0] = WASI_ESUCCESS;
        return 0;
    }

    case IMP_FD_CLOSE: {
        uint32_t fd = (uint32_t)args[0];
        if (fd == 4u && h->initrd_open) {
            h->initrd_open = 0;
            h->initrd_pos = 0;
            results[0] = WASI_ESUCCESS;
            return 0;
        }
        results[0] = WASI_EBADF;
        return 0;
    }

    case IMP_SNAPSHOT_POINT:
        results[0] = (uint64_t)(uint32_t)(-95); /* -EOPNOTSUPP */
        return 0;

    case IMP_DUMP_STACKTRACE:
        return 0;

    case IMP_RET_ZERO:
        if (nresults > 0) results[0] = 0;
        return 0;

    case IMP_RET_ENODEV_I32:
        results[0] = (uint64_t)(uint32_t)(-ENODEV_VAL);
        return 0;

    case IMP_RET_ENODEV_I64:
        results[0] = (uint64_t)(int64_t)(-ENODEV_VAL);
        return 0;

    default:
        if (nresults > 0) results[0] = 0;
        return 0;
    }
}

/* ---- Wasm section parser (imports + custom sections) ---- */
static int read_uleb32(const uint8_t **p, const uint8_t *end, uint32_t *out) {
    uint32_t v = 0;
    for (unsigned s = 0; s <= 28 && *p < end; s += 7) {
        uint8_t b = *(*p)++;
        v |= (uint32_t)(b & 0x7fu) << s;
        if (!(b & 0x80u)) { *out = v; return 1; }
    }
    return 0;
}

static ImpKind classify_import(const char *mod, size_t mlen, const char *name, size_t nlen) {
    #define EQ(s, slen, lit) ((slen) == sizeof(lit) - 1 && memcmp((s), (lit), sizeof(lit) - 1) == 0)
    if (EQ(mod, mlen, "wasi_snapshot_preview1")) {
        if (EQ(name, nlen, "random_get")) return IMP_RANDOM_GET;
        if (EQ(name, nlen, "clock_time_get")) return IMP_CLOCK_TIME_GET;
        if (EQ(name, nlen, "proc_exit")) return IMP_PROC_EXIT;
        if (EQ(name, nlen, "fd_write")) return IMP_FD_WRITE;
        if (EQ(name, nlen, "fd_read")) return IMP_FD_READ;
        if (EQ(name, nlen, "poll_oneoff")) return IMP_POLL_ONE_OFF;
        if (EQ(name, nlen, "sched_yield")) return IMP_SCHED_YIELD;
        if (EQ(name, nlen, "args_sizes_get")) return IMP_ARGS_SIZES_GET;
        if (EQ(name, nlen, "args_get")) return IMP_ARGS_GET;
        if (EQ(name, nlen, "fd_prestat_get")) return IMP_FD_PRESTAT_GET;
        if (EQ(name, nlen, "fd_prestat_dir_name")) return IMP_FD_PRESTAT_DIR_NAME;
        if (EQ(name, nlen, "path_open")) return IMP_PATH_OPEN;
        if (EQ(name, nlen, "fd_close")) return IMP_FD_CLOSE;
        if (EQ(name, nlen, "fd_filestat_get")) return IMP_FD_FILESTAT_GET;
        return IMP_RET_ZERO;
    }
    if (EQ(mod, mlen, "unkernel")) {
        if (EQ(name, nlen, "wasm_switch_to")) return IMP_SWITCH_TO;
        if (EQ(name, nlen, "wasm_snapshot_point")) return IMP_SNAPSHOT_POINT;
        if (EQ(name, nlen, "wasm_dump_stacktrace")) return IMP_DUMP_STACKTRACE;
        if (EQ(name, nlen, "kw_host_jit_compile")) return IMP_KW_COMPILE;
        if (EQ(name, nlen, "kw_host_jit_caps")) return IMP_KW_CAPS;
        if (EQ(name, nlen, "kw_host_jit_free")) return IMP_KW_FREE;
        /* i64 -ENODEV drivers */
        if (EQ(name, nlen, "wasm_driver_fb_init") ||
            EQ(name, nlen, "wasm_driver_net_init") ||
            EQ(name, nlen, "wasm_driver_input_init") ||
            EQ(name, nlen, "wasm_driver_camera_init") ||
            EQ(name, nlen, "wasm_driver_sound_init")) return IMP_RET_ENODEV_I64;
        /* i32 -ENODEV drivers */
        if (EQ(name, nlen, "wasm_driver_block_info") ||
            EQ(name, nlen, "wasm_driver_block_submit") ||
            EQ(name, nlen, "wasm_driver_vsock_init") ||
            EQ(name, nlen, "wasm_driver_vsock_send") ||
            EQ(name, nlen, "wasm_driver_shm_init") ||
            EQ(name, nlen, "wasm_driver_virtio_set_features") ||
            EQ(name, nlen, "wasm_driver_virtio_queue_set") ||
            EQ(name, nlen, "wasm_driver_serial_init") ||
            EQ(name, nlen, "wasm_driver_serial_open") ||
            EQ(name, nlen, "wasm_driver_bt_init") ||
            EQ(name, nlen, "wasm_driver_bt_info") ||
            EQ(name, nlen, "wasm_driver_bt_open") ||
            EQ(name, nlen, "wasm_driver_bt_send") ||
            EQ(name, nlen, "wasm_driver_usb_init") ||
            EQ(name, nlen, "wasm_driver_usb_port_op") ||
            EQ(name, nlen, "wasm_driver_usb_submit")) return IMP_RET_ENODEV_I32;
        return IMP_RET_ZERO;
    }
    #undef EQ
    return IMP_RET_ZERO;
}

static void parse_wasm_metadata(UnkernelHost *h, const uint8_t *wasm, size_t len,
                                int keep_cmdline, int keep_initrd) {
    if (len < 8) return;
    const uint8_t *p = wasm + 8, *end = wasm + len;
    while (p < end) {
        uint8_t sid = *p++;
        uint32_t sz;
        if (!read_uleb32(&p, end, &sz) || sz > (size_t)(end - p)) break;
        const uint8_t *sec_end = p + sz;
        if (sid == 2u) { /* Import section */
            uint32_t cnt;
            if (read_uleb32(&p, sec_end, &cnt)) {
                uint32_t fidx = 0;
                for (uint32_t i = 0; i < cnt && p < sec_end; i++) {
                    uint32_t mlen, nlen;
                    if (!read_uleb32(&p, sec_end, &mlen) || mlen > (size_t)(sec_end - p)) break;
                    const char *mod = (const char *)p; p += mlen;
                    if (!read_uleb32(&p, sec_end, &nlen) || nlen > (size_t)(sec_end - p)) break;
                    const char *name = (const char *)p; p += nlen;
                    if (p >= sec_end) break;
                    uint8_t kind = *p++;
                    if (kind == 0u) {
                        uint32_t tidx;
                        if (!read_uleb32(&p, sec_end, &tidx)) break;
                        if (fidx < 256u) h->imports[fidx] = classify_import(mod, mlen, name, nlen);
                        fidx++;
                    } else if (kind == 1u) {
                        uint32_t fl, mn, mx;
                        if (p >= sec_end) break;
                        p++;
                        if (!read_uleb32(&p, sec_end, &fl) || !read_uleb32(&p, sec_end, &mn)) break;
                        if (fl & 1u) read_uleb32(&p, sec_end, &mx);
                    } else if (kind == 2u) {
                        uint32_t fl, mn, mx;
                        if (!read_uleb32(&p, sec_end, &fl) || !read_uleb32(&p, sec_end, &mn)) break;
                        if (fl & 1u) read_uleb32(&p, sec_end, &mx);
                    } else if (kind == 3u) {
                        if (sec_end - p < 2) break;
                        p += 2;
                    }
                }
                h->num_imports = fidx;
            }
        } else if (sid == 0u) { /* Custom section */
            uint32_t nlen;
            if (read_uleb32(&p, sec_end, &nlen) && nlen <= (size_t)(sec_end - p)) {
                const char *cname = (const char *)p;
                const uint8_t *body = p + nlen;
                size_t blen = (size_t)(sec_end - body);
                if (!keep_initrd && nlen == 15 && memcmp(cname, "unkernel.initrd", 15) == 0) {
                    h->initrd = body;
                    h->initrd_len = blen;
                } else if (!keep_cmdline && nlen == 16 && memcmp(cname, "unkernel.cmdline", 16) == 0) {
                    size_t copy = blen < sizeof(h->cmdline) - 1 ? blen : sizeof(h->cmdline) - 1;
                    memcpy(h->cmdline, body, copy);
                    h->cmdline[copy] = '\0';
                    while (copy > 0 && (h->cmdline[copy - 1] == '\n' || h->cmdline[copy - 1] == '\r'))
                        h->cmdline[--copy] = '\0';
                }
            }
        }
        p = sec_end;
    }
}

static uint8_t *slurp_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    struct stat st;
    if (fstat(fileno(f), &st) != 0) { fclose(f); return NULL; }
    size_t n = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(n ? n : 1);
    if (!buf) { fclose(f); return NULL; }
    if (n > 0 && fread(buf, 1, n, f) != n) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_len = n;
    return buf;
}

#if defined(__x86_64__)
/* The x86_64 host has no cw_jit_set_mem_pages: expose `target_pages` of zero-filled guest RAM
 * the same way its memory.grow does (reserved[0] = active bytes, memlim = bytes - 8).
 * ctx->padding[0] (the host's "may be dirty" high-water mark) is deliberately left alone:
 * newly exposed pages are untouched zero pages, so nothing above the mark became dirty. */
static int cw_jit_set_mem_pages(CwJit *j, uint32_t target_pages) {
    if (!j || !j->vm || !j->ctx) return -1;
    uint64_t cur_pages = j->vm[5u]; /* HDR_MEM_PAGES */
    uint64_t max_pages = j->vm[6u]; /* HDR_MEM_MAX_PAGES */
    if (target_pages < cur_pages || target_pages > max_pages) return -1;
    uint64_t new_bytes = (uint64_t)target_pages * 65536ull;
    if (new_bytes > j->mem_len) return -1;
    uint64_t old_bytes = j->ctx->reserved[0];
    if (new_bytes > old_bytes) {
        if (mprotect(j->mem + old_bytes, (size_t)(new_bytes - old_bytes), PROT_READ | PROT_WRITE))
            return -1;
        j->ctx->reserved[0] = new_bytes;
    }
    j->vm[5u] = target_pages;
    j->ctx->memlim = (int64_t)j->ctx->reserved[0] - 8;
    return 0;
}
#endif

static double peak_rss_mib(void) {
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
#ifdef __APPLE__
    return (double)ru.ru_maxrss / (1024.0 * 1024.0);
#else
    return (double)ru.ru_maxrss / 1024.0;
#endif
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr,
            "Usage: %s <unkernel.wasm> [--mem MiB] [--cmdline STR] [--initrd PATH] "
            "[--cmd STR] [--prompt STR] [--timeout SEC] [--no-kwemu-jit]\n", argv[0]);
        return 2;
    }

    const char *wasm_path = argv[1];
    uint32_t mem_mib = 256u;
    const char *override_cmdline = NULL;
    const char *override_initrd = NULL;
    char *script_cmd = NULL;
    const char *prompt_match = " # ";
    int no_kwemu_jit = 0;
    double timeout_sec = 0.0;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--mem") == 0 && i + 1 < argc) mem_mib = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--cmdline") == 0 && i + 1 < argc) override_cmdline = argv[++i];
        else if (strcmp(argv[i], "--initrd") == 0 && i + 1 < argc) override_initrd = argv[++i];
        else if (strcmp(argv[i], "--cmd") == 0 && i + 1 < argc) script_cmd = argv[++i];
        else if (strcmp(argv[i], "--prompt") == 0 && i + 1 < argc) prompt_match = argv[++i];
        else if (strcmp(argv[i], "--no-kwemu-jit") == 0) no_kwemu_jit = 1;
        else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) timeout_sec = strtod(argv[++i], NULL);
        else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return 2;
        }
    }

    double t0 = now_ms();
    size_t wasm_len = 0;
    uint8_t *wasm = slurp_file(wasm_path, &wasm_len);
    if (!wasm) {
        fprintf(stderr, "[unkernel_host] failed to read %s: %s\n", wasm_path, strerror(errno));
        return 2;
    }

    UnkernelHost host;
    memset(&host, 0, sizeof host);
    host.script_cmd = script_cmd;
    host.prompt_match = prompt_match;
    host.use_stdin = (script_cmd == NULL);

    uint8_t *ext_initrd = NULL;
    if (override_cmdline) snprintf(host.cmdline, sizeof host.cmdline, "%s", override_cmdline);
    if (override_initrd) {
        ext_initrd = slurp_file(override_initrd, &host.initrd_len);
        if (!ext_initrd) {
            fprintf(stderr, "[unkernel_host] failed to read initrd %s\n", override_initrd);
            return 2;
        }
        host.initrd = ext_initrd;
    }

    parse_wasm_metadata(&host, wasm, wasm_len, override_cmdline != NULL, override_initrd != NULL);
    if (!host.cmdline[0]) snprintf(host.cmdline, sizeof host.cmdline, "console=hvc0 rdinit=/init");

    /* Allocate cleverWASM instance: 12M vmBuf words (~96 MiB demand-paged) + guest RAM */
    uint64_t vm_words = 12u * 1024u * 1024u;
    uint64_t mem_bytes = (uint64_t)mem_mib * 1024ull * 1024ull;
    uint32_t target_pages = (uint32_t)(mem_bytes / 65536ull);

    CwJit jit;
    if (cw_jit_init(&jit, vm_words, mem_bytes) != 0) {
        fprintf(stderr, "[unkernel_host] cw_jit_init failed\n");
        return 1;
    }
    host.jit = &jit;
    cw_jit_set_host_fn(&jit, unkernel_host_call, &host);

    double t_load0 = now_ms();
    uint32_t rc = cw_jit_load(&jit, wasm, wasm_len);
    double t_load_ms = now_ms() - t_load0;
    if (rc != 0) {
        fprintf(stderr, "[unkernel_host] cw_jit_load failed: rc=%u\n", rc);
        return 1;
    }

    if (cw_jit_set_mem_pages(&jit, target_pages) != 0) {
        fprintf(stderr, "[unkernel_host] cw_jit_set_mem_pages(%u) failed\n", target_pages);
        return 1;
    }

    double t_jit0 = now_ms();
    rc = cw_jit_compile(&jit, wasm, wasm_len);
    double t_jit_ms = now_ms() - t_jit0;
    if (rc != 0) {
        fprintf(stderr, "[unkernel_host] cw_jit_compile failed: rc=%u\n", rc);
        return 1;
    }

    uint32_t f_start = clever_wasm_find_export(wasm, wasm_len, jit.vm, jit.vm_words,
                                               (const uint8_t *)"_start", 6);
    uint32_t f_fork = clever_wasm_find_export(wasm, wasm_len, jit.vm, jit.vm_words,
                                              (const uint8_t *)"ret_from_fork", 13);
    if (f_start == 0xffffffffu || f_fork == 0xffffffffu) {
        fprintf(stderr, "[unkernel_host] missing _start or ret_from_fork export\n");
        return 1;
    }
    if (cw_jit_prepare(&jit, f_start, &host.fn_start) != 0 ||
        cw_jit_prepare(&jit, f_fork, &host.fn_ret_from_fork) != 0) {
        fprintf(stderr, "[unkernel_host] cw_jit_prepare failed\n");
        return 1;
    }

    uint32_t nfuncs = jit.image->meta[CW_META_NFUNCS];
    uint32_t native = jit.image->meta[CW_META_NATIVE];
    uint32_t def_total = nfuncs > host.num_imports ? (nfuncs - host.num_imports) : 0u;
    uint32_t def_native = 0u;
    for (uint32_t f = host.num_imports; f < nfuncs; f++) {
        if (cw_jit_native(&jit, f)) def_native++;
    }
    double code_bytes = CW_CODE_BYTES(jit.image);
    host.kw = kw_jit_create(&jit, no_kwemu_jit);

    if (host.use_stdin) {
        int fl = fcntl(STDIN_FILENO, F_GETFL, 0);
        if (fl >= 0) fcntl(STDIN_FILENO, F_SETFL, fl | O_NONBLOCK);
    }

    if (timeout_sec > 0.0) host.deadline_ms = now_ms() + timeout_sec * 1000.0;
    host.t_boot_start = now_ms();

    /* Launch _start on Fiber 0; proc_exit switches straight back to host.main_sp! */
    Fiber *f0 = fiber_alloc(&host);
    if (!f0) {
        fprintf(stderr, "[unkernel_host] fiber_alloc(0) failed\n");
        return 1;
    }
    fiber_init_stack(f0, fiber_entry_start, &host);
    host.cur_fiber = f0;
    cw_fiber_switch(&host.main_sp, f0->sp);

    double t_end = now_ms();
    double t_run_ms = t_end - host.t_boot_start;
    double t_cmd_ms = (host.t_cmd_inject_ms > 0.0) ? (t_end - host.t_cmd_inject_ms) : 0.0;
    double t_total_ms = t_end - t0;
    double rss = peak_rss_mib();

    fflush(stdout);
    fprintf(stderr,
        "\n=== cleverWASM unkernel stats ===\n"
        "  load+validate:  %.2f ms (bytecode insns: %u)\n"
        "  " CW_UNK_ARCH " JIT:%*s%.2f ms (%u/%u total = %.2f%%, %u/%u defined = %.2f%%, %.2f MiB code)\n"
        "  boot-to-prompt: %.2f ms%s\n"
        "  cmd+poweroff:   %.2f ms\n"
        "  guest runtime:  %.2f ms (total wall: %.2f ms)\n"
        "  fiber switches: %llu (forks: %llu)\n"
        "  peak RSS:       %.2f MiB (guest RAM: %u MiB)\n"
        "  exit code:      %u%s%s\n",
        t_load_ms, clever_wasm_code_len(jit.vm, jit.vm_words),
        (int)(12 - sizeof CW_UNK_ARCH), "", t_jit_ms, native, nfuncs, nfuncs ? (100.0 * native / nfuncs) : 0.0,
        def_native, def_total, def_total ? (100.0 * def_native / def_total) : 0.0,
        code_bytes / (1024.0 * 1024.0),
        host.prompt_seen ? host.t_prompt_ms : 0.0,
        host.prompt_seen ? "" : " (prompt not matched)",
        t_cmd_ms,
        t_run_ms, t_total_ms,
        (unsigned long long)host.switch_count, (unsigned long long)host.fork_count,
        rss, mem_mib,
        host.exit_code,
        host.trap_msg[0] ? " (" : "",
        host.trap_msg[0] ? host.trap_msg : "");
    if (host.trap_msg[0]) fprintf(stderr, ")\n");

    kw_jit_destroy(host.kw);
    cw_jit_free(&jit);
    free(ext_initrd);
    free(wasm);
    return (int)host.exit_code;
}
