/* CleverBox on Apple's Hypervisor.framework: an arm64 Linux machine whose CPUs are the host's cores.
 *
 *   cleverbox_hv [--exec-mode hv] [--cpus N] [--mem MIB] [--disk FILE[:rw]]... [--mount HOST:/GUEST[:ro]]...
 *                [--net[=host]] [--cmd COMMAND | --shell] [--append ARGS] [--timeout S] [--kernel IMAGE]
 *                [--initrd CPIO] [--verbose]
 *   cleverbox_hv --exec-mode wasm UNKERNEL_WASM [options of out/unkernel_host]
 *
 * What runs where (docs/CLEVERBOX_HYPERVISOR.md):
 *   on the CPU, in the VM      Linux (EL1) and every program (EL0), at the core's own speed; guest
 *                              page tables walked by the MMU, stage 2 by the hardware too
 *   Hypervisor.framework       GICv3 (distributor, redistributors, CPU interface), the virtual
 *                              timer, WFI, stage-2 faults on RAM
 *   this process               the device tree, PSCI (CPUs on and off, power off), the console
 *                              UART, virtio-mmio block / net / 9P / rng. The network is
 *                              jit/unkernel_net.c, the 9P2000.L server is jit/unkernel_host.c's
 *                              own (included below), so both modes share one host device plane.
 *
 * The guest is not trusted: every address it gives is checked against its RAM, every chain of
 * descriptors is bounded, and a 9P name is resolved below its share as in the wasm mode.
 */
#define main unkernel_host_main
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#include "unkernel_host.c"
#pragma clang diagnostic pop
#undef main

#include <Hypervisor/Hypervisor.h>
#include <pthread/qos.h>
#include <stdatomic.h>

#include "unkernel_hv.h"

