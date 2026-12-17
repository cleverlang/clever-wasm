/* CleverBox's third mode: arm64 Linux on Apple's Hypervisor.framework, with a desktop.
 *
 *   cleverbox-hv IMAGE --initrd CPIO --control FD [--shm FD] [--cpus N] [--mem MIB] [--display WxH]
 *                [--disk FILE]... [--append STR] [--prompt STR] [--restore FILE] [--net 0|1] [--mode hv]
 *                [--virgl FILE]
 *
 * jit/unkernel_hv.c (included below) is the machine without a picture: device tree, PSCI, GIC,
 * UART, virtio block, net and rng. This file adds what a desktop needs and the app's protocol,
 * which is the one of desktop/cleverbox_linux.c:
 *
 *   virtio-gpu     with --virgl it has 3D: the guest's OpenGL goes to virglrenderer, ANGLE and Metal, by
 *                  the code of the other modes (desktop/wasmdroid_machine.h, wasmdroid_virgl.c), on a
 *                  thread of its own. Without, 2D by jit/unkernel_host.c
 *   virtio-input   a keyboard, a mouse and a tablet (the devices 0, 1 and 2 of `ev`)
 *   virtio-console hvc0 is the guest's shell, on this process's stdin and stdout. hvc1 takes the
 *                  commands of `exec`: desktop/hv/init has the program at its other end
 *   snapshots      every register of every CPU, the GIC, the devices, and RAM as a sparse file that
 *                  a restored machine maps copy-on-write
 *
 * The kernel is another one than in the other modes (Linux 7.3.9, native, made by
 * desktop/hv/build_guest.sh), so their snapshots and this mode's are not interchangeable.
 *
 * A process has one machine. `restore` therefore runs this program again in the same process with
 * the snapshot as an open file: the sockets and the console stay. */
#include "cleverbox_frames.h"
#include "../jit/unkernel_hv.c" /* with a main of its own: this program starts at cleverbox_hv_main (-e) */
#include <mach-o/dyld.h>
#include <mach/mach_time.h>

#include "cleverbox_audit.h"
#include "cleverbox_frames.h" /* its second part */
#include "cleverbox_control.h"

/* ---- the devices this file adds ---- */
enum { INPUTS = 3, CONSOLES = 2 };
typedef struct {
    uint8_t *p;
    size_t at, n, cap;
} Queue; /* bytes that the guest has not taken yet */

typedef struct {
    VirtioDev *d;
    uint8_t select, subsel;
    InputEvent ring[1024];
    uint32_t head, tail;
} Input;

static VirtioDev *gpu, *console[CONSOLES];
static Input input[INPUTS];
static Queue typed[CONSOLES]; /* under the console's device lock */
static Sandbox gpu_sb;        /* what the GPU code of unkernel_host.c works on */
static Vcpu gpu_cpu;
static CwJitCtx gpu_ctx;
static RunOptions opt = {.prompt = " # ", .mem_mib = 4096, .cpus = 1, .display_w = 1280, .display_h = 800};
static uint64_t disk_ids[MAX_DISKS];
static uint32_t ndisks;
static double t_prompt;

static void config_changed(VirtioDev *d) {
    d->isr |= 2;
    d->generation++;
    set_spi(d->spi, 1);
}

static void note(Sandbox *sb, int what, int error) {
    (void)sb; (void)error;
    if (what != NOTE_SCREEN) return;
    if (frames_drawn && !opt.screen->width) frames_publish(); /* the picture ends without a frame */
    say("fb %u %u %u", opt.screen->width, opt.screen->width ? opt.screen->height : 0, opt.screen->stride);
}

/* virtio-gpu: a command at a time, in the order of the queue. */
static void gpu_config(void) {
    const uint32_t c[4] = {gpu_sb.dev.s.events, 0, 1, gpu_sb.dev.gl ? 2 : 0}; /* events, events to clear, scanouts, capsets */
    memcpy(gpu->config, c, sizeof c);
}

static void gpu_notify(VirtioDev *d, uint32_t queue) {
    if (gpu_sb.dev.gl) { gl_ring(gpu_sb.dev.gl); return; }
    Chain *c = &d->chain;
    Vq *q = &d->q[queue];
    int got;
    gpu_sb.dev.s.status = 4; /* display_resize() is ours below, the rest only asks whether there is a driver */
    while ((got = vq_pop(d, q, c)) == 1) {
        uint8_t small[512], *in = small, reply[GPU_REPLY] = {0};
        uint32_t len = GPU_HDR, put = 0;
        if (c->out_bytes > (8u << 20) || (c->out_bytes > sizeof small && !(in = malloc(c->out_bytes)))) { vq_push(d, q, c->head, 0); continue; }
        uint32_t n = chain_gather(c, 0, in, c->out_bytes);
        if (queue == 1) gpu_cursor(&gpu_cpu, in, n);
        else if (n >= GPU_HDR) {
            put_u32(reply, gpu_command(&gpu_cpu, in, n, reply, &len));
            if (get_u32(in + 4) & 1) { /* hand the fence back: the command is finished */
                put_u32(reply + 4, get_u32(in + 4) & 3);
                memcpy(reply + 8, in + 8, 13);
            }
            put = chain_scatter(c, 0, reply, len);
        }
        if (in != small) free(in);
        vq_push(d, q, c->head, put);
        d->requests++;
    }
    if (got < 0) hv_err("virtio-gpu: malformed request, device stopped"), q->ready = 0;
    vq_interrupt(d);
}

/* virtio-gpu with 3D. The renderer has a thread of its own, so no virtual CPU waits for it. This is
 * gl_work() of desktop/wasmdroid_machine.h on this machine's queues. Locks: the renderer's first,
 * which this thread holds while it works, then the device's, for its registers and queues. */
static int gl_queues(Gl *g) {
    VirtioDev *d = gpu;
    int did = 0;
    gpu_sb.dev.s.status = 4;
    for (uint32_t index = 0; index < 2; index++) {
        Vq *q = &d->q[index];
        while (g->nwait < 256 && !__atomic_load_n(&g->stop, __ATOMIC_RELAXED)) {
            if (g->drawing && gl_passed(g, g->hold)) gl_show(g);
            uint32_t done = 0;
            while (done < g->nwait && gl_passed(g, g->wait[done].need)) done++;
            pthread_mutex_lock(&d->lock);
            for (uint32_t i = 0; i < done; i++) vq_push(d, &d->q[g->wait[i].queue], (uint16_t)g->wait[i].head, g->wait[i].written);
            if (done) {
                vq_interrupt(d);
                memmove(g->wait, g->wait + done, (g->nwait -= done) * sizeof *g->wait);
            }
            const int got = d->status & 4 ? vq_pop(d, q, &d->chain) : 0;
            if (got < 0) d->q[0].ready = d->q[1].ready = 0;
            pthread_mutex_unlock(&d->lock);
            if (got < 0) { hv_err("virtio-gpu: malformed request, device stopped"); g->nwait = 0; return 1; }
            if (!got) break;
            did = 1;
            d->requests++;
            Chain *c = &d->chain; /* only this thread takes requests from this device */
            uint8_t small[4096], *in = small, reply[GL_REPLY] = {0};
            uint32_t len = GPU_HDR, written = 0, fenced = 0, n = 0;
            if (c->out_bytes <= (64u << 20) && (c->out_bytes <= sizeof small || (in = malloc(c->out_bytes)))) n = chain_gather(c, 0, in, c->out_bytes);
            if (index == 1) gpu_cursor(&gpu_cpu, in, n);
            else if (n >= GPU_HDR) {
                const uint32_t type = get_u32(in);
                put_u32(reply, gl_command(&gpu_cpu, g, in, n, reply, &len));
                fenced = get_u32(in + 4) & 3;
                if (fenced & 1) {
                    put_u32(reply + 4, fenced);
                    memcpy(reply + 8, in + 8, 13);
                }
                if (type == GL_FROM_HOST) fenced = 0; /* the pixels are there */
                written = chain_scatter(c, 0, reply, len);
            }
            if (in && in != small) free(in);
            /* Answered at once, but a fenced command waits for the last picture: that paces the guest
             * to what the GPU draws. Answers keep their order. */
            if (index == 0 && (g->nwait || (fenced & 1 && g->drawing && !gl_passed(g, g->hold)))) {
                g->wait[g->nwait++] = (GlAnswer){index, c->head, written, g->hold};
                continue;
            }
            pthread_mutex_lock(&d->lock);
            vq_push(d, q, c->head, written);
            vq_interrupt(d);
            pthread_mutex_unlock(&d->lock);
        }
    }
    return did;
}

