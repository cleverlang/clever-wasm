/* CleverBox Linux sandbox: the real unkernel.wasm kernel in the cleverWASM JIT, as a child process.
 *
 * This is the unmodified jit/unkernel_host.c (included below, with its blocking calls routed
 * through hooks) plus what a desktop app needs: a control channel, /dev/fb0, keyboard and mouse
 * devices, console resizing, and snapshot/restore of the running machine.
 *
 *   cleverbox-linux KERNEL.wasm --control FD [--shm FD] [--mem MiB]
 *
 * stdin/stdout are the guest console (a pty in raw mode). FD carries lines, both ways:
 *   app:    boot | snap | restore | size ROWS COLS | ev DEVICE TYPE CODE VALUE | quit
 *   helper: ready LOAD_MS JIT_MS NATIVE TOTAL CODE_BYTES | prompt BOOT_MS | snap US BYTES |
 *           restore US | fb W H STRIDE | input MASK | exit CODE | error TEXT
 * The shared memory holds a FbHeader page followed by the pixels.
 */
#include "kwemu_snapshot.h"
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int cb_poll(struct pollfd *p, nfds_t n, int timeout_ms);
static int cb_nanosleep(const struct timespec *req, struct timespec *rem);
static int cb_clock_gettime(clockid_t clk, struct timespec *ts);
static int cb_munmap(void *p, size_t n);
static void cb_free(void *p);

#define main unkernel_host_main
#define poll(p, n, t) cb_poll(p, n, t)
#define nanosleep(a, b) cb_nanosleep(a, b)
#define clock_gettime(c, t) cb_clock_gettime(c, t)
#define munmap(p, n) cb_munmap(p, n)
#define free(p) cb_free(p)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmissing-prototypes"
#include "../jit/unkernel_host.c"
#pragma clang diagnostic pop
#undef main
#undef poll
#undef nanosleep
#undef clock_gettime
#undef munmap
#undef free

#define FB_MAGIC 0x43574642u
#define FB_OFFSET 16384u
#define FB_MAX_BYTES (4u << 20)       /* the kernel allows at most 1M pixels */
#define IRQ_CONSOLE 1u
#define IRQ_INPUT 5u
#define EVENTS 4096u

typedef struct { uint32_t magic, width, height, stride; _Atomic uint64_t frame; } FbHeader;
typedef enum { OP_NONE, OP_FB_INIT, OP_FB_MODE, OP_FB_ATTACH, OP_IN_INIT, OP_IN_READ, OP_IN_STATE, OP_CONSOLE } ExtraOp;
typedef struct { uint16_t device, type, code; int32_t value; } Event;
typedef struct { Fiber *f, copy; uint8_t *stack; size_t len, cap; } SavedFiber;

/* Guest state that lives outside UnkernelHost, saved with a snapshot. */
typedef struct { uint64_t fb_addr; uint32_t fb_w, fb_h, fb_stride, in_mask; int prompt_sent; } Devices;

typedef struct {
    int valid;
    mach_vm_address_t mem, block;
    uint64_t mem_len;
    UnkernelHost host;
    SavedFiber *fibers;
    size_t nfibers, cap;
    KwSnapshot *kw;
    Devices dev;
    uint64_t guest_ns;          /* guest monotonic time at the snapshot */
} Snapshot;

static UnkernelHost H;
static CwJit J;
static Snapshot S;
static Devices D;
static ExtraOp extra[256];
static uint64_t irq_addr;
static uint32_t rows = 24, cols = 80;
static int control = -1, wake[2];
static FbHeader *fb;
static Event events[EVENTS];
static uint32_t ev_head, ev_tail;
static uint64_t mono_offset, next_frame_ns;
static enum { PARK_NONE, PARK_SNAP, PARK_RESTORE, PARK_QUIT } parked_for;

/* ---- Control channel ---- */

static pthread_mutex_t qlock = PTHREAD_MUTEX_INITIALIZER;
static char queue[256][64];
static uint32_t qhead, qtail;
static atomic_int pending;