#define hv_err(...) (fprintf(stderr, "cleverbox-hv: " __VA_ARGS__), fputc('\n', stderr))
#define HV_CHECK(call)                                                                       \
    do {                                                                                     \
        hv_return_t r_ = (call);                                                             \
        if (r_ != HV_SUCCESS) { hv_err("%s failed: 0x%x", #call, (unsigned)r_); return -1; } \
    } while (0)

#define VQ_MAX 256u      /* entries of each virtqueue */
#define CHAIN_MAX 512u   /* descriptors of one request */
#define KERNEL_OFFSET 0x200000ull

/* ---- the machine ---- */
typedef struct HvMachine HvMachine;
typedef struct VirtioDev VirtioDev;

typedef struct {
    HvMachine *m;
    uint32_t index;
    hv_vcpu_t id;
    hv_vcpu_exit_t *exit;
    pthread_t thread;
    int created, on; /* under m->lock */
    uint64_t entry, context;
    uint64_t mpidr;
    uint64_t exits, mmio, hvc, sysreg, vtimer, wfi;
} HvCpu;

typedef struct {
    uint16_t num;
    int ready;
    uint64_t desc, avail, used;
    uint16_t last_avail;
} Vq;

typedef struct {
    uint8_t *p;
    uint32_t len;
} Seg;

typedef struct {
    uint16_t head;
    uint32_t nout, nin, out_bytes, in_bytes;
    Seg out[CHAIN_MAX], in[CHAIN_MAX];
} Chain;

struct VirtioDev {
    HvMachine *m;
    const char *kind;
    uint32_t device_id, spi;
    uint64_t features, driver_features;
    uint32_t dev_sel, drv_sel, queue_sel, status, isr, generation;
    uint32_t nq;
    Vq q[2];
    uint8_t config[264];
    uint32_t config_len;
    pthread_mutex_t lock;
    void (*notify)(VirtioDev *d, uint32_t queue);
    Chain chain; /* under lock */
    /* block */
    int fd, read_only;
    uint64_t bytes;
    /* net */
    UsNet *net;
    uint8_t *frame;
    /* 9P */
    Conn nine;
    uint64_t requests, bytes_in, bytes_out;
};

typedef struct {
    pthread_mutex_t lock;
    uint8_t rx[4096];
    uint32_t head, tail; /* rx[head..tail) */
    uint32_t imsc, level;
} Uart;

struct HvMachine {
    uint8_t *ram;
    uint64_t ram_bytes;
    uint32_t ncpus;
    HvCpu cpu[HV_MAX_CPUS];
    VirtioDev dev[HV_MAX_DEVICES];
    uint32_t ndev;
    Uart uart;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    atomic_int stop;
    atomic_uint exit_code;
    char why[160];
    double t_start, t_vm, t_kernel, t_ready, t_end;
    int verbose, net_mode;
    Sandbox nine_sb; /* what jit/unkernel_host.c's 9P server reads: the shares */
    RunOptions nine_opt;
};

static HvMachine machine;

static void hv_stop(HvMachine *m, uint32_t code, const char *why) {
    pthread_mutex_lock(&m->lock);
    if (!atomic_load(&m->stop)) {
        atomic_store(&m->exit_code, code);
        snprintf(m->why, sizeof m->why, "%s", why ? why : "");
        m->t_end = now_ms();
        atomic_store(&m->stop, 1);
    }
    hv_vcpu_t ids[HV_MAX_CPUS];
    uint32_t n = 0;
    for (uint32_t i = 0; i < m->ncpus; i++)
        if (m->cpu[i].created) ids[n++] = m->cpu[i].id;
    pthread_cond_broadcast(&m->cond);
    pthread_mutex_unlock(&m->lock);
    if (n) hv_vcpus_exit(ids, n);
}

/* Guest RAM at [addr, addr + len), or NULL. */
static uint8_t *guest(HvMachine *m, uint64_t addr, uint64_t len) {
    if (addr < HV_RAM_BASE) return NULL;
    uint64_t off = addr - HV_RAM_BASE;
    if (off > m->ram_bytes || len > m->ram_bytes - off) return NULL;
    return m->ram + off;
}

static void set_spi(uint32_t spi, int level) { hv_gic_set_spi(32u + spi, level != 0); }

/* ---- flattened device tree ---- */
typedef struct {
    Buffer s, str;
    int bad;
} Fdt;

static void be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void fdt_word(Fdt *f, uint32_t v) { uint8_t b[4]; be32(b, v); f->bad |= buffer_add(&f->s, b, 4); }
static void fdt_pad(Fdt *f) { static const uint8_t z[4]; if (f->s.n & 3) f->bad |= buffer_add(&f->s, z, 4 - (f->s.n & 3)); }
static void fdt_begin(Fdt *f, const char *name) { fdt_word(f, 1); f->bad |= buffer_add(&f->s, name, strlen(name) + 1); fdt_pad(f); }
static void fdt_end(Fdt *f) { fdt_word(f, 2); }

static uint32_t fdt_string(Fdt *f, const char *name) {
    for (size_t at = 0; at < f->str.n; at += strlen((const char *)f->str.p + at) + 1)
        if (!strcmp((const char *)f->str.p + at, name)) return (uint32_t)at;
    uint32_t at = (uint32_t)f->str.n;
    f->bad |= buffer_add(&f->str, name, strlen(name) + 1);
    return at;
}

static void fdt_prop(Fdt *f, const char *name, const void *data, size_t len) {
    fdt_word(f, 3);
    fdt_word(f, (uint32_t)len);
    fdt_word(f, fdt_string(f, name));
    if (len) f->bad |= buffer_add(&f->s, data, len);
    fdt_pad(f);
}

static void fdt_cells(Fdt *f, const char *name, const uint32_t *v, size_t n) {
    uint8_t b[64];
    for (size_t i = 0; i < n; i++) be32(b + 4 * i, v[i]);
    fdt_prop(f, name, b, 4 * n);
}
#define FDT_CELLS(f, name, ...) do { const uint32_t v_[] = {__VA_ARGS__}; fdt_cells(f, name, v_, sizeof v_ / 4); } while (0)
static void fdt_u32(Fdt *f, const char *name, uint32_t v) { fdt_cells(f, name, &v, 1); }
static void fdt_str(Fdt *f, const char *name, const char *s) { fdt_prop(f, name, s, strlen(s) + 1); }
static void fdt_reg(Fdt *f, uint64_t base, uint64_t size) {
    FDT_CELLS(f, "reg", (uint32_t)(base >> 32), (uint32_t)base, (uint32_t)(size >> 32), (uint32_t)size);
}

/* The tree as a blob in `out`, or -1. */
static int fdt_finish(Fdt *f, Buffer *out) {
    fdt_word(f, 9);
    if (f->bad) return -1;
    uint8_t h[40] = {0}, rsv[16] = {0};
    uint32_t off_struct = 40 + 16, off_str = off_struct + (uint32_t)f->s.n, total = off_str + (uint32_t)f->str.n;
    be32(h, 0xd00dfeedu);
    be32(h + 4, total);
    be32(h + 8, off_struct);
    be32(h + 12, off_str);
    be32(h + 16, 40);
    be32(h + 20, 17);
    be32(h + 24, 16);
    be32(h + 28, 0);
    be32(h + 32, (uint32_t)f->str.n);
    be32(h + 36, (uint32_t)f->s.n);
    if (buffer_add(out, h, 40) || buffer_add(out, rsv, 16) || buffer_add(out, f->s.p, f->s.n) || buffer_add(out, f->str.p, f->str.n))
        return -1;
    return 0;
}

static uint64_t cpu_mpidr(uint32_t i) { return (1ull << 31) | ((uint64_t)(i >> 4) << 8) | (i & 15u); }

static int build_fdt(HvMachine *m, const char *cmdline, uint64_t initrd, uint64_t initrd_len, Buffer *out) {
    Fdt f = {0};
    char name[64];
    const uint32_t gic = 1;
    fdt_begin(&f, "");
    fdt_u32(&f, "#address-cells", 2);
    fdt_u32(&f, "#size-cells", 2);
    fdt_str(&f, "compatible", "linux,dummy-virt");
    fdt_str(&f, "model", "CleverBox Hypervisor.framework machine");
    fdt_u32(&f, "interrupt-parent", gic);

    fdt_begin(&f, "chosen");
    fdt_str(&f, "bootargs", cmdline);
    snprintf(name, sizeof name, "/uart@%llx", HV_UART_BASE);
    fdt_str(&f, "stdout-path", name);
    if (initrd_len) {
        FDT_CELLS(&f, "linux,initrd-start", (uint32_t)(initrd >> 32), (uint32_t)initrd);
        FDT_CELLS(&f, "linux,initrd-end", (uint32_t)((initrd + initrd_len) >> 32), (uint32_t)(initrd + initrd_len));
    }
    uint8_t seed[32];
    arc4random_buf(seed, sizeof seed);
    fdt_prop(&f, "rng-seed", seed, sizeof seed);
    fdt_end(&f);

    snprintf(name, sizeof name, "memory@%llx", HV_RAM_BASE);
    fdt_begin(&f, name);
    fdt_str(&f, "device_type", "memory");
    fdt_reg(&f, HV_RAM_BASE, m->ram_bytes);
    fdt_end(&f);

    fdt_begin(&f, "cpus");
    fdt_u32(&f, "#address-cells", 1);
    fdt_u32(&f, "#size-cells", 0);
    for (uint32_t i = 0; i < m->ncpus; i++) {
        uint32_t reg = (uint32_t)(cpu_mpidr(i) & 0xffffffu);
        snprintf(name, sizeof name, "cpu@%x", reg);
        fdt_begin(&f, name);
        fdt_str(&f, "device_type", "cpu");
        fdt_str(&f, "compatible", "arm,arm-v8");
        fdt_u32(&f, "reg", reg);
        fdt_str(&f, "enable-method", "psci");
        fdt_end(&f);
    }
    fdt_end(&f);

    fdt_begin(&f, "psci");
    static const char psci[] = "arm,psci-1.0\0arm,psci-0.2";
    fdt_prop(&f, "compatible", psci, sizeof psci);
    fdt_str(&f, "method", "hvc");
    fdt_end(&f);

    fdt_begin(&f, "timer");
    fdt_str(&f, "compatible", "arm,armv8-timer");
    FDT_CELLS(&f, "interrupts", 1, 13, 4, 1, 14, 4, 1, 11, 4, 1, 10, 4);
    fdt_prop(&f, "always-on", NULL, 0);
    fdt_end(&f);

    size_t redist = 0;
    hv_gic_get_redistributor_region_size(&redist);
    snprintf(name, sizeof name, "intc@%llx", HV_GICD_BASE);
    fdt_begin(&f, name);
    fdt_str(&f, "compatible", "arm,gic-v3");
    fdt_u32(&f, "#interrupt-cells", 3);
    fdt_prop(&f, "interrupt-controller", NULL, 0);
    fdt_u32(&f, "#redistributor-regions", 1);
    FDT_CELLS(&f, "reg", 0, (uint32_t)HV_GICD_BASE, 0, 0x10000, 0, (uint32_t)HV_GICR_BASE, 0, (uint32_t)redist);
    fdt_u32(&f, "phandle", gic);
    fdt_end(&f);

    snprintf(name, sizeof name, "uart@%llx", HV_UART_BASE);
    fdt_begin(&f, name);
    fdt_str(&f, "compatible", "arm,sbsa-uart");
    fdt_reg(&f, HV_UART_BASE, 0x1000);
    FDT_CELLS(&f, "interrupts", 0, HV_UART_SPI, 4);
    fdt_u32(&f, "current-speed", 115200);
    fdt_end(&f);

    for (uint32_t i = 0; i < m->ndev; i++) {
        uint64_t base = HV_VIRTIO_BASE + i * HV_VIRTIO_STRIDE;
        snprintf(name, sizeof name, "virtio_mmio@%llx", base);
        fdt_begin(&f, name);
        fdt_str(&f, "compatible", "virtio,mmio");
        fdt_reg(&f, base, HV_VIRTIO_STRIDE);
        FDT_CELLS(&f, "interrupts", 0, m->dev[i].spi, 4);
        fdt_prop(&f, "dma-coherent", NULL, 0);
        fdt_end(&f);
    }
    fdt_end(&f);
    int rc = fdt_finish(&f, out);
    buffer_free(&f.s);
    buffer_free(&f.str);
    return rc;
}

/* ---- console: an SBSA UART (a PL011 without its configuration registers) ---- */
enum { UART_DR = 0x00, UART_RSR = 0x04, UART_FR = 0x18, UART_IMSC = 0x38, UART_RIS = 0x3c, UART_MIS = 0x40, UART_ICR = 0x44 };
enum { UART_RXI = 1u << 4, UART_TXI = 1u << 5, UART_RTI = 1u << 6 };

static uint32_t uart_ris(const Uart *u) { return UART_TXI | (u->head != u->tail ? UART_RXI | UART_RTI : 0); }

static void uart_update(Uart *u) {
    uint32_t level = (uart_ris(u) & u->imsc) != 0;
    if (level != u->level) { u->level = level; set_spi(HV_UART_SPI, (int)level); }
}

static void uart_input(HvMachine *m, const uint8_t *p, size_t n) {
    Uart *u = &m->uart;
    pthread_mutex_lock(&u->lock);
    for (size_t i = 0; i < n && u->tail - u->head < sizeof u->rx; i++) u->rx[u->tail++ % sizeof u->rx] = p[i];
    uart_update(u);
    pthread_mutex_unlock(&u->lock);
}

static uint64_t uart_access(HvMachine *m, uint64_t off, int is_write, uint64_t val) {
    Uart *u = &m->uart;
    uint64_t r = 0;
    pthread_mutex_lock(&u->lock);
    if (is_write) {
        if (off == UART_DR) {
            uint8_t c = (uint8_t)val;
            (void)!write(STDOUT_FILENO, &c, 1);
        } else if (off == UART_IMSC) u->imsc = (uint32_t)val & 0x7ff;
    } else {
        switch (off) {
        case UART_DR:
            if (u->head != u->tail) r = u->rx[u->head++ % sizeof u->rx];
            break;
        case UART_FR: r = (u->head == u->tail ? 1u << 4 : 0) | 1u << 7; break; /* RXFE, TXFE */
        case UART_IMSC: r = u->imsc; break;
        case UART_RIS: r = uart_ris(u); break;
        case UART_MIS: r = uart_ris(u) & u->imsc; break;
        default: break;
        }
    }
    uart_update(u);
    pthread_mutex_unlock(&u->lock);
    return r;
}

/* ---- virtio-mmio (version 2), split virtqueues ---- */
enum {
    VIO_MAGIC = 0x000, VIO_VERSION = 0x004, VIO_DEVICE = 0x008, VIO_VENDOR = 0x00c, VIO_DEV_FEAT = 0x010,
    VIO_DEV_FEAT_SEL = 0x014, VIO_DRV_FEAT = 0x020, VIO_DRV_FEAT_SEL = 0x024, VIO_QUEUE_SEL = 0x030,
    VIO_QUEUE_NUM_MAX = 0x034, VIO_QUEUE_NUM = 0x038, VIO_QUEUE_READY = 0x044, VIO_QUEUE_NOTIFY = 0x050,
    VIO_INT_STATUS = 0x060, VIO_INT_ACK = 0x064, VIO_STATUS = 0x070, VIO_DESC_LO = 0x080, VIO_DESC_HI = 0x084,
    VIO_AVAIL_LO = 0x090, VIO_AVAIL_HI = 0x094, VIO_USED_LO = 0x0a0, VIO_USED_HI = 0x0a4, VIO_GENERATION = 0x0fc,
    VIO_CONFIG = 0x100,
};
#define VIRTIO_F_VERSION_1 (1ull << 32)
#define VRING_DESC_F_NEXT 1u
#define VRING_DESC_F_WRITE 2u

typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint32_t len;
    uint16_t flags, next;
} VqDesc;

/* The next request on queue `q`: 1, 0 for none, -1 for a malformed one (the device then stops). */
static int vq_pop(VirtioDev *d, Vq *q, Chain *c) {
    HvMachine *m = d->m;
    uint8_t *avail = guest(m, q->avail, 4u + 2u * q->num);
    VqDesc *desc = (VqDesc *)guest(m, q->desc, 16ull * q->num);
    if (!q->ready || !avail || !desc) return 0;
    uint16_t idx = __atomic_load_n((uint16_t *)(avail + 2), __ATOMIC_ACQUIRE);
    if (idx == q->last_avail) return 0;
    uint16_t head;
    memcpy(&head, avail + 4 + 2u * (q->last_avail % q->num), 2);
    q->last_avail++;
    c->head = head;
    c->nout = c->nin = c->out_bytes = c->in_bytes = 0;
    uint16_t i = head;
    for (uint32_t n = 0;; n++) {
        if (i >= q->num || n >= q->num || n >= CHAIN_MAX) return -1;
        VqDesc e;
        memcpy(&e, &desc[i], sizeof e);
        uint8_t *p = guest(m, e.addr, e.len);
        if (!p && e.len) return -1;
        if (e.flags & VRING_DESC_F_WRITE) {
            c->in[c->nin++] = (Seg){p, e.len};
            c->in_bytes += e.len;
        } else {
            if (c->nin) return -1; /* readable descriptors come first */
            c->out[c->nout++] = (Seg){p, e.len};
            c->out_bytes += e.len;
        }
        if (!(e.flags & VRING_DESC_F_NEXT)) break;
        i = e.next;
    }
    return 1;
}

static void vq_push(VirtioDev *d, Vq *q, uint16_t head, uint32_t len) {
    uint8_t *used = guest(d->m, q->used, 4u + 8u * q->num);
    if (!used) return;
    uint16_t idx;
    memcpy(&idx, used + 2, 2);
    uint32_t elem[2] = {head, len};
    memcpy(used + 4 + 8u * (idx % q->num), elem, 8);
    __atomic_store_n((uint16_t *)(used + 2), (uint16_t)(idx + 1), __ATOMIC_RELEASE);
}

static void vq_interrupt(VirtioDev *d) {
    if (!(d->isr & 1)) { d->isr |= 1; set_spi(d->spi, 1); }
}

/* Copies between a chain's segments and flat memory. */
static uint32_t chain_gather(const Chain *c, uint32_t skip, uint8_t *to, uint32_t max) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < c->nout && n < max; i++) {
        uint32_t len = c->out[i].len;
        if (skip >= len) { skip -= len; continue; }
        uint32_t take = len - skip < max - n ? len - skip : max - n;
        memcpy(to + n, c->out[i].p + skip, take);
        n += take;
        skip = 0;
    }
    return n;
}