/* gl_thread() of desktop/wasmdroid_machine.h, with gl_queues(). */
static void *gl_worker(void *arg) {
    Gl *g = arg;
    pthread_setname_np("gpu");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    pthread_mutex_lock(&g->lock);
    if (!gl_open(g) && g->restore) {
        if (gl_restore(g)) { hv_err("the GPU's state was not restored; the display stays as it is"); g->dead = 1; }
        g->used = 1;
    }
    blob_drop(g->restore);
    g->restore = NULL;
    for (;;) {
        if (g->save) gl_save(g);
        if (g->reset) { /* the driver starts over */
            g->reset = 0;
            if (g->used || g->dead) { wd_destroy(g->v); g->v = NULL; g->dead = g->used = 0; gl_open(g); }
        }
        if (!g->dead && g->v && wd_dead(g->v)) g->dead = 1;
        const int did = gl_queues(g), busy = g->drawing || g->nwait;
        g->quiet = !did && !busy;
        if (g->quiet && g->quiesce) pthread_cond_broadcast(&g->idle);
        pthread_mutex_unlock(&g->lock);
        pthread_mutex_lock(&g->bell_lock);
        if (!g->rung && !did) {
            if (busy) pthread_cond_timedwait_relative_np(&g->bell, &g->bell_lock, &(struct timespec){.tv_nsec = 100000});
            else pthread_cond_wait(&g->bell, &g->bell_lock);
        }
        g->rung = 0;
        pthread_mutex_unlock(&g->bell_lock);
        pthread_mutex_lock(&g->lock);
    }
    return NULL;
}

/* virtio-input: what each device can do, asked for through its configuration. */
enum { CFG_NAME = 1, CFG_IDS = 3, CFG_EV = 0x11, CFG_ABS = 0x12 };
static const char *const input_names[INPUTS] = {"CleverBox keyboard", "CleverBox mouse", "CleverBox tablet"};

static void cap_bits(uint8_t *data, uint32_t *size, uint32_t from, uint32_t to) {
    for (uint32_t b = from; b <= to; b++) data[b / 8] |= (uint8_t)(1u << (b & 7));
    if (to / 8 + 1 > *size) *size = to / 8 + 1;
}

static void input_config(uint32_t i) {
    Input *in = &input[i];
    uint8_t *c = in->d->config, *data = c + 8;
    uint32_t size = 0;
    memset(c, 0, 136);
    switch (in->select) {
    case CFG_NAME: size = (uint32_t)strlen(input_names[i]); memcpy(data, input_names[i], size); break;
    case CFG_IDS: size = 8; put_u16(data, 6); put_u16(data + 2, 0x4357); put_u16(data + 4, i + 1); put_u16(data + 6, 1); break;
    case CFG_EV:
        if (in->subsel == 1 && i == 0) cap_bits(data, &size, 1, 248);
        if (in->subsel == 1 && i == 1) cap_bits(data, &size, 0x110, 0x114);
        if (in->subsel == 1 && i == 2) cap_bits(data, &size, 0x110, 0x112);
        if (in->subsel == 2 && i == 1) { cap_bits(data, &size, 0, 1); cap_bits(data, &size, 6, 6); cap_bits(data, &size, 8, 8); cap_bits(data, &size, 11, 12); }
        if (in->subsel == 3 && i == 2) cap_bits(data, &size, 0, 1);
        break;
    case CFG_ABS:
        if (i == 2 && in->subsel < 2) { size = 20; put_u32(data + 4, 32767); }
        break;
    default: break;
    }
    c[0] = in->select;
    c[1] = in->subsel;
    c[2] = (uint8_t)size;
}

/* With the device's lock. */
static void input_deliver(Input *in) {
    VirtioDev *d = in->d;
    int any = 0;
    while (in->head != in->tail && d->q[0].ready) {
        if (vq_pop(d, &d->q[0], &d->chain) != 1) break;
        const InputEvent *e = &in->ring[in->head++ % 1024];
        uint8_t b[8];
        put_u16(b, e->type);
        put_u16(b + 2, e->code);
        put_u32(b + 4, (uint32_t)e->value);
        vq_push(d, &d->q[0], d->chain.head, chain_scatter(&d->chain, 0, b, 8));
        any = 1;
    }
    if (any) vq_interrupt(d);
}

static void input_notify(VirtioDev *d, uint32_t queue) {
    if (queue == 0) {
        for (int i = 0; i < INPUTS; i++) if (input[i].d == d) input_deliver(&input[i]);
        return;
    }
    while (vq_pop(d, &d->q[1], &d->chain) == 1) vq_push(d, &d->q[1], d->chain.head, 0); /* keyboard lights */
    vq_interrupt(d);
}

static void input_send(uint32_t i, uint32_t type, uint32_t code, int32_t value) {
    if (i >= INPUTS || type > 3 || code >= 768 || !input[i].d) return;
    Input *in = &input[i];
    pthread_mutex_lock(&in->d->lock);
    int ok = in->d->status & 4 && in->tail - in->head < 1024;
    if (type == 1 && ok) { /* a key goes down once and up once */
        uint8_t *byte = &gpu_sb.dev.s.keys[i][code / 8], bit = (uint8_t)(1u << (code & 7));
        if (!(*byte & bit) == !value) ok = 0;
        else *byte ^= bit;
    }
    if (ok) {
        in->ring[in->tail++ % 1024] = (InputEvent){(uint16_t)i, (uint16_t)type, (uint16_t)code, 0, value};
        if (type == 0 || in->tail - in->head > 900) input_deliver(in);
    }
    pthread_mutex_unlock(&in->d->lock);
}

/* virtio-console: queue 0 to the guest, queue 1 from it. */
static void console_deliver(int i) {
    VirtioDev *d = console[i];
    Queue *t = &typed[i];
    int any = 0;
    while (t->at < t->n && d->q[0].ready && vq_pop(d, &d->q[0], &d->chain) == 1) {
        size_t n = t->n - t->at;
        uint32_t put = chain_scatter(&d->chain, 0, t->p + t->at, n > 65536 ? 65536 : (uint32_t)n);
        t->at += put;
        vq_push(d, &d->q[0], d->chain.head, put);
        any = 1;
    }
    if (t->at == t->n) t->at = t->n = 0;
    if (any) vq_interrupt(d);
}

static void console_type(int i, const void *p, size_t n) {
    Queue *t = &typed[i];
    pthread_mutex_lock(&console[i]->lock);
    if (t->n + n > t->cap) {
        uint8_t *more = realloc(t->p, t->n + n + 4096);
        if (more) t->p = more, t->cap = t->n + n + 4096;
    }
    if (t->n + n <= t->cap && t->n < (8u << 20)) memcpy(t->p + t->n, p, n), t->n += n;
    if (console[i]->status & 4) console_deliver(i);
    pthread_mutex_unlock(&console[i]->lock);
}

/* Lines from the program at hvc1: "o ID BASE64" and "d ID STATUS". */
static void exec_line(const char *l) {
    unsigned id;
    int status, at = 0;
    if (sscanf(l, "o %u %n", &id, &at) == 1 && at) say("out %u %s", id, l + at);
    else if (sscanf(l, "d %u %d", &id, &status) == 2) say("done %u %d ", id, status);
}