static void say(const char *fmt, ...) {
    char b[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof b - 2) n = sizeof b - 2;
    b[n++] = '\n';
    for (ssize_t k, at = 0; at < n && ((k = write(control, b + at, (size_t)(n - at))) > 0 || errno == EINTR);) at += k > 0 ? k : 0;
}

static void *reader(void *arg) {
    (void)arg;
    char line[64];
    size_t n = 0;
    for (char c;;) {
        ssize_t r = read(control, &c, 1);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) _exit(0);                 /* the app is gone */
        if (c != '\n') { if (n < sizeof line - 1) line[n++] = c; continue; }
        line[n] = 0;
        n = 0;
        pthread_mutex_lock(&qlock);
        if (qtail - qhead < 256) memcpy(queue[qtail++ % 256], line, sizeof line);
        atomic_store(&pending, 1);
        pthread_mutex_unlock(&qlock);
        if (write(wake[1], "", 1) < 0 && errno != EAGAIN) _exit(1);
    }
}

static int next_command(char *out) {
    char drain[64];
    while (read(wake[0], drain, sizeof drain) > 0) {}
    pthread_mutex_lock(&qlock);
    int have = qhead != qtail;
    if (have) memcpy(out, queue[qhead++ % 256], 64);
    if (qhead == qtail) atomic_store(&pending, 0);
    pthread_mutex_unlock(&qlock);
    return have;
}

static void raise_irq(uint32_t irq) {
    uint32_t w;
    if (!irq_addr || !mem_ok(&J, irq_addr, 4)) return;
    memcpy(&w, J.mem + irq_addr, 4);
    w |= 1u << irq;
    memcpy(J.mem + irq_addr, &w, 4);
}

/* Give control to the main loop from a guest fiber; returns when the machine is resumed, which
 * after a restore is a later return of the same call. */
static void park(int why) {
    parked_for = why;
    cw_fiber_switch(&H.cur_fiber->sp, H.main_sp);
}

/* Commands that arrived while the guest ran. Called at host calls and in idle waits. */
static void service(void) {
    char c[64];
    while (next_command(c)) {
        unsigned a, b, t;
        int v;
        if (sscanf(c, "ev %u %u %u %d", &a, &t, &b, &v) == 4) {
            if (D.in_mask >> (a & 31u) & 1u && ev_tail - ev_head < EVENTS) {
                events[ev_tail++ % EVENTS] = (Event){(uint16_t)a, (uint16_t)t, (uint16_t)b, v};
                raise_irq(IRQ_INPUT);
            }
        } else if (sscanf(c, "size %u %u", &a, &b) == 2 && a - 1 < 1000 && b - 1 < 1000) {
            rows = a;
            cols = b;
            raise_irq(IRQ_CONSOLE);
        } else if (!strcmp(c, "snap")) park(PARK_SNAP);
        else if (!strcmp(c, "restore")) park(PARK_RESTORE);
        else if (!strcmp(c, "quit")) park(PARK_QUIT);
    }
}

/* ---- Hooks of unkernel_host.c ---- */

static uint64_t real_mono_ns(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC); }

/* Guest monotonic time does not see the gap between a snapshot and its restore. */
static int cb_clock_gettime(clockid_t clk, struct timespec *ts) {
    int r = clock_gettime(clk, ts);
    if (clk == CLOCK_MONOTONIC && mono_offset) {
        uint64_t ns = real_mono_ns() - mono_offset;
        ts->tv_sec = (time_t)(ns / 1000000000u);
        ts->tv_nsec = (long)(ns % 1000000000u);
    }
    return r;
}

/* `idle`: nothing more is drawn until the next wakeup, so the frame must not be left out. */
static void copy_frame(int idle) {
    if (!fb || !D.fb_addr) return;
    uint64_t now = real_mono_ns(), n = (uint64_t)D.fb_stride * D.fb_h;
    if ((now < next_frame_ns && !idle) || !mem_ok(&J, D.fb_addr, n)) return;
    next_frame_ns = now + 8000000;        /* at most 125 frames per second */
    memcpy((uint8_t *)fb + FB_OFFSET, J.mem + D.fb_addr, n);
    atomic_fetch_add_explicit(&fb->frame, 1, memory_order_release);
}