static uint32_t chain_scatter(const Chain *c, uint32_t skip, const uint8_t *from, uint32_t len) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < c->nin && n < len; i++) {
        uint32_t room = c->in[i].len;
        if (skip >= room) { skip -= room; continue; }
        uint32_t put = room - skip < len - n ? room - skip : len - n;
        memcpy(c->in[i].p + skip, from + n, put);
        n += put;
        skip = 0;
    }
    return n;
}

static void virtio_reset(VirtioDev *d) {
    d->driver_features = 0;
    d->status = d->queue_sel = d->dev_sel = d->drv_sel = 0;
    for (uint32_t i = 0; i < d->nq; i++) d->q[i] = (Vq){0};
    if (d->isr) { d->isr = 0; set_spi(d->spi, 0); }
}

static uint64_t virtio_access(VirtioDev *d, uint64_t off, int write, uint64_t val, int size) {
    uint64_t r = 0;
    pthread_mutex_lock(&d->lock);
    Vq *q = d->queue_sel < d->nq ? &d->q[d->queue_sel] : NULL;
    if (off >= VIO_CONFIG) {
        uint64_t at = off - VIO_CONFIG;
        if (!write && at < d->config_len) {
            uint64_t n = (uint64_t)size < d->config_len - at ? (uint64_t)size : d->config_len - at;
            memcpy(&r, d->config + at, n);
        }
    } else if (!write) {
        switch (off) {
        case VIO_MAGIC: r = 0x74726976; break; /* "virt" */
        case VIO_VERSION: r = 2; break;
        case VIO_DEVICE: r = d->device_id; break;
        case VIO_VENDOR: r = 0x4c454356; break; /* "VCEL" */
        case VIO_DEV_FEAT: r = d->dev_sel < 2 ? (uint32_t)(d->features >> (32 * d->dev_sel)) : 0; break;
        case VIO_QUEUE_NUM_MAX: r = q ? VQ_MAX : 0; break;
        case VIO_QUEUE_READY: r = q ? (uint64_t)q->ready : 0; break;
        case VIO_INT_STATUS: r = d->isr; break;
        case VIO_STATUS: r = d->status; break;
        case VIO_GENERATION: r = d->generation; break;
        default: break;
        }
    } else {
        uint32_t v = (uint32_t)val;
        switch (off) {
        case VIO_DEV_FEAT_SEL: d->dev_sel = v; break;
        case VIO_DRV_FEAT_SEL: d->drv_sel = v; break;
        case VIO_DRV_FEAT:
            if (d->drv_sel < 2) {
                uint64_t mask = 0xffffffffull << (32 * d->drv_sel);
                d->driver_features = (d->driver_features & ~mask) | (((uint64_t)v << (32 * d->drv_sel)) & d->features);
            }
            break;
        case VIO_QUEUE_SEL: d->queue_sel = v; break;
        case VIO_QUEUE_NUM: if (q && v && v <= VQ_MAX && !(v & (v - 1))) q->num = (uint16_t)v; break;
        case VIO_QUEUE_READY:
            if (q) { q->ready = (v & 1) && q->num; if (q->ready) q->last_avail = 0; }
            break;
        case VIO_DESC_LO: if (q) q->desc = (q->desc & ~0xffffffffull) | v; break;
        case VIO_DESC_HI: if (q) q->desc = (q->desc & 0xffffffffull) | (uint64_t)v << 32; break;
        case VIO_AVAIL_LO: if (q) q->avail = (q->avail & ~0xffffffffull) | v; break;
        case VIO_AVAIL_HI: if (q) q->avail = (q->avail & 0xffffffffull) | (uint64_t)v << 32; break;
        case VIO_USED_LO: if (q) q->used = (q->used & ~0xffffffffull) | v; break;
        case VIO_USED_HI: if (q) q->used = (q->used & 0xffffffffull) | (uint64_t)v << 32; break;
        case VIO_INT_ACK:
            d->isr &= ~v;
            if (!d->isr) set_spi(d->spi, 0);
            break;
        case VIO_STATUS:
            if (!v) virtio_reset(d);
            else d->status = v;
            break;
        case VIO_QUEUE_NOTIFY:
            if (v < d->nq && d->q[v].ready && (d->status & 4) && d->notify) d->notify(d, v);
            break;
        default: break;
        }
    }
    pthread_mutex_unlock(&d->lock);
    return r;
}