static void console_output(int i, const uint8_t *p, size_t n) {
    if (i == 0) {
        static char tail[64];
        static size_t have;
        write_all(STDOUT_FILENO, p, n);
        const size_t want = strlen(opt.prompt);
        for (size_t k = 0; !t_prompt && k < n; k++) {
            if (have == sizeof tail) memmove(tail, tail + 1, --have);
            tail[have++] = (char)p[k];
            if (have >= want && !memcmp(tail + have - want, opt.prompt, want)) {
                t_prompt = now_ms();
                say("prompt %.3f", t_prompt - machine.t_kernel);
            }
        }
        return;
    }
    static char line[512];
    static size_t have;
    for (size_t k = 0; k < n; k++) {
        if (p[k] == '\n') { line[have] = 0; exec_line(line); have = 0; }
        else if (p[k] != '\r' && have < sizeof line - 1) line[have++] = (char)p[k];
    }
}

static void console_notify(VirtioDev *d, uint32_t queue) {
    const int i = d == console[1];
    if (queue == 0) { console_deliver(i); return; }
    while (vq_pop(d, &d->q[1], &d->chain) == 1) {
        for (uint32_t k = 0; k < d->chain.nout; k++) console_output(i, d->chain.out[k].p, d->chain.out[k].len);
        vq_push(d, &d->q[1], d->chain.head, 0);
    }
    vq_interrupt(d);
}

static void console_size(uint32_t rows, uint32_t cols) {
    VirtioDev *d = console[0];
    pthread_mutex_lock(&d->lock);
    put_u16(d->config, cols);
    put_u16(d->config + 2, rows);
    if (d->status & 4) config_changed(d);
    pthread_mutex_unlock(&d->lock);
}

static void *stdin_thread(void *arg) {
    uint8_t b[4096];
    (void)arg;
    for (ssize_t n; (n = read(STDIN_FILENO, b, sizeof b)) > 0 || (n < 0 && errno == EINTR);) if (n > 0) console_type(0, b, (size_t)n);
    return NULL;
}

/* unkernel_hv.c's registers, and the two configurations that a driver writes to. */
static uint64_t desktop_mmio(HvCpu *cpu, uint64_t ipa, int write, uint64_t val, int size) {
    HvMachine *m = cpu->m;
    if (ipa < HV_VIRTIO_BASE || ipa >= HV_VIRTIO_BASE + m->ndev * HV_VIRTIO_STRIDE) return mmio(cpu, ipa, write, val, size);
    VirtioDev *d = &m->dev[(ipa - HV_VIRTIO_BASE) / HV_VIRTIO_STRIDE];
    const uint64_t off = (ipa - HV_VIRTIO_BASE) % HV_VIRTIO_STRIDE;
    if (write && off >= VIO_CONFIG) {
        pthread_mutex_lock(&d->lock);
        if (d == gpu && off == VIO_CONFIG + 4) { gpu_sb.dev.s.events &= ~(uint32_t)val; gpu_config(); }
        for (uint32_t i = 0; i < INPUTS; i++) {
            if (input[i].d != d) continue;
            if (off == VIO_CONFIG) { input[i].select = (uint8_t)val; if (size > 1) input[i].subsel = (uint8_t)(val >> 8); }
            else if (off == VIO_CONFIG + 1) input[i].subsel = (uint8_t)val;
            input_config(i);
        }
        pthread_mutex_unlock(&d->lock);
        return 0;
    }
    if (!write && off >= 0x0b0 && off < 0x0c0) return 0xffffffffu; /* the shared memory region asked for: there is none */
    const int status = write && off == VIO_STATUS;
    Gl *g = status && !(uint32_t)val && d == gpu ? gpu_sb.dev.gl : NULL;
    if (g) { gl_lock(g); gl_reset(g); }
    if (status && !(uint32_t)val && d == gpu) {
        pthread_mutex_lock(&d->lock);
        gpu_reset(&gpu_sb);
        gpu_config();
        pthread_mutex_unlock(&d->lock);
    }
    uint64_t r = virtio_access(d, off, write, val, size);
    if (g) gl_unlock(g);
    if (status && val & 4) {
        if (d->device_id == 18) {
            uint32_t open = 0;
            for (uint32_t i = 0; i < INPUTS; i++) open |= (input[i].d && input[i].d->status & 4 ? 1u : 0u) << i;
            say("input %u", gpu_sb.dev.s.input_open = open);
        }
        for (int i = 0; i < CONSOLES; i++)
            if (d == console[i]) { pthread_mutex_lock(&d->lock); console_deliver(i); pthread_mutex_unlock(&d->lock); }
    }
    return r;
}

/* ---- CPUs: their registers, and a loop that can stand still ---- */
static const hv_sys_reg_t sys_regs[] = {
    HV_SYS_REG_SCTLR_EL1, HV_SYS_REG_CPACR_EL1, HV_SYS_REG_TTBR0_EL1, HV_SYS_REG_TTBR1_EL1, HV_SYS_REG_TCR_EL1,
    HV_SYS_REG_APIAKEYLO_EL1, HV_SYS_REG_APIAKEYHI_EL1, HV_SYS_REG_APIBKEYLO_EL1, HV_SYS_REG_APIBKEYHI_EL1,
    HV_SYS_REG_APDAKEYLO_EL1, HV_SYS_REG_APDAKEYHI_EL1, HV_SYS_REG_APDBKEYLO_EL1, HV_SYS_REG_APDBKEYHI_EL1,
    HV_SYS_REG_APGAKEYLO_EL1, HV_SYS_REG_APGAKEYHI_EL1, HV_SYS_REG_SPSR_EL1, HV_SYS_REG_ELR_EL1, HV_SYS_REG_SP_EL0,
    HV_SYS_REG_SP_EL1, HV_SYS_REG_AFSR0_EL1, HV_SYS_REG_AFSR1_EL1, HV_SYS_REG_ESR_EL1, HV_SYS_REG_FAR_EL1, HV_SYS_REG_PAR_EL1,
    HV_SYS_REG_MAIR_EL1, HV_SYS_REG_AMAIR_EL1, HV_SYS_REG_VBAR_EL1, HV_SYS_REG_CONTEXTIDR_EL1, HV_SYS_REG_TPIDR_EL1,
    HV_SYS_REG_TPIDR_EL0, HV_SYS_REG_TPIDRRO_EL0, HV_SYS_REG_CSSELR_EL1, HV_SYS_REG_MDSCR_EL1, HV_SYS_REG_CNTKCTL_EL1,
    HV_SYS_REG_CNTV_CVAL_EL0, HV_SYS_REG_CNTV_CTL_EL0,
};
static const hv_gic_icc_reg_t icc_regs[] = {
    HV_GIC_ICC_REG_SRE_EL1, HV_GIC_ICC_REG_CTLR_EL1, HV_GIC_ICC_REG_PMR_EL1, HV_GIC_ICC_REG_BPR0_EL1, HV_GIC_ICC_REG_BPR1_EL1,
    HV_GIC_ICC_REG_AP0R0_EL1, HV_GIC_ICC_REG_AP1R0_EL1, HV_GIC_ICC_REG_IGRPEN0_EL1, HV_GIC_ICC_REG_IGRPEN1_EL1,
};
enum { NX = HV_REG_CPSR - HV_REG_X0 + 1, NSYS = sizeof sys_regs / sizeof *sys_regs, NICC = sizeof icc_regs / sizeof *icc_regs };

typedef struct {
    uint32_t on, pad;
    uint64_t entry, context;
    uint64_t x[NX], sys[NSYS], icc[NICC];
    hv_simd_fp_uchar16_t v[32];
} CpuState;

