/* clever-unkernel: run Linux (unkernel.wasm) on the verified clever-wasm JIT.
 *
 * One Module (the compiled kernel, shared and read-only) backs any number of sandboxes.
 * A sandbox is one Linux machine: copy-on-write guest RAM, one vCPU per OS thread, and the
 * devices Linux asks its host for (console, clock, entropy, vsock with a 9P file server, network).
 *
 *   code cache   The load and compile results are stored once and mapped afterwards.
 *   snapshots    Linux parks every task, so that the whole machine is in its RAM, and calls
 *                wasm_snapshot_point(). The host takes a copy-on-write view of the RAM there.
 *                A restore maps such a view into a new instance and calls kw_resume().
 *   mounts       9P2000.L over vsock, resolved component by component below one directory.
 *   SMP          jit/unkernel_smp.c: vCPU threads, futexes and Wasm atomics.
 *
 * Hosts: Apple Silicon macOS (with the kwemu host-JIT bridge), Linux AArch64 and Linux x86_64
 * (kwemu interprets guest code there, as with --no-kwemu-jit). See docs/UNKERNEL.md.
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
#include "../desktop/wasmdroid_virgl.h"
#include <CommonCrypto/CommonDigest.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/mount.h>
#else
#define CW_UNK_KWEMU_JIT 0
#include <sys/random.h>
#include <sys/statfs.h>
#endif
#include "cw_interp.h"
#include "unkernel_net.h"
#include "unkernel_smp.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <linux/fs.h>
#include <sys/syscall.h>
#elif defined(__APPLE__)
#include <sys/clonefile.h>
#endif

/* fiber_arm64.S spells its symbols the Mach-O way; ELF C symbols have no underscore. */
#if defined(__aarch64__) && !defined(__APPLE__)
extern void cw_fiber_switch(void **save_sp, void *new_sp) __asm__("_cw_fiber_switch");
extern void cw_fiber_trampoline(void) __asm__("_cw_fiber_trampoline");
#else
extern void cw_fiber_switch(void **save_sp, void *new_sp);
extern void cw_fiber_trampoline(void);
#endif

/* Interpreter call depth and value-stack base (x86-64) and the native stack limit, saved per fiber. */
#define CTX_LIMIT(c) ((c)->reserved[25])
#if defined(__x86_64__)
#define CTX_DEPTH(c) ((c)->depth)
#define CTX_VFP(c) ((c)->vfp)
#define IMAGE_USED(img) ((size_t)(img)->meta[CW_META_BYTES])
#else
#define IMAGE_USED(img) ((size_t)(img)->meta[CW_META_WORDS] * 4u)
#endif

/* Changes to the engine or the host must invalidate cached code: build_unkernel.sh passes a
 * digest of every source that goes into the cached state. */
#ifndef CW_UNK_BUILD_ID
#define CW_UNK_BUILD_ID "unversioned-build"
#endif

#define VM_WORDS ((12ull << 20) - CW_JIT_CTX_WORDS) /* interpreter buffer: whole pages with its context */
#define VM_MEM_PAGES 5u                  /* vm header words (src/vm_layout.clvr) */
#define VM_TABLE_LEN 8u
#define VM_GLOBALS 64u
#define VM_TABLE 3104u
#define VM_FUNCS 68640u
#define WASM_PAGE 65536u
#define CODE_MAP_BYTES (128ull << 20)    /* branch range: kernel code, then the kwemu arena */
#define ALIGN_FILE 65536u                /* file sections map on any page size up to 64 KiB */

#define FIBER_STACK_SIZE (256u * 1024u)
#define FIBER_GUARD_SIZE (64u * 1024u)
#define FIBER_TOTAL_SIZE (FIBER_GUARD_SIZE + FIBER_STACK_SIZE)
#define FIBER_POOL_MAX 64
#define FIBER_MAP_CAP 4096u              /* open-addressed table of parked tasks */

enum { WASI_ESUCCESS = 0, WASI_EAGAIN = 6, WASI_EBADF = 8, WASI_EFAULT = 21, WASI_EINVAL = 28, WASI_ENOENT = 44 };
enum { LINUX_ENOENT = 2, LINUX_EIO = 5, LINUX_EAGAIN = 11, LINUX_EBUSY = 16, LINUX_ENODEV = 19, LINUX_EINVAL = 22, LINUX_EROFS = 30 };
/* Bits of the pending-interrupt word the kernel exports as wasm_host_irqs. */
enum { IRQ_CONSOLE = 1, IRQ_NET = 2, IRQ_INPUT = 5, IRQ_VSOCK = 6, IRQ_SNAPSHOT = 8, IRQ_VIRTIO = 10 };

#define EXIT_TIMEOUT 124u
#define EXIT_HOST 255u