static VirtioDev *virtio_add(HvMachine *m, const char *kind, uint32_t device_id, uint32_t nq, uint64_t features,
                             void (*notify)(VirtioDev *, uint32_t)) {
    if (m->ndev == HV_MAX_DEVICES) return NULL;
    VirtioDev *d = &m->dev[m->ndev];
    *d = (VirtioDev){.m = m, .kind = kind, .device_id = device_id, .spi = HV_VIRTIO_SPI + m->ndev, .nq = nq,
                     .features = features | VIRTIO_F_VERSION_1, .notify = notify, .fd = -1};
    pthread_mutex_init(&d->lock, NULL);
    m->ndev++;
    return d;
}

/* block: one disk image, read-only unless it says :rw */
enum { BLK_T_IN = 0, BLK_T_OUT = 1, BLK_T_FLUSH = 4, BLK_T_GET_ID = 8 };
enum { BLK_S_OK = 0, BLK_S_IOERR = 1, BLK_S_UNSUPP = 2 };

static void blk_notify(VirtioDev *d, uint32_t queue) {
    Chain *c = &d->chain;
    Vq *q = &d->q[queue];
    int got;
    while ((got = vq_pop(d, q, c)) == 1) {
        uint8_t hdr[16];
        uint32_t used = 0;
        uint8_t status = BLK_S_OK;
        if (chain_gather(c, 0, hdr, 16) < 16 || !c->nin || !c->in[c->nin - 1].len) { vq_push(d, q, c->head, 0); continue; }
        uint32_t type = get_u32(hdr);
        uint64_t sector;
        memcpy(&sector, hdr + 8, 8);
        uint64_t off = sector * 512u;
        Seg *st = &c->in[c->nin - 1];
        if (type == BLK_T_IN) {
            uint32_t data = c->in_bytes - 1;
            if (off > d->bytes || data > d->bytes - off) status = BLK_S_IOERR;
            for (uint32_t i = 0; status == BLK_S_OK && i < c->nin; i++) {
                uint32_t len = c->in[i].len - (i == c->nin - 1 ? 1u : 0u);
                if (len && read_at(d->fd, c->in[i].p, len, (off_t)off)) status = BLK_S_IOERR;
                off += len;
            }
            if (status == BLK_S_OK) { used = data; d->bytes_in += data; }
        } else if (type == BLK_T_OUT) {
            uint32_t data = c->out_bytes - 16;
            if (d->read_only) status = BLK_S_IOERR;
            else if (off > d->bytes || data > d->bytes - off) status = BLK_S_IOERR;
            for (uint32_t i = 0, skip = 16; status == BLK_S_OK && i < c->nout; i++) {
                uint32_t len = c->out[i].len;
                if (skip >= len) { skip -= len; continue; }
                if (write_at(d->fd, c->out[i].p + skip, len - skip, (off_t)off)) status = BLK_S_IOERR;
                off += len - skip;
                skip = 0;
            }
            if (status == BLK_S_OK) d->bytes_out += data;
        } else if (type == BLK_T_FLUSH) {
            if (!d->read_only && fsync(d->fd)) status = BLK_S_IOERR;
        } else if (type == BLK_T_GET_ID) {
            static const char id[20] = "cleverbox-hv-disk";
            used = chain_scatter(c, 0, (const uint8_t *)id, c->in_bytes - 1 < 20 ? c->in_bytes - 1 : 20);
        } else status = BLK_S_UNSUPP;
        st->p[st->len - 1] = status;
        vq_push(d, q, c->head, used + 1);
        d->requests++;
    }
    if (got < 0) hv_err("%s: malformed request, device stopped", d->kind), d->q[queue].ready = 0;
    vq_interrupt(d);
}