static CpuState cpu_state[MAX_CPUS];
static int restored[MAX_CPUS]; /* start from cpu_state */
static uint64_t restored_count, vtimer_offset; /* the guest's counter when it was saved */
static int pausing;            /* under machine.lock, with the next two */
static int parked[MAX_CPUS];
static int gic_ready;          /* a restored GIC must be in place before any CPU runs */

static int cpu_save(HvCpu *c, CpuState *s) {
    for (int i = 0; i < NX; i++) HV_CHECK(hv_vcpu_get_reg(c->id, (hv_reg_t)(HV_REG_X0 + i), &s->x[i]));
    for (int i = 0; i < 32; i++) HV_CHECK(hv_vcpu_get_simd_fp_reg(c->id, (hv_simd_fp_reg_t)(HV_SIMD_FP_REG_Q0 + i), &s->v[i]));
    for (int i = 0; i < NSYS; i++) HV_CHECK(hv_vcpu_get_sys_reg(c->id, sys_regs[i], &s->sys[i]));
    for (int i = 0; i < NICC; i++) HV_CHECK(hv_gic_get_icc_reg(c->id, icc_regs[i], &s->icc[i]));
    HV_CHECK(hv_vcpu_get_vtimer_offset(c->id, &vtimer_offset)); /* every CPU has the same */
    return 0;
}

static int cpu_load(HvCpu *c, const CpuState *s) {
    HV_CHECK(hv_vcpu_set_vtimer_offset(c->id, vtimer_offset));
    for (int i = 0; i < NX; i++) HV_CHECK(hv_vcpu_set_reg(c->id, (hv_reg_t)(HV_REG_X0 + i), s->x[i]));
    for (int i = 0; i < 32; i++) HV_CHECK(hv_vcpu_set_simd_fp_reg(c->id, (hv_simd_fp_reg_t)(HV_SIMD_FP_REG_Q0 + i), s->v[i]));
    for (int i = 0; i < NSYS; i++) HV_CHECK(hv_vcpu_set_sys_reg(c->id, sys_regs[i], s->sys[i]));
    for (int i = 0; i < NICC; i++) HV_CHECK(hv_gic_set_icc_reg(c->id, icc_regs[i], s->icc[i]));
    return 0;
}

/* Wait here while a snapshot is taken. On the CPU's own thread, which alone may read it. */
static int cpu_pause(HvCpu *c) {
    HvMachine *m = c->m;
    int bad = 0;
    pthread_mutex_lock(&m->lock);
    if (pausing) {
        if (c->on) bad = cpu_save(c, &cpu_state[c->index]);
        parked[c->index] = bad ? -1 : 1;
        pthread_cond_broadcast(&m->cond);
        while (pausing && !atomic_load(&m->stop)) pthread_cond_wait(&m->cond, &m->lock);
        parked[c->index] = 0;
    }
    pthread_mutex_unlock(&m->lock);
    return bad;
}

static int desktop_loop(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    for (;;) {
        if (atomic_load(&m->stop)) return 0;
        if (__atomic_load_n(&pausing, __ATOMIC_ACQUIRE)) cpu_pause(cpu);
        hv_return_t r = hv_vcpu_run(cpu->id);
        if (r != HV_SUCCESS) { hv_err("cpu %u: hv_vcpu_run failed: 0x%x", cpu->index, (unsigned)r); return -1; }
        const hv_vcpu_exit_t *e = cpu->exit;
        if (e->reason == HV_EXIT_REASON_CANCELED) continue;
        if (e->reason == HV_EXIT_REASON_VTIMER_ACTIVATED) { hv_vcpu_set_vtimer_mask(cpu->id, false); continue; }
        const uint64_t esr = e->exception.syndrome;
        const uint32_t ec = e->reason == HV_EXIT_REASON_EXCEPTION ? (uint32_t)(esr >> 26) & 0x3f : 0x3f;
        switch (ec) {
        case 0x16: if (psci(cpu)) return 0; break; /* HVC */
        case 0x17: hv_advance(cpu); if (psci(cpu)) return 0; break; /* SMC */
        case 0x18: if (esr & 1) set_x(cpu, (uint32_t)(esr >> 5) & 31, 0); hv_advance(cpu); break; /* debug and PMU registers: 0 */
        case 0x01: hv_advance(cpu); break; /* WFI */
        case 0x24:
            if (esr & 1u << 24) { /* MMIO */
                const int size = 1 << ((esr >> 22) & 3);
                const uint32_t reg = (uint32_t)(esr >> 16) & 31;
                const uint64_t mask = size == 8 ? ~0ull : (1ull << (8 * size)) - 1;
                if (esr & 1u << 6) desktop_mmio(cpu, e->exception.physical_address, 1, get_x(cpu, reg) & mask, size);
                else {
                    uint64_t v = desktop_mmio(cpu, e->exception.physical_address, 0, 0, size) & mask;
                    if (esr & 1u << 21 && size < 8 && v >> (8 * size - 1) & 1) v |= ~mask;
                    set_x(cpu, reg, esr & 1u << 15 ? v : v & 0xffffffffull);
                }
                hv_advance(cpu);
                break;
            }
            __attribute__((fallthrough));
        default: {
            uint64_t pc = 0;
            hv_vcpu_get_reg(cpu->id, HV_REG_PC, &pc);
            hv_err("cpu %u: exit %u, esr 0x%llx at pc 0x%llx, address 0x%llx", cpu->index, e->reason, esr, pc, e->exception.physical_address);
            return -1;
        }
        }
    }
}

static void *desktop_cpu(void *arg) {
    HvCpu *cpu = arg;
    HvMachine *m = cpu->m;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    hv_return_t r = hv_vcpu_create(&cpu->id, &cpu->exit, NULL);
    if (r == HV_SUCCESS) r = hv_vcpu_set_sys_reg(cpu->id, HV_SYS_REG_MPIDR_EL1, cpu->mpidr);
    pthread_mutex_lock(&m->lock);
    cpu->created = r == HV_SUCCESS ? 1 : -1;
    pthread_cond_broadcast(&m->cond);
    while (!gic_ready && !atomic_load(&m->stop)) pthread_cond_wait(&m->cond, &m->lock);
    pthread_mutex_unlock(&m->lock);
    if (r != HV_SUCCESS) { hv_err("cpu %u: hv_vcpu_create failed: 0x%x", cpu->index, (unsigned)r); hv_stop(m, EXIT_HOST, "a vCPU could not be created"); return NULL; }
    while (!atomic_load(&m->stop)) {
        pthread_mutex_lock(&m->lock);
        while (!cpu->on && !pausing && !atomic_load(&m->stop)) pthread_cond_wait(&m->cond, &m->lock);
        const int on = cpu->on;
        const uint64_t entry = cpu->entry, context = cpu->context;
        pthread_mutex_unlock(&m->lock);
        if (!on) { cpu_pause(cpu); continue; }
        const int from = restored[cpu->index];
        restored[cpu->index] = 0;
        if (cpu->index == 0 && !m->t_kernel) m->t_kernel = now_ms();
        if ((from ? cpu_load(cpu, &cpu_state[cpu->index]) : cpu_start(cpu, entry, context)) || desktop_loop(cpu)) {
            hv_stop(m, EXIT_HOST, "a vCPU stopped on a fault this host cannot handle");
            break;
        }
    }
    hv_vcpu_destroy(cpu->id);
    return NULL;
}

/* ---- snapshots ---- */
#define HV_SNAP_MAGIC 0x32504e5356484243ull /* "CBHVSNP2" */
#define HV_SNAP_RAM (1u << 20)              /* where RAM begins in the file */
typedef struct {
    uint64_t magic, ram_bytes, count, disk_id[MAX_DISKS], meta_at, meta_bytes, stored, wall;
    uint32_t cpus, ndev, ndisks, display;
    uint64_t gl, gl_at, gl_bytes; /* its GPU has 3D: the renderer's state, after the rest */
} SnapFile;
typedef struct {
    uint64_t driver_features;
    uint32_t dev_sel, drv_sel, queue_sel, status, isr, generation;
    Vq q[2];
    uint8_t config[264];
} DevFile;