/* The kernel idles here. A command ends the wait early, which the kernel sees as a spurious wakeup. */
static int cb_poll(struct pollfd *p, nfds_t n, int timeout_ms) {
    (void)n;
    copy_frame(timeout_ms != 0);
    struct pollfd f[2] = {*p, {.fd = wake[0], .events = POLLIN}};
    int r = poll(f, 2, timeout_ms);
    if (r > 0 && f[1].revents) { service(); return 0; }
    p->revents = f[0].revents;
    return r;
}

static int cb_nanosleep(const struct timespec *req, struct timespec *rem) {
    (void)rem;
    struct pollfd f = {.fd = wake[0], .events = POLLIN};
    int64_t ms = (int64_t)req->tv_sec * 1000 + (req->tv_nsec + 999999) / 1000000;
    copy_frame(1);
    if (poll(&f, 1, ms > 1000 ? 1000 : (int)ms) > 0) service();
    return 0;
}

static SavedFiber *saved(const void *base, const void *f) {
    for (size_t i = 0; S.valid && i < S.nfibers; i++)
        if (S.fibers[i].copy.base == base || S.fibers[i].f == f) return &S.fibers[i];
    return NULL;
}
/* unkernel_host.c trims its fiber pool with these; a snapshot still owns its fibers. */
static int cb_munmap(void *p, size_t n) { return saved(p, NULL) ? 0 : munmap(p, n); }
static void cb_free(void *p) { if (!saved(NULL, p)) free(p); }

/* ---- Snapshot ---- */

static size_t each_fiber(UnkernelHost *h, Fiber **out) {
    size_t n = 0;
#define TAKE(x) do { if (x) { if (out) out[n] = (x); n++; } } while (0)
    for (uint32_t i = 0; i < FIBER_MAP_CAP; i++) TAKE(h->map[i].fiber);
    TAKE(h->cur_fiber);
    TAKE(h->dead_fiber);
    for (Fiber *f = h->free_pool; f; f = f->next_free) TAKE(f);
#undef TAKE
    return n;
}

static int cow(mach_vm_address_t *dst, const void *src, uint64_t len, int fixed) {
    vm_prot_t cur, max;
    return mach_vm_remap(mach_task_self(), dst, len, 0, fixed ? VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE : VM_FLAGS_ANYWHERE, mach_task_self(),
                         (mach_vm_address_t)src, TRUE, &cur, &max, VM_INHERIT_COPY) != KERN_SUCCESS;
}

/* Really free fibers of `set` that the running machine no longer knows. */
static void release_unknown(Fiber **set, size_t n, Fiber **live, size_t nlive) {
    for (size_t i = 0; i < n; i++) {
        int keep = 0;
        for (size_t k = 0; k < nlive && !keep; k++) keep = live[k] == set[i];
        if (!keep) { munmap(set[i]->base, FIBER_TOTAL_SIZE); free(set[i]); }
    }
}

static void drop_snapshot(void) {
    if (!S.valid) return;
    size_t n = each_fiber(&H, NULL);
    Fiber **live = malloc((n + S.nfibers + 1) * sizeof *live);
    if (live) {
        each_fiber(&H, live);
        for (size_t i = 0; i < S.nfibers; i++) live[n + i] = S.fibers[i].f;
        release_unknown(live + n, S.nfibers, live, n);
        free(live);
    }
    mach_vm_deallocate(mach_task_self(), S.mem, S.mem_len);
    mach_vm_deallocate(mach_task_self(), S.block, J.block_bytes);
    S.valid = 0;
}