static int blk_add(HvMachine *m, const char *spec) {
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s", spec);
    size_t n = strlen(path);
    int rw = n > 3 && !strcmp(path + n - 3, ":rw");
    if (rw || (n > 3 && !strcmp(path + n - 3, ":ro"))) path[n - 3] = 0;
    int fd = open(path, (rw ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) { hv_err("--disk %s: %s", path, strerror(errno)); if (fd >= 0) close(fd); return -1; }
    VirtioDev *d = virtio_add(m, "virtio-blk", 2, 1, (1ull << 2) | (rw ? 1ull << 9 : 1ull << 5), blk_notify);
    if (!d) { close(fd); return -1; }
    d->fd = fd;
    d->read_only = !rw;
    d->bytes = (uint64_t)st.st_size & ~511ull;
    uint64_t sectors = d->bytes / 512u;
    uint32_t seg_max = CHAIN_MAX - 2;
    memcpy(d->config, &sectors, 8);   /* capacity */
    memcpy(d->config + 12, &seg_max, 4);
    d->config_len = 60;
    return 0;
}

/* net: jit/unkernel_net.c, the same network as the wasm mode's */
#define NET_HDR 12u

static void net_deliver(VirtioDev *d) {
    Chain *c = &d->chain;
    Vq *q = &d->q[0];
    int any = 0;
    while (q->ready && us_net_rx_len(d->net)) {
        uint16_t saved = q->last_avail;
        if (vq_pop(d, q, c) != 1) { q->last_avail = saved; break; }
        size_t len = us_net_recv(d->net, d->frame + NET_HDR, 65536);
        memset(d->frame, 0, NET_HDR);
        d->frame[10] = 1; /* num_buffers */
        uint32_t put = chain_scatter(c, 0, d->frame, (uint32_t)(len + NET_HDR));
        vq_push(d, q, c->head, put);
        d->bytes_in += len;
        any = 1;
    }
    if (any) vq_interrupt(d);
}

static void net_notify(VirtioDev *d, uint32_t queue) {
    if (queue == 0) { net_deliver(d); return; }
    Chain *c = &d->chain;
    Vq *q = &d->q[1];
    while (vq_pop(d, q, c) == 1) {
        uint32_t n = chain_gather(c, NET_HDR, d->frame, 65536 + NET_HDR);
        if (n) us_net_send(d->net, d->frame, n);
        d->bytes_out += n;
        vq_push(d, q, c->head, 0);
    }
    vq_interrupt(d);
}

static void hv_net_ready(void *arg) {
    VirtioDev *d = arg;
    pthread_mutex_lock(&d->lock);
    if (d->status & 4) net_deliver(d);
    pthread_mutex_unlock(&d->lock);
}

static int net_add(HvMachine *m, int host_loopback) {
    VirtioDev *d = virtio_add(m, "virtio-net", 1, 2, 1ull << 5, net_notify); /* MAC */
    if (!d || !(d->frame = malloc(65536 + 2 * NET_HDR))) return -1;
    us_net_mac(d->config);
    d->config_len = 6;
    if (!(d->net = us_net_create(host_loopback, hv_net_ready, d))) { hv_err("cannot start the network"); return -1; }
    return 0;
}

/* 9P: one device per share, its tag the share's name; jit/unkernel_host.c's server answers */
static void nine_notify(VirtioDev *d, uint32_t queue) {
    Chain *c = &d->chain;
    Vq *q = &d->q[queue];
    Conn *k = &d->nine;
    while (vq_pop(d, q, c) == 1) {
        k->in.n = 0;
        k->out.n = k->out_at = 0;
        uint32_t used = 0;
        if (c->out_bytes <= NINE_MSIZE) {
            if (k->in.cap < c->out_bytes) {
                uint8_t *p = realloc(k->in.p, c->out_bytes);
                if (p) { k->in.p = p; k->in.cap = c->out_bytes; }
            }
            if (k->in.cap >= c->out_bytes) {
                k->in.n = chain_gather(c, 0, k->in.p, c->out_bytes);
                if (!nine_serve(&d->m->nine_sb, k) && k->out.n <= c->in_bytes)
                    used = chain_scatter(c, 0, k->out.p, (uint32_t)k->out.n);
            }
        }
        d->requests++;
        d->bytes_in += c->out_bytes;
        d->bytes_out += used;
        vq_push(d, q, c->head, used);
    }
    vq_interrupt(d);
}

static int nine_add(HvMachine *m, const Mount *mount) {
    VirtioDev *d = virtio_add(m, "virtio-9p", 9, 1, 1ull << 0, nine_notify); /* MOUNT_TAG */
    if (!d) return -1;
    d->nine.msize = NINE_MSIZE;
    uint16_t len = (uint16_t)strlen(mount->name);
    memcpy(d->config, &len, 2);
    memcpy(d->config + 2, mount->name, len);
    d->config_len = 2u + len;
    return 0;
}

/* rng: the host's random numbers */
static void rng_notify(VirtioDev *d, uint32_t queue) {
    Chain *c = &d->chain;
    Vq *q = &d->q[queue];
    while (vq_pop(d, q, c) == 1) {
        for (uint32_t i = 0; i < c->nin; i++) arc4random_buf(c->in[i].p, c->in[i].len);
        vq_push(d, q, c->head, c->in_bytes);
    }
    vq_interrupt(d);
}

/* ---- MMIO, PSCI and the vCPU threads ---- */
static uint64_t mmio(HvCpu *cpu, uint64_t ipa, int write, uint64_t val, int size) {
    HvMachine *m = cpu->m;
    if (ipa >= HV_UART_BASE && ipa < HV_UART_BASE + 0x1000) return uart_access(m, ipa - HV_UART_BASE, write, val);
    if (ipa >= HV_DEV_BASE && ipa < HV_DEV_BASE + 0x1000) {
        if (write && ipa == HV_DEV_BASE) {
            char why[64];
            snprintf(why, sizeof why, "the guest powered off with status %u", (uint32_t)val);
            hv_stop(m, (uint32_t)val & 0xff, why);
        } else if (write && ipa == HV_DEV_BASE + 4 && !m->t_ready) m->t_ready = now_ms();
        return 0;
    }
    if (ipa >= HV_VIRTIO_BASE && ipa < HV_VIRTIO_BASE + m->ndev * HV_VIRTIO_STRIDE) {
        uint64_t i = (ipa - HV_VIRTIO_BASE) / HV_VIRTIO_STRIDE;
        return virtio_access(&m->dev[i], ipa - HV_VIRTIO_BASE - i * HV_VIRTIO_STRIDE, write, val, size);
    }
    if (m->verbose) hv_err("cpu %u: %s of %d bytes at 0x%llx, nothing there", cpu->index, write ? "write" : "read", size, ipa);
    return 0;
}

enum {
    PSCI_VERSION = 0x84000000u, PSCI_CPU_SUSPEND = 0xc4000001u, PSCI_CPU_OFF = 0x84000002u, PSCI_CPU_ON = 0xc4000003u,
    PSCI_AFFINITY_INFO = 0xc4000004u, PSCI_MIGRATE_INFO_TYPE = 0x84000006u, PSCI_SYSTEM_OFF = 0x84000008u,
    PSCI_SYSTEM_RESET = 0x84000009u, PSCI_FEATURES = 0x8400000au, SMCCC_VERSION = 0x80000000u,
};
#define PSCI_NOT_SUPPORTED ((uint64_t)-1)
#define PSCI_INVALID ((uint64_t)-2)
#define PSCI_ALREADY_ON ((uint64_t)-4)

static HvCpu *cpu_by_mpidr(HvMachine *m, uint64_t mpidr) {
    for (uint32_t i = 0; i < m->ncpus; i++)
        if ((cpu_mpidr(i) & 0xff00ffffffull) == (mpidr & 0xff00ffffffull)) return &m->cpu[i];
    return NULL;
}

/* Returns 1 when this CPU has turned itself off. */
static int psci(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    uint64_t x[4];
    for (int i = 0; i < 4; i++) hv_vcpu_get_reg(cpu->id, (hv_reg_t)(HV_REG_X0 + i), &x[i]);
    uint32_t fn = (uint32_t)x[0];
    uint64_t r = PSCI_NOT_SUPPORTED;
    int off = 0;
    HvCpu *t;
    switch (fn) {
    case PSCI_VERSION: r = 0x10000; break; /* 1.0 */
    case SMCCC_VERSION: r = 0x10001; break;
    case PSCI_MIGRATE_INFO_TYPE: r = 2; break;
    case PSCI_FEATURES: {
        uint32_t q = (uint32_t)x[1];
        r = q == PSCI_VERSION || q == PSCI_CPU_OFF || q == PSCI_CPU_ON || q == PSCI_AFFINITY_INFO || q == PSCI_SYSTEM_OFF ||
                    q == PSCI_SYSTEM_RESET || q == PSCI_MIGRATE_INFO_TYPE || q == PSCI_FEATURES
                ? 0 : PSCI_NOT_SUPPORTED;
        break;
    }
    case PSCI_CPU_ON:
        pthread_mutex_lock(&m->lock);
        if (!(t = cpu_by_mpidr(m, x[1]))) r = PSCI_INVALID;
        else if (t->on) r = PSCI_ALREADY_ON;
        else {
            t->entry = x[2];
            t->context = x[3];
            t->on = 1;
            pthread_cond_broadcast(&m->cond);
            r = 0;
        }
        pthread_mutex_unlock(&m->lock);
        break;
    case PSCI_AFFINITY_INFO:
        pthread_mutex_lock(&m->lock);
        r = (t = cpu_by_mpidr(m, x[1])) ? (t->on ? 0 : 1) : PSCI_INVALID;
        pthread_mutex_unlock(&m->lock);
        break;
    case PSCI_CPU_OFF:
        pthread_mutex_lock(&m->lock);
        cpu->on = 0;
        pthread_mutex_unlock(&m->lock);
        off = 1;
        r = 0;
        break;
    case PSCI_SYSTEM_OFF: hv_stop(m, 0, "the guest powered off"); r = 0; break;
    case PSCI_SYSTEM_RESET: hv_stop(m, EXIT_HOST, "the guest asked for a reset (a kernel panic?)"); r = 0; break;
    default: break;
    }
    hv_vcpu_set_reg(cpu->id, HV_REG_X0, r);
    return off;
}

static int cpu_start(HvCpu *cpu, uint64_t pc, uint64_t x0) {
    HV_CHECK(hv_vcpu_set_reg(cpu->id, HV_REG_PC, pc));
    HV_CHECK(hv_vcpu_set_reg(cpu->id, HV_REG_X0, x0));
    for (int i = 1; i < 4; i++) HV_CHECK(hv_vcpu_set_reg(cpu->id, (hv_reg_t)(HV_REG_X0 + i), 0));
    HV_CHECK(hv_vcpu_set_reg(cpu->id, HV_REG_CPSR, 0x3c5)); /* EL1h, interrupts masked */
    HV_CHECK(hv_vcpu_set_sys_reg(cpu->id, HV_SYS_REG_SCTLR_EL1, 0x30d00800)); /* MMU and caches off */
    return 0;
}

static void hv_advance(HvCpu *cpu) {
    uint64_t pc;
    hv_vcpu_get_reg(cpu->id, HV_REG_PC, &pc);
    hv_vcpu_set_reg(cpu->id, HV_REG_PC, pc + 4);
}

static void set_x(HvCpu *cpu, uint32_t reg, uint64_t v) {
    if (reg < 31) hv_vcpu_set_reg(cpu->id, (hv_reg_t)(HV_REG_X0 + reg), v);
}

static uint64_t get_x(HvCpu *cpu, uint32_t reg) {
    uint64_t v = 0;
    if (reg < 31) hv_vcpu_get_reg(cpu->id, (hv_reg_t)(HV_REG_X0 + reg), &v);
    return v;
}

/* Runs the vCPU until it is turned off or the machine stops. -1: a fault this host cannot handle. */
static int cpu_loop(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    for (;;) {
        if (atomic_load(&m->stop)) return 0;
        hv_return_t r = hv_vcpu_run(cpu->id);
        if (r != HV_SUCCESS) { hv_err("cpu %u: hv_vcpu_run failed: 0x%x", cpu->index, (unsigned)r); return -1; }
        cpu->exits++;
        const hv_vcpu_exit_t *e = cpu->exit;
        if (e->reason == HV_EXIT_REASON_CANCELED) continue;
        if (e->reason == HV_EXIT_REASON_VTIMER_ACTIVATED) {
            /* The framework's GIC takes the timer's interrupt itself; this exit only says it fired. */
            cpu->vtimer++;
            hv_vcpu_set_vtimer_mask(cpu->id, false);
            continue;
        }
        if (e->reason != HV_EXIT_REASON_EXCEPTION) { hv_err("cpu %u: exit reason %u", cpu->index, e->reason); return -1; }
        uint64_t esr = e->exception.syndrome;
        uint32_t ec = (uint32_t)(esr >> 26) & 0x3f;
        switch (ec) {
        case 0x16: /* HVC */
            cpu->hvc++;
            if (psci(cpu)) return 0;
            break;
        case 0x17: /* SMC */
            cpu->hvc++;
            hv_advance(cpu);
            if (psci(cpu)) return 0;
            break;
        case 0x18: { /* MSR, MRS: registers the framework leaves to the host (debug, PMU) read as 0 */
            cpu->sysreg++;
            if (esr & 1) set_x(cpu, (uint32_t)(esr >> 5) & 31, 0);
            hv_advance(cpu);
            break;
        }
        case 0x24: { /* data abort: MMIO */
            cpu->mmio++;
            if (!(esr & (1u << 24))) {
                uint64_t pc;
                hv_vcpu_get_reg(cpu->id, HV_REG_PC, &pc);
                hv_err("cpu %u: access to 0x%llx at pc 0x%llx that cannot be emulated (esr 0x%llx)", cpu->index,
                       e->exception.physical_address, pc, esr);
                return -1;
            }
            int size = 1 << ((esr >> 22) & 3), wnr = (esr >> 6) & 1, sse = (esr >> 21) & 1, sf = (esr >> 15) & 1;
            uint32_t reg = (uint32_t)(esr >> 16) & 31;
            uint64_t mask = size == 8 ? ~0ull : (1ull << (8 * size)) - 1;
            if (wnr) mmio(cpu, e->exception.physical_address, 1, get_x(cpu, reg) & mask, size);
            else {
                uint64_t v = mmio(cpu, e->exception.physical_address, 0, 0, size) & mask;
                if (sse && size < 8 && (v >> (8 * size - 1)) & 1) v |= ~mask;
                if (!sf) v &= 0xffffffffull;
                set_x(cpu, reg, v);
            }
            hv_advance(cpu);
            break;
        }
        case 0x01: /* WFI, WFE: the framework's GIC waits for interrupts itself; seen only as a hint */
            cpu->wfi++;
            hv_advance(cpu);
            break;
        default: {
            uint64_t pc;
            hv_vcpu_get_reg(cpu->id, HV_REG_PC, &pc);
            hv_err("cpu %u: unexpected exception class 0x%x (esr 0x%llx) at pc 0x%llx, address 0x%llx", cpu->index, ec, esr, pc,
                   e->exception.physical_address);
            return -1;
        }
        }
    }
}

static void *hv_cpu_thread(void *arg) {
    HvCpu *cpu = arg;
    HvMachine *m = cpu->m;
    /* A vCPU is a guest's whole CPU: ask for the cores and clock of interactive work. */
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    hv_return_t r = hv_vcpu_create(&cpu->id, &cpu->exit, NULL);
    if (r == HV_SUCCESS) r = hv_vcpu_set_sys_reg(cpu->id, HV_SYS_REG_MPIDR_EL1, cpu->mpidr);
    pthread_mutex_lock(&m->lock);
    cpu->created = r == HV_SUCCESS ? 1 : -1;
    pthread_cond_broadcast(&m->cond);
    pthread_mutex_unlock(&m->lock);
    if (r != HV_SUCCESS) {
        hv_err("cpu %u: hv_vcpu_create failed: 0x%x", cpu->index, (unsigned)r);
        hv_stop(m, EXIT_HOST, "a vCPU could not be created");
        return NULL;
    }
    for (;;) {
        pthread_mutex_lock(&m->lock);
        while (!cpu->on && !atomic_load(&m->stop)) pthread_cond_wait(&m->cond, &m->lock);
        uint64_t entry = cpu->entry, context = cpu->context;
        pthread_mutex_unlock(&m->lock);
        if (atomic_load(&m->stop)) break;
        if (cpu->index == 0 && !m->t_kernel) m->t_kernel = now_ms();
        if (cpu_start(cpu, entry, context) || cpu_loop(cpu)) {
            char why[96];
            snprintf(why, sizeof why, "vCPU %u stopped on a fault this host cannot handle", cpu->index);
            hv_stop(m, EXIT_HOST, why);
            break;
        }
    }
    hv_vcpu_destroy(cpu->id);
    return NULL;
}

/* ---- loading: kernel Image, initramfs (+ the command and shares), device tree ---- */
static uint8_t *slurp(const char *path, size_t *len) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st;
    uint8_t *p = NULL;
    if (fd >= 0 && !fstat(fd, &st) && (p = malloc((size_t)st.st_size + 1)) && !read_at(fd, p, (size_t)st.st_size, 0))
        *len = (size_t)st.st_size;
    else { free(p); p = NULL; }
    if (fd >= 0) close(fd);
    return p;
}