static pthread_mutex_t ctl_lock = PTHREAD_MUTEX_INITIALIZER; /* the next four */
static int saving, snap_fd = -1;
static char save_to[PATH_MAX];
static double asked;

typedef struct { int fd; _Atomic uint64_t next; _Atomic int64_t stored; } RamCopy;
static void *ram_writer(void *arg) {
    RamCopy *r = arg;
    const uint64_t step = 16u << 20;
    for (uint64_t at; (at = atomic_fetch_add(&r->next, step)) < machine.ram_bytes;) {
        uint64_t n = machine.ram_bytes - at < step ? machine.ram_bytes - at : step;
        int64_t k = write_sparse(r->fd, machine.ram + at, n, (off_t)(HV_SNAP_RAM + at), NULL, 0);
        if (k < 0) { atomic_store(&r->stored, INT64_MIN / 2); break; }
        atomic_fetch_add(&r->stored, k);
    }
    return NULL;
}

/* The machine stands still. */
static const char *snap_write(int fd, SnapFile *to) {
    HvMachine *m = &machine;
    SnapFile h = {.gl = gpu_sb.dev.gl != NULL, .magic = HV_SNAP_MAGIC, .ram_bytes = m->ram_bytes, .cpus = m->ncpus, .ndev = m->ndev, .ndisks = ndisks, .display = gpu != NULL,
                  .count = mach_absolute_time() - vtimer_offset, .meta_at = HV_SNAP_RAM + m->ram_bytes, .wall = (uint64_t)time(NULL)};
    memcpy(h.disk_id, disk_ids, sizeof h.disk_id);
    Buffer b = {0};
    int bad = 0;
    hv_gic_state_t gic = hv_gic_state_create();
    size_t gic_size = 0;
    if (!gic || hv_gic_state_get_size(gic, &gic_size) != HV_SUCCESS || !gic_size) return "the GIC's state cannot be read";
    void *g = malloc(gic_size);
    if (!g || hv_gic_state_get_data(gic, g) != HV_SUCCESS) { free(g); os_release(gic); return "the GIC's state cannot be read"; }
    os_release(gic);
    uint64_t size = gic_size;
    bad |= buffer_add(&b, &size, 8) || buffer_add(&b, g, gic_size);
    free(g);
    for (uint32_t i = 0; i < m->ncpus; i++) {
        cpu_state[i].on = (uint32_t)m->cpu[i].on;
        cpu_state[i].entry = m->cpu[i].entry;
        cpu_state[i].context = m->cpu[i].context;
        bad |= buffer_add(&b, &cpu_state[i], sizeof cpu_state[i]);
    }
    bad |= buffer_add(&b, &m->uart.imsc, 8);
    for (uint32_t i = 0; i < m->ndev; i++) {
        const VirtioDev *d = &m->dev[i];
        DevFile f = {.driver_features = d->driver_features, .dev_sel = d->dev_sel, .drv_sel = d->drv_sel, .queue_sel = d->queue_sel,
                     .status = d->status, .isr = d->isr, .generation = d->generation, .q = {d->q[0], d->q[1]}};
        memcpy(f.config, d->config, sizeof f.config);
        bad |= buffer_add(&b, &f, sizeof f);
    }
    bad |= buffer_add(&b, &gpu_sb.dev.s, sizeof gpu_sb.dev.s);
    for (const GpuRes *r = gpu_sb.dev.res; r; r = r->next)
        bad |= buffer_add(&b, r, sizeof *r) || buffer_add(&b, r->pages, r->npages * sizeof *r->pages);
    if (h.gl) bad |= gl_tables_save(gpu_sb.dev.gl, &b);
    h.meta_bytes = b.n;
    h.gl_at = align_up(h.meta_at + h.meta_bytes, HV_SNAP_RAM); /* it is mapped from the file */
    RamCopy ram = {.fd = fd};
    pthread_t th[8];
    int started = 0;
    if (bad || ftruncate(fd, (off_t)(h.meta_at + b.n)) || write_at(fd, b.p, b.n, (off_t)h.meta_at)) bad = 1;
    for (; !bad && started < 8; started++) if (pthread_create(&th[started], NULL, ram_writer, &ram)) break;
    if (!bad) ram_writer(&ram);
    while (started) pthread_join(th[--started], NULL);
    h.stored = (uint64_t)atomic_load(&ram.stored);
    if (atomic_load(&ram.stored) < 0) bad = 1;
    buffer_free(&b);
    *to = h;
    return bad ? strerror(errno) : NULL;
}

static void *snap_thread(void *arg) {
    HvMachine *m = &machine;
    (void)arg;
    char tmp[PATH_MAX + 32];
    if (*save_to) snprintf(tmp, sizeof tmp, "%s.%d.partial", save_to, getpid());
    else { const char *dir = getenv("TMPDIR"); snprintf(tmp, sizeof tmp, "%s/cleverbox-hv.XXXXXX", dir && *dir ? dir : "/tmp"); }
    int fd = *save_to ? open(tmp, O_RDWR | O_CREAT | O_EXCL, 0600) : mkstemp(tmp);
    if (fd >= 0 && !*save_to) unlink(tmp);
    const char *why = fd < 0 ? strerror(errno) : NULL;
    SnapFile h = {0};
    GpuBlob *blob = NULL;
    Gl *g = gpu_sb.dev.gl;
    double t = now_ms();
    if (!why) {
        pthread_mutex_lock(&m->lock);
        __atomic_store_n(&pausing, 1, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&m->cond);
        for (uint32_t i = 0; i < m->ncpus && !why;) {
            if (parked[i] > 0) { i++; continue; }
            if (parked[i] < 0) { why = "a CPU's registers cannot be read"; break; }
            if (atomic_load(&m->stop) || now_ms() - t > 5000) { why = "the CPUs did not stop"; break; }
            hv_vcpus_exit(&m->cpu[i].id, 1);
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            if ((until.tv_nsec += 2000000) >= 1000000000) until.tv_nsec -= 1000000000, until.tv_sec++;
            pthread_cond_timedwait(&m->cond, &m->lock, &until);
        }
        pthread_mutex_unlock(&m->lock);
        if (!why) { /* no CPU runs, and no other thread touches a device */
            if (g) gl_pause(g); /* it has done all that was asked */
            for (uint32_t i = 0; i < m->ndev; i++) pthread_mutex_lock(&m->dev[i].lock);
            why = snap_write(fd, &h);
            for (uint32_t i = m->ndev; i--;) pthread_mutex_unlock(&m->dev[i].lock);
            if (g) gl_resume(g, why ? NULL : (blob = blob_new())); /* it writes its state down before anything new */
        }
        pthread_mutex_lock(&m->lock);
        __atomic_store_n(&pausing, 0, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&m->cond);
        pthread_mutex_unlock(&m->lock);
    }
    const double pause = now_ms() - t;
    if (!why && g) {
        if (!blob || blob_wait(blob)) why = "the GPU's state could not be read";
        else {
            h.gl_bytes = blob->len;
            if (write_at(fd, blob->data, blob->len, (off_t)h.gl_at)) why = strerror(errno);
            h.stored += blob->len;
        }
    }
    blob_drop(blob);
    if (!why && write_at(fd, &h, sizeof h, 0)) why = strerror(errno);
    const uint64_t bytes = h.stored;
    if (!why && *save_to && rename(tmp, save_to)) why = strerror(errno);
    if (why && *save_to && fd >= 0) unlink(tmp);
    pthread_mutex_lock(&ctl_lock);
    saving = 0;
    if (!why) { if (snap_fd >= 0) close(snap_fd); snap_fd = fd; }
    else if (fd >= 0) close(fd);
    const double total = now_ms() - asked;
    pthread_mutex_unlock(&ctl_lock);
    if (why) say("error snapshot failed: %s", why);
    else {
        say("snap %.1f %llu %.1f", pause * 1e3, (unsigned long long)bytes, total * 1e3);
        if (*save_to) say("saved %.2f %llu", pause, (unsigned long long)bytes);
    }
    return NULL;
}