/* Memory is captured copy-on-write; the small state (fiber stacks, tables, JIT code) is copied. */
static int take_snapshot(uint64_t *bytes) {
    drop_snapshot();
    S.mem_len = J.ctx->reserved[0];
    S.mem = S.block = 0;
    if (cow(&S.mem, J.mem, S.mem_len, 0)) return 1;
    if (cow(&S.block, J.block, J.block_bytes, 0)) { mach_vm_deallocate(mach_task_self(), S.mem, S.mem_len); return 1; }
    size_t n = each_fiber(&H, NULL);
    Fiber **all = malloc((n + 1) * sizeof *all);
    if (n > S.cap) {
        SavedFiber *g = realloc(S.fibers, n * sizeof *g);
        if (g) { memset(g + S.cap, 0, (n - S.cap) * sizeof *g); S.fibers = g; S.cap = n; }
    }
    if (!all || n > S.cap) goto fail;
    each_fiber(&H, all);
    *bytes = sizeof H;
    for (size_t i = 0; i < n; i++) {
        SavedFiber *f = &S.fibers[i];
        f->f = all[i];
        f->copy = *all[i];
        int parked = all[i] == H.cur_fiber;
        for (uint32_t k = 0; k < FIBER_MAP_CAP && !parked; k++) parked = H.map[k].fiber == all[i];
        f->len = parked ? (size_t)((uint8_t *)f->copy.base + FIBER_TOTAL_SIZE - (uint8_t *)f->copy.sp) : 0;
        if (f->len > f->cap) {
            uint8_t *s = realloc(f->stack, f->len);
            if (!s) goto fail;
            f->stack = s;
            f->cap = f->len;
        }
        memcpy(f->stack, f->copy.sp, f->len);
        *bytes += f->len;
    }
    free(all);
    S.nfibers = n;
    S.kw = kw_snapshot_save(H.kw, S.kw);
    *bytes += kw_snapshot_bytes(S.kw);
    S.host = H;
    S.dev = D;
    S.guest_ns = real_mono_ns() - mono_offset;
    S.valid = 1;
    return 0;
fail:
    free(all);
    mach_vm_deallocate(mach_task_self(), S.mem, S.mem_len);
    mach_vm_deallocate(mach_task_self(), S.block, J.block_bytes);
    return 1;
}

static int restore_snapshot(void) {
    if (!S.valid) return 1;
    size_t n = each_fiber(&H, NULL), k = S.nfibers;
    Fiber **all = malloc((n + k + 1) * sizeof *all);
    if (!all) return 1;
    each_fiber(&H, all);
    for (size_t i = 0; i < k; i++) all[n + i] = S.fibers[i].f;
    release_unknown(all, n, all + n, k);
    free(all);
    uint64_t now = J.ctx->reserved[0];
    mach_vm_address_t mem = (mach_vm_address_t)J.mem, block = (mach_vm_address_t)J.block;
    uint8_t *alias = J.ctx->interp_mem;            /* interpreter's second view: of the old pages */
    if (alias) mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)alias, J.mem_len);
    if (cow(&mem, (void *)S.mem, S.mem_len, 1) || cow(&block, (void *)S.block, J.block_bytes, 1)) {
        say("error restore failed: the machine is lost");
        _exit(1);
    }
    if (now > S.mem_len) mmap(J.mem + S.mem_len, now - S.mem_len, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    J.ctx->interp_mem = NULL;                      /* made again on demand */
    H = S.host;
    for (size_t i = 0; i < k; i++) {
        *S.fibers[i].f = S.fibers[i].copy;
        memcpy(S.fibers[i].copy.sp, S.fibers[i].stack, S.fibers[i].len);
    }
    kw_snapshot_restore(H.kw, S.kw);
    D = S.dev;
    mono_offset = real_mono_ns() - S.guest_ns;
    ev_head = ev_tail;
    return 0;
}

/* ---- Extra imports ---- */

static void announce_fb(void) {
    if (fb) { fb->width = D.fb_addr ? D.fb_w : 0; fb->height = D.fb_addr ? D.fb_h : 0; fb->stride = D.fb_stride; }
    next_frame_ns = 0;
    say("fb %u %u %u", D.fb_addr ? D.fb_w : 0, D.fb_addr ? D.fb_h : 0, D.fb_addr ? D.fb_stride : 0);
}