static int cpio_add(Buffer *b, const char *name, const void *data, size_t len, uint32_t mode) {
    char h[111];
    static const uint8_t pad[4];
    size_t nlen = strlen(name) + 1;
    snprintf(h, sizeof h, "070701%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X", 0u, mode, 0u, 0u, 1u, 0u, (uint32_t)len,
             0u, 0u, 0u, 0u, (uint32_t)nlen, 0u);
    if (buffer_add(b, h, 110) || buffer_add(b, name, nlen) || ((b->n & 3) && buffer_add(b, pad, 4 - (b->n & 3)))) return -1;
    if (len && buffer_add(b, data, len)) return -1;
    if ((b->n & 3) && buffer_add(b, pad, 4 - (b->n & 3))) return -1;
    return 0;
}

typedef struct {
    const char *kernel, *initrd, *cmd, *append;
    const char *disks[MAX_DISKS];
    uint32_t ndisks;
    Mount mounts[16];
    uint32_t nmounts, cpus;
    uint64_t mem_mib;
    int net, verbose, shell;
    double timeout_s;
} HvOptions;

static void *watchdog(void *arg) {
    HvMachine *m = &machine;
    double deadline = now_ms() + *(double *)arg * 1000.0;
    while (!atomic_load(&m->stop)) {
        if (now_ms() >= deadline) { hv_stop(m, EXIT_TIMEOUT, "timeout"); break; }
        if (quit_flag) { hv_stop(m, 128u + (uint32_t)quit_flag, "stopped by a signal"); break; }
        usleep(20000);
    }
    return NULL;
}

static void *console_thread(void *arg) {
    HvMachine *m = &machine;
    int raw = *(int *)arg;
    uint8_t buf[256];
    while (!atomic_load(&m->stop)) {
        struct pollfd p = {.fd = STDIN_FILENO, .events = POLLIN};
        int n = poll(&p, 1, 50);
        if (n <= 0) continue;
        ssize_t got = read(STDIN_FILENO, buf, sizeof buf);
        if (got <= 0) break;
        if (raw && memchr(buf, 0x1d, (size_t)got)) { hv_stop(m, 0, "Ctrl-] ended the machine"); break; } /* Ctrl-] */
        uart_input(m, buf, (size_t)got);
    }
    return NULL;
}