/* The devices and the screen of a saved machine. The same devices were added before. */
static const char *snap_load(int fd, const SnapFile *h, uint8_t **gic, uint64_t *gic_size) {
    HvMachine *m = &machine;
    static const char cut[] = "the file is damaged";
    if (h->meta_bytes > (256u << 20)) return cut;
    uint8_t *b = malloc(h->meta_bytes + 1);
    if (!b || read_at(fd, b, h->meta_bytes, (off_t)h->meta_at)) return cut;
    uint64_t at = 0;
#define TAKE(to, n) do { const uint64_t n_ = (n); if (n_ > h->meta_bytes - at) return cut; memcpy((to), b + at, n_); at += n_; } while (0)
    TAKE(gic_size, 8);
    if (*gic_size > h->meta_bytes || !(*gic = malloc(*gic_size + 1))) return cut;
    TAKE(*gic, *gic_size);
    for (uint32_t i = 0; i < m->ncpus; i++) {
        TAKE(&cpu_state[i], sizeof cpu_state[i]);
        restored[i] = m->cpu[i].on = (int)cpu_state[i].on;
        m->cpu[i].entry = cpu_state[i].entry;
        m->cpu[i].context = cpu_state[i].context;
    }
    TAKE(&m->uart.imsc, 8);
    for (uint32_t i = 0; i < m->ndev; i++) {
        VirtioDev *d = &m->dev[i];
        DevFile f;
        TAKE(&f, sizeof f);
        d->driver_features = f.driver_features;
        d->dev_sel = f.dev_sel; d->drv_sel = f.drv_sel; d->queue_sel = f.queue_sel;
        d->status = f.status; d->isr = f.isr; d->generation = f.generation;
        d->q[0] = f.q[0]; d->q[1] = f.q[1];
        for (int k = 0; k < 2; k++) if (d->q[k].num > VQ_MAX || (d->q[k].ready && !d->q[k].num)) return cut;
        memcpy(d->config, f.config, sizeof f.config);
    }
    Devices *d = &gpu_sb.dev;
    const uint32_t want_w = d->s.want_w, want_h = d->s.want_h;
    TAKE(&d->s, sizeof d->s);
    GpuRes **tail = &d->res;
    for (uint32_t i = 0; i < d->s.nres; i++) {
        GpuRes *r = malloc(sizeof *r);
        if (!r) return cut;
        TAKE(r, sizeof *r);
        r->next = NULL;
        if (!(r->pages = malloc((r->npages + 1ull) * sizeof *r->pages))) return cut;
        TAKE(r->pages, (uint64_t)r->npages * sizeof *r->pages);
        for (uint32_t k = 0; k < r->npages; k++) if (!mem_ok(&gpu_cpu, r->pages[k].addr, r->pages[k].len)) return cut;
        *tail = r;
        tail = &r->next;
    }
#undef TAKE
    if (h->gl) {
        if (gl_tables_load(&gpu_cpu, d->gl, b + at, b + h->meta_bytes)) return cut;
        GpuBlob *blob = blob_open(fd, h->gl_at, h->gl_bytes);
        if (!blob) return "the GPU's state cannot be mapped";
        gl_restore_from(d->gl, blob);
        blob_drop(blob);
    }
    free(b);
    for (uint32_t i = 0; i < INPUTS; i++) if (input[i].d) { input[i].select = input[i].d->config[0]; input[i].subsel = input[i].d->config[1]; }
    const GpuRes *r = d->s.scan_id ? gpu_res(&gpu_sb, d->s.scan_id) : NULL;
    if (gpu && r && (uint64_t)d->s.scan_w * d->s.scan_h * 4 <= SCREEN_MAX_BYTES && !gpu_scan_alloc(d)) {
        gpu_scan_mode(&gpu_sb, d->s.scan_w, d->s.scan_h);
        gpu_cursor_image(&gpu_cpu);
        d->full = 1;
        gpu_flush(&gpu_cpu, r, 0, 0, 0, 0);
    }
    if (gpu && (want_w != d->s.want_w || want_h != d->s.want_h)) { d->s.want_w = want_w; d->s.want_h = want_h; d->s.events |= 1; gpu_config(); gpu->isr |= 2; }
    return NULL;
}

/* ---- the app's commands ---- */
static char **saved_argv;
static int restore_wanted;

static void command(char *c) {
    unsigned a, b, t;
    int v = 0;
    if (sscanf(c, "ev %u %u %u %d", &a, &t, &b, &v) == 4) input_send(a, t, b, v);
    else if (sscanf(c, "size %u %u", &a, &b) == 2 && a - 1 < 1000 && b - 1 < 1000) console_size(a, b);
    else if (sscanf(c, "display %u %u", &a, &b) == 2 && a >= 64 && b >= 64 && a <= 3840 && b <= 3840 && gpu) {
        Devices *d = &gpu_sb.dev;
        pthread_mutex_lock(&gpu->lock);
        if (d->s.want_w != a || d->s.want_h != b) {
            pthread_mutex_lock(&d->lock);
            d->s.want_w = a;
            d->s.want_h = b;
            pthread_mutex_unlock(&d->lock);
            d->s.events |= 1;
            gpu_config();
            if (gpu->status & 4) config_changed(gpu);
        }
        pthread_mutex_unlock(&gpu->lock);
    } else if (sscanf(c, "exec %u %n", &a, &v) == 1 && v && c[v]) {
        size_t n = strlen(c + v);
        char *line = malloc(4 * ((n + 2) / 3) + 32);
        if (!line) { say("done %u 255 out of memory", a); return; }
        int at = sprintf(line, "%u ", a);
        base64((const uint8_t *)c + v, n, line + at);
        strcat(line, "\n");
        console_type(1, line, strlen(line));
        free(line);
    } else if (!strcmp(c, "snap") || !strncmp(c, "save /", 6)) {
        pthread_mutex_lock(&ctl_lock);
        int busy = saving;
        pthread_t th;
        if (!busy) {
            snprintf(save_to, sizeof save_to, "%s", c[1] == 'a' ? c + 5 : "");
            saving = 1;
            asked = now_ms();
            if (pthread_create(&th, NULL, snap_thread, NULL)) saving = 0, busy = 1;
            else pthread_detach(th);
        }
        pthread_mutex_unlock(&ctl_lock);
        if (busy) say("error a snapshot is still being written");
    } else if (!strncmp(c, "shot /", 6)) {
        if (!gpu || screenshot(&gpu_sb.dev, c + 5)) say("error cannot write %s", c + 5);
        else say("shot %s", c + 5);
    } else if (!strcmp(c, "stats")) {
        ExecAudit x = exec_audit();
        uint64_t blocks = 0, bytes = 0;
        for (uint32_t i = 0; i < ndisks; i++) blocks += machine.dev[i].requests, bytes += machine.dev[i].bytes_in;
        say("stats pictures %llu rss %.1f footprint %.1f blocks %llu block_bytes %llu exec_maps %u exec_pages %llu",
            (unsigned long long)gpu_sb.dev.flushes, peak_rss_mib(), footprint_mib(), (unsigned long long)blocks, (unsigned long long)bytes, x.maps,
            (unsigned long long)x.bytes >> 10);
        const Gl *g = gpu_sb.dev.gl;
        const WdStats *w = g && !g->dead && g->v ? wd_stats(g->v) : NULL;
        if (w && w->renderer[0]) say("renderer 3d %s", w->renderer);
        else say("renderer 2d");
    } else if (!strcmp(c, "restore")) {
        pthread_mutex_lock(&ctl_lock);
        restore_wanted = snap_fd >= 0 && !saving;
        pthread_mutex_unlock(&ctl_lock);
        if (restore_wanted) hv_stop(&machine, 0, "restore");
        else say("error there is no snapshot");
    } else if (!strcmp(c, "quit")) _exit(0);
}