#define log_err(...) (fprintf(stderr, "clever-unkernel: " __VA_ARGS__), fputc('\n', stderr))

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static uint64_t clock_ns(clockid_t clk) {
    struct timespec ts;
    clock_gettime(clk, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static size_t align_up(size_t n, size_t a) { return (n + a - 1u) / a * a; }

static void put_u16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put_u64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint16_t get_u16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t get_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t get_u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static int write_all(int fd, const void *data, size_t n) {
    const uint8_t *p = data;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) {
                struct pollfd pfd = {.fd = fd, .events = POLLOUT};
                poll(&pfd, 1, -1);
                continue;
            }
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static int read_at(int fd, void *data, size_t n, off_t off) {
    uint8_t *p = data;
    while (n) {
        ssize_t r = pread(fd, p, n, off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        p += r;
        off += r;
        n -= (size_t)r;
    }
    return 0;
}

static int write_at(int fd, const void *data, size_t n, off_t off) {
    const uint8_t *p = data;
    while (n) {
        ssize_t w = pwrite(fd, p, n, off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        p += w;
        off += w;
        n -= (size_t)w;
    }
    return 0;
}

static int all_zero(const uint8_t *p, size_t n) {
    const uint64_t *w = (const uint64_t *)(const void *)p;
    for (size_t i = 0; i < n / 8; i += 8)
        if (w[i] | w[i + 1] | w[i + 2] | w[i + 3] | w[i + 4] | w[i + 5] | w[i + 6] | w[i + 7]) return 0;
    return 1;
}

/* Write page-aligned memory and leave holes for pages that are zero or that `skip` (one bit
 * per 4 KiB page, may be NULL) marks as free. Returns the bytes written, or -1. */
static int64_t write_sparse(int fd, const uint8_t *p, size_t n, off_t off, const uint64_t *skip, uint64_t skip_bits) {
    int64_t written = 0;
    size_t run = SIZE_MAX;
    for (size_t at = 0; at <= n; at += 4096) {
        uint64_t page = at / 4096;
        int hole = at == n || (skip && page < skip_bits && (skip[page / 64] >> (page & 63) & 1)) ||
                   all_zero(p + at, 4096);
        if (!hole && run == SIZE_MAX) run = at;
        if (hole && run != SIZE_MAX) {
            if (write_at(fd, p + run, at - run, off + (off_t)run)) return -1;
            written += (int64_t)(at - run);
            run = SIZE_MAX;
        }
    }
    return written;
}

static int host_random(void *buf, size_t len) {
#if defined(__APPLE__)
    arc4random_buf(buf, len);
    return 0;
#else
    uint8_t *p = buf;
    while (len) {
        ssize_t n = getrandom(p, len < 1u << 20 ? len : 1u << 20, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
#endif
}

#if defined(__APPLE__)
static void sha256(const void *data, size_t n, uint8_t out[32]) { CC_SHA256(data, (CC_LONG)n, out); }
#else
static void sha256_block(uint32_t h[8], const uint8_t *p) {
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
#define ROR(x, n) ((x) >> (n) | (x) << (32 - (n)))
    uint32_t w[64], s[8];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++)
        w[i] = w[i - 16] + w[i - 7] + (ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ w[i - 15] >> 3) +
               (ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ w[i - 2] >> 10);
    memcpy(s, h, sizeof s);
    for (int i = 0; i < 64; i++) {
        uint32_t a = s[7] + (ROR(s[4], 6) ^ ROR(s[4], 11) ^ ROR(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + k[i] + w[i];
        uint32_t b = (ROR(s[0], 2) ^ ROR(s[0], 13) ^ ROR(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
        memmove(s + 1, s, 28);
        s[4] += a;
        s[0] = a + b;
    }
    for (int i = 0; i < 8; i++) h[i] += s[i];
#undef ROR
}

static void sha256(const void *data, size_t n, uint8_t out[32]) {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    const uint8_t *p = data;
    uint8_t tail[128] = {0};
    size_t rest = n % 64, pad = rest < 56 ? 64 : 128;
    for (size_t i = 0; i + 64 <= n; i += 64) sha256_block(h, p + i);
    memcpy(tail, p + n - rest, rest);
    tail[rest] = 0x80;
    for (int i = 0; i < 8; i++) tail[pad - 1 - (size_t)i] = (uint8_t)((uint64_t)n * 8 >> (8 * i));
    for (size_t i = 0; i < pad; i += 64) sha256_block(h, tail + i);
    for (int i = 0; i < 32; i++) out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
}
#endif

static void hex(const uint8_t *p, size_t n, char *out) {
    for (size_t i = 0; i < n; i++) snprintf(out + 2 * i, 3, "%02x", p[i]);
}

#if !CW_UNK_KWEMU_JIT
/* No host JIT for guest code blocks on this host: kwemu interprets them. */
typedef struct KwJit { int unused; } KwJit;
static uint32_t kw_host_jit_caps(const KwJit *kw) { (void)kw; return 0; }
static int kw_host_jit_compile(KwJit *kw, uint64_t ptr, uint64_t len, uint32_t slot, uint32_t flags) {
    (void)kw; (void)ptr; (void)len; (void)slot; (void)flags;
    return -1;
}
static void kw_host_jit_free(KwJit *kw, uint32_t slot) { (void)kw; (void)slot; }
static void kw_jit_destroy(KwJit *kw, int report) {
    (void)kw;
    if (report) fprintf(stderr, "  kwemu JIT:      caps=0 (the host JIT bridge is Apple Silicon only)\n");
}
#endif

#if CW_UNK_KWEMU_JIT
#include "unkernel_arm64_sfi.c" /* here, so that every program built from this file has the mode */
#else
typedef struct Sfi Sfi;
static uint32_t sfi_host_caps(const Sfi *s) { (void)s; return 0; }
static int sfi_host_compile(Sfi *s, uint64_t ptr, uint64_t len, uint32_t slot) { (void)s; (void)ptr; (void)len; (void)slot; return -1; }
static void sfi_host_free(Sfi *s, uint32_t slot) { (void)s; (void)slot; }
static void sfi_destroy(Sfi *s, int report) { (void)s; (void)report; }
#endif

#if defined(__x86_64__)
/* As the ARM64 host's: expose `pages` of zero-filled guest RAM. */
static int cw_jit_set_mem_pages(CwJit *j, uint32_t pages) {
    uint64_t bytes = (uint64_t)pages * WASM_PAGE, old = j->ctx->reserved[0];
    if (pages < j->vm[VM_MEM_PAGES] || pages > j->vm[VM_MEM_PAGES + 1] || bytes > j->mem_len) return -1;
    if (bytes > old && mprotect(j->mem + old, bytes - old, PROT_READ | PROT_WRITE)) return -1;
    if (bytes > old) j->ctx->reserved[0] = bytes;
    j->vm[VM_MEM_PAGES] = pages;
    j->ctx->memlim = (int64_t)j->ctx->reserved[0] - 8;
    return 0;
}
#endif

/* ---- the module: imports, metadata and compiled code shared by every sandbox ---- */
typedef enum {
    IMP_RET_ZERO = 0,
    IMP_RET_ENODEV_I32,
    IMP_RET_ENODEV_I64,
    IMP_KW_CAPS,
    IMP_KW_COMPILE,
    IMP_KW_FREE,
    IMP_SWITCH_TO,
    IMP_STACK_DROP,
    IMP_SNAPSHOT_POINT,
    IMP_CPU_COUNT,
    IMP_CPU_START,
    IMP_INIT_FLAG,
    IMP_ATOMIC,
    IMP_CONSOLE_SIZE,
    IMP_VSOCK_INIT,
    IMP_VSOCK_SEND,
    IMP_VSOCK_RX_LEN,
    IMP_VSOCK_RECV,
    IMP_NET_INIT,
    IMP_NET_SEND,
    IMP_NET_RX_LEN,
    IMP_NET_RECV,
    IMP_BLOCK_INFO,
    IMP_BLOCK_SUBMIT,
    IMP_VIRTIO_INIT,
    IMP_VIRTIO_FEATURES,
    IMP_VIRTIO_SET_FEATURES,
    IMP_VIRTIO_CONFIG,
    IMP_VIRTIO_STATUS,
    IMP_VIRTIO_QUEUE_MAX,
    IMP_VIRTIO_QUEUE_SET,
    IMP_VIRTIO_INTERRUPT,
    IMP_VIRTIO_NOTIFY,
    IMP_FB_INIT,
    IMP_FB_MODE,
    IMP_FB_ATTACH,
    IMP_INPUT_INIT,
    IMP_INPUT_READ,
    IMP_INPUT_STATE,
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
} ImpKind;

static const struct { const char *name; ImpKind kind; } import_table[] = {
    {"wasi_snapshot_preview1.random_get", IMP_RANDOM_GET},
    {"wasi_snapshot_preview1.clock_time_get", IMP_CLOCK_TIME_GET},
    {"wasi_snapshot_preview1.proc_exit", IMP_PROC_EXIT},
    {"wasi_snapshot_preview1.fd_write", IMP_FD_WRITE},
    {"wasi_snapshot_preview1.fd_read", IMP_FD_READ},
    {"wasi_snapshot_preview1.poll_oneoff", IMP_POLL_ONE_OFF},
    {"wasi_snapshot_preview1.sched_yield", IMP_SCHED_YIELD},
    {"wasi_snapshot_preview1.args_sizes_get", IMP_ARGS_SIZES_GET},
    {"wasi_snapshot_preview1.args_get", IMP_ARGS_GET},
    {"wasi_snapshot_preview1.fd_prestat_get", IMP_FD_PRESTAT_GET},
    {"wasi_snapshot_preview1.fd_prestat_dir_name", IMP_FD_PRESTAT_DIR_NAME},
    {"wasi_snapshot_preview1.path_open", IMP_PATH_OPEN},
    {"wasi_snapshot_preview1.fd_close", IMP_FD_CLOSE},
    {"wasi_snapshot_preview1.fd_filestat_get", IMP_FD_FILESTAT_GET},
    {"unkernel.wasm_switch_to", IMP_SWITCH_TO},
    {"unkernel.wasm_stack_drop", IMP_STACK_DROP},
    {"unkernel.wasm_snapshot_point", IMP_SNAPSHOT_POINT},
    {"unkernel.wasm_cpu_count", IMP_CPU_COUNT},
    {"unkernel.wasm_cpu_start", IMP_CPU_START},
    {"unkernel.wasm_init_flag", IMP_INIT_FLAG},
    {"unkernel.kw_host_jit_caps", IMP_KW_CAPS},
    {"unkernel.kw_host_jit_compile", IMP_KW_COMPILE},
    {"unkernel.kw_host_jit_free", IMP_KW_FREE},
    {"unkernel.wasm_driver_console_size", IMP_CONSOLE_SIZE},
    {"unkernel.wasm_driver_vsock_init", IMP_VSOCK_INIT},
    {"unkernel.wasm_driver_vsock_send", IMP_VSOCK_SEND},
    {"unkernel.wasm_driver_vsock_rx_len", IMP_VSOCK_RX_LEN},
    {"unkernel.wasm_driver_vsock_recv", IMP_VSOCK_RECV},
    {"unkernel.wasm_driver_block_info", IMP_BLOCK_INFO},
    {"unkernel.wasm_driver_block_submit", IMP_BLOCK_SUBMIT},
    {"unkernel.wasm_driver_virtio_init", IMP_VIRTIO_INIT},
    {"unkernel.wasm_driver_virtio_features", IMP_VIRTIO_FEATURES},
    {"unkernel.wasm_driver_virtio_set_features", IMP_VIRTIO_SET_FEATURES},
    {"unkernel.wasm_driver_virtio_config", IMP_VIRTIO_CONFIG},
    {"unkernel.wasm_driver_virtio_status", IMP_VIRTIO_STATUS},
    {"unkernel.wasm_driver_virtio_queue_max", IMP_VIRTIO_QUEUE_MAX},
    {"unkernel.wasm_driver_virtio_queue_set", IMP_VIRTIO_QUEUE_SET},
    {"unkernel.wasm_driver_virtio_interrupt", IMP_VIRTIO_INTERRUPT},
    {"unkernel.wasm_driver_virtio_notify", IMP_VIRTIO_NOTIFY},
    {"unkernel.wasm_driver_fb_init", IMP_FB_INIT},
    {"unkernel.wasm_driver_fb_mode", IMP_FB_MODE},
    {"unkernel.wasm_driver_fb_attach", IMP_FB_ATTACH},
    {"unkernel.wasm_driver_input_init", IMP_INPUT_INIT},
    {"unkernel.wasm_driver_input_read", IMP_INPUT_READ},
    {"unkernel.wasm_driver_input_state", IMP_INPUT_STATE},
    {"unkernel.wasm_driver_net_init", IMP_NET_INIT},
    {"unkernel.wasm_driver_net_send", IMP_NET_SEND},
    {"unkernel.wasm_driver_net_rx_len", IMP_NET_RX_LEN},
    {"unkernel.wasm_driver_net_recv", IMP_NET_RECV},
    {"unkernel.wasm_driver_camera_init", IMP_RET_ENODEV_I64},
    {"unkernel.wasm_driver_sound_init", IMP_RET_ENODEV_I64},
    {"unkernel.wasm_driver_shm_init", IMP_RET_ENODEV_I32},
    {"unkernel.wasm_driver_serial_init", IMP_RET_ENODEV_I32},
    {"unkernel.wasm_driver_serial_open", IMP_RET_ENODEV_I32},
    {"unkernel.wasm_driver_bt_init", IMP_RET_ENODEV_I32},
    {"unkernel.wasm_driver_bt_info", IMP_RET_ENODEV_I32},
    {"unkernel.wasm_driver_bt_open", IMP_RET_ENODEV_I32},
    {"unkernel.wasm_driver_bt_send", IMP_RET_ENODEV_I32},
    {"unkernel.wasm_driver_usb_init", IMP_RET_ENODEV_I32},
    {"unkernel.wasm_driver_usb_port_op", IMP_RET_ENODEV_I32},
    {"unkernel.wasm_driver_usb_submit", IMP_RET_ENODEV_I32},
};

#define MAX_IMPORTS 256u
#define NO_FUNC UINT32_MAX
#define CACHE_MAGIC 0x31454843414b5543ull /* "CUKACHE1" */
#define CACHE_ABI 2u
#define MAX_CPUS 16u

/* First section of a cache file. Offsets are from the start of the file; each section is
 * ALIGN_FILE aligned. The code is a second file, named by `nonce`, because on macOS it has
 * to be a signed file of its own to be mapped executable. */
typedef struct {
    uint64_t magic;
    uint32_t abi, header_bytes;
    char build[72], arch[16];
    uint8_t sha[32], nonce[8];
    uint32_t smp, nimports, nfuncs, native, defined, defined_native, insns, nthunks;
    uint32_t f_start, f_fork, f_resume, f_cpu_entry, f_cpu_resume;
    uint32_t g_irqs, g_init_flag; /* exported globals, NO_FUNC if absent */
    uint32_t init_pages, max_pages;
    uint8_t imports[MAX_IMPORTS];
    uint64_t initrd_off, initrd_len; /* within the wasm file */
    char cmdline[1024];
    uint64_t image_off, thunks_off, vm_off, vm_bytes, ram_off, ram_bytes, total;
    uint64_t text_bytes, text_code; /* mapped length; bytes of compiled kernel code in it */
    double load_ms, compile_ms;
    uint64_t check; /* FNV-1a of everything above */
} CacheHeader;

typedef struct {
    CacheHeader h;
    char path[PATH_MAX];
    const uint8_t *wasm; /* the bundle, mapped read-only */
    size_t wasm_len;
    const uint8_t *initrd;
    size_t initrd_len;
    uint8_t *own_initrd;
    int fd, text_fd;
    const uint8_t *text; /* read-only view of the code, for the copying fallback */
    int text_exec;       /* the code file can be mapped executable */
    const uint32_t *thunks; /* nthunks functions with a per-instance slot, then index_of[] */
    int warm;
    double open_ms, hash_ms, load_ms, compile_ms, store_ms;
} Module;

static uint64_t fnv1a(const void *data, size_t n) {
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t *)data)[i]) * 1099511628211ull;
    return h;
}

static int leb32(const uint8_t **p, const uint8_t *end, uint32_t *out) {
    uint32_t v = 0;
    for (unsigned s = 0; s <= 28 && *p < end; s += 7) {
        uint8_t b = *(*p)++;
        v |= (uint32_t)(b & 127u) << s;
        if (b < 128) { *out = v; return 1; }
    }
    return 0;
}

static int leb_name(const uint8_t **p, const uint8_t *end, const char **s, uint32_t *n) {
    if (!leb32(p, end, n) || *n > (size_t)(end - *p)) return 0;
    *s = (const char *)*p;
    *p += *n;
    return 1;
}

static ImpKind classify_import(const char *mod, uint32_t mlen, const char *name, uint32_t nlen) {
    for (size_t i = 0; i < sizeof import_table / sizeof *import_table; i++) {
        const char *s = import_table[i].name, *dot = strchr(s, '.');
        if ((size_t)(dot - s) == mlen && strlen(dot + 1) == nlen && !memcmp(s, mod, mlen) &&
            !memcmp(dot + 1, name, nlen))
            return import_table[i].kind;
    }
    return IMP_RET_ZERO;
}

/* Imports, exported globals and limits of the kernel module. */
static int parse_kernel(CacheHeader *h, const uint8_t *wasm, size_t len) {
    if (len < 8 || memcmp(wasm, "\0asm\1\0\0\0", 8)) return -1;
    const uint8_t *p = wasm + 8, *end = wasm + len;
    h->g_irqs = h->g_init_flag = NO_FUNC;
    while (p < end) {
        uint32_t id = *p++, size, n;
        if (!leb32(&p, end, &size) || size > (size_t)(end - p)) return -1;
        const uint8_t *next = p + size;
        if (id == 2) {
            if (!leb32(&p, next, &n)) return -1;
            while (n--) {
                const char *mod, *name;
                uint32_t mlen, nlen, flags, lo, hi = 0;
                if (!leb_name(&p, next, &mod, &mlen) || !leb_name(&p, next, &name, &nlen) || p == next) return -1;
                uint8_t kind = *p++;
                if (kind == 0) {
                    if (!leb32(&p, next, &lo) || h->nimports == MAX_IMPORTS) return -1;
                    h->imports[h->nimports++] = (uint8_t)classify_import(mod, mlen, name, nlen);
                } else if (kind == 2) {
                    if (!leb32(&p, next, &flags) || !leb32(&p, next, &lo)) return -1;
                    if ((flags & 1) && !leb32(&p, next, &hi)) return -1;
                    h->init_pages = lo;
                    h->max_pages = flags & 1 ? hi : 65536;
                } else
                    return -1; /* the kernel imports functions and its memory only */
            }
        } else if (id == 7) {
            if (!leb32(&p, next, &n)) return -1;
            while (n--) {
                const char *name;
                uint32_t nlen, index;
                if (!leb_name(&p, next, &name, &nlen) || p == next) return -1;
                uint8_t kind = *p++;
                if (!leb32(&p, next, &index)) return -1;
                if (kind == 3 && nlen == 14 && !memcmp(name, "wasm_host_irqs", 14)) h->g_irqs = index;
                if (kind == 3 && nlen == 23 && !memcmp(name, "__wasm_init_memory_flag", 23)) h->g_init_flag = index;
            }
        }
        p = next;
    }
    return h->init_pages && h->g_irqs < 512 && (h->g_init_flag == NO_FUNC || h->g_init_flag < 512) ? 0 : -1;
}

/* The bundle's initramfs and command line. */
static void parse_bundle(CacheHeader *h, const uint8_t *wasm, size_t len) {
    const uint8_t *p = wasm + 8, *end = wasm + len;
    snprintf(h->cmdline, sizeof h->cmdline, "console=hvc0 rdinit=/init");
    while (p < end) {
        uint32_t id = *p++, size, n;
        if (!leb32(&p, end, &size) || size > (size_t)(end - p)) return;
        const uint8_t *next = p + size;
        const char *name;
        if (!id && leb_name(&p, next, &name, &n)) {
            if (n == 15 && !memcmp(name, "unkernel.initrd", 15)) {
                h->initrd_off = (uint64_t)(p - wasm);
                h->initrd_len = (uint64_t)(next - p);
            } else if (n == 16 && !memcmp(name, "unkernel.cmdline", 16) && next - p < (ptrdiff_t)sizeof h->cmdline) {
                size_t k = (size_t)(next - p);
                memcpy(h->cmdline, p, k);
                h->cmdline[k] = 0;
                h->cmdline[strcspn(h->cmdline, "\r\n")] = 0;
            }
        }
        p = next;
    }
}

/* ---- code file ---- */
#if CW_UNK_KWEMU_JIT
static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

/* An ad-hoc code signature (a CodeDirectory of SHA-256 page hashes in a SuperBlob) for the
 * raw code. macOS maps a signed file executable without copying it and checks each page
 * against these hashes when it is first used. */
static uint8_t *code_signature(const uint8_t *code, size_t n, size_t *size) {
    static const char id[] = "clever-unkernel-code";
    const uint32_t page = 16384, count = (uint32_t)(n / page), hashes = 88 + sizeof id, dir = hashes + count * 32;
    uint8_t *s = calloc(1, 20 + dir), *d = s + 20;
    if (!s) return NULL;
    put_be32(s, 0xfade0cc0); put_be32(s + 4, 20 + dir); put_be32(s + 8, 1); put_be32(s + 16, 20);
    put_be32(d, 0xfade0c02); put_be32(d + 4, dir); put_be32(d + 8, 0x20400);
    put_be32(d + 12, 0x20002); /* ad hoc, linker signed */
    put_be32(d + 16, hashes); put_be32(d + 20, 88); put_be32(d + 28, count); put_be32(d + 32, (uint32_t)n);
    d[36] = 32; d[37] = 2; d[39] = 14;
    memcpy(d + 88, id, sizeof id);
    for (uint32_t i = 0; i < count; i++) sha256(code + (size_t)i * page, page, d + hashes + 32 * i);
    *size = 20 + dir;
    return s;
}
#endif

static int text_write(int fd, const uint8_t *code, size_t n) {
    if (write_at(fd, code, n, 0)) return -1;
#if CW_UNK_KWEMU_JIT
    size_t size = 0;
    uint8_t *sig = code_signature(code, n, &size);
    int rc = sig ? write_at(fd, sig, size, (off_t)n) : -1;
    free(sig);
    return rc;
#else
    return 0;
#endif
}

/* Attach the code file. text_exec stays 0 if the system does not let us execute from it. */
static int text_attach(Module *m) {
    struct stat st;
    size_t n = m->h.text_bytes;
    if (fstat(m->text_fd, &st) || (uint64_t)st.st_size < n) return -1;
    m->text = mmap(NULL, n, PROT_READ, MAP_PRIVATE, m->text_fd, 0);
    if (m->text == MAP_FAILED) return -1;
    if (getenv("CW_UNK_COPY_CODE")) return 0;
#if CW_UNK_KWEMU_JIT
    fsignatures_t sig = {.fs_blob_start = (void *)(uintptr_t)n, .fs_blob_size = (size_t)st.st_size - n};
    if (fcntl(m->text_fd, F_ADDFILESIGS_RETURN, &sig) == -1) return 0;
#endif
    void *probe = mmap(NULL, n, PROT_READ | PROT_EXEC, MAP_PRIVATE, m->text_fd, 0);
    if (probe != MAP_FAILED) {
        munmap(probe, n);
        m->text_exec = 1;
    }
    return 0;
}

/* Where kwemu may install code, the function table branches to a thunk that loads the
 * target from the instance (jit/unkernel_kwemu_jit.h). Those are the table's functions with
 * kwemu's block signature. `out` receives their indices, then the index by function. */
static uint32_t collect_thunks(const CwJit *j, uint32_t *out) {
#if CW_UNK_KWEMU_JIT
    uint32_t n = 0, nfuncs = j->image->meta[CW_META_NFUNCS];
    uint16_t *index_of = (uint16_t *)(void *)(out + KW_MAX_THUNKS);
    for (uint64_t i = 0; i < j->vm[VM_TABLE_LEN]; i++) {
        uint64_t f = j->vm[VM_TABLE + i];
        if (f >= nfuncs || index_of[f] || n == KW_MAX_THUNKS) continue;
        uint64_t sig = j->vm[VM_FUNCS + 2 * f + 1];
        if ((sig >> 16 & 65535) != 4 || sig >> 48 != 1 || j->image->fp_params[f] || j->image->fp_results[f]) continue;
        out[n] = (uint32_t)f;
        index_of[f] = (uint16_t)++n;
    }
    return n;
#else
    (void)j; (void)out;
    return 0;
#endif
}

#define THUNKS_BYTES ((4096u * 4u) + 2u * CW_JIT_MAX_FUNCS)

/* ---- cache directory ---- */
static int make_dirs(char *path) {
    for (char *p = path + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        int rc = mkdir(path, 0700);
        *p = '/';
        if (rc && errno != EEXIST && errno != EISDIR && errno != EROFS) return -1;
    }
    return mkdir(path, 0700) && errno != EEXIST ? -1 : 0;
}

/* The cache holds code this process will run: use only a directory nobody else can write. */
static int open_cache_dir(const char *dir, char *path, size_t size) {
    const char *xdg = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
    if (dir) snprintf(path, size, "%s", dir);
    else if (xdg && *xdg == '/') snprintf(path, size, "%s/clever-wasm/unkernel", xdg);
    else if (home && *home == '/') snprintf(path, size, "%s/.cache/clever-wasm/unkernel", home);
    else return -1;
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/') path[--n] = 0;
    if (!n || make_dirs(path)) return -1;
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    struct stat st;
    if (fd >= 0 && (fstat(fd, &st) || st.st_uid != geteuid() || (st.st_mode & 022))) {
        log_err("ignoring the cache directory %s: it must belong to you and not be writable by others", path);
        close(fd);
        return -1;
    }
    return fd;
}

static int own_file(int fd, struct stat *st) {
    return !fstat(fd, st) && S_ISREG(st->st_mode) && st->st_uid == geteuid() && !(st->st_mode & 022);
}

/* Remembers a file's digest by its identity, so that a warm start need not read 13 MiB. */
typedef struct {
    uint64_t magic, dev, ino, size, mtime_ns, ctime_ns;
    uint8_t sha[32];
    uint64_t check;
} DigestRef;

#if defined(__APPLE__)
#define ST_NS(st, f) ((uint64_t)(st)->st_##f##timespec.tv_sec * 1000000000ull + (uint64_t)(st)->st_##f##timespec.tv_nsec)
#else
#define ST_NS(st, f) ((uint64_t)(st)->st_##f##tim.tv_sec * 1000000000ull + (uint64_t)(st)->st_##f##tim.tv_nsec)
#endif

static void wasm_digest(Module *m, int dir, const struct stat *st) {
    DigestRef want = {.magic = CACHE_MAGIC, .dev = (uint64_t)st->st_dev, .ino = (uint64_t)st->st_ino,
                      .size = (uint64_t)st->st_size, .mtime_ns = ST_NS(st, m), .ctime_ns = ST_NS(st, c)}, got;
    const size_t id = offsetof(DigestRef, sha);
    char name[64];
    snprintf(name, sizeof name, "%016llx.digest", (unsigned long long)fnv1a(&want, id));
    int fd = dir >= 0 ? openat(dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC) : -1;
    if (fd >= 0) {
        struct stat own;
        int ok = own_file(fd, &own) && !read_at(fd, &got, sizeof got, 0) && !memcmp(&got, &want, id) &&
                 got.check == fnv1a(&got, offsetof(DigestRef, check));
        close(fd);
        if (ok) { memcpy(m->h.sha, got.sha, 32); return; }
    }
    double t = now_ms();
    sha256(m->wasm, m->wasm_len, m->h.sha);
    m->hash_ms = now_ms() - t;
    /* A file changed this recently could change again within its timestamp's resolution. */
    if (dir < 0 || clock_ns(CLOCK_REALTIME) < want.ctime_ns + 2000000000ull) return;
    memcpy(want.sha, m->h.sha, 32);
    want.check = fnv1a(&want, offsetof(DigestRef, check));
    char tmp[96];
    snprintf(tmp, sizeof tmp, "%s.%ld", name, (long)getpid());
    if ((fd = openat(dir, tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) < 0) return;
    int bad = write_at(fd, &want, sizeof want, 0);
    close(fd);
    if (bad || renameat(dir, tmp, dir, name)) unlinkat(dir, tmp, 0);
}

/* Both the file name and the checked image header distinguish the ISA
 * subset. A copied cache cannot enable SHA3 or LSE atomics on a baseline AArch64 host. */
static const char *cache_arch(void) {
#if defined(__aarch64__)
    uint32_t f = cw_jit_arm_features() & 3u;
    if (f == 3u) return CW_UNK_ARCH "+sha3+lse"; /* fits CacheHeader.arch[16] */
    if (f == 1u) return CW_UNK_ARCH "+sha3";
    if (f == 2u) return CW_UNK_ARCH "+lse";
#endif
    return CW_UNK_ARCH;
}

static void cache_names(const CacheHeader *h, char *prefix, char *image, char *text, size_t size) {
    char sha[65], nonce[17];
    hex(h->sha, 32, sha);
    hex(h->nonce, 8, nonce);
    snprintf(prefix, size, "%s-%s-%s-", sha, h->smp ? "smp" : "up", cache_arch());
    snprintf(image, size, "%s%016llx.image", prefix, (unsigned long long)fnv1a(CW_UNK_BUILD_ID, sizeof CW_UNK_BUILD_ID));
    snprintf(text, size, "%s%s.code", prefix, nonce);
}

static int header_valid(const CacheHeader *h, const CacheHeader *want, uint64_t file_size) {
    if (h->magic != CACHE_MAGIC || h->abi != CACHE_ABI || h->header_bytes != sizeof *h ||
        h->check != fnv1a(h, offsetof(CacheHeader, check)) || h->total != file_size ||
        memcmp(h->sha, want->sha, 32) || h->smp != want->smp || strncmp(h->build, CW_UNK_BUILD_ID, sizeof h->build - 1) ||
        strncmp(h->arch, cache_arch(), sizeof h->arch))
        return 0;
    return h->image_off + sizeof(CwJitImage) <= h->thunks_off && h->thunks_off + THUNKS_BYTES <= h->vm_off &&
           h->vm_off + h->vm_bytes <= h->ram_off && h->ram_off + h->ram_bytes <= h->total &&
           h->text_bytes % ALIGN_FILE == 0 && h->text_bytes < CODE_MAP_BYTES && h->nimports <= MAX_IMPORTS;
}

static int map_thunks(Module *m) {
    m->thunks = mmap(NULL, align_up(THUNKS_BYTES, ALIGN_FILE), PROT_READ, MAP_PRIVATE, m->fd, (off_t)m->h.thunks_off);
    return m->thunks == MAP_FAILED ? -1 : 0;
}

static int cache_load(Module *m, int dir) {
    char prefix[128], image[160], text[160];
    for (int attempt = 0; attempt < 2; attempt++) { /* a concurrent store may replace both files */
        CacheHeader h;
        struct stat st;
        cache_names(&m->h, prefix, image, text, sizeof image);
        int fd = openat(dir, image, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return -1;
        if (!own_file(fd, &st) || read_at(fd, &h, sizeof h, 0) || !header_valid(&h, &m->h, (uint64_t)st.st_size)) {
            close(fd);
            return -1;
        }
        cache_names(&h, prefix, image, text, sizeof image);
        int text_fd = openat(dir, text, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (text_fd < 0) { close(fd); continue; }
        m->h = h;
        m->fd = fd;
        m->text_fd = text_fd;
        if (own_file(text_fd, &st) && !text_attach(m) && !map_thunks(m)) return 0;
        close(fd);
        close(text_fd);
        return -1;
    }
    return -1;
}

static uint32_t loader_host_call(void *ud, uint32_t f, const uint64_t *args, uint32_t np, uint64_t *res, uint32_t nr) {
    struct { CwJit *j; const CacheHeader *h; } *l = ud;
    (void)np;
    if (f < l->h->nimports && l->h->imports[f] == IMP_ATOMIC)
        return us_atomic_call(NULL, l->j->mem, l->h->init_pages * (uint64_t)WASM_PAGE, args, res);
    for (uint32_t i = 0; i < nr; i++) res[i] = 0;
    return 0;
}

static uint32_t find_export(const CwJit *j, const uint8_t *wasm, size_t len, const char *name) {
    return clever_wasm_find_export(wasm, len, j->vm, j->vm_words, (const uint8_t *)name, strlen(name));
}

/* Load and compile the kernel with the verified engine and write both cache files. */
static int cold_build(Module *m, int dir) {
    CacheHeader *h = &m->h;
    const uint8_t *wasm = m->wasm;
    uint8_t *own = NULL, *code = NULL, *thunks = NULL;
    size_t len = m->wasm_len;
    int rc = -1;
    UsAtomics atomics = {.import = NO_FUNC};
    CwJit j = {0};
    char prefix[128], image[160] = "", text[160] = "", tmp[200] = "";
    parse_bundle(h, m->wasm, m->wasm_len);
    if (h->smp) {
        char why[160] = "";
        if (us_smp_kernel(m->wasm, m->wasm_len, &own, &len, sha256, why, sizeof why) ||
            us_lower_atomics(&own, &len, &atomics, why, sizeof why)) {
            log_err("no SMP kernel: %s", why);
            goto out;
        }
        wasm = own;
    }
    if (parse_kernel(h, wasm, len)) { log_err("not an unkernel module"); goto out; }
    if (atomics.import < h->nimports) h->imports[atomics.import] = IMP_ATOMIC;

    double t = now_ms();
    struct { CwJit *j; const CacheHeader *h; } loader = {&j, h};
    if (cw_jit_init(&j, VM_WORDS, (uint64_t)h->init_pages * WASM_PAGE)) { log_err("out of address space"); goto out; }
    cw_jit_set_host_fn(&j, loader_host_call, &loader);
    uint32_t err = cw_jit_load(&j, wasm, len);
    if (err) { log_err("the engine rejected the kernel: error %u", err); goto out; }
    m->load_ms = now_ms() - t;
    t = now_ms();
    /* The cache holds finished code, which any number of processes map read-only. */
    if ((err = cw_jit_compile(&j, wasm, len)) || (err = cw_jit_finish(&j))) { log_err("compilation failed: error %u", err); goto out; }
    m->compile_ms = now_ms() - t;

    t = now_ms();
    h->f_start = find_export(&j, wasm, len, "_start");
    h->f_fork = find_export(&j, wasm, len, "ret_from_fork");
    h->f_resume = find_export(&j, wasm, len, "kw_resume");
    h->f_cpu_entry = find_export(&j, wasm, len, "kw_secondary_entry");
    h->f_cpu_resume = find_export(&j, wasm, len, "kw_secondary_resume");
    if (h->f_start == NO_FUNC || h->f_fork == NO_FUNC) { log_err("the module has no _start or ret_from_fork"); goto out; }
    CwJitImage *img = calloc(1, align_up(sizeof *img, ALIGN_FILE));
    thunks = calloc(1, align_up(THUNKS_BYTES, ALIGN_FILE));
    if (!img || !thunks) { free(img); goto out; }
    *img = *j.image;
    img->code = NULL;
    img->wasm_copy = NULL;
    h->nthunks = collect_thunks(&j, (uint32_t *)(void *)thunks);
    size_t used = IMAGE_USED(img);
    h->text_code = used;
    h->text_bytes = align_up(align_up(used, 64) + h->nthunks * 12u + atomics.count * 96u, ALIGN_FILE);
    h->nfuncs = img->meta[CW_META_NFUNCS];
    h->native = img->meta[CW_META_NATIVE];
    h->defined = h->nfuncs - h->nimports;
    h->defined_native = 0;
    for (uint32_t f = h->nimports; f < h->nfuncs; f++) h->defined_native += cw_jit_native(&j, f) != 0;
    h->insns = clever_wasm_code_len(j.vm, j.vm_words);
    code = calloc(1, h->text_bytes);
    if (!code) { free(img); goto out; }
    memcpy(code, j.image->code, used);
#if defined(__aarch64__)
    uint32_t *w = (uint32_t *)(void *)code, at = (uint32_t)(align_up(used, 64) / 4);
    at += us_native_atomics(w, at, &atomics, &img->meta[CW_META_ENTRY(0)], img->meta[CW_META_TRAP_EXIT]);
#endif
#if CW_UNK_KWEMU_JIT
    for (uint32_t k = 0; k < h->nthunks; k++, at += 3) {
        uint32_t from = img->meta[CW_META_FUNCTAB] + ((const uint32_t *)(const void *)thunks)[k];
        w[from] = 0x14000000u | ((at - from) & 0x3ffffffu);
        w[at] = 0xf9400000u | (KW_CTX_SLOTS / 8) << 10 | 28u << 5 | 16; /* ldr x16, [x28, #slots] */
        w[at + 1] = 0xf9400000u | k << 10 | 16u << 5 | 16;              /* ldr x16, [x16, #8k]    */
        w[at + 2] = 0xd61f0200u;                                        /* br  x16                */
    }
#endif
#if defined(__aarch64__)
    (void)at;
#endif

    /* vmBuf words past the last one in use are zero and need no file space. */
    size_t words = VM_WORDS;
    while (words > 1 && !j.vm[words - 1]) words--;
    h->magic = CACHE_MAGIC;
    h->abi = CACHE_ABI;
    h->header_bytes = sizeof *h;
    snprintf(h->build, sizeof h->build, "%s", CW_UNK_BUILD_ID);
    snprintf(h->arch, sizeof h->arch, "%s", cache_arch());
    host_random(h->nonce, sizeof h->nonce);
    h->image_off = align_up(sizeof *h, ALIGN_FILE);
    h->thunks_off = h->image_off + align_up(sizeof *img, ALIGN_FILE);
    h->vm_off = h->thunks_off + align_up(THUNKS_BYTES, ALIGN_FILE);
    h->vm_bytes = align_up((CW_JIT_CTX_WORDS + words) * 8, ALIGN_FILE);
    h->ram_off = h->vm_off + h->vm_bytes;
    h->ram_bytes = (uint64_t)h->init_pages * WASM_PAGE;
    h->total = h->ram_off + h->ram_bytes;
    h->load_ms = m->load_ms;
    h->compile_ms = m->compile_ms;
    h->check = fnv1a(h, offsetof(CacheHeader, check));

    if (dir >= 0) {
        cache_names(h, prefix, image, text, sizeof image);
        snprintf(tmp, sizeof tmp, "%s.%ld", image, (long)getpid());
        m->fd = openat(dir, tmp, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        m->text_fd = openat(dir, text, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    } else { /* no cache: the same files, without names */
        char a[] = "/tmp/clever-unkernel.XXXXXX", b[] = "/tmp/clever-unkernel.XXXXXX";
        if ((m->fd = mkstemp(a)) >= 0) unlink(a);
        if ((m->text_fd = mkstemp(b)) >= 0) unlink(b);
    }
    uint8_t *vm_copy = (uint8_t *)j.block; /* the context before vmBuf is per instance */
    memset(vm_copy, 0, CW_JIT_CTX_WORDS * 8);
    int bad = m->fd < 0 || m->text_fd < 0 || ftruncate(m->fd, (off_t)h->total) ||
              write_at(m->fd, img, sizeof *img, (off_t)h->image_off) ||
              write_at(m->fd, thunks, THUNKS_BYTES, (off_t)h->thunks_off) ||
              write_sparse(m->fd, vm_copy, h->vm_bytes, (off_t)h->vm_off, NULL, 0) < 0 ||
              write_sparse(m->fd, j.mem, h->ram_bytes, (off_t)h->ram_off, NULL, 0) < 0 ||
              write_at(m->fd, h, sizeof *h, 0) || text_write(m->text_fd, code, h->text_bytes);
    free(img);
    if (bad) { log_err("cannot store the compiled kernel: %s", strerror(errno)); goto out; }
    if (dir >= 0) {
        /* macOS ties a signature to a file that is no longer open for writing. */
        close(m->text_fd);
        m->text_fd = openat(dir, text, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (m->text_fd < 0 || renameat(dir, tmp, dir, image)) { log_err("cannot store the cache: %s", strerror(errno)); goto out; }
        tmp[0] = 0;
        /* Drop what earlier builds left for this kernel. Running processes keep their maps. */
        int dup_fd = openat(dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        DIR *d = dup_fd >= 0 ? fdopendir(dup_fd) : NULL;
        for (struct dirent *e; d && (e = readdir(d));)
            if (!strncmp(e->d_name, prefix, strlen(prefix)) && strcmp(e->d_name, image) && strcmp(e->d_name, text))
                unlinkat(dir, e->d_name, 0);
        if (d) closedir(d);
    }
    if (text_attach(m) || map_thunks(m)) { log_err("cannot map the compiled kernel: %s", strerror(errno)); goto out; }
    m->store_ms = now_ms() - t;
    rc = 0;
out:
    if (rc && dir >= 0) {
        if (tmp[0]) unlinkat(dir, tmp, 0);
        if (text[0]) unlinkat(dir, text, 0);
    }
    if (j.block) cw_jit_free(&j);
    cw_jit_cache_clear();
    free(own);
    free(code);
    free(thunks);
    return rc;
}

static int module_open(Module *m, const char *path, int smp, const char *cache_dir, int no_cache) {
    memset(m, 0, sizeof *m);
    double t = now_ms();
    struct stat st;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 8) {
        log_err("cannot read %s: %s", path, fd < 0 ? strerror(errno) : "not a WebAssembly file");
        if (fd >= 0) close(fd);
        return -1;
    }
    m->wasm_len = (size_t)st.st_size;
    m->wasm = mmap(NULL, m->wasm_len, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m->wasm == MAP_FAILED) { log_err("cannot map %s: %s", path, strerror(errno)); return -1; }
    snprintf(m->path, sizeof m->path, "%s", path);
    m->h.smp = smp != 0;
    char dir_path[PATH_MAX];
    int dir = no_cache ? -1 : open_cache_dir(cache_dir, dir_path, sizeof dir_path);
    if (!no_cache && dir < 0 && cache_dir) { log_err("cannot use the cache directory %s", cache_dir); return -1; }
    wasm_digest(m, dir, &st);
    m->warm = dir >= 0 && !cache_load(m, dir);
    int lock = -1;
    if (!m->warm && dir >= 0) {
        /* One process compiles; others that start meanwhile wait and then load its result. */
        lock = openat(dir, "lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (lock >= 0 && !flock(lock, LOCK_EX)) m->warm = !cache_load(m, dir);
    }
    int rc = m->warm ? 0 : cold_build(m, dir);
    if (lock >= 0) close(lock);
    if (dir >= 0) close(dir);
    if (rc) return -1;
    if (m->h.initrd_len && m->h.initrd_off + m->h.initrd_len <= m->wasm_len) {
        m->initrd = m->wasm + m->h.initrd_off;
        m->initrd_len = m->h.initrd_len;
    }
    m->open_ms = now_ms() - t;
    return 0;
}

/* ---- sandboxes ---- */
typedef struct Sandbox Sandbox;

typedef struct Fiber {
    void *base, *sp; /* mapping including its guard; saved stack pointer while parked */
    struct Fiber *next;
} Fiber;

typedef struct {
    uint64_t task; /* Linux task_struct: 0 empty, 1 deleted */
    Fiber *fiber;
} FiberEntry;

typedef struct {
    Sandbox *sb;
    uint32_t id;
    CwJit jit;
    CwJitImage *image; /* private view of the shared image, with this vCPU's code address */
    uint8_t *code;
    KwJit *kw;
    Sfi *sfi; /* --exec-mode arm64-sfi */
    CwJitFn fn_entry, fn_fork;
    uint64_t entry_arg;
    uint64_t *slots; /* targets of the function-table thunks */
    pthread_t thread;
    int started, entered;
    /* Fiber scheduler: every Linux task of this CPU runs on a stack of its own. */
    void *main_sp;
    Fiber *cur, *dead, *pool;
    int pooled;
    uint64_t switch_from, fork_prev, fork_next, switches, forks;
    FiberEntry map[FIBER_MAP_CAP];
} Vcpu;

/* A machine at its consistent point: all its state is in the RAM. */
typedef struct {
    uint64_t magic;
    uint32_t version, header_bytes;
    uint8_t sha[32]; /* the kernel bundle */
    uint32_t smp, cpus, pages, vsock_cid, vsock_rx_max;
    uint32_t disks;         /* bit i: the disk's contents then are in FILE.disk<i> */
    uint64_t mono_ns;       /* the guest's monotonic clock */
    uint64_t ram_off, stored_bytes;
    uint64_t dev_bytes, dev_check; /* the devices' state, behind the RAM */
    uint64_t gpu_off, gpu_bytes;   /* the 3D renderer's, behind that; it checks its own */
    char prompt[128];
    uint64_t check;
} SnapHeader;

typedef struct GpuBlob GpuBlob;
#define MAX_DISKS 4u

typedef struct {
    SnapHeader h;
    const uint8_t *base; /* copy-on-write view in this process, or NULL */
    int fd;              /* file with the RAM at h.ram_off, or -1 */
    uint64_t *free_map;  /* pages that were free */
    uint64_t free_bits;
    uint8_t *dev;        /* h.dev_bytes of device state */
    GpuBlob *gpu;        /* the 3D renderer's state, or NULL */
    int disk[MAX_DISKS]; /* copies of the disks in h.disks */
    double pause_ms, write_ms;
} Snapshot;

#define SNAP_MAGIC 0x3150414e534b5543ull /* "CUKSNAP1" */
#define SNAP_VERSION 4u

typedef struct {
    char *host, *guest;
    int read_only, root_fd;
    char name[8];
} Mount;

typedef struct Packet {
    struct Packet *next;
    uint32_t len;
    uint8_t data[];
} Packet;

typedef struct {
    uint8_t *p;
    size_t n, cap;
} Buffer;

typedef struct NineFid {
    struct NineFid *next;
    uint32_t fid;
    int fd; /* open file, or -1 */
    int dir, append;
    char *path; /* below the root, "" for the root itself */
    Buffer list; /* directory listing being read: u64 ino, u8 type, NUL-terminated name */
} NineFid;

typedef struct Conn {
    struct Conn *next;
    uint32_t guest_port, host_port;
    uint32_t rx_count, rx_told, tx_count, peer_alloc, peer_fwd;
    int closing;
    const Mount *mount;
    uint32_t msize;
    Buffer in, out;
    size_t out_at;
    char *tty_cmd; /* a command in the guest instead of a file server */
    uint32_t tty_id;
    int tty_done;
    NineFid *fids[256];
} Conn;

/* ---- devices with a picture: see the section below ---- */
#define SCREEN_MAX_BYTES (32u << 20)
#define SCREEN_OFFSET 16384u
#define SCREEN_MAGIC 0x43574642u

typedef struct {
    int fd, writable;
    char *cow_dir;     /* the machine writes to a copy of its own, made in this directory */
    uint64_t size, id; /* id: tells one content from another */
} Disk;

/* What the machine shows: a page with this header, then XRGB8888 pixels at SCREEN_OFFSET. The
 * desktop app maps the same memory. */
typedef struct {
    uint32_t magic, width, height, stride;
    uint64_t frame; /* counts changes */
} Screen;

typedef struct {
    uint32_t num, last;
    uint64_t desc, avail, used;
} Virtq;

typedef struct {
    uint64_t addr;
    uint32_t len, start; /* start: offset in the resource */
} GpuPage;

typedef struct GpuRes {
    struct GpuRes *next;
    uint32_t id, format, w, h, npages, pad;
    GpuPage *pages;
} GpuRes;

/* Everything a snapshot keeps of the devices, followed by the GPU's resources. */
typedef struct {
    uint32_t display, ndisks;
    uint64_t disk_id[MAX_DISKS];
    /* virtio transport and GPU */
    uint32_t status, isr, events, want_w, want_h;
    uint32_t scan_id, scan_x, scan_y, scan_w, scan_h;
    uint32_t cursor_id, hot_x, hot_y;
    int32_t cursor_x, cursor_y;
    uint32_t nres;
    uint64_t features;
    Virtq q[2];
    /* /dev/fb0 */
    uint64_t fb_addr;
    uint32_t fb_w, fb_h, fb_stride;
    /* input: open devices, and the keys each one saw pressed */
    uint32_t input_open;
    uint8_t keys[3][96];
    uint32_t gl, pad; /* its GPU has 3D: gl_tables_save() follows the 2D resources */
} DevState;

typedef struct { uint16_t device, type, code, pad; int32_t value; } InputEvent;
#define INPUT_QUEUE 4096u

typedef struct Gl Gl;

typedef struct {
    DevState s;
    Gl *gl;                /* NULL: a GPU without 3D */
    int disk[MAX_DISKS];   /* what the machine reads and writes */
    uint64_t touched;      /* when a finger went down */
    double touch_ms;       /* from then to the next picture */
    GpuRes *res;
    uint32_t full;         /* the next flush shows a whole new picture */
    uint32_t gpu_shown;
    uint32_t *clean;       /* the scanout without the cursor, s.scan_w * s.scan_h pixels */
    size_t clean_cap;
    uint32_t cursor[64 * 64], cursor_w, cursor_h;
    Screen *screen;        /* NULL: no display */
    int own_screen;
    uint32_t last_w, last_h; /* of the picture that is still in its pixels */
    pthread_mutex_t lock;  /* input queue and wanted size: other threads use them */
    pthread_mutex_t picture; /* who draws: the GPU, or /dev/fb0's thread */
    InputEvent queue[INPUT_QUEUE];
    uint32_t head, tail;
    pthread_t fb_thread;
    int fb_running, fb_stop;
    uint64_t flushes, blocks, block_bytes;
} Devices;

enum { SETUP_NONE, SETUP_RUNNING, SETUP_OK, SETUP_FAILED };
enum { SNAP_NONE, SNAP_REQUESTED, SNAP_DONE, SNAP_FAILED };

struct Sandbox;
enum { NOTE_PROMPT, NOTE_SNAPSHOT, NOTE_SCREEN, NOTE_INPUT, NOTE_PICTURE, NOTE_TOUCH };

typedef struct {
    const char *cmd;      /* run at the prompt, then power off */
    int interactive;      /* forward this process's stdin */
    int raw_tty;          /* stdin is a terminal in raw mode */
    int label;            /* prefix each line with the sandbox number */
    int quiet;            /* drop the console output */
    int want_snapshot;    /* take one at the prompt */
    int stop_at_snapshot; /* and end the machine there */
    int stop_at_prompt;
    const char *save_path;
    const char *prompt, *cmdline;
    const uint8_t *initrd;
    size_t initrd_len;
    uint32_t mem_mib, cpus;
    const Mount *mounts;
    uint32_t nmounts;
    const Disk *disks;
    uint32_t ndisks;
    uint32_t display_w, display_h; /* 0: no display */
    int net;              /* 1: the guest can connect out; 2: to this host's loopback too */
    Screen *screen;       /* where to show it; NULL: private memory */
    const char *virgl;    /* virgl.wasm: a GPU with 3D */
    void (*note)(struct Sandbox *sb, int what, int error); /* the desktop app listens */
    void (*exec_output)(struct Sandbox *sb, uint32_t id, const uint8_t *p, size_t n);
    void (*exec_done)(struct Sandbox *sb, uint32_t id, int status, const char *error);
    int no_kwemu_jit;
    const char *exec_mode; /* wasm (default) or arm64-sfi; NULL: $CW_EXEC_MODE */
    double timeout_ms;
} RunOptions;

struct Sandbox {
    const Module *m;
    const RunOptions *o;
    uint32_t index, pages, ncpus;
    Vcpu *cpu;
    const CwJitImage *shared_image;

    /* console */
    char tail[256];
    size_t tail_len;
    int prompt_seen;
    Buffer line; /* labelled output waits here for its newline */
    Buffer input;
    size_t input_at;
    int stdin_eof, input_ready, muted, setup;
    uint32_t setup_next;
    Buffer hidden;

    /* initramfs file */
    int initrd_open;
    size_t initrd_pos;

    /* devices */
    uint32_t vsock_cid, vsock_rx_max;
    Packet *rx_head, *rx_tail;
    Conn *conns;
    UsNet *net;
    UsNetStats net_stats;
    pthread_mutex_t vs_lock; /* of the three above */
    Devices dev;

    int snap_state, snap_tries;
    Snapshot snap;
    pthread_t saver;
    int saving, save_error;
    int64_t mono_offset;
    int restored;
    pthread_mutex_t console_lock; /* any vCPU may print */

    int exited;
    uint32_t exit_code;
    char why[256];
    double deadline;
    /* CPU 0 sleeps in select(); a notify on its interrupt word ends the sleep. */
    int wake[2];
    uint32_t asleep;
    uint64_t snap_at; /* when to ask for the snapshot; 0: not waiting to */
    UsBus bus;

    double t_create, t_enter, t_prompt, t_command, t_ready, t_end;
};

static volatile sig_atomic_t winch_flag, quit_flag;

static Fiber *fiber_alloc(Vcpu *v) {
    Fiber *f = v->pool;
    if (f) {
        v->pool = f->next;
        v->pooled--;
        return f;
    }
    void *mem = mmap(NULL, FIBER_TOTAL_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mem == MAP_FAILED) return NULL;
    if (mprotect(mem, FIBER_GUARD_SIZE, PROT_NONE) || !(f = calloc(1, sizeof *f))) {
        munmap(mem, FIBER_TOTAL_SIZE);
        return NULL;
    }
    f->base = mem;
    return f;
}

static void fiber_free(Fiber *f) {
    munmap(f->base, FIBER_TOTAL_SIZE);
    free(f);
}

static void fiber_recycle(Vcpu *v, Fiber *f) {
    if (!f) return;
    if (v->pooled == FIBER_POOL_MAX) { fiber_free(f); return; }
    f->next = v->pool;
    v->pool = f;
    v->pooled++;
}

static void fiber_reap(Vcpu *v) {
    fiber_recycle(v, v->dead);
    v->dead = NULL;
}

static void fiber_init_stack(Fiber *f, void (*entry)(void *), void *arg) {
    uint8_t *top = (uint8_t *)f->base + FIBER_TOTAL_SIZE;
#if defined(__x86_64__)
    /* Popped by cw_fiber_switch (jit/fiber_x86_64.S): mxcsr and x87 control word, r15, r14,
     * r13, r12, rbx, rbp, return address. */
    uint64_t *frame = (uint64_t *)(top - 64);
    memset(frame, 0, 64);
    frame[0] = 0x1F80ull | (0x037Full << 32);
    frame[4] = (uint64_t)(uintptr_t)arg;
    frame[5] = (uint64_t)(uintptr_t)entry;
    frame[7] = (uint64_t)(uintptr_t)cw_fiber_trampoline;
#else
    uint64_t *frame = (uint64_t *)(void *)(top - 160);
    memset(frame, 0, 160);
    frame[0] = (uint64_t)(uintptr_t)entry;                /* x19 */
    frame[1] = (uint64_t)(uintptr_t)arg;                  /* x20 */
    frame[11] = (uint64_t)(uintptr_t)cw_fiber_trampoline; /* x30 */
#endif
    f->sp = frame;
}

static uint32_t task_hash(uint64_t k) {
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdull;
    return (uint32_t)(k ^ k >> 33) & (FIBER_MAP_CAP - 1);
}

static int map_put(Vcpu *v, uint64_t task, Fiber *f) {
    FiberEntry *slot = NULL;
    uint32_t at = task_hash(task);
    for (uint32_t i = 0; i < FIBER_MAP_CAP; i++, at = (at + 1) & (FIBER_MAP_CAP - 1)) {
        FiberEntry *e = &v->map[at];
        if (e->task == task) {
            if (e->fiber != f) fiber_recycle(v, e->fiber);
            e->fiber = f;
            return 0;
        }
        if (e->task <= 1 && !slot) slot = e;
        if (!e->task) break;
    }
    if (!slot) return -1;
    *slot = (FiberEntry){task, f};
    return 0;
}

static Fiber *map_take(Vcpu *v, uint64_t task) {
    uint32_t at = task_hash(task);
    for (uint32_t i = 0; i < FIBER_MAP_CAP && v->map[at].task; i++, at = (at + 1) & (FIBER_MAP_CAP - 1)) {
        FiberEntry *e = &v->map[at];
        if (e->task != task) continue;
        Fiber *f = e->fiber;
        /* A deletion before an empty entry needs no marker. */
        *e = (FiberEntry){v->map[(at + 1) & (FIBER_MAP_CAP - 1)].task != 0, NULL};
        return f;
    }
    return NULL;
}

static int mem_ok(const Vcpu *v, uint64_t off, uint64_t len) {
    uint64_t active = v->jit.ctx->reserved[0];
    return off <= active && len <= active - off;
}

/* Ask the kernel for a snapshot after a pause, when CPU 0 next has nothing to do. A task that is
 * in an uninterruptible sleep when a park cycle begins can block all of it, for 2 s. */
static void snapshot_later(Sandbox *sb, double ms) {
    __atomic_store_n(&sb->snap_at, clock_ns(CLOCK_MONOTONIC) + (uint64_t)(ms * 1e6), __ATOMIC_SEQ_CST);
}

static uint32_t *irq_word(const Sandbox *sb) {
    const Vcpu *v = &sb->cpu[0];
    uint64_t at = (uint32_t)v->jit.vm[VM_GLOBALS + sb->m->h.g_irqs];
    return at % 4 == 0 && mem_ok(v, at, 4) ? (uint32_t *)(void *)(v->jit.mem + at) : NULL;
}

static void raise_irq(Sandbox *sb, uint32_t bit) {
    uint32_t *w = irq_word(sb);
    if (w) __atomic_fetch_or(w, 1u << bit, __ATOMIC_SEQ_CST);
}

/* Ends CPU 0's sleep. Called after a store that it checks before it sleeps. */
static void wake_cpu0(void *arg) {
    Sandbox *sb = arg;
    if (__atomic_exchange_n(&sb->asleep, 0, __ATOMIC_SEQ_CST)) (void)!write(sb->wake[1], "", 1);
}

/* Frames wait for the guest; called by the network's thread. */
static void net_ready(void *arg) {
    raise_irq(arg, IRQ_NET);
    wake_cpu0(arg);
}

/* End the machine: leave the fiber this vCPU runs on for good. */
static void __attribute__((noreturn)) leave(Vcpu *v, uint32_t code, const char *why, ...) {
    Sandbox *sb = v->sb;
    if (!__atomic_exchange_n(&sb->exited, 1, __ATOMIC_SEQ_CST)) {
        sb->exit_code = code;
        if (why) {
            va_list ap;
            va_start(ap, why);
            vsnprintf(sb->why, sizeof sb->why, why, ap);
            va_end(ap);
        }
    }
    us_bus_stop(&sb->bus);
    wake_cpu0(sb);
    cw_fiber_switch(NULL, v->main_sp);
    abort();
}

/* Tell the engine which stack this thread is on (after every switch). */
static void fiber_bounds(Vcpu *v) {
    cw_jit_stack_bounds((uint8_t *)v->cur->base + FIBER_GUARD_SIZE, FIBER_STACK_SIZE);
}

static void fiber_main(void *arg) {
    Vcpu *v = arg;
    fiber_bounds(v);
    uint64_t res[8] = {0};
    uint32_t n = 0;
    uint32_t rc = cw_jit_call_fn(&v->jit, &v->fn_entry, &v->entry_arg, v->fn_entry.nparams, res, &n);
    leave(v, EXIT_HOST, "the kernel's entry function ended (trap %u on CPU %u)", rc, v->id);
}

static void fiber_fork(void *arg) {
    Vcpu *v = arg;
    fiber_reap(v);
    fiber_bounds(v);
    uint64_t args[2] = {v->fork_prev, v->fork_next}, res[8] = {0};
    uint32_t n = 0;
#if defined(__x86_64__)
    /* x86-64 code counts call depth in the context. A new task starts on an empty stack. */
    CTX_DEPTH(v->jit.ctx) = 0;
    CTX_VFP(v->jit.ctx) = 0;
#endif
    uint32_t rc = cw_jit_call_fn(&v->jit, &v->fn_fork, args, 2, res, &n);
    leave(v, EXIT_HOST, "ret_from_fork ended (trap %u on CPU %u)", rc, v->id);
}

static void switch_to(Vcpu *v, const uint64_t *args, uint64_t *results) {
    uint64_t prev = args[0], next = args[1];
    int is_new = (uint32_t)args[2] != 0, prev_dead = (uint32_t)args[3] != 0;
    CwJitCtx *ctx = v->jit.ctx;
    uint64_t entry_sp = ctx->entry_sp, limit = CTX_LIMIT(ctx);
#if defined(__x86_64__)
    uint64_t depth = CTX_DEPTH(ctx), vfp = CTX_VFP(ctx);
#endif
    Fiber *from = v->cur, *to = map_take(v, next);
    if (is_new) {
        fiber_recycle(v, to); /* the stack of a task that was parked, or an older task's */
        if (!(to = fiber_alloc(v))) leave(v, EXIT_HOST, "out of memory for task stacks");
        fiber_init_stack(to, fiber_fork, v);
        v->fork_prev = prev;
        v->fork_next = next;
        v->forks++;
    } else if (!to)
        leave(v, EXIT_HOST, "switch to unknown task 0x%llx", (unsigned long long)next);
    if (prev_dead) v->dead = from;
    else if (map_put(v, prev, from)) leave(v, EXIT_HOST, "more than %u tasks", FIBER_MAP_CAP);
    v->switch_from = prev;
    v->cur = to;
    v->switches++;
    cw_fiber_switch(prev_dead ? NULL : &from->sp, to->sp);
    fiber_reap(v);
    ctx->entry_sp = entry_sp;
    CTX_LIMIT(ctx) = limit;
#if defined(__x86_64__)
    CTX_DEPTH(ctx) = depth;
    CTX_VFP(ctx) = vfp;
#endif
    fiber_bounds(v);
    results[0] = v->switch_from;
}

static int buffer_add(Buffer *b, const void *p, size_t n) {
    if (b->cap - b->n < n) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap - b->n < n) cap *= 2;
        uint8_t *q = realloc(b->p, cap);
        if (!q) return -1;
        b->p = q;
        b->cap = cap;
    }
    if (n) memcpy(b->p + b->n, p, n);
    b->n += n;
    return 0;
}

static void buffer_free(Buffer *b) {
    free(b->p);
    *b = (Buffer){0};
}

/* ---- vsock (virtio-vsock packets over wasm_driver_vsock_*) ---- */
enum { VS_REQUEST = 1, VS_RESPONSE, VS_RST, VS_SHUTDOWN, VS_RW, VS_CREDIT_UPDATE, VS_CREDIT_REQUEST };
#define VS_HEADER 44u
#define VS_WINDOW (512u << 10) /* what the guest may have in flight to us */
#define NINE_PORT 564u
#define NINE_MSIZE 131072u

static void vs_send(Sandbox *sb, Conn *c, uint32_t op, uint32_t flags, const uint8_t *data, uint32_t len) {
    Packet *p = malloc(sizeof *p + VS_HEADER + len);
    if (!p) return;
    uint8_t *h = p->data;
    memset(h, 0, VS_HEADER);
    put_u64(h, 2);
    put_u64(h + 8, sb->vsock_cid);
    put_u32(h + 16, c->host_port);
    put_u32(h + 20, c->guest_port);
    put_u32(h + 24, len);
    put_u16(h + 28, 1);
    put_u16(h + 30, op);
    put_u32(h + 32, flags);
    put_u32(h + 36, VS_WINDOW);
    put_u32(h + 40, c->rx_count);
    c->rx_told = c->rx_count;
    if (len) memcpy(h + VS_HEADER, data, len);
    p->len = VS_HEADER + len;
    p->next = NULL;
    if (sb->rx_tail) sb->rx_tail->next = p;
    else sb->rx_head = p;
    sb->rx_tail = p;
    raise_irq(sb, IRQ_VSOCK);
}

/* Send what the guest has room for. */
static void vs_flush(Sandbox *sb, Conn *c) {
    while (c->out_at < c->out.n) {
        uint32_t room = c->peer_alloc - (c->tx_count - c->peer_fwd), n = (uint32_t)(c->out.n - c->out_at);
        if (room > c->peer_alloc || !room) return;
        if (n > room) n = room;
        if (n > sb->vsock_rx_max - VS_HEADER) n = sb->vsock_rx_max - VS_HEADER;
        vs_send(sb, c, VS_RW, 0, c->out.p + c->out_at, n);
        c->tx_count += n;
        c->out_at += n;
    }
    c->out.n = c->out_at = 0;
}

/* ---- 9P2000.L file server: one host directory for each connection ----
 *
 * The guest is not trusted. Every name is one path component, checked, and looked up with
 * openat(O_NOFOLLOW) from the mount's directory, so neither "..", a symbolic link nor a
 * rename on the host can lead outside it. Symbolic links are resolved by the guest, in the
 * guest's own tree. Only regular files are opened; set-id bits and devices are refused. */
enum {
    T_LERROR = 6, T_STATFS = 8, T_LOPEN = 12, T_LCREATE = 14, T_SYMLINK = 16, T_MKNOD = 18, T_RENAME = 20,
    T_READLINK = 22, T_GETATTR = 24, T_SETATTR = 26, T_XATTRWALK = 30, T_READDIR = 40, T_FSYNC = 50, T_LOCK = 52,
    T_GETLOCK = 54, T_LINK = 70, T_MKDIR = 72, T_RENAMEAT = 74, T_UNLINKAT = 76, T_VERSION = 100, T_ATTACH = 104,
    T_FLUSH = 108, T_WALK = 110, T_READ = 116, T_WRITE = 118, T_CLUNK = 120, T_REMOVE = 122,
};

/* errno as Linux numbers it: the values 9P2000.L carries. */
static uint32_t linux_errno(int e) {
#if defined(__linux__)
    return (uint32_t)e;
#else
    static const struct { int host; uint32_t guest; } t[] = {
        {EAGAIN, 11}, {EDEADLK, 35}, {ENAMETOOLONG, 36}, {ENOSYS, 38}, {ENOTEMPTY, 39}, {ELOOP, 40},
        {ENOTSUP, 95}, {EOPNOTSUPP, 95}, {EOVERFLOW, 75}, {ESTALE, 116}, {EDQUOT, 122}, {ENOATTR, 61}};
    for (size_t i = 0; i < sizeof t / sizeof *t; i++)
        if (t[i].host == e) return t[i].guest;
    return e > 0 && e <= 34 ? (uint32_t)e : 5; /* 1..34 agree except EAGAIN/EDEADLK; else EIO */
#endif
}

typedef struct {
    const uint8_t *p, *end;
    int bad;
} Reader;

static const uint8_t *rd(Reader *r, size_t n) {
    static const uint8_t zero[8];
    if (r->bad || n > (size_t)(r->end - r->p)) { r->bad = 1; return zero; }
    r->p += n;
    return r->p - n;
}
static uint32_t rd16(Reader *r) { return get_u16(rd(r, 2)); }
static uint32_t rd32(Reader *r) { return get_u32(rd(r, 4)); }
static uint64_t rd64(Reader *r) { return get_u64(rd(r, 8)); }

/* A string without NUL bytes. */
static int rd_str(Reader *r, char *out, size_t size) {
    uint32_t n = rd16(r);
    const uint8_t *s = r->bad || n > (size_t)(r->end - r->p) ? NULL : r->p;
    if (!s) { r->bad = 1; return EINVAL; }
    r->p += n;
    if (n >= size) return ENAMETOOLONG;
    if (memchr(s, 0, n)) return EINVAL;
    memcpy(out, s, n);
    out[n] = 0;
    return 0;
}

static int rd_name(Reader *r, char name[256]) {
    int e = rd_str(r, name, 256);
    if (e) return e;
    return !name[0] || !strcmp(name, ".") || !strcmp(name, "..") || strchr(name, '/') ? EINVAL : 0;
}

static void wr8(Buffer *b, uint32_t v) { uint8_t c = (uint8_t)v; buffer_add(b, &c, 1); }
static void wr16(Buffer *b, uint32_t v) { uint8_t c[2]; put_u16(c, v); buffer_add(b, c, 2); }
static void wr32(Buffer *b, uint32_t v) { buffer_add(b, &v, 4); }
static void wr64(Buffer *b, uint64_t v) { buffer_add(b, &v, 8); }

/* The directory that holds `path` (which may be "" for the root) and its last component. */
static int nine_parent(const Mount *m, const char *path, char name[256], int *out) {
    int fd = fcntl(m->root_fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) return errno;
    strcpy(name, ".");
    while (*path) {
        size_t n = strcspn(path, "/");
        if (n > 255) { close(fd); return ENAMETOOLONG; }
        memcpy(name, path, n);
        name[n] = 0;
        path += n;
        if (!*path) break;
        path++;
        int next = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int e = errno;
        close(fd);
        if (next < 0) return e == ELOOP ? ENOTDIR : e;
        fd = next;
    }
    *out = fd;
    return 0;
}

static int nine_stat(const Mount *m, const char *path, struct stat *st) {
    char name[256];
    int dir, e = nine_parent(m, path, name, &dir);
    if (e) return e;
    e = fstatat(dir, name, st, AT_SYMLINK_NOFOLLOW) ? errno : 0;
    close(dir);
    return e;
}

/* Open an existing directory or regular file. Nothing else: a FIFO or a device could block
 * the machine or act on the host. */
static int nine_open(const Mount *m, const char *path, int flags, int *out, struct stat *st) {
    char name[256];
    int dir, e = nine_parent(m, path, name, &dir);
    if (e) return e;
    if (fstatat(dir, name, st, AT_SYMLINK_NOFOLLOW)) e = errno;
    else if (S_ISDIR(st->st_mode)) flags = O_RDONLY | O_DIRECTORY;
    else if (!S_ISREG(st->st_mode)) e = S_ISLNK(st->st_mode) ? ELOOP : EPERM;
    int fd = e ? -1 : openat(dir, name, flags | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (!e && fd < 0) e = errno;
    if (fd >= 0 && (fstat(fd, st) || !(S_ISREG(st->st_mode) || S_ISDIR(st->st_mode)))) {
        close(fd);
        e = EPERM;
    }
    close(dir);
    *out = fd;
    return e;
}

static int nine_join(const char *dir, const char *name, char *out) {
    int n = snprintf(out, PATH_MAX, "%s%s%s", dir, *dir ? "/" : "", name);
    return n < 0 || n >= PATH_MAX ? ENAMETOOLONG : 0;
}

static NineFid *nine_fid(Conn *c, uint32_t fid) {
    NineFid *f = c->fids[fid & 255];
    while (f && f->fid != fid) f = f->next;
    return f;
}

static void nine_clunk(Conn *c, uint32_t fid) {
    for (NineFid **at = &c->fids[fid & 255], *f; (f = *at); at = &f->next) {
        if (f->fid != fid) continue;
        *at = f->next;
        if (f->fd >= 0) close(f->fd);
        buffer_free(&f->list);
        free(f->path);
        free(f);
        return;
    }
}

static int nine_set(Conn *c, uint32_t fid, const char *path, int dir) {
    char *copy = strdup(path);
    nine_clunk(c, fid);
    NineFid *f = calloc(1, sizeof *f);
    if (!f || !copy) { free(f); free(copy); return ENOMEM; }
    *f = (NineFid){.next = c->fids[fid & 255], .fid = fid, .fd = -1, .dir = dir, .path = copy};
    c->fids[fid & 255] = f;
    return 0;
}

static void nine_reset(Conn *c) {
    for (uint32_t i = 0; i < 256; i++)
        while (c->fids[i]) nine_clunk(c, c->fids[i]->fid);
}

static void wr_qid(Buffer *b, const struct stat *st) {
    wr8(b, S_ISDIR(st->st_mode) ? 0x80 : S_ISLNK(st->st_mode) ? 2 : 0);
    wr32(b, 0); /* no version: the guest revalidates by attributes */
    wr64(b, (uint64_t)st->st_ino ^ (uint64_t)st->st_dev << 48);
}

/* A rename moves open fids along with the names they were opened by. */
static void nine_renamed(Conn *c, const char *from, const char *to) {
    size_t n = strlen(from);
    for (uint32_t i = 0; i < 256; i++)
        for (NineFid *f = c->fids[i]; f; f = f->next) {
            if (strncmp(f->path, from, n) || (f->path[n] && f->path[n] != '/')) continue;
            char path[PATH_MAX];
            int len = snprintf(path, sizeof path, "%s%s", to, f->path + n);
            char *copy = len > 0 && len < (int)sizeof path ? strdup(path) : NULL;
            if (copy) { free(f->path); f->path = copy; }
        }
}

static int nine_list(const Mount *m, NineFid *f) {
    struct stat st;
    int fd = -1, e = nine_open(m, f->path, O_RDONLY, &fd, &st);
    if (e) return e;
    DIR *d = fdopendir(fd);
    if (!d) { e = errno; close(fd); return e; }
    f->list.n = 0;
    errno = 0;
    for (struct dirent *ent; (ent = readdir(d)); errno = 0) {
        uint8_t type = ent->d_type == DT_UNKNOWN ? DT_REG : ent->d_type;
        wr64(&f->list, (uint64_t)ent->d_ino);
        wr8(&f->list, type);
        if (buffer_add(&f->list, ent->d_name, strlen(ent->d_name) + 1)) { closedir(d); return ENOMEM; }
    }
    e = errno;
    closedir(d);
    return e;
}

static int nine_setattr(const Mount *m, const NineFid *f, Reader *r) {
    uint32_t valid = rd32(r), mode = rd32(r), uid = rd32(r), gid = rd32(r);
    uint64_t size = rd64(r);
    uint64_t t[4];
    for (int i = 0; i < 4; i++) t[i] = rd64(r);
    if (r->bad) return EINVAL;
    /* Files appear as root's: keeping that is all a change of owner may do. */
    if (((valid & 2) && uid) || ((valid & 4) && gid)) return EPERM;
    if ((valid & 8) && f->fd >= 0 && !ftruncate(f->fd, (off_t)size)) valid &= ~8u; /* it may have no name left */
    if ((valid & 1) || (valid & 8)) {
        struct stat st;
        int fd = -1, e = nine_open(m, f->path, valid & 8 ? O_WRONLY : O_RDONLY, &fd, &st);
        if (e) return e;
        if ((valid & 8) && ftruncate(fd, (off_t)size)) e = errno;
        if (!e && (valid & 1) && fchmod(fd, mode & 0777)) e = errno;
        close(fd);
        if (e) return e;
    }
    if (valid & 0x30) {
        struct timespec ts[2] = {{.tv_nsec = UTIME_OMIT}, {.tv_nsec = UTIME_OMIT}};
        if (valid & 0x10) ts[0] = (struct timespec){.tv_sec = (time_t)t[0], .tv_nsec = valid & 0x80 ? (long)t[1] : UTIME_NOW};
        if (valid & 0x20) ts[1] = (struct timespec){.tv_sec = (time_t)t[2], .tv_nsec = valid & 0x100 ? (long)t[3] : UTIME_NOW};
        char name[256];
        int dir, e = nine_parent(m, f->path, name, &dir);
        if (e) return e;
        e = utimensat(dir, name, ts, AT_SYMLINK_NOFOLLOW) ? errno : 0;
        close(dir);
        if (e) return e;
    }
    return 0;
}

/* Answer one request: append the body of the reply to `w`, or return an errno. */
static int nine_request(Sandbox *sb, Conn *c, uint32_t type, Reader *r, Buffer *w) {
    const Mount *m = c->mount;
    char name[256], path[PATH_MAX], path2[PATH_MAX];
    struct stat st;
    NineFid *f;
    int e, dir;
    if (type == T_VERSION) {
        uint32_t msize = rd32(r);
        if ((e = rd_str(r, name, sizeof name))) return e;
        c->msize = msize < 4096 ? 4096 : msize < NINE_MSIZE ? msize : NINE_MSIZE;
        nine_reset(c);
        const char *version = strncmp(name, "9P2000.L", 8) ? "unknown" : "9P2000.L";
        wr32(w, c->msize);
        wr16(w, (uint32_t)strlen(version));
        buffer_add(w, version, strlen(version));
        return 0;
    }
    if (type == T_FLUSH) return 0; /* requests are answered in order, so it is done */
    uint32_t fid = rd32(r);
    if (type == T_ATTACH) {
        rd32(r);
        if ((e = rd_str(r, name, sizeof name)) || (e = rd_str(r, path, sizeof path))) return e;
        const Mount *found = NULL;
        for (uint32_t i = 0; i < sb->o->nmounts; i++)
            if (!strcmp(path, sb->o->mounts[i].name)) found = &sb->o->mounts[i];
        if (!found || (m && m != found)) return ENOENT;
        c->mount = found;
        if ((e = nine_stat(found, "", &st)) || (e = nine_set(c, fid, "", 1))) return e;
        wr_qid(w, &st);
        return 0;
    }
    f = nine_fid(c, fid);
    if (!m || !f || r->bad) return EBADF;
    int changes = type == T_LCREATE || type == T_SYMLINK || type == T_RENAME || type == T_SETATTR || type == T_LINK ||
                  type == T_MKDIR || type == T_RENAMEAT || type == T_UNLINKAT || type == T_WRITE || type == T_REMOVE;
    if (changes && m->read_only) {
        if (type == T_REMOVE) nine_clunk(c, fid);
        return EROFS;
    }
    switch (type) {
    case T_WALK: {
        uint32_t newfid = rd32(r), n = rd16(r), done = 0;
        size_t count_at = w->n;
        int is_dir = f->dir;
        if (n > 16) return EINVAL;
        strcpy(path, f->path);
        wr16(w, 0);
        for (e = 0; done < n; done++) {
            if ((e = rd_str(r, name, sizeof name))) break;
            if (!is_dir) { e = ENOTDIR; break; }
            if (!strcmp(name, "..")) {
                char *slash = strrchr(path, '/');
                *(slash ? slash : path) = 0;
            } else if (!*name || !strcmp(name, ".") || strchr(name, '/')) {
                e = EINVAL;
                break;
            } else {
                if ((e = nine_join(path, name, path2))) break;
                strcpy(path, path2);
            }
            if ((e = nine_stat(m, path, &st))) break;
            is_dir = S_ISDIR(st.st_mode);
            wr_qid(w, &st);
        }
        if (e && !done) return e;
        put_u16(w->p + count_at, done);
        return done == n ? nine_set(c, newfid, path, is_dir) : 0;
    }
    case T_CLUNK:
        nine_clunk(c, fid);
        return 0;
    case T_STATFS: {
#if defined(__APPLE__) || defined(__linux__)
        struct statfs s;
        if (fstatfs(m->root_fd, &s)) return errno;
        wr32(w, 0x01021997);
        wr32(w, (uint32_t)s.f_bsize);
        wr64(w, (uint64_t)s.f_blocks); wr64(w, (uint64_t)s.f_bfree); wr64(w, (uint64_t)s.f_bavail);
        wr64(w, (uint64_t)s.f_files); wr64(w, (uint64_t)s.f_ffree);
        wr64(w, 0);
        wr32(w, 255);
        return 0;
#endif
    }
    case T_LOPEN: {
        uint32_t flags = rd32(r), access = flags & 3;
        int host = access == 1 ? O_WRONLY : access == 2 ? O_RDWR : O_RDONLY, fd = -1;
        if (flags & 0x200) host |= O_TRUNC;
        if (m->read_only && (access || (flags & 0x200))) return EROFS;
        if (f->fd >= 0) return EINVAL;
        if ((e = nine_open(m, f->path, host, &fd, &st))) return e;
        if (S_ISDIR(st.st_mode) != f->dir) { close(fd); return ESTALE; }
        if (f->dir) close(fd);
        else f->fd = fd;
        wr_qid(w, &st);
        wr32(w, 0);
        return 0;
    }
    case T_LCREATE: {
        if ((e = rd_name(r, name))) return e;
        uint32_t flags = rd32(r), mode = rd32(r), access = flags & 3;
        char last[256];
        if (!f->dir || f->fd >= 0) return EINVAL;
        if ((e = nine_join(f->path, name, path)) || (e = nine_parent(m, path, last, &dir))) return e;
        int host = (access == 1 ? O_WRONLY : access == 2 ? O_RDWR : O_RDONLY) | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
        int fd = openat(dir, last, host | O_CREAT | O_EXCL, mode & 0777);
        e = fd < 0 ? errno : 0;
        close(dir);
        if (e == EEXIST && !(flags & 0x80)) e = nine_open(m, path, host | (flags & 0x200 ? O_TRUNC : 0), &fd, &st);
        if (e) return e;
        if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); return EISDIR; }
        if ((e = nine_set(c, fid, path, 0))) { close(fd); return e; }
        nine_fid(c, fid)->fd = fd;
        wr_qid(w, &st);
        wr32(w, 0);
        return 0;
    }
    case T_MKDIR:
    case T_SYMLINK: {
        char last[256], target[PATH_MAX];
        if ((e = rd_name(r, name))) return e;
        if (type == T_SYMLINK && (e = rd_str(r, target, sizeof target))) return e;
        uint32_t mode = type == T_MKDIR ? rd32(r) : 0;
        if (r->bad || !f->dir) return EINVAL;
        if ((e = nine_join(f->path, name, path)) || (e = nine_parent(m, path, last, &dir))) return e;
        e = (type == T_MKDIR ? mkdirat(dir, last, mode & 0777) : symlinkat(target, dir, last)) ? errno : 0;
        if (!e && fstatat(dir, last, &st, AT_SYMLINK_NOFOLLOW)) e = errno;
        close(dir);
        if (!e) wr_qid(w, &st);
        return e;
    }
    case T_LINK: {
        NineFid *old = nine_fid(c, rd32(r));
        char last[256];
        int from;
        if ((e = rd_name(r, name))) return e;
        if (!old || !f->dir) return EINVAL;
        if ((e = nine_stat(m, old->path, &st))) return e;
        if (!S_ISREG(st.st_mode)) return EPERM;
        if ((e = nine_join(f->path, name, path)) || (e = nine_parent(m, old->path, last, &from))) return e;
        if (!(e = nine_parent(m, path, path2, &dir))) {
            e = linkat(from, last, dir, path2, 0) ? errno : 0;
            close(dir);
        }
        close(from);
        return e;
    }
    case T_UNLINKAT:
    case T_REMOVE: {
        int flags = 0;
        char last[256];
        if (type == T_UNLINKAT) {
            if ((e = rd_name(r, name))) return e;
            flags = rd32(r) & 0x200 ? AT_REMOVEDIR : 0;
            if ((e = nine_join(f->path, name, path))) return e;
        } else {
            strcpy(path, f->path);
            flags = f->dir ? AT_REMOVEDIR : 0;
            nine_clunk(c, fid);
            if (!*path) return EBUSY;
        }
        if ((e = nine_parent(m, path, last, &dir))) return e;
        e = unlinkat(dir, last, flags) ? errno : 0;
        close(dir);
        return e;
    }
    case T_RENAME:
    case T_RENAMEAT: {
        char from_name[256], to_name[256];
        int from, to;
        if (type == T_RENAMEAT) {
            if ((e = rd_name(r, name)) || (e = nine_join(f->path, name, path))) return e;
        } else
            strcpy(path, f->path);
        NineFid *d = nine_fid(c, rd32(r));
        if ((e = rd_name(r, name))) return e;
        if (!d || !d->dir) return EBADF;
        if (!*path) return EBUSY;
        if ((e = nine_join(d->path, name, path2))) return e;
        if ((e = nine_parent(m, path, from_name, &from))) return e;
        if (!(e = nine_parent(m, path2, to_name, &to))) {
            e = renameat(from, from_name, to, to_name) ? errno : 0;
            close(to);
        }
        close(from);
        if (!e) nine_renamed(c, path, path2);
        return e;
    }
    case T_READLINK: {
        char last[256];
        if ((e = nine_parent(m, f->path, last, &dir))) return e;
        ssize_t n = readlinkat(dir, last, path, sizeof path - 1);
        e = n < 0 ? errno : 0;
        close(dir);
        if (e) return e;
        wr16(w, (uint32_t)n);
        buffer_add(w, path, (size_t)n);
        return 0;
    }
    case T_GETATTR: {
        if ((e = f->fd < 0 ? nine_stat(m, f->path, &st) : fstat(f->fd, &st) ? errno : 0)) return e;
        wr64(w, 0x7ff);
        wr_qid(w, &st);
        uint32_t fmt = S_ISDIR(st.st_mode) ? 0040000 : S_ISLNK(st.st_mode) ? 0120000 : S_ISREG(st.st_mode) ? 0100000
                     : S_ISFIFO(st.st_mode) ? 0010000 : S_ISSOCK(st.st_mode) ? 0140000 : S_ISBLK(st.st_mode) ? 0060000 : 0020000;
        wr32(w, fmt | (st.st_mode & 0777));
        wr32(w, 0); wr32(w, 0); /* owned by the guest's root */
        wr64(w, (uint64_t)st.st_nlink); wr64(w, 0); wr64(w, (uint64_t)st.st_size);
        wr64(w, 4096); wr64(w, (uint64_t)st.st_blocks);
        uint64_t t[3] = {ST_NS(&st, a), ST_NS(&st, m), ST_NS(&st, c)};
        for (int i = 0; i < 3; i++) { wr64(w, t[i] / 1000000000ull); wr64(w, t[i] % 1000000000ull); }
        wr64(w, 0); wr64(w, 0); wr64(w, 0); wr64(w, 0);
        return 0;
    }
    case T_SETATTR:
        return nine_setattr(m, f, r);
    case T_READDIR: {
        uint64_t offset = rd64(r);
        uint32_t count = rd32(r);
        if (!f->dir) return ENOTDIR;
        if (count > c->msize - 11) count = c->msize - 11;
        if ((!offset || !f->list.p) && (e = nine_list(m, f))) return e;
        size_t at = w->n;
        wr32(w, 0);
        /* An entry's offset is the position of the next one in the listing. */
        while (offset < f->list.n) {
            const uint8_t *ent = f->list.p + offset;
            size_t len = strnlen((const char *)ent + 9, f->list.n - offset > 9 ? f->list.n - offset - 9 : 0);
            if (w->n - at - 4 + 24 + len > count || offset + 10 + len > f->list.n) break;
            offset += 10 + len;
            wr8(w, ent[8] == DT_DIR ? 0x80 : ent[8] == DT_LNK ? 2 : 0);
            wr32(w, 0);
            wr64(w, get_u64(ent));
            wr64(w, offset);
            wr8(w, ent[8]);
            wr16(w, (uint32_t)len);
            buffer_add(w, ent + 9, len);
        }
        put_u32(w->p + at, (uint32_t)(w->n - at - 4));
        return 0;
    }
    case T_READ: {
        uint64_t offset = rd64(r);
        uint32_t count = rd32(r);
        if (f->fd < 0) return f->dir ? EISDIR : EBADF;
        if (count > c->msize - 11) count = c->msize - 11;
        wr32(w, 0);
        size_t at = w->n;
        static const uint8_t zero[4096];
        for (uint32_t left = count; left;) { /* room for the data */
            uint32_t n = left < sizeof zero ? left : (uint32_t)sizeof zero;
            if (buffer_add(w, zero, n)) return ENOMEM;
            left -= n;
        }
        ssize_t n = pread(f->fd, w->p + at, count, (off_t)offset);
        if (n < 0) return errno;
        w->n = at + (size_t)n;
        put_u32(w->p + at - 4, (uint32_t)n);
        return 0;
    }
    case T_WRITE: {
        uint64_t offset = rd64(r);
        uint32_t count = rd32(r);
        const uint8_t *data = rd(r, count);
        if (r->bad) return EINVAL;
        if (f->fd < 0) return f->dir ? EISDIR : EBADF;
        ssize_t n = pwrite(f->fd, data, count, (off_t)offset);
        if (n < 0) return errno;
        wr32(w, (uint32_t)n);
        return 0;
    }
    case T_FSYNC:
        return f->fd >= 0 && fsync(f->fd) ? errno : 0;
    case T_LOCK: /* locks are the guest's own */
        wr8(w, 0);
        return 0;
    case T_GETLOCK: {
        rd(r, 1);
        uint64_t start = rd64(r), length = rd64(r);
        uint32_t id = rd32(r);
        if ((e = rd_str(r, path, sizeof path))) return e;
        wr8(w, 2);
        wr64(w, start); wr64(w, length);
        wr32(w, id);
        wr16(w, (uint32_t)strlen(path));
        buffer_add(w, path, strlen(path));
        return 0;
    }
    default:
        return EOPNOTSUPP;
    }
}

/* Serve every complete request in the connection's input. Returns -1 to reset it. */
static int nine_serve(Sandbox *sb, Conn *c) {
    size_t at = 0;
    while (c->in.n - at >= 7) {
        uint32_t size = get_u32(c->in.p + at);
        if (size < 7 || size > NINE_MSIZE) return -1;
        if (c->in.n - at < size) break;
        const uint8_t *q = c->in.p + at;
        uint32_t type = q[4];
        Reader r = {q + 7, q + size, 0};
        size_t start = c->out.n;
        uint8_t head[7] = {0};
        memcpy(head + 5, q + 5, 2);
        head[4] = (uint8_t)(type + 1);
        if (buffer_add(&c->out, head, 7)) return -1;
        errno = 0;
        int e = nine_request(sb, c, type, &r, &c->out);
        if (e) {
            c->out.n = start + 7;
            c->out.p[start + 4] = T_LERROR + 1;
            wr32(&c->out, linux_errno(e));
        }
        put_u32(c->out.p + start, (uint32_t)(c->out.n - start));
        at += size;
    }
    memmove(c->in.p, c->in.p + at, c->in.n - at);
    c->in.n -= at;
    return 0;
}

#define TTY_CLOSED "the guest closed the connection"
static int tty_serve(Sandbox *sb, Conn *c);
static void tty_open(Sandbox *sb, Conn *c);
static void tty_report(Sandbox *sb, Conn *c, int status, const char *error);

static void conn_free(Sandbox *sb, Conn *c) {
    for (Conn **at = &sb->conns; *at; at = &(*at)->next)
        if (*at == c) { *at = c->next; break; }
    nine_reset(c);
    if (c->tty_cmd) tty_report(sb, c, 255, TTY_CLOSED);
    free(c->tty_cmd);
    buffer_free(&c->in);
    buffer_free(&c->out);
    free(c);
}

static void vs_packet(Sandbox *sb, const uint8_t *h, const uint8_t *data, uint32_t len) {
    uint32_t guest = get_u32(h + 16), host = get_u32(h + 20), op = get_u16(h + 30);
    Conn *c = sb->conns;
    while (c && (c->guest_port != guest || c->host_port != host)) c = c->next;
    if (!c) {
        Conn none = {.guest_port = guest, .host_port = host};
        if (op == VS_RST) return;
        if (op != VS_REQUEST || host != NINE_PORT || !sb->o->nmounts || !(c = calloc(1, sizeof *c))) {
            vs_send(sb, &none, VS_RST, 0, NULL, 0);
            return;
        }
        *c = (Conn){.next = sb->conns, .guest_port = guest, .host_port = host, .msize = NINE_MSIZE};
        sb->conns = c;
    }
    c->peer_alloc = get_u32(h + 36);
    c->peer_fwd = get_u32(h + 40);
    switch (op) {
    case VS_REQUEST:
        vs_send(sb, c, VS_RESPONSE, 0, NULL, 0);
        break;
    case VS_RESPONSE:
        if (c->tty_cmd) tty_open(sb, c);
        break;
    case VS_RW:
        c->rx_count += len; /* consumed at once: requests are served here */
        if (buffer_add(&c->in, data, len) || (c->tty_cmd ? tty_serve(sb, c) : nine_serve(sb, c))) {
            vs_send(sb, c, VS_RST, 0, NULL, 0);
            conn_free(sb, c);
            return;
        }
        vs_flush(sb, c);
        if (c->rx_count - c->rx_told > VS_WINDOW / 4) vs_send(sb, c, VS_CREDIT_UPDATE, 0, NULL, 0);
        break;
    case VS_CREDIT_UPDATE:
        vs_flush(sb, c);
        break;
    case VS_CREDIT_REQUEST:
        vs_send(sb, c, VS_CREDIT_UPDATE, 0, NULL, 0);
        break;
    case VS_SHUTDOWN:
        if ((get_u32(h + 32) & 3) != 3) break;
        vs_send(sb, c, VS_RST, 0, NULL, 0);
        conn_free(sb, c);
        break;
    default: /* RST, or not a stream packet */
        conn_free(sb, c);
    }
}

static void vsock_close(Sandbox *sb) {
    while (sb->conns) conn_free(sb, sb->conns);
    while (sb->rx_head) {
        Packet *p = sb->rx_head;
        sb->rx_head = p->next;
        free(p);
    }
    sb->rx_tail = NULL;
}

/* ---- disks (kwblk), display (virtio-gpu and /dev/fb0) and input (evdev) ----
 *
 * The kernel calls all of these on CPU 0, except reads of a disk, which any CPU may ask for.
 * Requests finish before the call returns. Addresses and lengths come from the guest: each is
 * checked against its memory and read once. */
static void blk_info(Vcpu *v, const uint64_t *a, uint64_t *res) {
    const RunOptions *o = v->sb->o;
    uint32_t dev = (uint32_t)a[0];
    enum { F_RO = 1, F_FLUSH = 2, F_DISCARD = 4, F_WRITE_ZEROES = 8, F_ANY_CPU = 16 };
    res[0] = (uint32_t)-LINUX_ENODEV;
    if (dev >= o->ndisks || !mem_ok(v, a[1], 16)) return;
    const Disk *d = &o->disks[dev];
    put_u64(v->jit.mem + a[1], d->size);
    put_u32(v->jit.mem + a[1] + 8, F_ANY_CPU | (d->writable ? F_FLUSH | F_DISCARD | F_WRITE_ZEROES : F_RO));
    put_u32(v->jit.mem + a[1] + 12, 0);
    res[0] = 0;
}

/* The range reads as zeros from now on. */
static int disk_zero(int fd, uint64_t at, uint64_t n) {
#if defined(__APPLE__)
    const uint64_t whole = align_up(at, 4096), end = (at + n) / 4096 * 4096;
    if (whole < end) {
        fpunchhole_t hole = {.fp_offset = (off_t)whole, .fp_length = (off_t)(end - whole)};
        if (!fcntl(fd, F_PUNCHHOLE, &hole)) {
            static const uint8_t zero[4096];
            return write_at(fd, zero, whole - at, (off_t)at) || write_at(fd, zero, at + n - end, (off_t)end) ? -1 : 0;
        }
    }
#elif defined(__linux__)
    if (!fallocate(fd, 3 /* keep the size, punch a hole */, (off_t)at, (off_t)n)) return 0;
#endif
    static const uint8_t zeros[65536];
    for (uint64_t k; n; at += k, n -= k)
        if (write_at(fd, zeros, k = n < sizeof zeros ? n : sizeof zeros, (off_t)at)) return -1;
    return 0;
}

static int blk_request(Vcpu *v, const uint8_t *r) {
    const RunOptions *o = v->sb->o;
    uint32_t dev = get_u32(r), op = get_u32(r + 4), nsegs = get_u32(r + 24);
    uint64_t sector = get_u64(r + 8), bytes = get_u64(r + 16);
    enum { READ, WRITE, FLUSH, DISCARD, WRITE_ZEROES };
    if (dev >= o->ndisks || op > WRITE_ZEROES) return -LINUX_EINVAL;
    const Disk *d = &o->disks[dev];
    const int fd = v->sb->dev.disk[dev];
    if (op != READ && !d->writable) return op == FLUSH ? 0 : -LINUX_EROFS;
    if (op == FLUSH) return !d->cow_dir && fsync(fd) ? -LINUX_EIO : 0; /* a copy ends with its machine */
    if (nsegs > 128 || sector > d->size / 512 || bytes > d->size - sector * 512) return -LINUX_EINVAL;
    if (op >= DISCARD) return disk_zero(fd, sector * 512, bytes) ? -LINUX_EIO : 0;
    uint64_t at = sector * 512, left = bytes;
    for (uint32_t i = 0; i < nsegs && left; i++) {
        uint64_t addr = get_u64(r + 32 + 16 * i), len = get_u64(r + 40 + 16 * i);
        if (len > left || !mem_ok(v, addr, len)) return -LINUX_EINVAL;
        if (op == READ ? read_at(fd, v->jit.mem + addr, len, (off_t)at)
                       : write_at(fd, v->jit.mem + addr, len, (off_t)at))
            return -LINUX_EIO;
        at += len;
        left -= len;
    }
    __atomic_fetch_add(&v->sb->dev.blocks, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&v->sb->dev.block_bytes, bytes, __ATOMIC_RELAXED);
    return left ? -LINUX_EINVAL : 0;
}

/* The picture: copy rows to the screen, then count a frame. */
static void screen_mode(Sandbox *sb, uint32_t w, uint32_t h) {
    Screen *s = sb->dev.screen;
    if (w) sb->dev.last_w = w, sb->dev.last_h = h;
    if (s->width == w && s->height == h) return; /* a machine restored in place finds its mode here */
    __atomic_store_n(&s->width, 0, __ATOMIC_RELEASE); /* no reader sees half a mode */
    s->height = h;
    s->stride = w * 4;
    if (w) memset((uint8_t *)s + SCREEN_OFFSET, 0, (size_t)w * h * 4);
    __atomic_store_n(&s->width, w, __ATOMIC_RELEASE);
    if (sb->o->note) sb->o->note(sb, NOTE_SCREEN, 0);
}
static void screen_changed(Sandbox *sb) { __atomic_fetch_add(&sb->dev.screen->frame, 1, __ATOMIC_RELEASE); }

static GpuRes *gpu_res(Sandbox *sb, uint32_t id) {
    GpuRes *r = sb->dev.res;
    while (r && r->id != id) r = r->next;
    return r;
}

static void gpu_free(GpuRes *r) {
    free(r->pages);
    free(r);
}

/* The byte offsets of blue, green and red in a pixel, or -1 for an unknown format. */
static int gpu_order(uint32_t format) {
    switch (format) {
    case 1: case 2: return 0x012;       /* B8G8R8A8, B8G8R8X8 */
    case 3: case 4: return 0x321;       /* A8R8G8B8, X8R8G8B8 */
    case 67: case 134: return 0x210;    /* R8G8B8A8, R8G8B8X8 */
    case 68: case 121: return 0x123;    /* X8B8G8R8, A8B8G8R8 */
    default: return -1;
    }
}

/* Copy `n` pixels of a resource from its guest pages, starting at byte `off`. */
static void gpu_row(Vcpu *v, const GpuRes *r, uint64_t off, uint32_t *out, uint32_t n) {
    uint8_t *dst = (uint8_t *)out;
    size_t left = (size_t)n * 4;
    uint32_t lo = 0, hi = r->npages;
    while (lo < hi) { /* the last page that starts at or before off */
        uint32_t mid = (lo + hi) / 2;
        if (r->pages[mid].start <= off) lo = mid + 1;
        else hi = mid;
    }
    for (uint32_t i = lo ? lo - 1 : 0; left && i < r->npages; i++) {
        const GpuPage *p = &r->pages[i];
        uint64_t skip = off - p->start;
        if (off < p->start || skip >= p->len) continue;
        size_t k = p->len - skip < left ? p->len - (size_t)skip : left;
        memcpy(dst, v->jit.mem + p->addr + skip, k);
        dst += k;
        off += k;
        left -= k;
    }
    memset(dst, 0, left);
    int order = gpu_order(r->format);
    if (order == 0x012) return;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t x = out[i];
        out[i] = 0xff000000u | (x >> (order & 15) * 8 & 255) << 16 | (x >> (order >> 4 & 15) * 8 & 255) << 8 |
                 (x >> (order >> 8) * 8 & 255);
    }
}

/* Show a rectangle of the scanout: the picture, with the cursor blended over it. */
static void gpu_show(Sandbox *sb, int64_t x0, int64_t y0, int64_t x1, int64_t y1) {
    Devices *d = &sb->dev;
    const int64_t w = d->s.scan_w, h = d->s.scan_h;
    uint32_t *pixels = (uint32_t *)(void *)((uint8_t *)d->screen + SCREEN_OFFSET);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    if (x0 >= x1 || y0 >= y1 || !d->clean) return;
    for (int64_t y = y0; y < y1; y++) {
        uint32_t *row = pixels + y * w;
        memcpy(row + x0, d->clean + y * w + x0, (size_t)(x1 - x0) * 4);
        int64_t cy = y - d->s.cursor_y;
        if (cy < 0 || cy >= d->cursor_h) continue;
        for (uint32_t i = 0; i < d->cursor_w; i++) { /* premultiplied alpha */
            int64_t x = (int64_t)d->s.cursor_x + i;
            uint32_t c = d->cursor[cy * d->cursor_w + i], a = 255 - (c >> 24);
            if (x < x0 || x >= x1 || a == 255) continue;
            uint32_t under = row[x], rb = (under & 0xff00ff) * a + 0x800080, g = (under >> 8 & 255) * a + 128;
            rb = (rb + (rb >> 8 & 0xff00ff)) >> 8 & 0xff00ff;
            g = (g + (g >> 8)) >> 8 & 255;
            uint32_t sum = (c & 0xffffff) + (rb | g << 8);
            row[x] = 0xff000000u | sum;
        }
    }
}

static int gpu_scan_alloc(Devices *d) {
    size_t n = (size_t)d->s.scan_w * d->s.scan_h;
    if (n > d->clean_cap) {
        uint32_t *p = realloc(d->clean, n * 4);
        if (!p) return -1;
        d->clean = p;
        d->clean_cap = n;
    }
    return 0;
}

/* Fetch a rectangle of the scanned-out resource and show it. */
static void gpu_flush(Vcpu *v, const GpuRes *r, uint64_t x0, uint64_t y0, uint64_t x1, uint64_t y1) {
    Devices *d = &v->sb->dev;
    const DevState *s = &d->s;
    uint64_t left = s->scan_x, top = s->scan_y;
    if (d->full) { x0 = left; y0 = top; x1 = left + s->scan_w; y1 = top + s->scan_h; }
    d->full = 0;
    if (x0 < left) x0 = left;
    if (y0 < top) y0 = top;
    if (x1 > left + s->scan_w) x1 = left + s->scan_w;
    if (y1 > top + s->scan_h) y1 = top + s->scan_h;
    if (x0 >= x1 || y0 >= y1) return;
    for (uint64_t y = y0; y < y1; y++)
        gpu_row(v, r, (y * r->w + x0) * 4, d->clean + (y - top) * s->scan_w + (x0 - left), (uint32_t)(x1 - x0));
    gpu_show(v->sb, (int64_t)(x0 - left), (int64_t)(y0 - top), (int64_t)(x1 - left), (int64_t)(y1 - top));
    d->flushes++;
    screen_changed(v->sb);
}

static void gpu_cursor_image(Vcpu *v) {
    Devices *d = &v->sb->dev;
    const GpuRes *r = d->s.cursor_id ? gpu_res(v->sb, d->s.cursor_id) : NULL;
    d->cursor_w = r && r->w <= 64 && r->h <= 64 && r->npages ? r->w : 0;
    d->cursor_h = d->cursor_w ? r->h : 0;
    for (uint32_t y = 0; y < d->cursor_h; y++) gpu_row(v, r, (uint64_t)y * r->w * 4, d->cursor + y * r->w, r->w);
}

/* The scanout has this mode now; 0 gives the screen back. */
static void gpu_scan_mode(Sandbox *sb, uint32_t w, uint32_t h) {
    Devices *d = &sb->dev;
    pthread_mutex_lock(&d->picture);
    if (w || d->gpu_shown) screen_mode(sb, w, h);
    d->gpu_shown = w != 0;
    pthread_mutex_unlock(&d->picture);
}

static void gpu_scan_off(Sandbox *sb) {
    DevState *s = &sb->dev.s;
    s->scan_id = s->scan_w = s->scan_h = 0;
    gpu_scan_mode(sb, 0, 0);
}

static void gpu_reset(Sandbox *sb) {
    Devices *d = &sb->dev;
    for (GpuRes *r; (r = d->res);) { d->res = r->next; gpu_free(r); }
    gpu_scan_off(sb);
    d->s.cursor_id = d->cursor_w = d->cursor_h = d->s.events = d->s.status = 0;
    d->s.features = 0;
    memset(d->s.q, 0, sizeof d->s.q);
    __atomic_store_n(&d->s.isr, 0, __ATOMIC_SEQ_CST);
}

/* An EDID 1.4 block with one mode at 60 Hz (CVT reduced blanking). */
static uint32_t edid_blank(uint32_t h) {
    uint32_t n = (uint32_t)(460e-6 * 60 * (h + 3) / (1 - 460e-6 * 60)) + 1;
    return n < 15 ? 15 : n;
}
static void gpu_edid(uint32_t w, uint32_t h, uint8_t e[128]) {
    static const uint8_t magic[8] = {0, 255, 255, 255, 255, 255, 255, 0},
                         srgb[10] = {0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54};
    const uint32_t hb = 160, vb = edid_blank(h), maker = ('C' - 64u) << 10 | ('W' - 64u) << 5 | ('M' - 64u);
    const uint32_t clock = (uint32_t)(((uint64_t)(w + hb) * (h + vb) * 60 + 5000) / 10000), mmw = w * 254 / 960, mmh = h * 254 / 960;
    memset(e, 0, 128);
    memcpy(e, magic, 8);
    e[8] = (uint8_t)(maker >> 8); e[9] = (uint8_t)maker;
    e[10] = e[16] = 1; e[17] = 36; e[18] = 1; e[19] = 4;
    e[20] = 0xa5; e[21] = (uint8_t)(mmw / 10); e[22] = (uint8_t)(mmh / 10); e[23] = 120; e[24] = 6;
    memcpy(e + 25, srgb, 10);
    memset(e + 38, 1, 16);
    uint8_t *t = e + 54;
    put_u16(t, clock);
    t[2] = (uint8_t)w; t[3] = (uint8_t)hb; t[4] = (uint8_t)(w >> 8 << 4 | hb >> 8);
    t[5] = (uint8_t)h; t[6] = (uint8_t)vb; t[7] = (uint8_t)(h >> 8 << 4 | vb >> 8);
    t[8] = 48; t[9] = 32; t[10] = 3 << 4 | 6;
    t[12] = (uint8_t)mmw; t[13] = (uint8_t)mmh; t[14] = (uint8_t)(mmw >> 8 << 4 | mmh >> 8); t[17] = 0x1a;
    e[75] = 0xfc;
    memcpy(e + 77, "CleverBox\n   ", 13);
    e[93] = e[111] = 0x10;
    uint32_t sum = 0;
    for (int i = 0; i < 127; i++) sum += e[i];
    e[127] = (uint8_t)(0u - sum);
}

enum {
    GPU_DISPLAY_INFO = 0x100, GPU_CREATE_2D, GPU_UNREF, GPU_SET_SCANOUT, GPU_FLUSH, GPU_TRANSFER, GPU_ATTACH, GPU_DETACH,
    GPU_EDID = 0x10a, GPU_CURSOR_UPDATE = 0x300, GPU_CURSOR_MOVE,
    GPU_OK = 0x1100, GPU_OK_DISPLAY, GPU_OK_EDID = 0x1104,
    GPU_ERR = 0x1200, GPU_ERR_MEMORY, GPU_ERR_SCANOUT, GPU_ERR_RESOURCE, GPU_ERR_PARAMETER = 0x1205,
};
#define GPU_HDR 24u
#define GPU_REPLY (GPU_HDR + 8u + 1024u)

static int in_res(const GpuRes *r, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    return x <= r->w && w <= r->w - x && y <= r->h && h <= r->h - y;
}

/* One command of the control queue: fills `out` behind its header and returns the answer's type. */
static uint32_t gpu_command(Vcpu *v, const uint8_t *c, size_t n, uint8_t *out, uint32_t *out_len) {
    Sandbox *sb = v->sb;
    Devices *d = &sb->dev;
    DevState *s = &d->s;
    uint32_t a[8] = {0};
    for (size_t i = 0; i < 8 && GPU_HDR + 4 * i + 4 <= n; i++) a[i] = get_u32(c + GPU_HDR + 4 * i);
    GpuRes *r;
    switch (get_u32(c)) {
    case GPU_DISPLAY_INFO:
        pthread_mutex_lock(&d->lock);
        put_u32(out + GPU_HDR + 8, s->want_w);
        put_u32(out + GPU_HDR + 12, s->want_h);
        pthread_mutex_unlock(&d->lock);
        put_u32(out + GPU_HDR + 16, 1);
        *out_len = GPU_HDR + 16 * 24;
        return GPU_OK_DISPLAY;
    case GPU_EDID:
        if (a[0]) return GPU_ERR_SCANOUT;
        put_u32(out + GPU_HDR, 128);
        pthread_mutex_lock(&d->lock);
        gpu_edid(s->want_w, s->want_h, out + GPU_HDR + 8);
        pthread_mutex_unlock(&d->lock);
        *out_len = GPU_REPLY;
        return GPU_OK_EDID;
    case GPU_CREATE_2D: /* id, format, width, height */
        if (!a[0] || gpu_res(sb, a[0])) return GPU_ERR_RESOURCE;
        if (gpu_order(a[1]) < 0 || !a[2] || !a[3] || a[2] > 16384 || a[3] > 16384) return GPU_ERR_PARAMETER;
        if (s->nres == 65536 || !(r = calloc(1, sizeof *r))) return GPU_ERR_MEMORY;
        *r = (GpuRes){.next = d->res, .id = a[0], .format = a[1], .w = a[2], .h = a[3]};
        d->res = r;
        s->nres++;
        return GPU_OK;
    case GPU_UNREF:
        for (GpuRes **at = &d->res; (r = *at); at = &r->next) {
            if (r->id != a[0]) continue;
            *at = r->next;
            s->nres--;
            if (s->scan_id == r->id) gpu_scan_off(sb);
            gpu_free(r);
            return GPU_OK;
        }
        return GPU_ERR_RESOURCE;
    case GPU_ATTACH: { /* id, count, then {u64 address, u32 length, u32 0} */
        if (!(r = gpu_res(sb, a[0]))) return GPU_ERR_RESOURCE;
        if (a[1] > (n - GPU_HDR - 8) / 16) return GPU_ERR_PARAMETER;
        GpuPage *p = malloc((a[1] + 1ull) * sizeof *p);
        if (!p) return GPU_ERR_MEMORY;
        uint64_t total = 0;
        for (uint32_t i = 0; i < a[1]; i++) {
            const uint8_t *e = c + GPU_HDR + 8 + 16ull * i;
            p[i] = (GpuPage){get_u64(e), get_u32(e + 8), (uint32_t)total};
            total += p[i].len;
            if (!mem_ok(v, p[i].addr, p[i].len) || total > UINT32_MAX) { free(p); return GPU_ERR_PARAMETER; }
        }
        free(r->pages);
        r->pages = p;
        r->npages = a[1];
        return GPU_OK;
    }
    case GPU_DETACH:
        if (!(r = gpu_res(sb, a[0]))) return GPU_ERR_RESOURCE;
        r->npages = 0;
        return GPU_OK;
    case GPU_SET_SCANOUT: /* rectangle, scanout, id */
        if (a[4]) return GPU_ERR_SCANOUT;
        if (!a[5] || !a[2] || !a[3]) { gpu_scan_off(sb); return GPU_OK; }
        if (!(r = gpu_res(sb, a[5]))) return GPU_ERR_RESOURCE;
        if (!in_res(r, a[0], a[1], a[2], a[3]) || (uint64_t)a[2] * a[3] * 4 > SCREEN_MAX_BYTES) return GPU_ERR_PARAMETER;
        s->scan_x = a[0]; s->scan_y = a[1]; s->scan_w = a[2]; s->scan_h = a[3];
        if (gpu_scan_alloc(d)) { gpu_scan_off(sb); return GPU_ERR_MEMORY; }
        s->scan_id = a[5];
        d->full = 1;
        gpu_scan_mode(sb, a[2], a[3]);
        return GPU_OK;
    case GPU_TRANSFER: /* the pixels are read when they are shown */
        return (r = gpu_res(sb, a[6])) ? in_res(r, a[0], a[1], a[2], a[3]) ? GPU_OK : GPU_ERR_PARAMETER : GPU_ERR_RESOURCE;
    case GPU_FLUSH: /* rectangle, id */
        if (!(r = gpu_res(sb, a[4]))) return GPU_ERR_RESOURCE;
        if (s->scan_id == r->id) gpu_flush(v, r, a[0], a[1], (uint64_t)a[0] + a[2], (uint64_t)a[1] + a[3]);
        return GPU_OK;
    default:
        return GPU_ERR;
    }
}

static void gpu_cursor(Vcpu *v, const uint8_t *c, size_t n) {
    Devices *d = &v->sb->dev;
    if (n < GPU_HDR + 32) return;
    int32_t ox = d->s.cursor_x, oy = d->s.cursor_y;
    uint32_t ow = d->cursor_w, oh = d->cursor_h;
    d->s.cursor_x = (int32_t)get_u32(c + GPU_HDR + 4);
    d->s.cursor_y = (int32_t)get_u32(c + GPU_HDR + 8);
    if (get_u32(c) == GPU_CURSOR_UPDATE) {
        d->s.cursor_id = get_u32(c + GPU_HDR + 16);
        d->s.hot_x = get_u32(c + GPU_HDR + 20);
        d->s.hot_y = get_u32(c + GPU_HDR + 24);
        gpu_cursor_image(v);
    }
    if (!d->s.scan_id) return;
    gpu_show(v->sb, ox, oy, (int64_t)ox + ow, (int64_t)oy + oh);
    gpu_show(v->sb, d->s.cursor_x, d->s.cursor_y, (int64_t)d->s.cursor_x + d->cursor_w, (int64_t)d->s.cursor_y + d->cursor_h);
    screen_changed(v->sb);
}

typedef struct { uint64_t addr; uint32_t len; } Span;

/* A request of a virtqueue: what the driver sent, copied, and where its answer goes. */
typedef struct {
    uint32_t head, nout;
    size_t n;
    uint8_t *in, small[256];
    Span out[256];
} Request;

static void request_free(Request *r) { if (r->in != r->small) free(r->in); }

/* 1: there is one, 0: there is none, -1: the driver broke the protocol. */
static int virtq_pop(Vcpu *v, Virtq *q, Request *r) {
    const uint8_t *mem = v->jit.mem;
    Span in[256];
    if (!q->num) return 0;
    uint16_t avail = __atomic_load_n((const uint16_t *)(const void *)(mem + q->avail + 2), __ATOMIC_ACQUIRE);
    if (avail == (uint16_t)q->last) return 0;
    uint32_t i = get_u16(mem + q->avail + 4 + 2 * (q->last % q->num)), nin = 0, flags = 1;
    uint64_t total = 0;
    q->last = (q->last + 1) & 0xffff;
    r->head = i;
    r->nout = 0;
    for (uint32_t k = 0; flags & 1; k++) {
        if (i >= q->num || k >= q->num) return -1;
        uint8_t desc[16];
        memcpy(desc, mem + q->desc + 16 * i, 16);
        Span s = {get_u64(desc), get_u32(desc + 8)};
        flags = get_u16(desc + 12);
        i = get_u16(desc + 14);
        if (flags & 4 || !mem_ok(v, s.addr, s.len) || (r->nout && !(flags & 2))) return -1;
        if (flags & 2) r->out[r->nout++] = s;
        else { in[nin++] = s; total += s.len; }
    }
    if (total > 8u << 20 || !(r->in = total > sizeof r->small ? malloc(total) : r->small)) return -1;
    r->n = 0;
    for (uint32_t k = 0; k < nin; r->n += in[k++].len) memcpy(r->in + r->n, mem + in[k].addr, in[k].len);
    return 1;
}

static uint32_t virtq_reply(Vcpu *v, const Request *r, const uint8_t *reply, uint32_t len) {
    uint32_t written = 0;
    for (uint32_t k = 0; k < r->nout && written < len; k++) {
        uint32_t m = r->out[k].len < len - written ? r->out[k].len : len - written;
        memcpy(v->jit.mem + r->out[k].addr, reply + written, m);
        written += m;
    }
    return written;
}

static void virtq_push(Vcpu *v, const Virtq *q, uint32_t head, uint32_t written) {
    uint8_t *mem = v->jit.mem;
    if (!q->num) return;
    uint16_t *used = (uint16_t *)(void *)(mem + q->used + 2), at = *used;
    uint8_t *e = mem + q->used + 4 + 8 * (at % q->num);
    put_u32(e, head);
    put_u32(e + 4, written);
    __atomic_store_n(used, (uint16_t)(at + 1), __ATOMIC_SEQ_CST);
}

static void virtq_interrupt(Vcpu *v, const Virtq *q) {
    Sandbox *sb = v->sb;
    if (!q->num || __atomic_load_n((uint16_t *)(void *)(v->jit.mem + q->avail), __ATOMIC_SEQ_CST) & 1) return;
    __atomic_fetch_or(&sb->dev.s.isr, 1, __ATOMIC_SEQ_CST);
    raise_irq(sb, IRQ_VIRTIO);
    if (sb->dev.gl) wake_cpu0(sb); /* from the GPU's thread */
}

/* Serve a virtqueue. Returns nonzero if the driver broke the protocol. */
static int virtq_run(Vcpu *v, uint32_t index) {
    Virtq *q = &v->sb->dev.s.q[index];
    Request r;
    int got, pushed = 0;
    while ((got = virtq_pop(v, q, &r)) > 0) {
        uint32_t written = 0;
        if (index == 1) gpu_cursor(v, r.in, r.n);
        else if (r.n >= GPU_HDR) {
            uint8_t reply[GPU_REPLY] = {0};
            uint32_t len = GPU_HDR;
            put_u32(reply, gpu_command(v, r.in, r.n, reply, &len));
            uint32_t fence = get_u32(r.in + 4) & 3;
            if (fence & 1) { /* hand the fence back: the command is finished */
                put_u32(reply + 4, fence);
                memcpy(reply + 8, r.in + 8, 13);
            }
            written = virtq_reply(v, &r, reply, len);
        }
        request_free(&r);
        virtq_push(v, q, r.head, written);
        pushed = 1;
    }
    if (pushed) virtq_interrupt(v, q);
    return got < 0;
}

#if CW_UNK_KWEMU_JIT
#include "../desktop/wasmdroid_machine.h"
#else /* 3D and what comes with it need macOS */
struct GpuBlob { uint8_t *data; uint64_t len; double save_ms; };
static int gl_create(Sandbox *sb) { (void)sb; errno = ENOTSUP; return -1; }
static int gl_start(Sandbox *sb) { (void)sb; return -1; }
static void gl_destroy(Sandbox *sb) { (void)sb; }
static void gl_ring(Gl *g) { (void)g; }
static void gl_lock(Gl *g) { (void)g; }
static void gl_unlock(Gl *g) { (void)g; }
static void gl_reset(Gl *g) { (void)g; }
static void gl_pause(Gl *g) { (void)g; }
static void gl_resume(Gl *g, GpuBlob *save) { (void)g; (void)save; }
static int gl_tables_save(const Gl *g, Buffer *b) { (void)g; (void)b; return -1; }
static int gl_tables_load(Vcpu *v, Gl *g, const uint8_t *p, const uint8_t *end) { (void)v; (void)g; (void)p; (void)end; return -1; }
static void gl_restore_from(Gl *g, GpuBlob *b) { (void)g; (void)b; }
static GpuBlob *blob_new(void) { return NULL; }
static GpuBlob *blob_open(int fd, uint64_t off, uint64_t len) { (void)fd; (void)off; (void)len; return NULL; }
static void blob_drop(GpuBlob *b) { (void)b; }
static int blob_wait(GpuBlob *b) { (void)b; return -1; }
static int tty_serve(Sandbox *sb, Conn *c) { (void)sb; (void)c; return -1; }
static void tty_open(Sandbox *sb, Conn *c) { (void)sb; (void)c; }
static void tty_report(Sandbox *sb, Conn *c, int status, const char *error) { (void)sb; (void)c; (void)status; (void)error; }
static int tty_exec(Sandbox *sb, uint32_t id, const char *cmd) { (void)sb; (void)id; (void)cmd; return -1; }
#endif

#define GPU_FEATURES(sb) (1ull << 32 | 1ull << 1 | ((sb)->dev.gl ? 1 : 0)) /* VERSION_1, EDID, VIRGL */

static void virtio_call(Vcpu *v, ImpKind kind, const uint64_t *a, uint64_t *res) {
    static const uint32_t size[2] = {256, 16};
    Sandbox *sb = v->sb;
    DevState *s = &sb->dev.s;
    uint32_t dev = (uint32_t)a[0], q = (uint32_t)a[1];
    int present = !dev && sb->dev.screen;
    switch (kind) {
    case IMP_VIRTIO_INIT: res[0] = present ? 16 : 0; break;
    case IMP_VIRTIO_FEATURES: res[0] = present ? GPU_FEATURES(sb) : 0; break;
    case IMP_VIRTIO_SET_FEATURES:
        res[0] = (uint32_t)(!present ? -LINUX_ENODEV : a[1] & ~GPU_FEATURES(sb) ? -LINUX_EINVAL : 0);
        if (!res[0]) s->features = a[1];
        break;
    case IMP_VIRTIO_CONFIG: { /* device, offset, buffer, length, write */
        uint32_t off = (uint32_t)a[1], n = (uint32_t)a[3], cfg[4] = {s->events, 0, 1, sb->dev.gl ? 2 : 0}; /* capsets */
        if (!present || !mem_ok(v, a[2], n)) break;
        uint8_t *p = v->jit.mem + a[2];
        if ((uint32_t)a[4]) {
            if (off == 4 && n >= 4) __atomic_fetch_and(&s->events, ~get_u32(p), __ATOMIC_SEQ_CST);
            break;
        }
        memset(p, 0, n);
        if (off < sizeof cfg) memcpy(p, (uint8_t *)cfg + off, n < sizeof cfg - off ? n : sizeof cfg - off);
        break;
    }
    case IMP_VIRTIO_STATUS:
        if (!present) break;
        if (sb->dev.gl) gl_lock(sb->dev.gl);
        if (!(a[1] & 0xff)) {
            gpu_reset(sb);
            if (sb->dev.gl) gl_reset(sb->dev.gl);
        }
        if (sb->dev.gl) gl_unlock(sb->dev.gl);
        __atomic_store_n(&s->status, (uint32_t)a[1] & 0xff, __ATOMIC_SEQ_CST);
        break;
    case IMP_VIRTIO_QUEUE_MAX: res[0] = present && q < 2 ? size[q] : 0; break;
    case IMP_VIRTIO_QUEUE_SET: {
        uint32_t n = (uint32_t)a[2];
        res[0] = (uint32_t)-LINUX_ENOENT;
        if (!present || q > 1) break;
        res[0] = (uint32_t)-LINUX_EINVAL;
        if (n && (n > size[q] || n & (n - 1) || (a[3] | a[4] | a[5]) & 1 || !mem_ok(v, a[3], 16ull * n) ||
                  !mem_ok(v, a[4], 6 + 2ull * n) || !mem_ok(v, a[5], 6 + 8ull * n)))
            break;
        if (sb->dev.gl) gl_lock(sb->dev.gl);
        s->q[q] = n ? (Virtq){n, 0, a[3], a[4], a[5]} : (Virtq){0};
        if (sb->dev.gl) gl_unlock(sb->dev.gl);
        res[0] = 0;
        break;
    }
    case IMP_VIRTIO_INTERRUPT: res[0] = present ? __atomic_exchange_n(&s->isr, 0, __ATOMIC_SEQ_CST) : 0; break;
    case IMP_VIRTIO_NOTIFY:
        if (present && sb->dev.gl) { gl_ring(sb->dev.gl); break; }
        if (!present || q > 1 || !virtq_run(v, q)) break;
        log_err("the virtio-gpu driver broke its queue %u; the display stops", q);
        s->q[0] = s->q[1] = (Virtq){0};
        break;
    default: break;
    }
}

/* Ask the guest to change its mode. Any thread. */
static void display_resize(Sandbox *sb, uint32_t w, uint32_t h) {
    Devices *d = &sb->dev;
    if (!d->screen) return;
    pthread_mutex_lock(&d->lock);
    int same = d->s.want_w == w && d->s.want_h == h;
    d->s.want_w = w;
    d->s.want_h = h;
    pthread_mutex_unlock(&d->lock);
    if (same || !(__atomic_load_n(&d->s.status, __ATOMIC_SEQ_CST) & 4)) return; /* the driver reads it when it starts */
    __atomic_fetch_or(&d->s.events, 1, __ATOMIC_SEQ_CST);
    __atomic_fetch_or(&d->s.isr, 2, __ATOMIC_SEQ_CST);
    raise_irq(sb, IRQ_VIRTIO);
    wake_cpu0(sb);
}

/* /dev/fb0 is plain memory that programs draw in: look for changes 60 times a second. */
static void *fb_thread(void *arg) {
    Sandbox *sb = arg;
    Devices *d = &sb->dev;
    const uint8_t *src = sb->cpu[0].jit.mem + d->s.fb_addr;
    uint8_t *dst = (uint8_t *)d->screen + SCREEN_OFFSET;
    const size_t row = (size_t)d->s.fb_w * 4;
    us_thread_setup("fb0");
    while (!__atomic_load_n(&d->fb_stop, __ATOMIC_ACQUIRE)) {
        int changed = 0;
        pthread_mutex_lock(&d->picture);
        if (!d->gpu_shown) {
            screen_mode(sb, d->s.fb_w, d->s.fb_h);
            for (uint32_t y = 0; y < d->s.fb_h; y++) {
                const uint8_t *from = src + (size_t)y * d->s.fb_stride;
                if (!memcmp(dst + y * row, from, row)) continue;
                memcpy(dst + y * row, from, row);
                changed = 1;
            }
        }
        pthread_mutex_unlock(&d->picture);
        if (changed) screen_changed(sb);
        nanosleep(&(struct timespec){.tv_nsec = 16000000}, NULL);
    }
    return NULL;
}

static void fb_stop(Sandbox *sb) {
    Devices *d = &sb->dev;
    if (!d->fb_running) return;
    __atomic_store_n(&d->fb_stop, 1, __ATOMIC_RELEASE);
    pthread_join(d->fb_thread, NULL);
    d->fb_running = d->fb_stop = 0;
    if (!d->gpu_shown) screen_mode(sb, 0, 0);
}

static void fb_start(Sandbox *sb) {
    Devices *d = &sb->dev;
    if (d->s.fb_addr && !d->fb_running) d->fb_running = !pthread_create(&d->fb_thread, NULL, fb_thread, sb);
}

static void fb_attach(Vcpu *v, const uint64_t *a, uint64_t *res) {
    DevState *s = &v->sb->dev.s;
    uint64_t w = (uint32_t)a[1], h = (uint32_t)a[2], stride = (uint32_t)a[3];
    fb_stop(v->sb);
    int ok = v->sb->dev.screen && a[0] && w && h && w <= 4096 && h <= 4096 && stride >= w * 4 && w * h * 4 <= SCREEN_MAX_BYTES &&
             mem_ok(v, a[0], stride * h);
    s->fb_addr = ok ? a[0] : 0;
    s->fb_w = (uint32_t)w;
    s->fb_h = (uint32_t)h;
    s->fb_stride = (uint32_t)stride;
    fb_start(v->sb);
    res[0] = 0; /* physical size unknown */
}

/* Queue one evdev event (device 0 keyboard, 1 mouse, 2 tablet). Any thread. As the kernel expects,
 * nothing new goes to a device that no program has open, and no release is lost. */
static int input_event(Sandbox *sb, uint32_t device, uint32_t type, uint32_t code, int32_t value) {
    Devices *d = &sb->dev;
    int sent = 0;
    if (!d->screen || device > 2 || type > 3 || code >= 768) return 0;
    pthread_mutex_lock(&d->lock);
    int open = d->s.input_open >> device & 1;
    if (type == 1 && value && code == 0x110) __atomic_store_n(&d->touched, clock_ns(CLOCK_MONOTONIC), __ATOMIC_SEQ_CST);
    if (type == 1) {
        uint8_t *byte = &d->s.keys[device][code / 8], bit = (uint8_t)(1u << (code & 7));
        int down = *byte & bit;
        if (value ? open && !down : down) *byte ^= bit, sent = 1;
    } else
        sent = open;
    if (sent && (sent = d->tail - d->head < INPUT_QUEUE))
        d->queue[d->tail++ % INPUT_QUEUE] = (InputEvent){(uint16_t)device, (uint16_t)type, (uint16_t)code, 0, value};
    pthread_mutex_unlock(&d->lock);
    if (sent) {
        raise_irq(sb, IRQ_INPUT);
        wake_cpu0(sb);
    }
    return sent;
}

/* Let go of every key a device still holds. */
static void input_release(Sandbox *sb, uint32_t device) {
    int any = 0;
    for (uint32_t k = 0; k < 768; k++)
        if (sb->dev.s.keys[device][k / 8] >> (k & 7) & 1) any |= input_event(sb, device, 1, k, 0);
    if (any) input_event(sb, device, 0, 0, 0);
}

static uint64_t input_read(Vcpu *v, uint64_t at, uint64_t max) {
    Devices *d = &v->sb->dev;
    pthread_mutex_lock(&d->lock);
    uint64_t n = d->tail - d->head;
    if (n > max) n = max;
    if (!mem_ok(v, at, n * sizeof(InputEvent))) n = 0;
    for (uint64_t i = 0; i < n; i++) memcpy(v->jit.mem + at + i * sizeof(InputEvent), &d->queue[d->head++ % INPUT_QUEUE], sizeof(InputEvent));
    pthread_mutex_unlock(&d->lock);
    return n;
}

static void input_state(Sandbox *sb, uint32_t open) {
    Devices *d = &sb->dev;
    uint32_t was = d->s.input_open;
    for (uint32_t i = 0; i < 3; i++)
        if (was >> i & 1 && !(open >> i & 1)) input_release(sb, i);
    pthread_mutex_lock(&d->lock);
    d->s.input_open = open & 7;
    pthread_mutex_unlock(&d->lock);
    if (sb->o->note && was != (open & 7)) sb->o->note(sb, NOTE_INPUT, 0);
}

static int devices_save(Sandbox *sb, uint8_t **out, uint64_t *len) {
    Devices *d = &sb->dev;
    Buffer b = {0};
    pthread_mutex_lock(&d->lock);
    int bad = buffer_add(&b, &d->s, sizeof d->s);
    pthread_mutex_unlock(&d->lock);
    for (GpuRes *r = d->res, plain; r; r = r->next)
        bad |= (plain = *r, plain.next = NULL, plain.pages = NULL, buffer_add(&b, &plain, sizeof plain)) || buffer_add(&b, r->pages, r->npages * sizeof *r->pages);
    if (d->gl) bad |= gl_tables_save(d->gl, &b);
    if (bad) { buffer_free(&b); return -1; }
    *out = b.p;
    *len = b.n;
    return 0;
}

/* A copy of the file that shares its blocks until one of them changes. It has no name. */
static int disk_copy(int from, const char *dir) {
    static uint32_t count;
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/.clever-disk.%ld.%u", dir, (long)getpid(), __atomic_fetch_add(&count, 1, __ATOMIC_SEQ_CST));
#if defined(__APPLE__)
    if (fclonefileat(from, AT_FDCWD, path, 0)) return -1;
    int fd = open(path, O_RDWR | O_CLOEXEC);
#else
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd >= 0 && ioctl(fd, FICLONE, from)) { int e = errno; close(fd); errno = e; fd = -1; }
#endif
    int e = errno;
    unlink(path);
    errno = e;
    return fd;
}

static int devices_create(Sandbox *sb, const Snapshot *snap) {
    const RunOptions *o = sb->o;
    Devices *d = &sb->dev;
    pthread_mutex_init(&d->lock, NULL);
    pthread_mutex_init(&d->picture, NULL);
    if (o->display_w) {
        d->screen = o->screen;
        if (!d->screen) {
            void *p = mmap(NULL, SCREEN_OFFSET + SCREEN_MAX_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (p == MAP_FAILED) return -1;
            d->screen = p;
            d->own_screen = 1;
        }
        d->screen->magic = SCREEN_MAGIC;
    }
    for (uint32_t i = 0; i < o->ndisks; i++) {
        const Disk *k = &o->disks[i];
        const int from = snap && snap->h.disks >> i & 1 ? snap->disk[i] : k->fd;
        if ((d->disk[i] = k->cow_dir ? disk_copy(from, k->cow_dir) : k->fd) < 0) return -1;
    }
    if (o->virgl && gl_create(sb)) return -1;
    if (!snap) {
        d->s = (DevState){.display = o->display_w != 0, .ndisks = o->ndisks, .want_w = o->display_w, .want_h = o->display_h};
        for (uint32_t i = 0; i < o->ndisks; i++) d->s.disk_id[i] = o->disks[i].id;
        d->s.gl = d->gl != NULL;
        return d->gl ? gl_start(sb) : 0;
    }
    /* A restored machine: its driver goes on with the queues and buffers it set up. */
    Vcpu *v = &sb->cpu[0];
    const uint8_t *p = snap->dev, *end = p + snap->h.dev_bytes;
    memcpy(&d->s, p, sizeof d->s);
    p += sizeof d->s;
    for (uint32_t i = 0; i < 2; i++) {
        const Virtq *q = &d->s.q[i];
        if (q->num && (q->num > 256 || q->num & (q->num - 1) || (q->avail | q->used) & 1 || !mem_ok(v, q->desc, 16ull * q->num) ||
                       !mem_ok(v, q->avail, 6 + 2ull * q->num) || !mem_ok(v, q->used, 6 + 8ull * q->num)))
            return -1;
    }
    GpuRes **tail = &d->res;
    for (uint32_t i = 0; i < d->s.nres; i++) {
        GpuRes *r = malloc(sizeof *r);
        if (!r || (size_t)(end - p) < sizeof *r) { free(r); return -1; }
        memcpy(r, p, sizeof *r);
        p += sizeof *r;
        r->next = NULL;
        r->pages = NULL;
        size_t n = r->npages * sizeof *r->pages;
        if (n > (size_t)(end - p) || !(r->pages = malloc(n + 1))) { free(r); return -1; }
        memcpy(r->pages, p, n);
        p += n;
        *tail = r;
        tail = &r->next;
        for (uint32_t k = 0; k < r->npages; k++)
            if (!mem_ok(v, r->pages[k].addr, r->pages[k].len)) return -1;
    }
    if (d->gl) {
        if (gl_tables_load(v, d->gl, p, end)) return -1;
        gl_restore_from(d->gl, snap->gpu);
    }
    if (!d->screen) return 0;
    const GpuRes *r = d->s.scan_id ? gpu_res(sb, d->s.scan_id) : NULL;
    if (r) {
        if (!in_res(r, d->s.scan_x, d->s.scan_y, d->s.scan_w, d->s.scan_h) ||
            (uint64_t)d->s.scan_w * d->s.scan_h * 4 > SCREEN_MAX_BYTES || gpu_scan_alloc(d))
            return -1;
        d->full = 1;
        gpu_cursor_image(v);
        gpu_scan_mode(sb, d->s.scan_w, d->s.scan_h);
        gpu_flush(v, r, 0, 0, 0, 0);
    } else if (!d->s.fb_addr && !d->gl)
        screen_mode(sb, 0, 0);
    if (d->s.fb_addr && (d->s.fb_w > 4096 || d->s.fb_h > 4096 || d->s.fb_stride < d->s.fb_w * 4 ||
                         (uint64_t)d->s.fb_w * d->s.fb_h * 4 > SCREEN_MAX_BYTES || !mem_ok(v, d->s.fb_addr, (uint64_t)d->s.fb_stride * d->s.fb_h)))
        return -1;
    fb_start(sb);
    if (d->s.isr) raise_irq(sb, IRQ_VIRTIO);
    for (uint32_t i = 0; i < 3; i++) input_release(sb, i);
    if (o->display_w != d->s.want_w || o->display_h != d->s.want_h) display_resize(sb, o->display_w, o->display_h);
    return d->gl ? gl_start(sb) : 0;
}

static void devices_destroy(Sandbox *sb) {
    Devices *d = &sb->dev;
    gl_destroy(sb);
    if (d->screen) fb_stop(sb);
    for (uint32_t i = 0; sb->o && i < sb->o->ndisks; i++)
        if (sb->o->disks[i].cow_dir && d->disk[i] > 0) close(d->disk[i]);
    for (GpuRes *r; (r = d->res);) { d->res = r->next; gpu_free(r); }
    free(d->clean);
    if (d->own_screen) munmap(d->screen, SCREEN_OFFSET + SCREEN_MAX_BYTES);
    d->clean = NULL;
    d->screen = NULL;
}

/* A snapshot goes on only with the devices it was taken with. NULL, or what is wrong. */
static const char *devices_match(const Snapshot *snap, const RunOptions *o) {
    const DevState *s = (const DevState *)(const void *)snap->dev;
    if (s->gl != (o->virgl != NULL)) return s->gl ? "its GPU has 3D: give --virgl" : "its GPU has no 3D";
    if (s->display != (o->display_w != 0)) return s->display ? "it has a display: give --display" : "it has no display";
    if (s->ndisks != o->ndisks) return "it was taken with another number of disks";
    for (uint32_t i = 0; i < o->ndisks; i++)
        if (o->disks[i].id != s->disk_id[i]) return "a disk is not the one it was taken with, or changed since";
    if (snap->h.disks)
        for (uint32_t i = 0; i < o->ndisks; i++)
            if (snap->h.disks >> i & 1 && !o->disks[i].cow_dir) return "it has a disk's contents: give that one with :cow";
    return NULL;
}

static int disk_open(const char *spec, Disk *d) {
    char path[PATH_MAX];
    size_t n = strlen(spec);
    d->writable = n > 3 && !strcmp(spec + n - 3, ":rw");
    const int cow = n > 4 && !strcmp(spec + n - 4, ":cow");
    n -= d->writable ? 3 : cow ? 4 : 0;
    if (n >= sizeof path) { log_err("the disk's path is too long"); return -1; }
    memcpy(path, spec, n);
    path[n] = 0;
    struct stat st;
    d->fd = open(path, (d->writable ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (d->fd < 0 || fstat(d->fd, &st)) { log_err("cannot open the disk %s: %s", path, strerror(errno)); return -1; }
    if (!S_ISREG(st.st_mode) || st.st_size < 512) { log_err("the disk %s is not a disk image", path); return -1; }
    if (d->writable && flock(d->fd, LOCK_EX | LOCK_NB)) { log_err("the disk %s is in use", path); return -1; }
    d->size = (uint64_t)st.st_size / 512 * 512;
    if (cow) {
        char *slash = strrchr(path, '/');
        if (slash) slash[slash == path] = 0;
        if (!(d->cow_dir = strdup(slash ? path : "."))) return -1;
        d->writable = 1;
    }
#if defined(__APPLE__)
    uint64_t key[4] = {(uint64_t)st.st_size, (uint64_t)st.st_mtimespec.tv_sec, (uint64_t)st.st_mtimespec.tv_nsec, st.st_ino};
#else
    uint64_t key[4] = {(uint64_t)st.st_size, (uint64_t)st.st_mtim.tv_sec, (uint64_t)st.st_mtim.tv_nsec, st.st_ino};
#endif
    d->id = fnv1a(key, sizeof key);
    return 0;
}

static int display_size(const char *text, RunOptions *o) {
    char *end;
    unsigned long w = strtoul(text, &end, 10), h = *end == 'x' ? strtoul(end + 1, &end, 10) : 0;
    if (*end || w < 64 || h < 64 || w > 3840 || h > 3840) return -1;
    o->display_w = (uint32_t)w;
    o->display_h = (uint32_t)h;
    return 0;
}

/* Write the picture as a PNG without compression. */
static uint32_t crc32_of(uint32_t crc, const uint8_t *p, size_t n) {
    static uint32_t table[256];
    if (!table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c >> 1 ^ (c & 1 ? 0xedb88320u : 0);
            table[i] = c;
        }
    crc = ~crc;
    while (n--) crc = table[(crc ^ *p++) & 255] ^ crc >> 8;
    return ~crc;
}
static void put_net32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (24 - 8 * i)); }
static int png_chunk(Buffer *b, const char *type, const uint8_t *p, size_t n) {
    uint8_t w[4];
    put_net32(w, (uint32_t)n);
    if (buffer_add(b, w, 4) || buffer_add(b, type, 4) || buffer_add(b, p, n)) return -1;
    put_net32(w, crc32_of(0, b->p + b->n - n - 4, n + 4));
    return buffer_add(b, w, 4);
}
static int screenshot(const Devices *d, const char *path) {
    uint32_t w = d->last_w, h = d->last_h, a = 1, c = 0;
    if (!w || !h) return -1;
    uint8_t head[13] = {0};
    put_net32(head, w);
    put_net32(head + 4, h);
    head[8] = 8;
    head[9] = 2; /* RGB */
    const size_t row = 1 + (size_t)w * 3;
    uint8_t *line = malloc(5 + row);
    Buffer z = {0}, png = {0};
    int bad = !line || row > 65535 || buffer_add(&z, "\x78\x01", 2);
    for (uint32_t y = 0; y < h && !bad; y++) {
        const uint8_t *src = (const uint8_t *)d->screen + SCREEN_OFFSET + (size_t)y * w * 4;
        line[0] = y + 1 == h; /* a stored block */
        put_u16(line + 1, (uint32_t)row);
        put_u16(line + 3, ~(uint32_t)row);
        line[5] = 0;
        for (uint32_t x = 0; x < w; x++)
            for (int k = 0; k < 3; k++) line[6 + 3 * x + (uint32_t)k] = src[4 * x + 2 - (uint32_t)k];
        for (size_t i = 0; i < row; i++) { a = (a + line[5 + i]) % 65521; c = (c + a) % 65521; }
        bad = buffer_add(&z, line, 5 + row);
    }
    uint8_t sum[4];
    put_net32(sum, c << 16 | a);
    bad = bad || buffer_add(&z, sum, 4) || buffer_add(&png, "\x89PNG\r\n\x1a\n", 8) || png_chunk(&png, "IHDR", head, 13) ||
          png_chunk(&png, "IDAT", z.p, z.n) || png_chunk(&png, "IEND", NULL, 0);
    int fd = bad ? -1 : open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    bad = fd < 0 || write_all(fd, png.p, png.n);
    if (fd >= 0) close(fd);
    free(line);
    buffer_free(&z);
    buffer_free(&png);
    return bad ? -1 : 0;
}

/* ---- snapshots ---- */
static void snapshot_free(Snapshot *s) {
    if (s->base) munmap((void *)(uintptr_t)s->base, (size_t)s->h.pages * WASM_PAGE);
    if (s->fd >= 0) close(s->fd);
    for (uint32_t i = 0; i < MAX_DISKS; i++) if (s->h.disks >> i & 1) close(s->disk[i]);
    blob_drop(s->gpu);
    free(s->free_map);
    free(s->dev);
    *s = (Snapshot){.fd = -1};
}

static uint64_t guest_mono(const Sandbox *sb) { return clock_ns(CLOCK_MONOTONIC) + (uint64_t)sb->mono_offset; }

/* Called by the kernel at its consistent point: keep the RAM as it is now. */
static int snapshot_take(Vcpu *v, uint64_t free_map, uint64_t free_bits) {
    Sandbox *sb = v->sb;
    double t = now_ms();
    size_t n = (size_t)sb->pages * WASM_PAGE;
    Snapshot s = {.fd = -1};
    s.h = (SnapHeader){.magic = SNAP_MAGIC, .version = SNAP_VERSION, .header_bytes = sizeof s.h, .smp = sb->m->h.smp,
                       .cpus = sb->ncpus, .pages = sb->pages, .vsock_cid = sb->vsock_cid,
                       .vsock_rx_max = sb->vsock_rx_max, .mono_ns = guest_mono(sb), .ram_off = ALIGN_FILE};
    memcpy(s.h.sha, sb->m->h.sha, 32);
    Gl *gl = sb->dev.gl;
    if (gl) gl_pause(gl);
    for (uint32_t i = 0; i < sb->o->ndisks; i++) {
        if (!sb->o->disks[i].cow_dir) continue;
        if ((s.disk[i] = disk_copy(sb->dev.disk[i], sb->o->disks[i].cow_dir)) < 0) goto fail;
        s.h.disks |= 1u << i;
    }
    if ((gl && !(s.gpu = blob_new())) || devices_save(sb, &s.dev, &s.h.dev_bytes)) goto fail;
    s.h.dev_check = fnv1a(s.dev, s.h.dev_bytes);
    size_t at = sb->tail_len;
    while (at && sb->tail[at - 1] != '\n') at--;
    snprintf(s.h.prompt, sizeof s.h.prompt, "%s", sb->tail + at);
    if (free_map && free_bits <= n / 4096 && mem_ok(v, free_map, (free_bits + 63) / 64 * 8) &&
        (s.free_map = malloc((free_bits + 63) / 64 * 8))) {
        memcpy(s.free_map, v->jit.mem + free_map, (free_bits + 63) / 64 * 8);
        s.free_bits = free_bits;
    }
#if CW_UNK_KWEMU_JIT
    mach_vm_address_t addr = 0;
    vm_prot_t cur, max;
    if (mach_vm_remap(mach_task_self(), &addr, n, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                      (mach_vm_address_t)v->jit.mem, TRUE, &cur, &max, VM_INHERIT_NONE) != KERN_SUCCESS)
        goto fail;
    s.base = (const uint8_t *)addr;
#else
    /* No call copies a mapping of this process on write, so copy the pages in use. */
    s.h.ram_off = 0;
    s.fd = (int)syscall(SYS_memfd_create, "clever-unkernel-snapshot", 1u);
    if (s.fd < 0 || ftruncate(s.fd, (off_t)n) || write_sparse(s.fd, v->jit.mem, n, 0, s.free_map, s.free_bits) < 0)
        goto fail;
    void *map = mmap(NULL, n, PROT_READ, MAP_SHARED, s.fd, 0);
    if (map == MAP_FAILED) goto fail;
    s.base = map;
#endif
    if (gl) gl_resume(gl, s.gpu);
    s.pause_ms = now_ms() - t;
    sb->snap = s;
    return 0;
fail:
    if (gl) gl_resume(gl, NULL);
    snapshot_free(&s);
    return -LINUX_EINVAL;
}

static void disk_name(char *out, size_t size, const char *path, uint32_t i) { snprintf(out, size, "%s.disk%u", path, i); }

static int disks_write(const Snapshot *s, const char *path) {
    char name[PATH_MAX];
    for (uint32_t i = 0; i < MAX_DISKS; i++) {
        if (!(s->h.disks >> i & 1)) continue;
        disk_name(name, sizeof name, path, i);
        if (unlink(name) && errno != ENOENT) return -1;
#if defined(__APPLE__)
        if (fclonefileat(s->disk[i], AT_FDCWD, name, 0)) return -1;
#else
        int fd = open(name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600), bad = fd < 0 || ioctl(fd, FICLONE, s->disk[i]);
        if (fd >= 0) close(fd);
        if (bad) return -1;
#endif
    }
    return 0;
}

/* Store a snapshot. Free and zero pages are holes. */
static int snapshot_write(Snapshot *s, const char *path) {
    double t = now_ms();
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof tmp, "%s.%ld.tmp", path, (long)getpid()) >= (int)sizeof tmp) { errno = ENAMETOOLONG; return -1; }
    int fd = open(tmp, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    SnapHeader h = s->h;
    h.ram_off = ALIGN_FILE;
    size_t n = (size_t)h.pages * WASM_PAGE;
    if (s->gpu) { /* its renderer may still be writing it */
        if (blob_wait(s->gpu)) { close(fd); unlink(tmp); errno = EBUSY; return -1; }
        h.gpu_bytes = s->gpu->len;
        h.gpu_off = align_up((size_t)(h.ram_off + n + h.dev_bytes), ALIGN_FILE);
    }
    int64_t stored = ftruncate(fd, (off_t)(h.ram_off + n)) ? -1
                   : write_sparse(fd, s->base, n, (off_t)h.ram_off, s->free_map, s->free_bits);
    h.stored_bytes = stored < 0 ? 0 : (uint64_t)stored;
    h.check = fnv1a(&h, offsetof(SnapHeader, check));
    if (stored < 0 || write_at(fd, s->dev, h.dev_bytes, (off_t)(h.ram_off + n)) || write_at(fd, &h, sizeof h, 0) ||
        (s->gpu && write_at(fd, s->gpu->data, h.gpu_bytes, (off_t)h.gpu_off)) || disks_write(s, path) || rename(tmp, path)) {
        int e = errno;
        close(fd);
        unlink(tmp);
        errno = e;
        return -1;
    }
    close(fd);
    s->h.stored_bytes = h.stored_bytes;
    s->write_ms = now_ms() - t;
    return 0;
}

static void *save_thread(void *arg) {
    Sandbox *sb = arg;
    if (snapshot_write(&sb->snap, sb->o->save_path)) sb->save_error = errno ? errno : EIO;
    return NULL;
}

static int snapshot_open(Snapshot *s, const char *path, const Module *m) {
    struct stat st;
    *s = (Snapshot){.fd = open(path, O_RDONLY | O_CLOEXEC)};
    SnapHeader *h = &s->h;
    const char *why = NULL;
    if (s->fd < 0) why = strerror(errno);
    else if (fstat(s->fd, &st) || read_at(s->fd, h, sizeof *h, 0) || h->magic != SNAP_MAGIC ||
             h->version != SNAP_VERSION || h->header_bytes != sizeof *h || h->check != fnv1a(h, offsetof(SnapHeader, check)) ||
             memchr(h->prompt, 0, sizeof h->prompt) == NULL)
        why = "not a snapshot of this version";
    else if (memcmp(h->sha, m->h.sha, 32)) why = "taken with another kernel";
    else if (h->smp != m->h.smp || !h->cpus || h->cpus > MAX_CPUS) why = "taken with another kernel variant (--cpus)";
    else if (h->pages < m->h.init_pages || h->pages > m->h.max_pages || h->pages > 65536 || h->ram_off != ALIGN_FILE ||
             h->dev_bytes < sizeof(DevState) || h->dev_bytes > 64u << 20 ||
             (uint64_t)st.st_size != (h->gpu_bytes ? h->gpu_off + h->gpu_bytes : h->ram_off + (uint64_t)h->pages * WASM_PAGE + h->dev_bytes) ||
             h->gpu_off % ALIGN_FILE || h->disks >> MAX_DISKS ||
             (h->gpu_bytes && h->gpu_off < h->ram_off + (uint64_t)h->pages * WASM_PAGE + h->dev_bytes))
        why = "damaged";
    else if (!(s->dev = malloc(h->dev_bytes)) ||
             read_at(s->fd, s->dev, h->dev_bytes, (off_t)(h->ram_off + (uint64_t)h->pages * WASM_PAGE)) ||
             h->dev_check != fnv1a(s->dev, h->dev_bytes))
        why = "damaged";
    uint32_t disks = why ? 0 : h->disks;
    if (why) h->disks = 0;
    else if (h->gpu_bytes && !(s->gpu = blob_open(s->fd, h->gpu_off, h->gpu_bytes))) why = strerror(errno);
    for (uint32_t i = 0; i < MAX_DISKS && !why; i++) {
        char name[PATH_MAX];
        if (!(disks >> i & 1)) continue;
        disk_name(name, sizeof name, path, i);
        if ((s->disk[i] = open(name, O_RDONLY | O_CLOEXEC)) >= 0) continue;
        why = "a disk of it is missing";
        h->disks &= (1u << i) - 1;
    }
    if (!why) return 0;
    log_err("cannot restore %s: %s", path, why);
    snapshot_free(s);
    return -1;
}

/* Take a snapshot now, of a machine that runs. Any thread; o->note hears of the end. */
static void __attribute__((unused)) snapshot_request(Sandbox *sb) {
    if (__atomic_load_n(&sb->snap_state, __ATOMIC_SEQ_CST) == SNAP_REQUESTED) return;
    sb->snap_tries = 0;
    __atomic_store_n(&sb->snap_state, SNAP_REQUESTED, __ATOMIC_SEQ_CST);
    raise_irq(sb, IRQ_SNAPSHOT);
    wake_cpu0(sb);
}

/* ---- console ---- */
static pthread_mutex_t stdout_lock = PTHREAD_MUTEX_INITIALIZER;

static void console_out(Sandbox *sb, const uint8_t *p, size_t n) {
    if (!n) return;
    if (sb->muted) { buffer_add(&sb->hidden, p, n); return; }
    if (sb->o->quiet) return;
    if (!sb->o->label) { write_all(STDOUT_FILENO, p, n); return; }
    while (n) {
        const uint8_t *nl = memchr(p, '\n', n);
        size_t k = nl ? (size_t)(nl - p) + 1 : n;
        buffer_add(&sb->line, p, k);
        p += k;
        n -= k;
        if (!nl) break;
        char label[24];
        int len = snprintf(label, sizeof label, "[%u] ", sb->index);
        pthread_mutex_lock(&stdout_lock);
        write_all(STDOUT_FILENO, label, (size_t)len);
        write_all(STDOUT_FILENO, sb->line.p, sb->line.n);
        pthread_mutex_unlock(&stdout_lock);
        sb->line.n = 0;
    }
}

static void type_text(Sandbox *sb, const char *s) { buffer_add(&sb->input, s, strlen(s)); }

/* Type `cmd`, with each {} replaced by the sandbox's number. */
static void type_command(Sandbox *sb, const char *cmd) {
    char number[16];
    snprintf(number, sizeof number, "%u", sb->index);
    for (const char *at; (at = strstr(cmd, "{}")); cmd = at + 2) {
        buffer_add(&sb->input, cmd, (size_t)(at - cmd));
        type_text(sb, number);
    }
    type_text(sb, cmd);
}

/* The shell is at its prompt: do the next thing that was asked for. Returns 1 to stop. */
static int advance(Sandbox *sb) {
    const RunOptions *o = sb->o;
    if (sb->setup_next < o->nmounts) {
        /* Mount the host's directories with the guest's own tool. The line is hidden; its
         * outcome comes back behind a control character that typing it cannot produce. */
        const Mount *m = &o->mounts[sb->setup_next++];
        sb->muted = 1;
        sb->setup = SETUP_RUNNING;
        type_text(sb, " /usr/bin/kwbox 9p ");
        type_text(sb, m->name);
        type_text(sb, " '");
        type_text(sb, m->guest);
        type_text(sb, m->read_only ? "' ro" : "'");
        type_text(sb, " && printf '\\036ok\\n' || printf '\\036no\\n'\n");
        return 0;
    }
    if (o->want_snapshot && sb->snap_state != SNAP_DONE) {
        sb->snap_state = SNAP_REQUESTED;
        /* With several CPUs, 1 cycle in 130 begun right at the prompt found the shell in such a
         * sleep; after a pause none did. On one CPU none does, and a machine saved at once
         * runs its first command 20 ms sooner than one saved while its shell waits. */
        if (sb->ncpus > 1) snapshot_later(sb, 5);
        else raise_irq(sb, IRQ_SNAPSHOT);
        wake_cpu0(sb);
        return 0;
    }
    if (o->stop_at_prompt) return 1;
    if (sb->muted) {
        size_t at = sb->tail_len;
        while (at && sb->tail[at - 1] != '\n' && sb->tail[at - 1] != '\r') at--;
        sb->muted = 0;
        sb->hidden.n = 0;
        console_out(sb, (const uint8_t *)sb->tail + at, sb->tail_len - at);
    }
    if (o->cmd && !sb->input_ready) {
        sb->t_command = now_ms();
        type_command(sb, o->cmd);
        type_text(sb, "\npoweroff -f\n");
    }
    sb->input_ready = 1;
    return 0;
}

/* Console output. Returns 1 if the machine should stop. */
static int console_write(Sandbox *sb, const uint8_t *p, size_t n) {
    int stop = 0;
    const char *prompt = sb->o->prompt;
    size_t shown = 0;
    if (sb->input_ready || !*prompt) { console_out(sb, p, n); return 0; }
    for (size_t i = 0; i < n && !sb->input_ready && !stop; i++) {
        if (sb->tail_len == sizeof sb->tail - 1) memmove(sb->tail, sb->tail + 1, --sb->tail_len);
        sb->tail[sb->tail_len++] = p[i] ? (char)p[i] : ' ';
        sb->tail[sb->tail_len] = 0;
        if (sb->setup == SETUP_RUNNING && sb->tail_len >= 3 && sb->tail[sb->tail_len - 3] == '\036') {
            sb->setup = strcmp(sb->tail + sb->tail_len - 2, "ok") ? SETUP_FAILED : SETUP_OK;
            sb->tail_len = 0;
        }
        if (sb->setup == SETUP_RUNNING || !strstr(sb->tail, prompt)) continue;
        console_out(sb, p + shown, i + 1 - shown);
        shown = i + 1;
        if (!sb->prompt_seen) {
            sb->t_prompt = now_ms();
            if (sb->o->note) sb->o->note(sb, NOTE_PROMPT, 0);
        }
        sb->prompt_seen = 1;
        if (sb->snap_state == SNAP_REQUESTED) continue;
        if (sb->setup == SETUP_FAILED) return 1;
        sb->setup = SETUP_NONE;
        stop = advance(sb);
        if (!sb->input_ready && !sb->o->want_snapshot) sb->tail_len = 0; /* look for the prompt after the setup line */
    }
    console_out(sb, p + shown, n - shown);
    return stop;
}

static int wants_stdin(const Sandbox *sb) {
    return sb->o->interactive && !sb->stdin_eof && sb->input_at == sb->input.n &&
           (sb->input_ready || now_ms() > sb->t_enter + 5000.0); /* a custom initrd may have no such prompt */
}

static int stdin_ready(void) {
    struct pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN};
    return poll(&pfd, 1, 0) > 0;
}

static void console_fill(Vcpu *v) {
    Sandbox *sb = v->sb;
    if (!wants_stdin(sb) || !stdin_ready()) return;
    char data[4096];
    ssize_t n = read(STDIN_FILENO, data, sizeof data);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n > 0 && sb->o->raw_tty && memchr(data, 0x1d, (size_t)n)) leave(v, 0, "ended with Ctrl-]");
    if (n > 0) buffer_add(&sb->input, data, (size_t)n);
    else {
        sb->stdin_eof = 1;
        type_text(sb, "\npoweroff -f\n");
    }
}

static size_t iov_copy(Vcpu *v, uint32_t iovs, uint32_t count, const uint8_t *src, size_t n, int *bad) {
    size_t done = 0;
    for (uint32_t i = 0; i < count && done < n; i++) {
        uint32_t ptr = get_u32(v->jit.mem + iovs + 8ull * i), len = get_u32(v->jit.mem + iovs + 8ull * i + 4);
        if (!mem_ok(v, ptr, len)) { *bad = 1; return 0; }
        size_t k = len < n - done ? len : n - done;
        memcpy(v->jit.mem + ptr, src + done, k);
        done += k;
    }
    return done;
}

/* ---- imports ---- */
static void poll_oneoff(Vcpu *v, const uint64_t *args, uint64_t *results) {
    Sandbox *sb = v->sb;
    uint8_t *mem = v->jit.mem;
    uint32_t in = (uint32_t)args[0], out = (uint32_t)args[1], n = (uint32_t)args[2], count = (uint32_t)args[3];
    results[0] = n ? WASI_EFAULT : WASI_EINVAL;
    if (!n || !mem_ok(v, in, n * 48ull) || !mem_ok(v, out, n * 32ull) || !mem_ok(v, count, 4)) return;
    results[0] = WASI_ESUCCESS;
    int has_stdin = 0, has_clock = 0;
    uint64_t stdin_data = 0, clock_data = 0, wait = UINT64_MAX;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *s = mem + in + 48ull * i;
        if (s[8] == 1 && get_u32(s + 16) == 0) {
            has_stdin = 1;
            stdin_data = get_u64(s);
        } else if (s[8] == 0) {
            uint64_t t = get_u64(s + 24), now = get_u32(s + 16) ? guest_mono(sb) : clock_ns(CLOCK_REALTIME);
            if (get_u16(s + 40) & 1) t = t > now ? t - now : 0;
            if (!has_clock || t < wait) {
                wait = t;
                clock_data = get_u64(s);
            }
            has_clock = 1;
        }
    }
    const uint32_t *irqs = irq_word(sb);
    int input = 0;
    for (;;) {
        if (quit_flag) leave(v, 128u + (uint32_t)quit_flag, "stopped by a signal");
        if (winch_flag) { winch_flag = 0; raise_irq(sb, IRQ_CONSOLE); }
        if (has_stdin) console_fill(v);
        input = has_stdin && sb->input_at < sb->input.n;
        if (input || !wait || (irqs && __atomic_load_n(irqs, __ATOMIC_SEQ_CST)) || sb->bus.stopping) break;
        uint64_t ns = wait;
        double left = sb->deadline ? (sb->deadline - now_ms()) * 1e6 : 1e18;
        uint64_t snap_at = __atomic_load_n(&sb->snap_at, __ATOMIC_SEQ_CST);
        if (snap_at) {
            uint64_t now = clock_ns(CLOCK_MONOTONIC);
            if (snap_at <= now) {
                __atomic_store_n(&sb->snap_at, 0, __ATOMIC_SEQ_CST);
                raise_irq(sb, IRQ_SNAPSHOT);
                break;
            }
            if (snap_at - now < ns) ns = snap_at - now;
        }
        if (left <= 0) leave(v, EXIT_TIMEOUT, "timeout");
        if ((double)ns > left) ns = (uint64_t)left;
        if (ns > 3600000000000ull) ns = 3600000000000ull;
        struct timeval tv = {.tv_sec = (time_t)(ns / 1000000000ull), .tv_usec = (suseconds_t)(ns % 1000000000ull / 1000)};
        fd_set set;
        FD_ZERO(&set);
        FD_SET(sb->wake[0], &set);
        int top = sb->wake[0];
        if (has_stdin && wants_stdin(sb)) FD_SET(STDIN_FILENO, &set);
        __atomic_store_n(&sb->asleep, 1, __ATOMIC_SEQ_CST);
        int rc = 0;
        if ((!irqs || !__atomic_load_n(irqs, __ATOMIC_SEQ_CST)) && __atomic_load_n(&sb->snap_at, __ATOMIC_SEQ_CST) == snap_at)
            rc = select(top + 1, &set, NULL, NULL, &tv);
        __atomic_store_n(&sb->asleep, 0, __ATOMIC_SEQ_CST);
        if (rc > 0 && FD_ISSET(sb->wake[0], &set)) {
            char drain[64];
            (void)!read(sb->wake[0], drain, sizeof drain);
        }
        if (!rc && ns == wait) break; /* the kernel's own timeout passed */
        if (!rc && has_clock && wait != UINT64_MAX) wait = 0;
    }
    uint32_t events = 0;
    if (input || has_clock) {
        uint8_t *ev = mem + out;
        memset(ev, 0, 32);
        put_u64(ev, input ? stdin_data : clock_data);
        ev[10] = input != 0;
        if (input) put_u64(ev + 16, sb->input.n - sb->input_at);
        events = 1;
    }
    put_u32(mem + count, events);
}

static int start_cpu(Sandbox *sb, uint32_t id, uint64_t idle);

static uint32_t host_call(void *ud, uint32_t func, const uint64_t *a, uint32_t np, uint64_t *res, uint32_t nr) {
    Vcpu *v = ud;
    Sandbox *sb = v->sb;
    uint8_t *mem = v->jit.mem;
    (void)np;
    ImpKind kind = func < sb->m->h.nimports ? (ImpKind)sb->m->h.imports[func] : IMP_RET_ZERO;
    if (kind == IMP_ATOMIC) { /* the hot ones never get here: us_native_atomics() */
        uint32_t rc = us_atomic_call(&sb->bus, mem, v->jit.ctx->reserved[0], a, res);
        if (sb->bus.stopping) leave(v, 0, NULL);
        return rc;
    }
    if (sb->bus.stopping) leave(v, 0, NULL);
    if (sb->deadline && now_ms() >= sb->deadline) leave(v, EXIT_TIMEOUT, "timeout");
    if (quit_flag) leave(v, 128u + (uint32_t)quit_flag, "stopped by a signal");
    switch (kind) {
    case IMP_KW_CAPS:
        res[0] = v->sfi ? sfi_host_caps(v->sfi) : kw_host_jit_caps(v->kw);
        break;
    case IMP_KW_COMPILE:
        if (v->sfi && !sfi_host_compile(v->sfi, a[0], a[1], (uint32_t)a[2])) res[0] = 0;
        else res[0] = (uint32_t)kw_host_jit_compile(v->kw, a[0], a[1], (uint32_t)a[2], (uint32_t)a[3]);
        break;
    case IMP_KW_FREE:
        if (v->sfi) sfi_host_free(v->sfi, (uint32_t)a[0]);
        kw_host_jit_free(v->kw, (uint32_t)a[0]);
        break;
    case IMP_SWITCH_TO:
        switch_to(v, a, res);
        break;
    case IMP_STACK_DROP:
        fiber_recycle(v, map_take(v, a[0]));
        break;
    case IMP_CPU_COUNT:
        res[0] = sb->ncpus;
        break;
    case IMP_CPU_START:
        res[0] = (uint32_t)start_cpu(sb, (uint32_t)a[0], a[1]);
        break;
    case IMP_INIT_FLAG:
        res[0] = sb->m->h.g_init_flag == NO_FUNC ? 0 : (uint32_t)v->jit.vm[VM_GLOBALS + sb->m->h.g_init_flag];
        break;
    case IMP_SNAPSHOT_POINT: {
        int32_t result = (int32_t)a[0], rc = -LINUX_EINVAL;
        if (sb->snap_state != SNAP_REQUESTED) { res[0] = (uint32_t)rc; break; }
        if (!result) rc = __atomic_load_n(&sb->rx_head, __ATOMIC_SEQ_CST) ? -LINUX_EBUSY : snapshot_take(v, a[2], a[3]);
        if (!result && !rc) {
            sb->snap_state = SNAP_DONE;
            if (sb->o->note) sb->o->note(sb, NOTE_SNAPSHOT, 0);
            if (sb->o->save_path) sb->saving = !pthread_create(&sb->saver, NULL, save_thread, sb);
            if (sb->o->stop_at_snapshot) leave(v, 0, NULL);
            if (advance(sb)) leave(v, 0, NULL);
        } else if ((result || rc == -LINUX_EBUSY) && ++sb->snap_tries < 8) {
            snapshot_later(sb, 20); /* a task or a device was busy */
        } else {
            char who[64] = "";
            for (size_t i = 0; i < sizeof who - 1 && a[1] && mem_ok(v, a[1] + i, 1) && mem[a[1] + i]; i++)
                who[i] = (char)mem[a[1] + i];
            sb->snap_state = SNAP_FAILED;
            if (sb->o->note) {
                sb->o->note(sb, NOTE_SNAPSHOT, result ? result : rc);
                res[0] = (uint32_t)rc;
                break;
            }
            leave(v, EXIT_HOST, "snapshot failed: error %d%s%s", result ? result : rc, *who ? ", blocked by " : "", who);
        }
        res[0] = (uint32_t)rc;
        break;
    }
    case IMP_CONSOLE_SIZE: {
        struct winsize ws;
        res[0] = sb->o->interactive && !ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) ? (uint32_t)ws.ws_row << 16 | ws.ws_col : 0;
        break;
    }
    case IMP_NET_INIT:
        res[0] = (uint64_t)-(int64_t)LINUX_ENODEV;
        if (!sb->net || !mem_ok(v, a[0], 6)) break;
        us_net_mac(mem + (uint32_t)a[0]);
        res[0] = 0;
        break;
    case IMP_NET_SEND:
        res[0] = a[1];
        if (sb->net && a[1] <= UINT32_MAX && mem_ok(v, a[0], a[1])) us_net_send(sb->net, mem + a[0], a[1]);
        break;
    case IMP_NET_RX_LEN: res[0] = sb->net ? us_net_rx_len(sb->net) : 0; break;
    case IMP_NET_RECV:
        res[0] = 0;
        if (!sb->net) break;
        if (a[0] && (a[1] > UINT32_MAX || !mem_ok(v, a[0], a[1]))) break;
        res[0] = us_net_recv(sb->net, a[0] ? mem + a[0] : NULL, a[1]);
        break;
    case IMP_VSOCK_INIT:
        sb->vsock_cid = (uint32_t)a[0];
        sb->vsock_rx_max = (uint32_t)a[1];
        res[0] = sb->vsock_rx_max > VS_HEADER ? 0 : (uint32_t)-LINUX_ENODEV;
        break;
    case IMP_VSOCK_SEND: {
        uint32_t len = (uint32_t)a[2];
        res[0] = (uint32_t)-LINUX_EINVAL;
        if (!mem_ok(v, a[0], VS_HEADER) || (len && !mem_ok(v, a[1], len))) break;
        pthread_mutex_lock(&sb->vs_lock);
        vs_packet(sb, mem + a[0], mem + a[1], len);
        pthread_mutex_unlock(&sb->vs_lock);
        res[0] = 0;
        break;
    }
    case IMP_VSOCK_RX_LEN:
        pthread_mutex_lock(&sb->vs_lock);
        res[0] = sb->rx_head ? sb->rx_head->len : 0;
        pthread_mutex_unlock(&sb->vs_lock);
        break;
    case IMP_VSOCK_RECV: {
        uint32_t max = (uint32_t)a[1];
        res[0] = 0;
        pthread_mutex_lock(&sb->vs_lock);
        Packet *p = sb->rx_head;
        uint32_t n = !p ? 0 : p->len < max ? p->len : max;
        if (p && (!a[0] || mem_ok(v, a[0], n))) {
            if (a[0]) memcpy(mem + a[0], p->data, n);
            res[0] = p->len;
            if (!(sb->rx_head = p->next)) sb->rx_tail = NULL;
            free(p);
        }
        pthread_mutex_unlock(&sb->vs_lock);
        break;
    }
    case IMP_BLOCK_INFO:
        blk_info(v, a, res);
        break;
    case IMP_BLOCK_SUBMIT: {
        uint8_t req[32 + 128 * 16];
        res[0] = (uint32_t)-LINUX_EINVAL;
        if (!mem_ok(v, a[0], sizeof req)) break;
        memcpy(req, mem + a[0], sizeof req);
        res[0] = (uint32_t)blk_request(v, req);
        put_u32(mem + a[0] + 28, (uint32_t)res[0]);
        break;
    }
    case IMP_VIRTIO_INIT: case IMP_VIRTIO_FEATURES: case IMP_VIRTIO_SET_FEATURES: case IMP_VIRTIO_CONFIG:
    case IMP_VIRTIO_STATUS: case IMP_VIRTIO_QUEUE_MAX: case IMP_VIRTIO_QUEUE_SET: case IMP_VIRTIO_INTERRUPT:
    case IMP_VIRTIO_NOTIFY:
        virtio_call(v, kind, a, res);
        break;
    case IMP_FB_INIT: case IMP_INPUT_INIT:
        res[0] = sb->dev.screen ? 0 : (uint64_t)-(int64_t)LINUX_ENODEV;
        break;
    case IMP_FB_MODE: { /* the kernel takes at most a million pixels */
        uint32_t w = sb->dev.s.want_w, h = sb->dev.s.want_h;
        res[0] = (uint64_t)w * h > 1u << 20 ? 1280u << 16 | 800u : w << 16 | h;
        break;
    }
    case IMP_FB_ATTACH:
        fb_attach(v, a, res);
        break;
    case IMP_INPUT_READ:
        res[0] = input_read(v, a[0], a[1]);
        break;
    case IMP_INPUT_STATE:
        input_state(sb, (uint32_t)a[0]);
        break;
    case IMP_CLOCK_TIME_GET: {
        uint32_t out = (uint32_t)a[2];
        if (!mem_ok(v, out, 8)) { res[0] = WASI_EFAULT; break; }
        put_u64(mem + out, (uint32_t)a[0] ? guest_mono(sb) : clock_ns(CLOCK_REALTIME));
        res[0] = WASI_ESUCCESS;
        break;
    }
    case IMP_RANDOM_GET:
        res[0] = mem_ok(v, (uint32_t)a[0], (uint32_t)a[1]) && !host_random(mem + (uint32_t)a[0], (uint32_t)a[1])
                     ? WASI_ESUCCESS : WASI_EFAULT;
        break;
    case IMP_PROC_EXIT:
        leave(v, (uint32_t)a[0], NULL);
    case IMP_FD_WRITE: {
        uint32_t fd = (uint32_t)a[0], iovs = (uint32_t)a[1], n = (uint32_t)a[2], out = (uint32_t)a[3], total = 0;
        if (fd != 1 && fd != 2) { res[0] = WASI_EBADF; break; }
        res[0] = WASI_EFAULT;
        if (!mem_ok(v, iovs, n * 8ull) || !mem_ok(v, out, 4)) break;
        int stop = 0;
        for (uint32_t i = 0; i < n && !stop; i++) {
            uint32_t ptr = get_u32(mem + iovs + 8ull * i), len = get_u32(mem + iovs + 8ull * i + 4);
            if (!mem_ok(v, ptr, len)) return 0;
            pthread_mutex_lock(&sb->console_lock);
            if (fd == 1) stop = console_write(sb, mem + ptr, len);
            else if (!sb->o->quiet) write_all(STDERR_FILENO, mem + ptr, len);
            pthread_mutex_unlock(&sb->console_lock);
            total += len;
        }
        if (stop && sb->setup == SETUP_FAILED) {
            write_all(STDERR_FILENO, sb->hidden.p, sb->hidden.n);
            leave(v, EXIT_HOST, "cannot mount %s", sb->o->mounts[sb->setup_next - 1].guest);
        }
        if (stop) leave(v, 0, NULL);
        put_u32(mem + out, total);
        res[0] = WASI_ESUCCESS;
        break;
    }
    case IMP_FD_READ: {
        uint32_t fd = (uint32_t)a[0], iovs = (uint32_t)a[1], n = (uint32_t)a[2], out = (uint32_t)a[3];
        int bad = 0;
        size_t k;
        res[0] = WASI_EFAULT;
        if (!mem_ok(v, iovs, n * 8ull) || !mem_ok(v, out, 4)) break;
        if (fd == 4 && sb->initrd_open) {
            k = iov_copy(v, iovs, n, sb->o->initrd + sb->initrd_pos, sb->o->initrd_len - sb->initrd_pos, &bad);
            sb->initrd_pos += k;
        } else if (fd == 0) {
            if (!sb->t_ready && sb->prompt_seen) sb->t_ready = now_ms();
            console_fill(v);
            if (sb->input_at == sb->input.n) { res[0] = WASI_EAGAIN; break; }
            k = iov_copy(v, iovs, n, sb->input.p + sb->input_at, sb->input.n - sb->input_at, &bad);
            sb->input_at += k;
            if (sb->input_at == sb->input.n) sb->input_at = sb->input.n = 0;
        } else {
            res[0] = WASI_EBADF;
            break;
        }
        if (bad) break;
        put_u32(mem + out, (uint32_t)k);
        res[0] = WASI_ESUCCESS;
        break;
    }
    case IMP_POLL_ONE_OFF:
        poll_oneoff(v, a, res);
        break;
    case IMP_ARGS_SIZES_GET: {
        uint32_t count = (uint32_t)a[0], size = (uint32_t)a[1];
        if (!mem_ok(v, count, 4) || !mem_ok(v, size, 4)) { res[0] = WASI_EFAULT; break; }
        put_u32(mem + count, 2);
        put_u32(mem + size, (uint32_t)(sizeof "vmlinux" + strlen(sb->o->cmdline) + 1));
        res[0] = WASI_ESUCCESS;
        break;
    }
    case IMP_ARGS_GET: {
        uint32_t argv = (uint32_t)a[0], buf = (uint32_t)a[1];
        size_t n = strlen(sb->o->cmdline) + 1;
        if (!mem_ok(v, argv, 8) || !mem_ok(v, buf, sizeof "vmlinux" + n)) { res[0] = WASI_EFAULT; break; }
        put_u32(mem + argv, buf);
        put_u32(mem + argv + 4, buf + (uint32_t)sizeof "vmlinux");
        memcpy(mem + buf, "vmlinux", sizeof "vmlinux");
        memcpy(mem + buf + sizeof "vmlinux", sb->o->cmdline, n);
        res[0] = WASI_ESUCCESS;
        break;
    }
    case IMP_FD_PRESTAT_GET: {
        uint32_t out = (uint32_t)a[1];
        if ((uint32_t)a[0] != 3) { res[0] = WASI_EBADF; break; }
        if (!mem_ok(v, out, 8)) { res[0] = WASI_EFAULT; break; }
        put_u64(mem + out, 1ull << 32); /* a directory whose name has one byte */
        res[0] = WASI_ESUCCESS;
        break;
    }
    case IMP_FD_PRESTAT_DIR_NAME:
        if ((uint32_t)a[0] != 3) { res[0] = WASI_EBADF; break; }
        if (!(uint32_t)a[2] || !mem_ok(v, (uint32_t)a[1], 1)) { res[0] = WASI_EFAULT; break; }
        mem[(uint32_t)a[1]] = '/';
        res[0] = WASI_ESUCCESS;
        break;
    case IMP_PATH_OPEN: {
        uint32_t path = (uint32_t)a[2], len = (uint32_t)a[3], out = (uint32_t)a[8];
        if ((uint32_t)a[0] != 3) { res[0] = WASI_EBADF; break; }
        if (!mem_ok(v, path, len) || !mem_ok(v, out, 4)) { res[0] = WASI_EFAULT; break; }
        res[0] = WASI_ENOENT;
        if (!sb->o->initrd || len != 6 || memcmp(mem + path, "initrd", 6)) break;
        sb->initrd_open = 1;
        sb->initrd_pos = 0;
        put_u32(mem + out, 4);
        res[0] = WASI_ESUCCESS;
        break;
    }
    case IMP_FD_FILESTAT_GET: {
        uint32_t out = (uint32_t)a[1];
        if ((uint32_t)a[0] != 4 || !sb->initrd_open) { res[0] = WASI_EBADF; break; }
        if (!mem_ok(v, out, 64)) { res[0] = WASI_EFAULT; break; }
        memset(mem + out, 0, 64);
        mem[out + 16ull] = 4; /* a regular file */
        put_u64(mem + out + 24ull, 1);
        put_u64(mem + out + 32ull, sb->o->initrd_len);
        res[0] = WASI_ESUCCESS;
        break;
    }
    case IMP_FD_CLOSE:
        res[0] = (uint32_t)a[0] == 4 && sb->initrd_open ? WASI_ESUCCESS : WASI_EBADF;
        if ((uint32_t)a[0] == 4) sb->initrd_open = 0;
        break;
    case IMP_RET_ENODEV_I32:
        res[0] = (uint32_t)-LINUX_ENODEV;
        break;
    case IMP_RET_ENODEV_I64:
        res[0] = (uint64_t)-(int64_t)LINUX_ENODEV;
        break;
    default: /* IMP_SCHED_YIELD succeeds; absent devices report nothing */
        if (nr) res[0] = 0;
    }
    return 0;
}

/* ---- machine setup ---- */
static int map_code(const Module *m, Vcpu *v) {
    const size_t n = m->h.text_bytes;
#if CW_UNK_KWEMU_JIT
    /* One branch range: the shared kernel code, then this vCPU's own executable arena. */
    uint8_t *p = mmap(NULL, CODE_MAP_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (p == MAP_FAILED) return -1;
    v->code = p;
    if (m->text_exec && mmap(p, n, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, m->text_fd, 0) != MAP_FAILED) return 0;
    pthread_jit_write_protect_np(0);
    memcpy(p, m->text, n);
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(p, n);
#else
    if (m->text_exec) {
        uint8_t *p = mmap(NULL, n, PROT_READ | PROT_EXEC, MAP_PRIVATE, m->text_fd, 0);
        if (p != MAP_FAILED) { v->code = p; return 0; }
    }
    uint8_t *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return -1;
    v->code = p;
    memcpy(p, m->text, n);
    if (mprotect(p, n, PROT_READ | PROT_EXEC)) return -1;
    __builtin___clear_cache((char *)p, (char *)p + n);
#endif
    return 0;
}

static size_t code_map_bytes(const Module *m) {
#if CW_UNK_KWEMU_JIT
    (void)m;
    return CODE_MAP_BYTES;
#else
    return m->h.text_bytes;
#endif
}

static int map_fixed(void *at, size_t n, int fd, uint64_t off) {
    return mmap(at, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, (off_t)off) == MAP_FAILED ? -1 : 0;
}

static int map_ram(Sandbox *sb, CwJit *j, const Snapshot *snap) {
    const CacheHeader *h = &sb->m->h;
    size_t n = (size_t)sb->pages * WASM_PAGE;
    if (!snap) {
        if (map_fixed(j->mem, h->ram_bytes, sb->m->fd, h->ram_off)) return -1;
        j->ctx->reserved[0] = h->ram_bytes;
        j->vm[VM_MEM_PAGES] = h->init_pages;
        return cw_jit_set_mem_pages(j, sb->pages);
    }
    if (snap->fd >= 0) {
        if (map_fixed(j->mem, n, snap->fd, snap->h.ram_off)) return -1;
    } else {
#if CW_UNK_KWEMU_JIT
        mach_vm_address_t addr = (mach_vm_address_t)j->mem;
        vm_prot_t cur, max;
        /* Not atomic: while it replaces the range, another thread's mmap could land there. So
         * machines that share a snapshot in memory are created by one thread (run_all). */
        if (mach_vm_remap(mach_task_self(), &addr, n, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                          (mach_vm_address_t)snap->base, TRUE, &cur, &max, VM_INHERIT_NONE) != KERN_SUCCESS)
            return -1;
#else
        return -1;
#endif
    }
    j->ctx->reserved[0] = n;
    j->vm[VM_MEM_PAGES] = sb->pages;
    return cw_jit_set_mem_pages(j, sb->pages);
}

static int vcpu_create(Sandbox *sb, uint32_t id, const Snapshot *snap, uint32_t entry) {
    const Module *m = sb->m;
    const CacheHeader *h = &m->h;
    Vcpu *v = &sb->cpu[id];
    CwJit *j = &v->jit;
    const size_t head = ALIGN_FILE;
    v->sb = sb;
    v->id = id;
    if (cw_jit_init(j, VM_WORDS, id ? 0 : (uint64_t)sb->pages * WASM_PAGE)) return -1;
    /* Everything after the first pages of the block is a copy-on-write view of the file. */
    if (read_at(m->fd, (uint8_t *)j->block + CW_JIT_CTX_WORDS * 8, head - CW_JIT_CTX_WORDS * 8,
                (off_t)h->vm_off + CW_JIT_CTX_WORDS * 8) ||
        (h->vm_bytes > head && map_fixed((uint8_t *)j->block + head, h->vm_bytes - head, m->fd, h->vm_off + head)))
        return -1;
    if (id) { /* share CPU 0's memory */
        CwJit *first = &sb->cpu[0].jit;
        munmap(j->mem, (8ull << 30) + WASM_PAGE); /* its own, unused reservation */
        j->mem = j->ctx->mem = first->mem;
        j->mem_len = j->ctx->mem_len = first->mem_len;
        j->ctx->reserved[0] = first->ctx->reserved[0];
        j->vm[VM_MEM_PAGES] = sb->pages;
        if (cw_jit_set_mem_pages(j, sb->pages)) return -1;
    } else if (map_ram(sb, j, snap))
        return -1;
    size_t image_bytes = align_up(sizeof(CwJitImage), ALIGN_FILE);
    void *image = mmap(NULL, image_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE, m->fd, (off_t)h->image_off);
    if (image == MAP_FAILED) return -1;
    v->image = image;
    if (map_code(m, v)) return -1;
    v->image->code = (void *)v->code;
    v->image->code_bytes = code_map_bytes(m);
    j->image = v->image;
    cw_jit_set_host_fn(j, host_call, v);
#if CW_UNK_KWEMU_JIT
    v->image->meta[CW_META_WORDS] = CODE_MAP_BYTES / 4; /* guard faults in kwemu's code are traps too */
    if (!(v->slots = malloc(KW_MAX_THUNKS * sizeof *v->slots))) return -1;
    for (uint32_t k = 0; k < h->nthunks; k++)
        v->slots[k] = (uint64_t)(uintptr_t)(v->code + 4ull * v->image->meta[CW_META_ENTRY(m->thunks[k])]);
    j->ctx->reserved[KW_CTX_SLOTS_WORD] = (uint64_t)(uintptr_t)v->slots;
    KwSlots table = {h->nthunks, (const uint16_t *)(const void *)(m->thunks + KW_MAX_THUNKS), v->slots};
    const char *mode = sb->o->exec_mode ? sb->o->exec_mode : getenv("CW_EXEC_MODE");
    const uint32_t sfi_bytes = mode && !strcmp(mode, "arm64-sfi") ? SFI_CODE_BYTES : 0;
    v->kw = kw_jit_create(j, sb->o->no_kwemu_jit, table, (uint32_t)(h->text_bytes / 4),
                          (uint32_t)((CODE_MAP_BYTES - sfi_bytes - h->text_bytes) / 4));
    if (!v->kw) return -1;
    if (sfi_bytes && !(v->sfi = sfi_create(j, table, (uint8_t *)v->code + CODE_MAP_BYTES - sfi_bytes))) return -1;
#endif
    if (entry == NO_FUNC || cw_jit_prepare(j, entry, &v->fn_entry) || cw_jit_prepare(j, h->f_fork, &v->fn_fork)) return -1;
    return 0;
}

static void vcpu_destroy(Vcpu *v, int report) {
    if (!v->sb) return;
    sfi_destroy(v->sfi, report);
    kw_jit_destroy(v->kw, report);
    free(v->slots);
    if (v->cur) fiber_free(v->cur);
    if (v->dead) fiber_free(v->dead);
    for (Fiber *f; (f = v->pool);) { v->pool = f->next; fiber_free(f); }
    for (uint32_t i = 0; i < FIBER_MAP_CAP; i++)
        if (v->map[i].fiber) fiber_free(v->map[i].fiber);
    if (v->code) munmap(v->code, code_map_bytes(v->sb->m));
    if (v->image) munmap(v->image, align_up(sizeof(CwJitImage), ALIGN_FILE));
    v->jit.image = NULL;
    if (v->id) v->jit.mem = NULL;
    if (v->jit.block) cw_jit_free(&v->jit);
}

static void vcpu_run(Vcpu *v) {
    Fiber *f = fiber_alloc(v);
    if (!f) {
        snprintf(v->sb->why, sizeof v->sb->why, "out of memory for task stacks");
        v->sb->exit_code = EXIT_HOST;
        return;
    }
    fiber_init_stack(f, fiber_main, v);
    v->cur = f;
    cw_fiber_switch(&v->main_sp, f->sp);
}

static void *cpu_thread(void *arg) {
    us_thread_setup("vcpu");
    vcpu_run(arg);
    return NULL;
}

static int start_cpu(Sandbox *sb, uint32_t id, uint64_t idle) {
    if (!id || id >= sb->ncpus || sb->cpu[id].started) return -LINUX_EINVAL;
    Vcpu *v = &sb->cpu[id];
    if (vcpu_create(sb, id, NULL, sb->restored ? sb->m->h.f_cpu_resume : sb->m->h.f_cpu_entry)) return -LINUX_EAGAIN;
    v->entry_arg = idle;
    if (pthread_create(&v->thread, NULL, cpu_thread, v)) return -LINUX_EAGAIN;
    v->started = 1;
    return 0;
}

static int sandbox_create(Sandbox *sb, const Module *m, const RunOptions *o, uint32_t index, const Snapshot *snap) {
    memset(sb, 0, sizeof *sb);
    sb->t_create = now_ms();
    sb->m = m;
    sb->o = o;
    sb->index = index;
    sb->snap.fd = sb->wake[0] = sb->wake[1] = -1;
    sb->pages = snap ? snap->h.pages : o->mem_mib * 16u;
    pthread_mutex_init(&sb->console_lock, NULL);
    pthread_mutex_init(&sb->vs_lock, NULL);
    sb->ncpus = snap ? snap->h.cpus : o->cpus;
    sb->cpu = calloc(sb->ncpus, sizeof *sb->cpu);
    if (!sb->cpu || pipe(sb->wake) || sb->wake[0] >= FD_SETSIZE) return -1;
    for (int i = 0; i < 2; i++) {
        fcntl(sb->wake[i], F_SETFL, O_NONBLOCK);
        fcntl(sb->wake[i], F_SETFD, FD_CLOEXEC);
    }
    if (snap) {
        sb->mono_offset = (int64_t)(snap->h.mono_ns - clock_ns(CLOCK_MONOTONIC));
        sb->restored = 1;
        sb->vsock_cid = snap->h.vsock_cid;
        sb->vsock_rx_max = snap->h.vsock_rx_max;
        sb->tail_len = strlen(strcpy(sb->tail, snap->h.prompt));
        sb->prompt_seen = 1;
    }
    if (vcpu_create(sb, 0, snap, snap ? m->h.f_resume : m->h.f_start) || !irq_word(sb)) return -1;
    if (o->timeout_ms > 0) sb->deadline = now_ms() + o->timeout_ms;
    sb->bus = (UsBus){.cpu0_word = irq_word(sb), .wake_cpu0 = wake_cpu0, .arg = sb};
    if (snap) *irq_word(sb) = 0;
    if (devices_create(sb, snap)) return -1;
    if (o->net && !(sb->net = us_net_create(o->net > 1, net_ready, sb))) return -1;
    if (snap) {
        if (o->interactive && !o->nmounts) console_out(sb, (const uint8_t *)sb->tail, sb->tail_len);
        advance(sb);
        if (!sb->input_ready) sb->tail_len = 0;
    }
    return 0;
}

static void sandbox_run(Sandbox *sb) {
    sb->t_enter = now_ms();
    sb->cpu[0].thread = pthread_self();
    vcpu_run(&sb->cpu[0]);
    sb->t_end = now_ms();
    for (uint32_t i = 1; i < sb->ncpus; i++)
        if (sb->cpu[i].started) pthread_join(sb->cpu[i].thread, NULL);
    if (sb->saving) pthread_join(sb->saver, NULL);
    if (sb->line.n) console_out(sb, (const uint8_t *)"\n", 1);
}

static void sandbox_destroy(Sandbox *sb, int report) {
    us_net_destroy(sb->net, &sb->net_stats); /* first: its thread raises interrupts */
    sb->net = NULL;
    devices_destroy(sb);
    vsock_close(sb);
    for (uint32_t i = sb->cpu ? sb->ncpus : 0; i-- > 0;) vcpu_destroy(&sb->cpu[i], report && !i);
    free(sb->cpu);
    for (int i = 0; i < 2; i++)
        if (sb->wake[i] >= 0) close(sb->wake[i]);
    buffer_free(&sb->line);
    buffer_free(&sb->input);
    buffer_free(&sb->hidden);
}

/* ---- profiler (--profile): where the vCPUs' time goes ---- */
#if CW_UNK_KWEMU_JIT
#define PROFILE_US 1000u /* between two samples of one vCPU */

typedef struct {
    Sandbox *sb;
    pthread_t thread;
    int stop;
    uint64_t total, guest, host, idle, *funcs; /* samples, by kernel function */
} Profiler;

static void *profile_thread(void *arg) {
    Profiler *p = arg;
    const Module *m = p->sb->m;
    us_thread_setup("profiler");
    while (!__atomic_load_n(&p->stop, __ATOMIC_ACQUIRE)) {
        for (uint32_t i = 0; i < p->sb->ncpus; i++) {
            Vcpu *v = &p->sb->cpu[i];
            if (i && !__atomic_load_n(&v->started, __ATOMIC_ACQUIRE)) continue;
            mach_port_t port = pthread_mach_thread_np(v->thread);
            arm_thread_state64_t st;
            mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
            struct thread_basic_info info;
            mach_msg_type_number_t k = THREAD_BASIC_INFO_COUNT;
            if (thread_info(port, THREAD_BASIC_INFO, (thread_info_t)&info, &k) || info.run_state != TH_STATE_RUNNING) {
                p->idle++;
                continue;
            }
            if (thread_suspend(port)) continue;
            int bad = thread_get_state(port, ARM_THREAD_STATE64, (thread_state_t)&st, &n);
            thread_resume(port);
            if (bad) continue;
            uint64_t at = arm_thread_state64_get_pc(st) - (uint64_t)(uintptr_t)v->code;
            p->total++;
            if (at >= CODE_MAP_BYTES) { p->host++; continue; }
            if (at >= m->h.text_bytes) {
                p->guest++;
                continue;
            }
            /* The nearest entry below: they are in no order, and imports have none. */
            const uint32_t *meta = v->image->meta;
            uint32_t best = 0, from = 0, w = (uint32_t)(at / 4);
            for (uint32_t f = m->h.nimports; f < m->h.nfuncs; f++)
                if (meta[CW_META_ENTRY(f)] <= w && meta[CW_META_ENTRY(f)] > from) { best = f; from = meta[CW_META_ENTRY(f)]; }
            p->funcs[best]++;
        }
        usleep(PROFILE_US);
    }
    return NULL;
}

/* Function names of a module, from its custom section "name". */
static const uint8_t *find_name(const uint8_t *wasm, size_t len, uint32_t func, uint32_t *n) {
    const uint8_t *p = wasm + 8, *end = wasm + len;
    while (p < end) {
        uint32_t id = *p++, size, count, index;
        const char *name;
        if (!leb32(&p, end, &size) || size > (size_t)(end - p)) return NULL;
        const uint8_t *next = p + size;
        if (!id && leb_name(&p, next, &name, n) && *n == 4 && !memcmp(name, "name", 4))
            while (p < next) {
                uint32_t sub = *p++;
                if (!leb32(&p, next, &size) || size > (size_t)(next - p)) return NULL;
                const uint8_t *sub_end = p + size;
                if (sub == 1 && leb32(&p, sub_end, &count))
                    while (count-- && leb32(&p, sub_end, &index) && leb_name(&p, sub_end, &name, n))
                        if (index == func) return (const uint8_t *)name;
                p = sub_end;
            }
        p = next;
    }
    return NULL;
}

static void profile_report(Profiler *p) {
    const Module *m = p->sb->m;
    UsAtomics atomics = {.import = NO_FUNC};
    uint8_t *own = NULL;
    size_t len = m->wasm_len;
    char why[160];
    if (m->h.smp && us_smp_kernel(m->wasm, m->wasm_len, &own, &len, sha256, why, sizeof why)) own = NULL;
    const uint8_t *wasm = own ? own : m->wasm;
    if (m->h.smp) { /* the rewriting adds one import, which moves the functions behind it */
        uint8_t *copy = malloc(len);
        size_t n = len;
        if (copy) memcpy(copy, wasm, len);
        if (!copy || us_lower_atomics(&copy, &n, &atomics, why, sizeof why)) atomics.import = NO_FUNC;
        free(copy);
    }
    double all = p->total ? (double)p->total : 1;
    fprintf(stderr, "\n=== profile: %llu running samples, %llu idle ===\n"
            "  %6.2f%%  compiled guest code (kwemu JIT)\n  %6.2f%%  host (imports, system)\n", (unsigned long long)p->total,
            (unsigned long long)p->idle, 100 * (double)p->guest / all, 100 * (double)p->host / all);
    for (int k = 0; k < 40; k++) {
        uint32_t best = 0;
        for (uint32_t f = 1; f < m->h.nfuncs; f++) if (p->funcs[f] > p->funcs[best]) best = f;
        if (!p->funcs[best]) break;
        uint32_t n = 0, f = best > atomics.import ? best - 1 : best;
        const uint8_t *name = find_name(wasm, len, f, &n);
        fprintf(stderr, "  %6.2f%%  %.*s [%u]\n", 100 * (double)p->funcs[best] / all, name ? (int)n : 7, name ? (const char *)name : "unnamed", f);
        p->funcs[best] = 0;
    }
    free(own);
}
#endif

/* ---- terminal ---- */
static struct termios saved_tty;
static volatile sig_atomic_t tty_is_raw;

static void tty_restore(void) {
    if (tty_is_raw) tcsetattr(STDIN_FILENO, TCSADRAIN, &saved_tty);
    tty_is_raw = 0;
}

static void on_signal(int sig) {
    if (sig == SIGWINCH) { winch_flag = 1; return; }
    if (quit_flag) { /* the guest did not give way to the first one */
        tty_restore();
        _exit(128 + sig);
    }
    quit_flag = sig;
}

/* Pass every key to the guest, Ctrl-C included. The terminal is put back on every way out. */
static void tty_raw(void) {
    if (tcgetattr(STDIN_FILENO, &saved_tty)) return;
    struct sigaction sa = {.sa_handler = on_signal};
    sigemptyset(&sa.sa_mask);
    static const int sigs[] = {SIGWINCH, SIGTERM, SIGHUP, SIGINT, SIGQUIT, SIGPIPE};
    for (size_t i = 0; i < sizeof sigs / sizeof *sigs; i++) sigaction(sigs[i], &sa, NULL);
    atexit(tty_restore);
    struct termios raw = saved_tty;
    cfmakeraw(&raw);
    tty_is_raw = 1;
    tcsetattr(STDIN_FILENO, TCSADRAIN, &raw);
}

/* ---- command line ---- */
static double peak_rss_mib(void) {
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
#if defined(__APPLE__)
    return (double)ru.ru_maxrss / 1048576.0;
#else
    return (double)ru.ru_maxrss / 1024.0;
#endif
}

/* Memory that is this process's alone: what one more sandbox costs. */
static double footprint_mib(void) {
#if defined(__APPLE__)
    task_vm_info_data_t info;
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &n) != KERN_SUCCESS) return 0;
    return (double)info.phys_footprint / 1048576.0;
#else
    FILE *f = fopen("/proc/self/smaps_rollup", "r");
    char line[256];
    double kib = 0, v;
    while (f && fgets(line, sizeof line, f))
        if (sscanf(line, "Private_Dirty: %lf", &v) == 1 || sscanf(line, "Private_Clean: %lf", &v) == 1) kib += v;
    if (f) fclose(f);
    return kib / 1024.0;
#endif
}

static void print_module(const Module *m) {
    const CacheHeader *h = &m->h;
    if (m->warm)
        fprintf(stderr, "  code cache:     warm, mapped in %.2f ms (the cold start took %.0f ms)\n", m->open_ms,
                h->load_ms + h->compile_ms);
    else
        fprintf(stderr, "  code cache:     cold (hash %.2f ms, store %.2f ms)\n"
                "  load+validate:  %.2f ms (bytecode insns: %u)\n"
                "  " CW_UNK_ARCH " JIT:%*s%.2f ms\n", m->hash_ms, m->store_ms, m->load_ms, h->insns,
                (int)(12 - sizeof CW_UNK_ARCH), "", m->compile_ms);
    fprintf(stderr, "  native code:    %u/%u defined = %.2f%%, %.2f MiB\n", h->defined_native, h->defined,
            h->defined ? 100.0 * h->defined_native / h->defined : 0.0, (double)h->text_code / 1048576.0);
}

static int parse_mount(const char *spec, Mount *m, uint32_t index) {
    char *s = strdup(spec);
    if (!s) return -1;
    size_t n = strlen(s);
    m->read_only = 0;
    if (n > 3 && (!strcmp(s + n - 3, ":ro") || !strcmp(s + n - 3, ":rw"))) {
        m->read_only = s[n - 1] == 'o';
        s[n - 3] = 0;
    }
    char *colon = strrchr(s, ':');
    const char *why = NULL;
    if (!colon || colon == s || colon[1] != '/' || !colon[2]) why = "expected HOST_DIR:/GUEST/PATH[:ro|:rw]";
    else {
        *colon = 0;
        m->host = s;
        m->guest = colon + 1;
        for (const char *p = m->guest; *p; p++)
            if ((unsigned char)*p < 32 || *p == 127 || *p == '\'') why = "the guest path has a quote or a control character";
        if (strstr(m->guest, "/../") || (strlen(m->guest) > 2 && !strcmp(m->guest + strlen(m->guest) - 3, "/..")))
            why = "the guest path has a .. component";
        if (strlen(m->guest) > 512) why = "the guest path is too long";
    }
    if (!why && (m->root_fd = open(m->host, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) why = strerror(errno);
    if (why) {
        log_err("--mount %s: %s", spec, why);
        free(s);
        return -1;
    }
    snprintf(m->name, sizeof m->name, "m%u", index);
    return 0;
}

static void usage(FILE *f, const char *self) {
    fprintf(f,
"Usage: %s UNKERNEL_WASM [options]\n"
"\n"
"  --shell                 interactive shell (the default without --cmd); Ctrl-] ends it\n"
"  --cmd COMMAND           run COMMAND at the shell prompt, then power off\n"
"  --mount HOST:GUEST[:ro] share a host directory with the guest (repeatable; rw by default)\n"
"  --disk FILE[:rw|:cow]   attach a disk image, read-only by default (/dev/wda, then wdb, ...;\n"
"                          with :cow the machine writes to a copy that ends with it;\n"
"                          an erofs or ext4 image labelled kwroot becomes the root)\n"
"  --net[=host]            an eth0 that connects out through this host (TCP, UDP, DNS; nobody can\n"
"                          connect in); with =host, 10.0.2.2 is this host's own 127.0.0.1\n"
"  --display WxH           a screen of this size: /dev/dri/card0, /dev/fb0, keyboard, mouse\n"
"  --virgl FILE            the GPU draws 3D with this virgl.wasm, on ANGLE and Metal (macOS)\n"
"  --import-kwsnap FILE    turn an unpacked .kwsnap (- for stdin) into --snapshot FILE, and end\n"
"  --exec COMMAND          run COMMAND in an Android guest, without its console; the machine\n"
"                          ends after the last one (repeatable)\n"
"  --screenshot FILE       write the screen's last picture as PNG when the machine ends\n"
"  --mem MIB               guest memory (default 256)\n"
"  --cpus N                virtual CPUs (default 1; more boots the bundle's SMP kernel)\n"
"  --snapshot FILE         save the booted machine at its prompt; ends there unless\n"
"                          --cmd or --shell says how to go on\n"
"  --restore FILE          start from a snapshot instead of booting\n"
"  --fork N                run N isolated copies of the machine in parallel; each {} in\n"
"                          --cmd becomes the copy's number (from 0)\n"
"  --bench                 measure cold and warm starts, snapshots and parallel sandboxes\n"
"  --cache-dir DIR         compiled code cache (default ~/.cache/clever-wasm/unkernel)\n"
"  --no-cache              compile from scratch and keep nothing\n"
"  --timeout SECONDS       stop the machine after this long (exit status 124)\n"
"  --profile               report which kernel functions and guest code took the time\n"
"  --cmdline STR  --append STR  --initrd FILE  --prompt STR  --no-kwemu-jit  --quiet\n"
        "  --exec-mode wasm|arm64-sfi  how guest programs run: through Wasm (default) or, on Apple\n"
        "                        Silicon, natively in a software sandbox (docs/ARM64_DIRECT_SFI.md)\n"
"\n"
"Exit status: the guest's (0 after poweroff), 124 timeout, 255 host error.\n", self);
}

typedef struct {
    Sandbox sb;
    int created;
    double create, ready, total;
} Forked;

static void run_one(void *arg, uint32_t i) {
    Forked *f = (Forked *)arg + i;
    if (!f->created) return;
    sandbox_run(&f->sb);
    f->ready = f->sb.t_ready ? f->sb.t_ready - f->sb.t_enter : 0;
    f->total = f->sb.t_end - f->sb.t_enter;
    sandbox_destroy(&f->sb, 0);
}

/* N copies of a snapshot, each on its own thread. */
static Forked *run_all(const Module *m, const RunOptions *o, const Snapshot *snap, uint32_t n, double *wall, double (*sample)(void),
                       double *peak) {
    Forked *all = calloc(n, sizeof *all);
    double t = now_ms();
    for (uint32_t i = 0; all && i < n; i++) {
        Forked *f = &all[i];
        f->created = !sandbox_create(&f->sb, m, o, i, snap);
        if (!f->created) {
            f->sb.exit_code = EXIT_HOST;
            snprintf(f->sb.why, sizeof f->sb.why, "cannot create the sandbox: %s", strerror(errno));
            sandbox_destroy(&f->sb, 0);
        }
        f->create = now_ms() - f->sb.t_create;
    }
    if (!all || us_parallel_peak(n, run_one, all, sample, peak)) {
        log_err("cannot start %u sandboxes", n);
        free(all);
        return NULL;
    }
    *wall = now_ms() - t;
    return all;
}

/* Boot to the prompt and keep the machine in memory. */
static int boot_snapshot(const Module *m, const RunOptions *base, Snapshot *snap, double *boot_ms) {
    RunOptions o = *base;
    Sandbox sb;
    o.cmd = NULL;
    o.interactive = o.label = 0;
    o.quiet = 1;
    o.nmounts = 0;
    o.want_snapshot = o.stop_at_snapshot = 1;
    int rc = sandbox_create(&sb, m, &o, 0, NULL);
    if (!rc) {
        sandbox_run(&sb);
        rc = sb.snap_state == SNAP_DONE ? 0 : -1;
        *snap = sb.snap;
        if (boot_ms) *boot_ms = sb.t_prompt - sb.t_create;
    }
    if (rc) log_err("the machine did not reach its prompt: %s", sb.why[0] ? sb.why : "it ended");
    sandbox_destroy(&sb, 0);
    return rc;
}

static int run_fork(const Module *m, const RunOptions *o, const Snapshot *snap, uint32_t n, int report) {
    double wall = 0;
    Forked *all = run_all(m, o, snap, n, &wall, NULL, NULL);
    uint32_t code = 0;
    if (!all) return (int)EXIT_HOST;
    for (uint32_t i = 0; i < n; i++) {
        if (all[i].sb.exit_code > code) code = all[i].sb.exit_code;
        if (all[i].sb.why[0]) log_err("sandbox %u: %s", i, all[i].sb.why);
    }
    if (report) {
        fprintf(stderr, "\n=== clever-unkernel: %u parallel sandboxes ===\n", n);
        print_module(m);
        for (uint32_t i = 0; i < n; i++)
            fprintf(stderr, "  sandbox %-3u     created in %.3f ms, its shell read the command after %.2f ms, done after %.2f ms, exit %u\n",
                    i, all[i].create, all[i].ready, all[i].total, all[i].sb.exit_code);
        fprintf(stderr, "  all done:       %.2f ms (%.1f sandboxes/s)\n  peak RSS:       %.2f MiB\n", wall, n * 1e3 / wall,
                peak_rss_mib());
    }
    free(all);
    return (int)code;
}

static void module_close(Module *m) {
    munmap((void *)(uintptr_t)m->wasm, m->wasm_len);
    if (m->text) munmap((void *)(uintptr_t)m->text, m->h.text_bytes);
    if (m->thunks) munmap((void *)(uintptr_t)m->thunks, align_up(THUNKS_BYTES, ALIGN_FILE));
    close(m->fd);
    close(m->text_fd);
}

static int by_value(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void bench_row(const char *what, double *v, int n) {
    qsort(v, (size_t)n, sizeof *v, by_value);
    printf("  %-44s %9.3f %9.3f %9.3f   n=%d\n", what, v[0], v[n / 2], v[n - 1], n);
    fflush(stdout);
}

static void plain_loop(void *arg, uint32_t seed) {
    uint64_t x = seed + 1;
    (void)arg;
    for (uint32_t i = 0; i < 300000000; i++) {
        x = x * 6364136223846793005ull + i;
        if (x & 64) x ^= x >> 7;
    }
    *(volatile uint64_t *)&x = x;
}

#define BENCH_RUNS 20
static int bench(const char *path, const RunOptions *base, int smp) {
    char dir[] = "/tmp/clever-unkernel-bench.XXXXXX";
    double v[7][BENCH_RUNS];
    Module m;
    int rc = -1;
    uint32_t perf = 0, cores = us_cores(&perf);
    if (!mkdtemp(dir)) return -1;
    printf("clever-unkernel benchmark: %u cores (%u performance), %u MiB guests, %u vCPU\n", cores, perf, base->mem_mib, base->cpus);
    printf("\n  %-44s %9s %9s %9s\n", "milliseconds", "min", "median", "max");
    double t = now_ms();
    if (module_open(&m, path, smp, dir, 0)) goto out;
    v[0][0] = now_ms() - t;
    v[1][0] = m.compile_ms;
    bench_row("cold start: load, compile, store", v[0], 1);
    bench_row("  of which compiling", v[1], 1);
    for (int i = 0; i < BENCH_RUNS; i++) {
        Sandbox sb;
        RunOptions o = *base;
        o.quiet = o.stop_at_prompt = 1;
        o.cmd = NULL;
        o.interactive = 0;
        module_close(&m);
        t = now_ms();
        if (module_open(&m, path, smp, dir, 0)) goto out;
        if (sandbox_create(&sb, &m, &o, 0, NULL)) { sandbox_destroy(&sb, 0); goto out; }
        v[0][i] = now_ms() - t;
        sandbox_run(&sb);
        v[1][i] = sb.t_prompt - t;
        sandbox_destroy(&sb, 0);
        if (!sb.prompt_seen || !m.warm) { log_err("no warm boot: %s", sb.why); goto out; }
    }
    bench_row("warm start: until the kernel's first instruction", v[0], BENCH_RUNS);
    bench_row("warm start: until the shell prompt", v[1], BENCH_RUNS);

    Snapshot snap = {.fd = -1}, file = {.fd = -1};
    char snap_path[64];
    snprintf(snap_path, sizeof snap_path, "%s/machine.snap", dir);
    for (int i = 0; i < BENCH_RUNS; i++) {
        snapshot_free(&snap);
        if (boot_snapshot(&m, base, &snap, NULL)) goto out;
        v[0][i] = snap.pause_ms;
        if (snapshot_write(&snap, snap_path)) goto out;
        v[1][i] = snap.write_ms;
    }
    bench_row("snapshot: guest paused (copy-on-write)", v[0], BENCH_RUNS);
    bench_row("snapshot: written to a file, guest running", v[1], BENCH_RUNS);
    if (snapshot_open(&file, snap_path, &m)) goto out;
    for (int from_file = 0; from_file < 2; from_file++) {
        for (int i = 0; i < BENCH_RUNS; i++) {
            RunOptions o = *base;
            Sandbox sb;
            o.quiet = 1;
            o.interactive = 0;
            o.cmd = ":";
            if (sandbox_create(&sb, &m, &o, 0, from_file ? &file : &snap)) { sandbox_destroy(&sb, 0); goto out; }
            sandbox_run(&sb);
            v[0][i] = sb.t_enter - sb.t_create;
            v[1][i] = sb.t_end - sb.t_create;
            uint32_t code = sb.exit_code;
            sandbox_destroy(&sb, 0);
            if (code) goto out;
        }
        bench_row(from_file ? "restore from file: until the kernel resumes" : "fork in memory: until the kernel resumes", v[0], BENCH_RUNS);
        bench_row(from_file ? "restore from file: command run, powered off" : "fork in memory: command run, powered off", v[1], BENCH_RUNS);
    }
    printf("  snapshot file: %.1f MiB stored of %u MiB\n", (double)file.h.stored_bytes / 1048576.0, base->mem_mib);

    /* The same fixed work in each sandbox. Perfect scaling would keep the time flat; what the
     * cores can do right now (they differ in speed, and other programs run) is measured with
     * a loop that shares nothing. */
    static const char work[] = "i=0; while [ $i -lt 40000 ]; do i=$((i+1)); done";
    static const uint32_t counts[] = {1, 2, 4, 6, 8, 12, 16, 18, 24, 32, 64};
    printf("\n  %-10s %12s %12s %10s %14s %14s\n", "sandboxes", "wall ms", "loops/s", "scaling", "plain threads", "MiB/sandbox");
    double one = 0, plain_one = 0;
    for (size_t k = 0; k < sizeof counts / sizeof *counts && counts[k] <= cores; k++) {
        uint32_t n = counts[k];
        double best = 1e18, plain = 1e18, mib = 0;
        for (int run = 0; run < 5; run++) {
            RunOptions o = *base;
            o.quiet = 1;
            o.interactive = 0;
            o.cmd = work;
            double before = footprint_mib(), wall = 0, peak = 0;
            Forked *all = run_all(&m, &o, &snap, n, &wall, footprint_mib, &peak);
            if (!all) goto out;
            if (peak - before > mib) mib = peak - before;
            uint32_t bad = 0;
            for (uint32_t i = 0; i < n; i++) bad |= all[i].sb.exit_code;
            free(all);
            if (bad) goto out;
            if (wall < best) best = wall;
            t = now_ms();
            if (us_parallel(n, plain_loop, NULL)) goto out;
            if ((t = now_ms() - t) < plain) plain = t;
        }
        if (!one) { one = best; plain_one = plain; }
        printf("  %-10u %12.1f %12.0f %9.2fx %13.2fx %14.1f\n", n, best, n * 40000e3 / best, n * one / best,
               n * plain_one / plain, mib / n);
        fflush(stdout);
    }
    printf("\n  peak RSS of this process: %.1f MiB\n", peak_rss_mib());
    snapshot_free(&snap);
    snapshot_free(&file);
    rc = 0;
out:;
    DIR *d = opendir(dir);
    for (struct dirent *e; d && (e = readdir(d));) unlinkat(dirfd(d), e->d_name, 0);
    if (d) closedir(d);
    rmdir(dir);
    if (rc) log_err("the benchmark failed");
    return rc;
}

/* --exec: one command after the other. While Android boots nobody listens: try again. */
typedef struct {
    const char *cmd[64];
    uint32_t n;
    Sandbox *sb;
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int done, over, status;
    char error[200];
} Execs;
static Execs *execs_now;

static void execs_output(Sandbox *sb, uint32_t id, const uint8_t *p, size_t n) {
    (void)sb; (void)id;
    write_all(STDOUT_FILENO, p, n);
}
static void execs_done(Sandbox *sb, uint32_t id, int status, const char *error) {
    Execs *e = execs_now;
    (void)sb; (void)id;
    if (!e) return;
    pthread_mutex_lock(&e->lock);
    snprintf(e->error, sizeof e->error, "%s", error ? error : "");
    e->status = status;
    e->done = 1;
    pthread_cond_signal(&e->changed);
    pthread_mutex_unlock(&e->lock);
}
static void *execs_thread(void *arg) {
    Execs *e = execs_now = arg;
    int over = 0;
    for (uint32_t i = 0; i < e->n && !over; i++)
        for (;;) {
            e->done = 0;
            if (tty_exec(e->sb, i, e->cmd[i])) { log_err("cannot run a command in this guest"); break; }
            pthread_mutex_lock(&e->lock);
            while (!e->done && !e->over) pthread_cond_wait(&e->changed, &e->lock);
            over = e->over;
            pthread_mutex_unlock(&e->lock);
            if (over || !e->error[0]) break;
            if (strcmp(e->error, TTY_CLOSED)) { log_err("%s", e->error); break; }
            usleep(200000);
        }
    if (!over) {
        us_bus_stop(&e->sb->bus);
        wake_cpu0(e->sb);
    }
    return NULL;
}

/* --exec-mode wasm (this runner, the default) or hv: the Hypervisor.framework machine of
 * out/cleverbox_hv next to this binary (jit/unkernel_hv.c, docs/CLEVERBOX_HYPERVISOR.md). */
static int exec_mode(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        int eq = !strncmp(argv[i], "--exec-mode=", 12);
        const char *mode = eq ? argv[i] + 12 : !strcmp(argv[i], "--exec-mode") && i + 1 < argc ? argv[i + 1] : NULL;
        if (!mode) continue;
        if (!strcmp(mode, "hv")) {
            char path[PATH_MAX];
            const char *slash = strrchr(argv[0], '/');
            snprintf(path, sizeof path, "%.*s/cleverbox_hv", slash ? (int)(slash - argv[0]) : 1, slash ? argv[0] : ".");
            execv(path, argv);
            log_err("--exec-mode hv: %s: %s (tools/build_hv.sh)", path, strerror(errno));
            exit(EXIT_HOST);
        }
        if (!strcmp(mode, "arm64-sfi")) continue;
        if (strcmp(mode, "wasm")) { log_err("--exec-mode %s: wasm, arm64-sfi or hv", mode); exit(2); }
        int n = eq ? 1 : 2;
        memmove(argv + i, argv + i + n, (size_t)(argc - i - n + 1) * sizeof *argv);
        argc -= n;
        i--;
    }
    return argc;
}

int main(int argc, char **argv) {
    argc = exec_mode(argc, argv);
    const double t0 = now_ms();
    static Mount mounts[16];
    static Disk disks[MAX_DISKS];
    RunOptions o = {.prompt = " # ", .mem_mib = 256, .cpus = 1, .mounts = mounts, .disks = disks};
    const char *path = NULL, *initrd = NULL, *save = NULL, *restore = NULL, *cache_dir = NULL;
    const char *append = "", *shot = NULL, *import = NULL;
    static Execs execs = {.lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER};
    int no_cache = 0, shell = 0, want_bench = 0, quiet = 0, profile = 0;
    uint32_t nfork = 0, machine_set = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *value = i + 1 < argc ? argv[i + 1] : NULL;
        static const char *const with_value[] = {"--cmd", "--mount", "--mem", "--cpus", "--snapshot", "--restore", "--fork",
                                                 "--cache-dir", "--timeout", "--cmdline", "--initrd", "--prompt", "--disk", "--display",
                                                 "--screenshot", "--append", "--virgl", "--import-kwsnap", "--exec", "--exec-mode"};
        int takes = 0;
        for (size_t k = 0; k < sizeof with_value / sizeof *with_value; k++) takes |= !strcmp(a, with_value[k]);
        if (takes && !value) { log_err("%s needs a value", a); return 2; }
        i += takes;
        char *end = NULL;
        unsigned long number = takes ? strtoul(value, &end, 10) : 0;
        int is_number = takes && *value >= '0' && *value <= '9' && !*end;
        if (!strcmp(a, "--help") || !strcmp(a, "-h")) { usage(stdout, argv[0]); return 0; }
        else if (!strcmp(a, "--snapshot-version")) { printf("%u\n", SNAP_VERSION); return 0; }
        else if (!strcmp(a, "--cmd")) o.cmd = value;
        else if (!strcmp(a, "--mount")) {
            if (o.nmounts == 16) { log_err("at most 16 mounts"); return 2; }
            if (parse_mount(value, &mounts[o.nmounts], o.nmounts)) return 2;
            o.nmounts++;
        } else if (!strcmp(a, "--mem")) {
            if (!is_number || number < 32 || number > 4095) { log_err("--mem takes 32 to 4095 MiB"); return 2; }
            o.mem_mib = (uint32_t)number;
            machine_set = 1;
        } else if (!strcmp(a, "--cpus")) {
            if (!is_number || !number || number > MAX_CPUS) { log_err("--cpus takes 1 to %u", MAX_CPUS); return 2; }
            o.cpus = (uint32_t)number;
            machine_set = 1;
        } else if (!strcmp(a, "--fork")) {
            if (!is_number || !number || number > 256) { log_err("--fork takes 1 to 256"); return 2; }
            nfork = (uint32_t)number;
        } else if (!strcmp(a, "--timeout")) {
            o.timeout_ms = strtod(value, &end) * 1e3;
            if (*end || !(o.timeout_ms > 0)) { log_err("--timeout takes seconds"); return 2; }
        }
        else if (!strcmp(a, "--disk")) {
            if (o.ndisks == MAX_DISKS) { log_err("at most %u disks", MAX_DISKS); return 2; }
            if (disk_open(value, &disks[o.ndisks])) return 2;
            o.ndisks++;
        } else if (!strcmp(a, "--display")) {
            if (display_size(value, &o)) { log_err("--display takes a size such as 1280x800, up to 3840x3840"); return 2; }
        }
        else if (!strcmp(a, "--net")) o.net = 1;
        else if (!strcmp(a, "--net=host")) o.net = 2;
        else if (!strcmp(a, "--screenshot")) shot = value;
        else if (!strcmp(a, "--virgl")) o.virgl = value;
        else if (!strcmp(a, "--import-kwsnap")) import = value;
        else if (!strcmp(a, "--exec")) {
            if (execs.n == 64) { log_err("at most 64 commands"); return 2; }
            execs.cmd[execs.n++] = value;
        }
        else if (!strcmp(a, "--append")) append = value;
        else if (!strcmp(a, "--snapshot")) save = value;
        else if (!strcmp(a, "--restore")) restore = value;
        else if (!strcmp(a, "--cache-dir")) cache_dir = value;
        else if (!strcmp(a, "--cmdline")) o.cmdline = value;
        else if (!strcmp(a, "--initrd")) initrd = value;
        else if (!strcmp(a, "--prompt")) o.prompt = value;
        else if (!strcmp(a, "--shell")) shell = 1;
        else if (!strcmp(a, "--bench")) want_bench = 1;
        else if (!strcmp(a, "--no-cache")) no_cache = 1;
        else if (!strcmp(a, "--no-kwemu-jit")) o.no_kwemu_jit = 1;
        else if (!strcmp(a, "--exec-mode")) {
            o.exec_mode = value;
            if (strcmp(value, "wasm") && strcmp(value, "arm64-sfi")) { log_err("--exec-mode: wasm or arm64-sfi"); return 2; }
            if (!CW_UNK_KWEMU_JIT && strcmp(value, "wasm")) { log_err("--exec-mode arm64-sfi needs Apple Silicon"); return 2; }
        }
        else if (!strcmp(a, "--quiet")) quiet = 1;
        else if (!strcmp(a, "--profile")) profile = 1;
        else if (*a != '-' && !path) path = a;
        else { log_err("unknown option %s", a); usage(stderr, argv[0]); return 2; }
    }
    int writable = 0;
    for (uint32_t i = 0; i < o.ndisks; i++) writable |= disks[i].writable && !disks[i].cow_dir;
    const char *conflict = !path ? "no unkernel.wasm given"
        : shell && o.cmd ? "--shell and --cmd exclude each other"
        : nfork && (shell || save) ? "--fork runs --cmd; it takes no --shell or --snapshot"
        : nfork && !o.cmd ? "--fork needs --cmd"
        : o.virgl && !CW_UNK_KWEMU_JIT ? "--virgl needs macOS on Apple silicon"
        : o.virgl && !o.display_w ? "--virgl needs --display"
        : import && (!save || !CW_UNK_KWEMU_JIT) ? "--import-kwsnap writes to --snapshot FILE, on macOS"
        : execs.n && (shell || o.cmd || nfork || save) ? "--exec excludes --shell, --cmd, --fork and --snapshot"
        : save && restore ? "--snapshot saves a machine that was booted, not restored"
        : save && o.nmounts ? "mounts belong to a running machine: give --mount with --restore"
        : shot && (!o.display_w || nfork || want_bench) ? "--screenshot needs --display and one machine"
        : save && writable ? "a snapshot cannot hold what is on a writable disk"
        : restore && (machine_set || o.cmdline || *append || initrd) ? "a restored machine keeps its memory, CPUs, command line and initramfs"
        : NULL;
    if (conflict) { log_err("%s", conflict); if (!path) usage(stderr, argv[0]); return 2; }
    us_thread_setup("main");

    Snapshot snap = {.fd = -1};
    int smp = o.cpus > 1;
    if (restore) { /* the snapshot says which kernel it needs */
        int fd = open(restore, O_RDONLY | O_CLOEXEC);
        SnapHeader h;
        if (fd >= 0 && !read_at(fd, &h, sizeof h, 0) && h.magic == SNAP_MAGIC && h.smp == 1) smp = 1;
        if (fd >= 0) close(fd);
    }
    Module m;
    if (module_open(&m, path, smp, cache_dir, no_cache)) return (int)EXIT_HOST;
#if CW_UNK_KWEMU_JIT
    if (import) {
        FILE *f = strcmp(import, "-") ? fopen(import, "rb") : stdin;
        if (!f) { log_err("cannot read %s: %s", import, strerror(errno)); return (int)EXIT_HOST; }
        return kws_import(f, save, &m, &o) ? (int)EXIT_HOST : 0;
    }
#endif
    char cmdline[sizeof m.h.cmdline + 1024];
    /* Start every CPU before the first program, which then sees them all. */
    if (snprintf(cmdline, sizeof cmdline, "%s%s%s%s", o.cmdline ? o.cmdline : m.h.cmdline, smp && !o.cmdline ? " kw.smp=boot" : "",
                 *append ? " " : "", append) >= (int)sizeof cmdline) {
        log_err("the kernel command line is too long");
        return 2;
    }
    o.cmdline = cmdline;
    o.initrd = m.initrd;
    o.initrd_len = m.initrd_len;
    if (initrd) {
        struct stat st;
        int fd = open(initrd, O_RDONLY | O_CLOEXEC);
        void *p = fd < 0 || fstat(fd, &st) || !st.st_size ? MAP_FAILED : mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (p == MAP_FAILED) { log_err("cannot read the initramfs %s", initrd); return (int)EXIT_HOST; }
        close(fd);
        o.initrd = p;
        o.initrd_len = (size_t)st.st_size;
    }
    if (want_bench) return bench(path, &o, smp) ? (int)EXIT_HOST : 0;
    if (restore) {
        if (snapshot_open(&snap, restore, &m)) return (int)EXIT_HOST;
        const char *why = devices_match(&snap, &o);
        if (why) { log_err("cannot restore %s: %s", restore, why); return (int)EXIT_HOST; }
        if (m.h.f_resume == NO_FUNC) { log_err("this kernel cannot resume snapshots"); return (int)EXIT_HOST; }
    }
    if (nfork) {
        o.label = 1;
        if (!restore && boot_snapshot(&m, &o, &snap, NULL)) return (int)EXIT_HOST;
        return run_fork(&m, &o, &snap, nfork, !quiet);
    }

    o.want_snapshot = save != NULL;
    o.save_path = save;
    o.stop_at_snapshot = save && !o.cmd && !shell;
    o.interactive = !o.cmd && !o.stop_at_snapshot && !execs.n;
    if (execs.n) {
        o.quiet = quiet; /* its console is a log */
        o.exec_output = execs_output;
        o.exec_done = execs_done;
    }
    o.raw_tty = o.interactive && isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
    Sandbox sb;
    if (o.raw_tty) tty_raw(); /* first: a restored machine shows its prompt at once */
    if (sandbox_create(&sb, &m, &o, 0, restore ? &snap : NULL)) {
        tty_restore();
        log_err("cannot create the machine: %s", strerror(errno));
        return (int)EXIT_HOST;
    }
#if CW_UNK_KWEMU_JIT
    Profiler prof = {.sb = &sb};
    if (profile) {
        prof.funcs = calloc(CW_JIT_MAX_FUNCS, sizeof *prof.funcs);
        sb.cpu[0].thread = pthread_self();
        profile = prof.funcs && !pthread_create(&prof.thread, NULL, profile_thread, &prof);
    }
#endif
    if (execs.n) {
        execs.sb = &sb;
        if (pthread_create(&execs.thread, NULL, execs_thread, &execs)) execs.n = 0;
    }
    sandbox_run(&sb);
    tty_restore();
    if (execs.n) {
        pthread_mutex_lock(&execs.lock);
        execs.over = 1;
        pthread_cond_signal(&execs.changed);
        pthread_mutex_unlock(&execs.lock);
        pthread_join(execs.thread, NULL);
        if (!sb.exit_code) sb.exit_code = (uint32_t)execs.status;
    }
#if CW_UNK_KWEMU_JIT
    if (profile) {
        __atomic_store_n(&prof.stop, 1, __ATOMIC_RELEASE);
        pthread_join(prof.thread, NULL);
        profile_report(&prof);
        free(prof.funcs);
    }
#else
    (void)profile;
#endif

    int code = (int)sb.exit_code;
    if (shot && screenshot(&sb.dev, shot)) {
        log_err("no picture for %s", shot);
        code = code ? code : (int)EXIT_HOST;
    }
    if (sb.save_error) {
        log_err("cannot write %s: %s", save, strerror(sb.save_error));
        code = (int)EXIT_HOST;
    } else if (save && !sb.saving) {
        log_err("no snapshot was taken");
        code = code ? code : (int)EXIT_HOST;
    }
    if (sb.why[0]) log_err("%s", sb.why);
    if (!quiet) {
        fprintf(stderr, "\n=== clever-unkernel stats ===\n");
        print_module(&m);
        fprintf(stderr, "  engine ready:   %.2f ms after the process started\n", sb.t_enter - t0);
        if (restore) {
            fprintf(stderr, "  restore:        %.3f ms to a resumed kernel", sb.t_enter - sb.t_create);
            if (sb.t_ready) fprintf(stderr, ", %.2f ms until its shell reads input", sb.t_ready - sb.t_create);
            fputc('\n', stderr);
        } else
            fprintf(stderr, "  boot-to-prompt: %.2f ms%s\n", sb.prompt_seen ? sb.t_prompt - sb.t_enter : 0.0,
                    sb.prompt_seen ? "" : " (prompt not matched)");
        if (sb.saving && !sb.save_error)
            fprintf(stderr, "  snapshot:       guest paused %.3f ms; %.1f MiB written in %.2f ms\n", sb.snap.pause_ms,
                    (double)sb.snap.h.stored_bytes / 1048576.0, sb.snap.write_ms);
        if (sb.t_command) fprintf(stderr, "  cmd+poweroff:   %.2f ms\n", sb.t_end - sb.t_command);
        uint64_t switches = 0, forks = 0;
        for (uint32_t i = 0; i < sb.ncpus; i++) { switches += sb.cpu[i].switches; forks += sb.cpu[i].forks; }
        fprintf(stderr, "  guest runtime:  %.2f ms (total wall: %.2f ms)\n"
                "  fiber switches: %llu (forks: %llu)\n"
                "  peak RSS:       %.2f MiB (guest RAM: %u MiB, %u vCPU)\n"
                "  exit code:      %d\n", sb.t_end - sb.t_enter, sb.t_end - t0, (unsigned long long)switches,
                (unsigned long long)forks, peak_rss_mib(), sb.pages / 16, sb.ncpus, code);
    }
    sandbox_destroy(&sb, !quiet);
    if (o.net && !quiet) {
        const UsNetStats *n = &sb.net_stats;
        fprintf(stderr, "  network:        %llu TCP connections, %llu UDP flows, %llu DNS queries; %llu frames out, %llu in, %llu dropped\n",
                (unsigned long long)n->tcp, (unsigned long long)n->udp, (unsigned long long)n->dns,
                (unsigned long long)n->tx_frames, (unsigned long long)n->rx_frames, (unsigned long long)n->dropped);
    }
    return code;
}