static int hv_run(HvOptions *o) {
    HvMachine *m = &machine;
    m->t_start = now_ms();
    m->ncpus = o->cpus;
    m->verbose = o->verbose;
    m->ram_bytes = o->mem_mib << 20;
    pthread_mutex_init(&m->lock, NULL);
    pthread_cond_init(&m->cond, NULL);
    pthread_mutex_init(&m->uart.lock, NULL);

    size_t kernel_len = 0, initrd_len = 0;
    uint8_t *kernel = slurp(o->kernel, &kernel_len), *initrd = slurp(o->initrd, &initrd_len);
    if (!kernel || kernel_len < 64 || get_u32(kernel + 56) != 0x644d5241u) { hv_err("%s: not an arm64 Linux Image (tools/build_hv.sh kernel)", o->kernel); return EXIT_HOST; }
    if (!initrd) { hv_err("%s: %s (tools/build_hv.sh initrd)", o->initrd, strerror(errno)); return EXIT_HOST; }
    uint64_t text_offset, image_size;
    memcpy(&text_offset, kernel + 8, 8);
    memcpy(&image_size, kernel + 16, 8);
    if (!image_size) image_size = kernel_len;

    /* The devices: disks first, so that the root is /dev/vda. */
    for (uint32_t i = 0; i < o->ndisks; i++)
        if (blk_add(m, o->disks[i])) return EXIT_HOST;
    if (o->net && net_add(m, o->net == 2)) return EXIT_HOST;
    m->nine_opt.mounts = o->mounts;
    m->nine_opt.nmounts = o->nmounts;
    m->nine_sb.o = &m->nine_opt;
    for (uint32_t i = 0; i < o->nmounts; i++)
        if (nine_add(m, &o->mounts[i])) return EXIT_HOST;
    if (!virtio_add(m, "virtio-rng", 4, 1, 0, rng_notify)) return EXIT_HOST;

    /* The initramfs, and after it a second archive: the command and the shares. */
    Buffer rd = {0}, extra = {0};
    static const uint8_t zero[4];
    if (buffer_add(&rd, initrd, initrd_len) || ((rd.n & 3) && buffer_add(&rd, zero, 4 - (rd.n & 3)))) return EXIT_HOST;
    free(initrd);
    if (o->cmd && cpio_add(&rd, "hv/cmd", o->cmd, strlen(o->cmd), 0100644)) return EXIT_HOST;
    for (uint32_t i = 0; i < o->nmounts; i++) {
        char line[700];
        int n = snprintf(line, sizeof line, "%s %s %s\n", o->mounts[i].name, o->mounts[i].guest, o->mounts[i].read_only ? "ro" : "rw");
        if (buffer_add(&extra, line, (size_t)n)) return EXIT_HOST;
    }
    if (extra.n && cpio_add(&rd, "hv/mounts", extra.p, extra.n, 0100644)) return EXIT_HOST;
    if (cpio_add(&rd, "TRAILER!!!", NULL, 0, 0)) return EXIT_HOST;
    buffer_free(&extra);

    /* RAM: kernel at 2 MiB, the device tree in the last 2 MiB, the initramfs below it. */
    uint64_t kernel_at = HV_RAM_BASE + KERNEL_OFFSET + text_offset;
    uint64_t dtb_at = HV_RAM_BASE + m->ram_bytes - (2ull << 20);
    uint64_t initrd_at = (dtb_at - rd.n) & ~0xfffull;
    if (m->ram_bytes < (64ull << 20) || initrd_at < kernel_at + image_size + (16ull << 20)) {
        hv_err("--mem %llu MiB is too little for this kernel and initramfs", o->mem_mib);
        return EXIT_HOST;
    }
    m->ram = mmap(NULL, m->ram_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (m->ram == MAP_FAILED) { hv_err("cannot reserve %llu MiB of guest RAM", o->mem_mib); return EXIT_HOST; }
    memcpy(guest(m, kernel_at, kernel_len), kernel, kernel_len);
    memcpy(guest(m, initrd_at, rd.n), rd.p, rd.n);
    free(kernel);

    char cmdline[2048];
    struct timespec wall;
    clock_gettime(CLOCK_REALTIME, &wall);
    char tty[48] = "";
    struct winsize ws;
    if (!o->cmd && isatty(STDIN_FILENO) && !ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) && ws.ws_row && ws.ws_col)
        snprintf(tty, sizeof tty, "hv.tty=%ux%u ", ws.ws_row, ws.ws_col);
    snprintf(cmdline, sizeof cmdline, "console=ttyAMA0 rdinit=/init panic=-1 hv.time=%lld %s%s%s", (long long)wall.tv_sec, tty,
             o->verbose ? "" : "quiet loglevel=1 ", o->append ? o->append : "");
    Buffer dtb = {0};
    if (build_fdt(m, cmdline, initrd_at, rd.n, &dtb) || dtb.n > (2u << 20)) { hv_err("cannot build the device tree"); return EXIT_HOST; }
    memcpy(guest(m, dtb_at, dtb.n), dtb.p, dtb.n);
    buffer_free(&dtb);
    size_t initramfs_bytes = rd.n;
    buffer_free(&rd);

    /* The VM: 40-bit physical addresses, the framework's GICv3, then the vCPUs. */
    hv_vm_config_t config = hv_vm_config_create();
    uint32_t ipa = 0;
    hv_vm_config_get_max_ipa_size(&ipa);
    if (ipa > 40) ipa = 40;
    hv_vm_config_set_ipa_size(config, ipa);
    hv_return_t r = hv_vm_create(config);
    if (r != HV_SUCCESS) {
        hv_err("hv_vm_create failed: 0x%x. Is the binary signed with com.apple.security.hypervisor "
               "(desktop/cleverbox_hv.entitlements)?", (unsigned)r);
        return EXIT_HOST;
    }
    hv_gic_config_t gic = hv_gic_config_create();
    hv_gic_config_set_distributor_base(gic, HV_GICD_BASE);
    hv_gic_config_set_redistributor_base(gic, HV_GICR_BASE);
    if ((r = hv_gic_create(gic)) != HV_SUCCESS) { hv_err("hv_gic_create failed: 0x%x", (unsigned)r); return EXIT_HOST; }
    if ((r = hv_vm_map(m->ram, HV_RAM_BASE, m->ram_bytes, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC)) != HV_SUCCESS) {
        hv_err("hv_vm_map failed: 0x%x", (unsigned)r);
        return EXIT_HOST;
    }
    m->t_vm = now_ms();

    if (o->verbose)
        hv_err("%u vCPUs, %llu MiB at 0x%llx, kernel %zu bytes at 0x%llx, initramfs %zu bytes, %u devices, IPA %u bits",
               m->ncpus, o->mem_mib, HV_RAM_BASE, kernel_len, kernel_at, initramfs_bytes, m->ndev, ipa);
    for (uint32_t i = 0; i < m->ncpus; i++) {
        HvCpu *c = &m->cpu[i];
        *c = (HvCpu){.m = m, .index = i, .mpidr = cpu_mpidr(i)};
        if (i == 0) { c->on = 1; c->entry = kernel_at; c->context = dtb_at; }
        if (pthread_create(&c->thread, NULL, hv_cpu_thread, c)) { hv_err("cannot start a vCPU thread"); return EXIT_HOST; }
        /* Created one after the other: the framework gives redistributors in creation order. */
        pthread_mutex_lock(&m->lock);
        while (!c->created) pthread_cond_wait(&m->cond, &m->lock);
        pthread_mutex_unlock(&m->lock);
    }

    int raw = 0;
    pthread_t console, dog;
    if (!o->cmd && isatty(STDIN_FILENO)) { tty_raw(); raw = 1; }
    else {
        struct sigaction sa = {.sa_handler = on_signal};
        sigemptyset(&sa.sa_mask);
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGTERM, &sa, NULL);
        sigaction(SIGHUP, &sa, NULL);
    }
    double timeout = o->timeout_s > 0 ? o->timeout_s : 1e12;
    pthread_create(&dog, NULL, watchdog, &timeout);
    if (!o->cmd) pthread_create(&console, NULL, console_thread, &raw);
    for (uint32_t i = 0; i < m->ncpus; i++) pthread_join(m->cpu[i].thread, NULL);
    hv_stop(m, EXIT_HOST, "every vCPU stopped");
    pthread_join(dog, NULL);
    if (!o->cmd) pthread_join(console, NULL);
    tty_restore();

    uint32_t code = atomic_load(&m->exit_code);
    uint64_t exits = 0, mmio_n = 0, hvc = 0, sysreg = 0, vtimer = 0, wfi = 0;
    for (uint32_t i = 0; i < m->ncpus; i++) {
        exits += m->cpu[i].exits; mmio_n += m->cpu[i].mmio; hvc += m->cpu[i].hvc;
        sysreg += m->cpu[i].sysreg; vtimer += m->cpu[i].vtimer; wfi += m->cpu[i].wfi;
    }
    fprintf(stderr, "\n=== cleverbox hv stats ===\n");
    fprintf(stderr, "  exec mode:      hv (Hypervisor.framework, %u vCPUs, %llu MiB guest RAM)\n", m->ncpus, o->mem_mib);
    fprintf(stderr, "  VM ready:       %.2f ms after the process started\n", m->t_vm - m->t_start);
    if (m->t_ready) fprintf(stderr, "  boot-to-prompt: %.2f ms (kernel entry to the guest's ready mark)\n", m->t_ready - m->t_kernel);
    if (m->t_ready) fprintf(stderr, "  command:        %.2f ms\n", m->t_end - m->t_ready);
    fprintf(stderr, "  total wall:     %.2f ms\n", m->t_end - m->t_start);
    fprintf(stderr, "  vCPU exits:     %llu (MMIO %llu, PSCI %llu, sysreg %llu, vtimer %llu, WFI %llu)\n", exits, mmio_n, hvc, sysreg,
            vtimer, wfi);
    for (uint32_t i = 0; i < m->ndev; i++) {
        VirtioDev *d = &m->dev[i];
        if (d->device_id == 1) continue;
        if (d->requests) fprintf(stderr, "  %-15s %llu requests, %.1f MiB in, %.1f MiB out\n", d->kind, d->requests,
                                  (double)d->bytes_in / 1048576.0, (double)d->bytes_out / 1048576.0);
    }
    for (uint32_t i = 0; i < m->ndev; i++) {
        VirtioDev *d = &m->dev[i];
        if (d->device_id != 1) continue;
        UsNetStats s = {0};
        us_net_destroy(d->net, &s);
        fprintf(stderr, "  network:        %llu TCP connections, %llu UDP flows, %llu DNS queries; %llu frames out, %llu in, %llu dropped\n",
                s.tcp, s.udp, s.dns, s.tx_frames, s.rx_frames, s.dropped);
    }
    fprintf(stderr, "  peak RSS:       %.2f MiB\n", peak_rss_mib());
    fprintf(stderr, "  exit code:      %u%s%s\n", code, m->why[0] ? " - " : "", m->why);
    return (int)code;
}