/* One line, read a byte at a time: after a restore the next program reads on from here. */
static int read_line(char *line, size_t cap) {
    size_t n = 0;
    for (char c;;) {
        ssize_t r = read(control, &c, 1);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) _exit(0); /* the app is gone */
        if (c == '\n') { line[n] = 0; return 0; }
        if (n < cap - 1) line[n++] = c;
    }
}
static char line_buffer[65536];
static void *reader(void *arg) {
    (void)arg;
    while (!atomic_load(&machine.stop) && !read_line(line_buffer, sizeof line_buffer)) command(line_buffer);
    return NULL;
}

/* Run again with the snapshot in `fd`. The sockets and the console are inherited. */
static void run_again(void) {
    char path[PATH_MAX], fd[16];
    uint32_t n = sizeof path;
    int argc = 0;
    while (saved_argv[argc]) argc++;
    char **args = calloc((size_t)argc + 3, sizeof *args);
    if (!args || _NSGetExecutablePath(path, &n)) return;
    int k = 0;
    for (int i = 0; i < argc; i++) {
        if (i > 1 && (!strcmp(saved_argv[i], "--restore") || !strcmp(saved_argv[i], "--restore-fd"))) { i++; continue; }
        args[k++] = saved_argv[i];
    }
    fcntl(snap_fd, F_SETFD, 0);
    snprintf(fd, sizeof fd, "%d", snap_fd);
    args[k++] = (char *)"--restore-fd";
    args[k++] = fd;
    execv(path, args);
}

static int usage_error(const char *why) {
    fprintf(stderr, "cleverbox-hv: %s\nusage: cleverbox-hv IMAGE --initrd CPIO --control FD [--shm FD] [--cpus N] [--mem MIB] [--display WxH] "
                    "[--disk FILE]... [--append STR] [--prompt STR] [--restore FILE] [--net 0|1] [--virgl FILE]\n", why);
    return 2;
}

static int failed(const char *why) { say("error %s", why); return 1; }