static uint32_t host_call(void *ud, uint32_t f, const uint64_t *a, uint32_t na, uint64_t *r, uint32_t nr) {
    if (atomic_load_explicit(&pending, memory_order_relaxed)) service();
    switch (f < 256 ? extra[f] : OP_NONE) {
    case OP_NONE: {
        uint32_t rc = unkernel_host_call(ud, f, a, na, r, nr);
        if (D.fb_addr) copy_frame(0);
        if (H.prompt_seen && !D.prompt_sent) { D.prompt_sent = 1; say("prompt %.3f", H.t_prompt_ms); }
        return rc;
    }
    case OP_FB_INIT: r[0] = fb ? 0 : (uint64_t)-(int64_t)ENODEV_VAL; return 0;
    case OP_FB_MODE: r[0] = 640u << 16 | 480u; return 0;
    case OP_FB_ATTACH: {
        uint64_t w = (uint32_t)a[1], h = (uint32_t)a[2], stride = (uint32_t)a[3];
        int ok = a[0] && w && h && w <= 4096 && h <= 4096 && stride >= w * 4 && stride % 4 == 0 && stride * h <= FB_MAX_BYTES &&
                 (a[4] == 0x34325258u || a[4] == 0x34325241u) && mem_ok(&J, a[0], stride * h);
        D.fb_addr = ok ? a[0] : 0;
        D.fb_w = (uint32_t)w; D.fb_h = (uint32_t)h; D.fb_stride = (uint32_t)stride;
        announce_fb();
        if (nr) r[0] = 0;                          /* physical size unknown */
        return 0;
    }
    case OP_IN_INIT: r[0] = fb ? 0 : (uint64_t)-(int64_t)ENODEV_VAL; return 0;
    case OP_IN_READ: {
        uint64_t n = ev_tail - ev_head;
        if (n > a[1]) n = a[1];
        if (!mem_ok(&J, a[0], n * 12)) n = 0;
        for (uint64_t i = 0; i < n; i++) {
            Event e = events[ev_head++ % EVENTS];
            uint8_t *p = J.mem + a[0] + i * 12;
            put_u16(p, e.device); put_u16(p + 2, e.type); put_u16(p + 4, e.code); put_u16(p + 6, 0);
            put_u32(p + 8, (uint32_t)e.value);
        }
        r[0] = n;
        return 0;
    }
    case OP_IN_STATE: D.in_mask = (uint32_t)a[0]; say("input %u", D.in_mask); return 0;
    case OP_CONSOLE: r[0] = rows << 16 | cols; return 0;
    }
    return 21;
}

static int sleb(const uint8_t **p, const uint8_t *end, int64_t *v) {
    uint64_t r = 0;
    for (unsigned s = 0; s < 64 && *p < end; s += 7) {
        uint8_t b = *(*p)++;
        r |= (uint64_t)(b & 127u) << s;
        if (b < 128) { if (b & 64 && s + 7 < 64) r |= ~0ull << (s + 7); *v = (int64_t)r; return 1; }
    }
    return 0;
}

/* Ordinals of the imports above, and the value of the exported constant `wasm_host_irqs`. The
 * module has been validated; anything unexpected just leaves the device absent. */