/* ---- command line ---- */
static void hv_usage(FILE *f, const char *self) {
    fprintf(f,
"Usage: %s [--exec-mode hv] [options]          arm64 Linux on Hypervisor.framework\n"
"       %s --exec-mode wasm UNKERNEL_WASM [...]  unkernel.wasm on the cleverWASM JIT (out/unkernel_host)\n"
"\n"
"  --cpus N                vCPUs, 1 to %u (default 1)\n"
"  --mem MIB               guest RAM (default 4096)\n"
"  --disk FILE[:rw]        a disk, read-only by default; the first is the root, an EROFS image\n"
"                          (default ~/.cache/clever-wasm/omarchy/omarchy-arm64.erofs)\n"
"  --mount HOST:/GUEST[:ro] share a host directory over virtio-9p (repeatable)\n"
"  --net[=host]            eth0 through this host's user-mode network (jit/unkernel_net.c);\n"
"                          =host lets the guest reach this host's 127.0.0.1 at 10.0.2.2\n"
"  --cmd COMMAND           run COMMAND with bash in the Omarchy root, then power off with its status\n"
"  --shell                 an interactive shell (the default without --cmd); Ctrl-] ends it\n"
"  --append ARGS           more kernel command line\n"
"  --timeout S             stop the machine after S seconds (exit 124)\n"
"  --kernel IMAGE          arm64 Linux Image (default ~/.cache/clever-wasm/hv/Image)\n"
"  --initrd FILE           initramfs (default ~/.cache/clever-wasm/hv/initrd.cpio.gz)\n"
"  --verbose               the kernel's messages and the VMM's notes\n"
"\n"
"tools/build_hv.sh builds the kernel, the initramfs and this binary. docs/CLEVERBOX_HYPERVISOR.md\n",
            self, self, HV_MAX_CPUS);
}

int cw_hv_main(int argc, char **argv) {
    const char *mode = "hv";
    int rest = 0;
    char **args = calloc((size_t)argc + 1, sizeof *args);
    if (!args) return EXIT_HOST;
    args[rest++] = argv[0];
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--exec-mode") && i + 1 < argc) mode = argv[++i];
        else if (!strncmp(argv[i], "--exec-mode=", 12)) mode = argv[i] + 12;
        else args[rest++] = argv[i];
    }
    if (!strcmp(mode, "wasm")) return unkernel_host_main(rest, args);
    if (strcmp(mode, "hv")) { hv_err("--exec-mode %s: hv or wasm", mode); return 2; }

    static char kernel[PATH_MAX], initrd[PATH_MAX], disk[PATH_MAX];
    const char *home = getenv("HOME"), *xdg = getenv("XDG_CACHE_HOME");
    char cache[PATH_MAX];
    if (xdg && *xdg) snprintf(cache, sizeof cache, "%s/clever-wasm", xdg);
    else snprintf(cache, sizeof cache, "%s/.cache/clever-wasm", home ? home : ".");
    snprintf(kernel, sizeof kernel, "%s/hv/Image", cache);
    snprintf(initrd, sizeof initrd, "%s/hv/initrd.cpio.gz", cache);
    snprintf(disk, sizeof disk, "%s/omarchy/omarchy-arm64.erofs", cache);
    HvOptions o = {.kernel = kernel, .initrd = initrd, .cpus = 1, .mem_mib = 4096};
    for (int i = 1; i < rest; i++) {
        const char *a = args[i], *v = i + 1 < rest ? args[i + 1] : NULL;
        int takes = !strcmp(a, "--cpus") || !strcmp(a, "--mem") || !strcmp(a, "--disk") || !strcmp(a, "--mount") ||
                    !strcmp(a, "--cmd") || !strcmp(a, "--append") || !strcmp(a, "--timeout") || !strcmp(a, "--kernel") ||
                    !strcmp(a, "--initrd");
        if (takes && !v) { hv_err("%s needs a value", a); return 2; }
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) { hv_usage(stdout, args[0]); return 0; }
        else if (!strcmp(a, "--cpus")) o.cpus = (uint32_t)strtoul(v, NULL, 10);
        else if (!strcmp(a, "--mem")) o.mem_mib = strtoull(v, NULL, 10);
        else if (!strcmp(a, "--disk")) {
            if (o.ndisks == MAX_DISKS) { hv_err("at most %u disks", MAX_DISKS); return 2; }
            o.disks[o.ndisks++] = v;
        } else if (!strcmp(a, "--mount")) {
            if (o.nmounts == 16) { hv_err("at most 16 mounts"); return 2; }
            if (parse_mount(v, &o.mounts[o.nmounts], o.nmounts)) return 2;
            o.nmounts++;
        } else if (!strcmp(a, "--cmd")) o.cmd = v;
        else if (!strcmp(a, "--append")) o.append = v;
        else if (!strcmp(a, "--timeout")) o.timeout_s = strtod(v, NULL);
        else if (!strcmp(a, "--kernel")) o.kernel = v;
        else if (!strcmp(a, "--initrd")) o.initrd = v;
        else if (!strcmp(a, "--net")) o.net = 1;
        else if (!strcmp(a, "--net=host")) o.net = 2;
        else if (!strcmp(a, "--shell")) o.shell = 1;
        else if (!strcmp(a, "--verbose") || !strcmp(a, "-v")) o.verbose = 1;
        else { hv_err("unknown option %s (see --help)", a); return 2; }
        if (takes) i++;
    }
    if (o.cpus < 1 || o.cpus > HV_MAX_CPUS) { hv_err("--cpus must be 1 to %u", HV_MAX_CPUS); return 2; }
    uint32_t max = 0;
    if (hv_vm_get_max_vcpu_count(&max) == HV_SUCCESS && max && o.cpus > max) { hv_err("this Mac allows %u vCPUs", max); return 2; }
    if (o.mem_mib < 128 || o.mem_mib > (1u << 20)) { hv_err("--mem must be 128 MiB to 1 TiB"); return 2; }
    if (!o.ndisks) o.disks[o.ndisks++] = disk;
    free(args);
    return hv_run(&o);
}

int main(int argc, char **argv) { return cw_hv_main(argc, argv); }