int cleverbox_hv_main(int argc, char **argv);
int cleverbox_hv_main(int argc, char **argv) {
    HvMachine *m = &machine;
    const char *initrd_path = NULL, *append = "", *restore = NULL, *disk[MAX_DISKS];
    int shm = -1, restore_fd = -1;
    saved_argv = argv;
    m->t_start = now_ms();
    for (int i = 2; i < argc; i += 2) {
        const char *a = argv[i], *value = i + 1 < argc ? argv[i + 1] : NULL;
        if (!value) return usage_error("an option has no value");
        if (!strcmp(a, "--control")) control = atoi(value);
        else if (!strcmp(a, "--shm")) shm = atoi(value);
        else if (!strcmp(a, "--initrd")) initrd_path = value;
        else if (!strcmp(a, "--cpus")) opt.cpus = (uint32_t)strtoul(value, NULL, 10);
        else if (!strcmp(a, "--mem")) opt.mem_mib = (uint32_t)strtoul(value, NULL, 10);
        else if (!strcmp(a, "--append")) append = value;
        else if (!strcmp(a, "--prompt")) opt.prompt = value;
        else if (!strcmp(a, "--restore")) restore = value;
        else if (!strcmp(a, "--restore-fd")) restore_fd = atoi(value);
        else if (!strcmp(a, "--virgl")) opt.virgl = value;
        else if (!strcmp(a, "--net")) opt.net = atoi(value) != 0;
        else if (!strcmp(a, "--mode")) { if (strcmp(value, "hv")) return usage_error("this binary has the mode hv only"); }
        else if (!strcmp(a, "--display")) { if (display_size(value, &opt)) return usage_error("a display is at most 3840x3840"); }
        else if (!strcmp(a, "--disk")) { if (ndisks == MAX_DISKS) return usage_error("too many disks"); disk[ndisks++] = value; }
        else return usage_error("unknown option");
    }
    if (argc < 2 || control < 0 || !initrd_path) return usage_error("no kernel, initramfs or control channel");
    if (opt.cpus < 1 || opt.cpus > MAX_CPUS || opt.mem_mib < 256 || opt.mem_mib > 65536) return usage_error("memory is 256 to 65536 MiB, CPUs are 1 to 16");
    if (!*opt.prompt || strlen(opt.prompt) > 63) return usage_error("the prompt is 1 to 63 bytes");
    signal(SIGPIPE, SIG_IGN);
    fcntl(control, F_SETFD, 0);
    if (shm >= 0) {
        if (!(opt.screen = frames_open(shm))) return usage_error("cannot map the shared memory");
    }
    opt.note = note;

    /* The machine: RAM first. The GPU code takes guest addresses as offsets: the gigabyte below RAM
     * is mapped without access to the guest, so that a wrong one reads zeros. */
    m->ncpus = opt.cpus;
    m->ram_bytes = (uint64_t)opt.mem_mib << 20;
    pthread_mutex_init(&m->lock, NULL);
    pthread_cond_init(&m->cond, NULL);
    pthread_mutex_init(&m->uart.lock, NULL);
    uint8_t *space = mmap(NULL, HV_RAM_BASE + m->ram_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (space == MAP_FAILED) return failed("cannot reserve the guest's memory");
    m->ram = space + HV_RAM_BASE;
    gpu_ctx.reserved[0] = HV_RAM_BASE + m->ram_bytes;
    gpu_cpu.sb = &gpu_sb;
    gpu_cpu.jit.ctx = &gpu_ctx;
    gpu_cpu.jit.mem = space;
    gpu_sb.o = &opt;
    gpu_sb.dev.screen = opt.screen;
    pthread_mutex_init(&gpu_sb.dev.lock, NULL);
    pthread_mutex_init(&gpu_sb.dev.picture, NULL);

    /* The devices, always in this order: a snapshot counts on it. */
    for (uint32_t i = 0; i < ndisks; i++) {
        struct stat st;
        if (blk_add(m, disk[i]) || fstat(m->dev[i].fd, &st)) return failed("cannot open a disk image");
        const uint64_t id[3] = {(uint64_t)st.st_size, (uint64_t)st.st_mtimespec.tv_sec, (uint64_t)st.st_mtimespec.tv_nsec};
        disk_ids[i] = fnv1a(id, sizeof id);
    }
    for (int i = 0; i < CONSOLES; i++) {
        if (!(console[i] = virtio_add(m, i ? "virtio-console (exec)" : "virtio-console", 3, 2, 1, console_notify))) return failed("no room for a device");
        console[i]->config_len = 12;
        put_u16(console[i]->config, 80);
        put_u16(console[i]->config + 2, 24);
        put_u32(console[i]->config + 4, 1);
    }
    struct winsize ws;
    if (!ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) && ws.ws_row && ws.ws_col) console_size(ws.ws_row, ws.ws_col);
    if (opt.screen) {
        if (opt.virgl && gl_create(&gpu_sb)) return failed("out of memory");
        gpu = virtio_add(m, "virtio-gpu", 16, 2, 1ull << 1 | (opt.virgl ? 1 : 0), gpu_notify); /* EDID, VIRGL */
        if (!gpu) return failed("no room for a device");
        gpu->config_len = 16;
        gpu_sb.dev.s.want_w = opt.display_w;
        gpu_sb.dev.s.want_h = opt.display_h;
        gpu_config();
        for (uint32_t i = 0; i < INPUTS; i++) {
            if (!(input[i].d = virtio_add(m, input_names[i], 18, 2, 0, input_notify))) return failed("no room for a device");
            input[i].d->config_len = 136;
            input_config(i);
        }
    }
    if (!virtio_add(m, "virtio-rng", 4, 1, 0, rng_notify)) return failed("no room for a device");
    if (opt.net && net_add(m, 0)) return failed("cannot start the network");
    for (uint32_t i = 0; i < m->ncpus; i++) m->cpu[i] = (HvCpu){.m = m, .index = i, .mpidr = cpu_mpidr(i)};

    uint8_t *gic_state = NULL;
    uint64_t gic_size = 0;
    const int again = restore_fd >= 0;
    if (restore && (restore_fd = open(restore, O_RDONLY)) < 0) return failed("cannot open the snapshot");
    if (restore_fd >= 0) {
        SnapFile h;
        struct stat st;
        const char *why = NULL;
        if (fstat(restore_fd, &st) || read_at(restore_fd, &h, sizeof h, 0) || h.magic != HV_SNAP_MAGIC) why = "it is not a snapshot of this mode";
        else if (h.ram_bytes != m->ram_bytes || h.cpus != m->ncpus || h.ndev != m->ndev || h.ndisks != ndisks || h.display != (gpu != NULL) || h.gl != (gpu_sb.dev.gl != NULL) ||
                 memcmp(h.disk_id, disk_ids, sizeof h.disk_id)) why = "it is of another machine";
        else if ((uint64_t)st.st_size != (h.gl ? h.gl_at + h.gl_bytes : h.meta_at + h.meta_bytes) || h.meta_at != HV_SNAP_RAM + h.ram_bytes) why = "the file is damaged";
        else if (mmap(m->ram, m->ram_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, restore_fd, HV_SNAP_RAM) != (void *)m->ram) why = strerror(errno);
        else why = snap_load(restore_fd, &h, &gic_state, &gic_size);
        if (why) { say("error cannot restore %s: %s", restore ? restore : "the snapshot", why); return 1; }
        restored_count = h.count;
        snap_fd = restore_fd;
        t_prompt = 1; /* it was there before */
    } else {
        size_t kernel_len = 0, initrd_len = 0;
        uint8_t *kernel = slurp(argv[1], &kernel_len), *initrd = slurp(initrd_path, &initrd_len);
        if (!kernel || kernel_len < 64 || get_u32(kernel + 56) != 0x644d5241u || !initrd)
            return failed("no guest kernel for this mode: run desktop/hv/build_guest.sh");
        uint64_t text_offset, image_size;
        memcpy(&text_offset, kernel + 8, 8);
        memcpy(&image_size, kernel + 16, 8);
        if (!image_size) image_size = kernel_len;
        const uint64_t kernel_at = HV_RAM_BASE + KERNEL_OFFSET + text_offset, dtb_at = HV_RAM_BASE + m->ram_bytes - (2ull << 20);
        const uint64_t initrd_at = (dtb_at - initrd_len) & ~0xfffull;
        if (initrd_len > m->ram_bytes / 2 || initrd_at < kernel_at + image_size + (16ull << 20) || !guest(m, kernel_at, kernel_len))
            return failed("too little memory for the kernel and its initramfs");
        memcpy(guest(m, kernel_at, kernel_len), kernel, kernel_len);
        memcpy(guest(m, initrd_at, initrd_len), initrd, initrd_len);
        free(kernel);
        free(initrd);
        char cmdline[2048];
        const int verbose = getenv("CLEVERBOX_HV_VERBOSE") != NULL;
        if (snprintf(cmdline, sizeof cmdline, "%sconsole=hvc0 rdinit=/init panic=-1 hv.time=%lld %s%s", verbose ? "earlycon=pl011,0x9000000 " : "",
                     (long long)time(NULL), verbose ? "" : "quiet loglevel=1 ", append) >= (int)sizeof cmdline)
            return failed("the kernel command line is too long");
        Buffer dtb = {0};
        if (build_fdt(m, cmdline, initrd_at, initrd_len, &dtb) || dtb.n > (2u << 20)) return failed("cannot build the device tree");
        memcpy(guest(m, dtb_at, dtb.n), dtb.p, dtb.n);
        buffer_free(&dtb);
        m->cpu[0].on = 1;
        m->cpu[0].entry = kernel_at;
        m->cpu[0].context = dtb_at;
    }

    /* The VM: as jit/unkernel_hv.c makes it. */
    hv_vm_config_t config = hv_vm_config_create();
    uint32_t ipa = 0;
    hv_vm_config_get_max_ipa_size(&ipa);
    hv_vm_config_set_ipa_size(config, ipa > 40 ? 40 : ipa);
    if (hv_vm_create(config) != HV_SUCCESS) return failed("Hypervisor.framework refused a machine: the helper needs its entitlement");
    hv_gic_config_t gic = hv_gic_config_create();
    hv_gic_config_set_distributor_base(gic, HV_GICD_BASE);
    hv_gic_config_set_redistributor_base(gic, HV_GICR_BASE);
    if (hv_gic_create(gic) != HV_SUCCESS) return failed("Hypervisor.framework has no GIC here");
    if (hv_vm_map(m->ram, HV_RAM_BASE, m->ram_bytes, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC) != HV_SUCCESS) return failed("cannot map the guest's memory");

    say("ready %.2f 0 0 0 0 1", now_ms() - m->t_start);
    while (!again) { /* the machine starts when the app says so */
        read_line(line_buffer, sizeof line_buffer);
        if (!strcmp(line_buffer, "boot")) break;
        unsigned a, b;
        if (!strcmp(line_buffer, "quit")) _exit(0);
        if (!strncmp(line_buffer, "size ", 5) || (sscanf(line_buffer, "display %u %u", &a, &b) == 2)) command(line_buffer);
    }
    const double t = now_ms();
    if (restore_fd >= 0) vtimer_offset = mach_absolute_time() - restored_count; /* the guest's clock goes on where it was */
    for (uint32_t i = 0; i < m->ncpus; i++) {
        if (pthread_create(&m->cpu[i].thread, NULL, desktop_cpu, &m->cpu[i])) return failed("cannot start a vCPU thread");
        pthread_mutex_lock(&m->lock); /* one after the other: redistributors are given in this order */
        while (!m->cpu[i].created) pthread_cond_wait(&m->cond, &m->lock);
        pthread_mutex_unlock(&m->lock);
    }
    if (gic_state) {
        hv_return_t r = hv_gic_set_state(gic_state, gic_size);
        free(gic_state);
        if (r != HV_SUCCESS) return failed("this macOS does not take the snapshot's interrupt controller");
        for (uint32_t i = 0; i < m->ndev; i++) set_spi(m->dev[i].spi, m->dev[i].isr != 0);
    }
    pthread_mutex_lock(&m->lock);
    gic_ready = 1;
    pthread_cond_broadcast(&m->cond);
    pthread_mutex_unlock(&m->lock);
    if (restore_fd >= 0) {
        say("restore %.1f", (now_ms() - t) * 1e3);
        say("input %u", gpu_sb.dev.s.input_open);
        char set[96]; /* the wall clock stood still in the snapshot */
        snprintf(set, sizeof set, "exec 0 date -s @%lld", (long long)time(NULL));
        command(set);
    }
    pthread_t th;
    if (gpu_sb.dev.gl) {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 16u << 20); /* the renderer runs on it */
        if (pthread_create(&th, &attr, gl_worker, gpu_sb.dev.gl)) return failed("cannot start a thread");
        gl_ring(gpu_sb.dev.gl); /* what was asked before it was there */
    }
    if (pthread_create(&th, NULL, stdin_thread, NULL) || pthread_create(&th, NULL, reader, NULL)) return failed("cannot start a thread");
    for (uint32_t i = 0; i < m->ncpus; i++) pthread_join(m->cpu[i].thread, NULL);
    if (restore_wanted) {
        hv_vm_destroy();
        run_again();
        return failed("cannot restart the helper");
    }
    if (atomic_load(&m->exit_code)) fprintf(stderr, "cleverbox-hv: %s\n", m->why);
    say("exit %u", (unsigned)atomic_load(&m->exit_code));
    fflush(NULL);
    _exit(0); /* the renderer's thread is still there */
}