static void find_devices(const uint8_t *wasm, size_t len) {
    static const struct { const char *name; ExtraOp op; } known[] = {
        {"wasm_driver_fb_init", OP_FB_INIT}, {"wasm_driver_fb_mode", OP_FB_MODE}, {"wasm_driver_fb_attach", OP_FB_ATTACH},
        {"wasm_driver_input_init", OP_IN_INIT}, {"wasm_driver_input_read", OP_IN_READ}, {"wasm_driver_input_state", OP_IN_STATE},
        {"wasm_driver_console_size", OP_CONSOLE}};
    const uint8_t *p = wasm + 8, *end = wasm + len, *globals = NULL, *globals_end = NULL;
    uint32_t irq_global = UINT32_MAX, imported_globals = 0;
    while (p < end) {
        uint8_t id = *p++;
        uint32_t size, n, x;
        if (!read_uleb32(&p, end, &size) || size > (size_t)(end - p)) return;
        const uint8_t *q = p, *e = p + size;
        p = e;
        if (id == 2 && read_uleb32(&q, e, &n)) {
            for (uint32_t i = 0, f = 0; i < n && q < e; i++) {
                uint32_t ml, nl;
                if (!read_uleb32(&q, e, &ml) || ml > (size_t)(e - q)) return;
                q += ml;
                if (!read_uleb32(&q, e, &nl) || nl > (size_t)(e - q)) return;
                const uint8_t *name = q;
                q += nl;
                if (q >= e) return;
                uint8_t kind = *q++;
                if (kind == 0) {
                    if (!read_uleb32(&q, e, &x)) return;
                    for (size_t k = 0; k < sizeof known / sizeof *known; k++)
                        if (f < 256 && strlen(known[k].name) == nl && !memcmp(name, known[k].name, nl)) extra[f] = known[k].op;
                    f++;
                } else if (kind == 3) { q += 2; imported_globals++; }
                else {
                    if (kind == 1) q++;
                    uint32_t flags;
                    if (!read_uleb32(&q, e, &flags) || !read_uleb32(&q, e, &x) || (flags & 1 && !read_uleb32(&q, e, &x))) return;
                }
            }
        } else if (id == 6) { globals = q; globals_end = e; }
        else if (id == 7 && read_uleb32(&q, e, &n)) {
            for (uint32_t i = 0; i < n && q < e; i++) {
                uint32_t nl;
                if (!read_uleb32(&q, e, &nl) || nl > (size_t)(e - q)) return;
                int is = nl == 14 && !memcmp(q, "wasm_host_irqs", 14);
                q += nl;
                if (q >= e) return;
                uint8_t kind = *q++;
                if (!read_uleb32(&q, e, &x)) return;
                if (is && kind == 3) irq_global = x;
            }
        }
    }
    uint32_t n;
    if (!globals || irq_global == UINT32_MAX || irq_global < imported_globals || !read_uleb32(&globals, globals_end, &n)) return;
    for (uint32_t i = imported_globals; i < imported_globals + n && globals + 3 < globals_end; i++) {
        globals += 2;
        uint8_t op = *globals++;
        int64_t v;
        if ((op != 0x41 && op != 0x42) || !sleb(&globals, globals_end, &v) || globals >= globals_end || *globals++ != 0x0b) return;
        if (i == irq_global) irq_addr = (uint64_t)v;
    }
}

/* ---- Main loop ---- */

static uint64_t us_since(uint64_t t) { return (real_mono_ns() - t) / 1000; }

int main(int argc, char **argv) {
    int shm = -1;
    uint32_t mem_mib = 256;
    for (int i = 2; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--control")) control = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--shm")) shm = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--mem")) mem_mib = (uint32_t)atoi(argv[i + 1]);
    }
    if (argc < 2 || control < 0 || mem_mib < 64 || mem_mib > 2048) { fprintf(stderr, "usage: cleverbox-linux KERNEL.wasm --control FD [--shm FD] [--mem MiB]\n"); return 2; }
    signal(SIGPIPE, SIG_IGN);
    /* stdin becomes non-blocking; stdout needs its own open file description to stay blocking */
    const char *tty = ttyname(0);
    int out = tty ? open(tty, O_WRONLY | O_NOCTTY) : -1;
    if (out >= 0) { dup2(out, 1); close(out); }
    if (shm >= 0) {
        void *m = mmap(NULL, FB_OFFSET + FB_MAX_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, shm, 0);
        if (m != MAP_FAILED) { fb = m; fb->magic = FB_MAGIC; }
    }
    size_t len = 0;
    uint8_t *wasm = slurp_file(argv[1], &len);
    if (!wasm) { say("error cannot read the kernel: %s", strerror(errno)); return 2; }
    H.prompt_match = " # ";
    H.use_stdin = 1;
    H.jit = &J;
    parse_wasm_metadata(&H, wasm, len, 0, 0);
    find_devices(wasm, len);
    if (!H.cmdline[0]) snprintf(H.cmdline, sizeof H.cmdline, "console=hvc0 rdinit=/init");
    if (cw_jit_init(&J, 12u << 20, (uint64_t)mem_mib << 20)) { say("error out of address space"); return 1; }
    cw_jit_set_host_fn(&J, host_call, &H);
    uint64_t t = real_mono_ns();
    uint32_t rc = cw_jit_load(&J, wasm, len);
    uint64_t load = us_since(t);
    if (rc || cw_jit_set_mem_pages(&J, mem_mib * 16)) { say("error kernel rejected: %u", rc); return 1; }
    t = real_mono_ns();
    rc = cw_jit_compile(&J, wasm, len);
    uint64_t jit = us_since(t);
    uint32_t start = clever_wasm_find_export(wasm, len, J.vm, J.vm_words, (const uint8_t *)"_start", 6);
    uint32_t fork_ret = clever_wasm_find_export(wasm, len, J.vm, J.vm_words, (const uint8_t *)"ret_from_fork", 13);
    if (rc || start == UINT32_MAX || fork_ret == UINT32_MAX || cw_jit_prepare(&J, start, &H.fn_start) || cw_jit_prepare(&J, fork_ret, &H.fn_ret_from_fork)) {
        say("error kernel not runnable: %u", rc);
        return 1;
    }
    uint32_t total = J.image->meta[CW_META_NFUNCS] - H.num_imports, native = 0;
    for (uint32_t f = H.num_imports; f < H.num_imports + total; f++) native += cw_jit_native(&J, f) != 0;
    uint32_t code_bytes = J.image->meta[CW_META_WORDS] * 4;
    H.kw = kw_jit_create(&J, 0);

    pthread_t th;
    if (pipe(wake) || pthread_create(&th, NULL, reader, NULL)) return 1;
    for (int i = 0; i < 2; i++) fcntl(wake[i], F_SETFL, O_NONBLOCK);
    say("ready %.2f %.2f %u %u %u", (double)load / 1e3, (double)jit / 1e3, native, total, code_bytes);

    /* Everything is compiled; the machine starts when the app says so. */
    for (char c[64];;) {
        struct pollfd w = {.fd = wake[0], .events = POLLIN};
        if (!next_command(c)) { poll(&w, 1, -1); continue; }
        unsigned a, b;
        if (!strcmp(c, "boot")) break;
        if (!strcmp(c, "quit")) return 0;
        if (sscanf(c, "size %u %u", &a, &b) == 2 && a - 1 < 1000 && b - 1 < 1000) { rows = a; cols = b; }
    }
    int fl = fcntl(0, F_GETFL);
    if (fl >= 0) fcntl(0, F_SETFL, fl | O_NONBLOCK);
    H.t_boot_start = now_ms();
    Fiber *f0 = fiber_alloc(&H);
    if (!f0) return 1;
    fiber_init_stack(f0, fiber_entry_start, &H);
    H.cur_fiber = f0;
    while (!H.exited) {
        parked_for = PARK_NONE;
        cw_fiber_switch(&H.main_sp, H.cur_fiber->sp);
        uint64_t bytes = 0, t0 = real_mono_ns();
        int bad;
        switch (H.exited ? PARK_NONE : parked_for) {
        case PARK_SNAP:
            bad = take_snapshot(&bytes);
            if (bad) say("error snapshot failed");
            else say("snap %.1f %llu", (double)(real_mono_ns() - t0) / 1e3, (unsigned long long)bytes);
            break;
        case PARK_RESTORE:
            bad = restore_snapshot();
            if (bad) { say("error there is no snapshot"); break; }
            say("restore %.1f", (double)(real_mono_ns() - t0) / 1e3);
            announce_fb();
            say("input %u", D.in_mask);
            break;
        case PARK_QUIT: say("exit 0"); return 0;
        case PARK_NONE: break;
        }
    }
    if (H.trap_msg[0]) say("error %s", H.trap_msg);
    say("exit %u", H.exit_code);
    return 0;
}
