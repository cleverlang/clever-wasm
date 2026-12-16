/* Server side of desktop/wgpu_linux_bridge.h. With -DWLB_MAIN also the command
 *
 *   cleverbox-wgpu (--unix PATH | --ring FILE) [--size WxH] [--window] [--once] [--max-mb N]
 */
#include "wgpu_linux_bridge.h"
#include "cw_gpu.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define RX_CAP ((size_t)WLB_MAX_PAYLOAD + 4096)
#define ARENA_MAX (256ull << 20)

struct WlbConn {
    CbGpu *g;
    uint32_t reg[WLB_HANDLES];      /* client's number -> handle of the verified table */
    uint8_t *rx, *tx, *arena;
    size_t rx_len, tx_len, tx_cap, arena_len;
    int arena_fd, greeted;
    WlbStats stats;
};

WlbConn *wlb_open(CbGpu *g) {
    WlbConn *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->g = g;
    c->arena_fd = -1;
    c->rx = mmap(NULL, RX_CAP, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);   /* pages appear when used */
    if (c->rx == MAP_FAILED) { free(c); return NULL; }
    return c;
}

void wlb_close(WlbConn *c) {
    if (!c) return;
    ms_wait(cb_gpu_shim(c->g));                       /* zero-copy buffers alias the arena */
    for (uint32_t i = 1; i < WLB_HANDLES; i++) {
        uint64_t h = c->reg[i];
        if (h && i != 0 && (h >> 12 & 15) != 1) cb_gpu_call(c->g, WLB_destroy, NULL, 0, &h);
    }
    if (c->arena) munmap(c->arena, c->arena_len);
    if (c->arena_fd >= 0) close(c->arena_fd);
    munmap(c->rx, RX_CAP);
    free(c->tx);
    free(c);
}

void wlb_rx(WlbConn *c, uint8_t **at, size_t *room) { *at = c->rx + c->rx_len; *room = RX_CAP - c->rx_len; }
const uint8_t *wlb_tx(WlbConn *c, size_t *len) { *len = c->tx_len; return c->tx; }
void wlb_tx_clear(WlbConn *c) { c->stats.bytes_out += c->tx_len; c->tx_len = 0; }
void wlb_stats(const WlbConn *c, WlbStats *out) { *out = c->stats; }

/* Room for a reply with `payload` bytes; returns where the payload goes. */
static uint8_t *reply(WlbConn *c, uint32_t result, uint32_t payload) {
    uint32_t size = cw_gpu_frame_bytes(0, payload);
    if (c->tx_len + size > c->tx_cap) {
        size_t cap = (c->tx_len + size) * 2;
        uint8_t *p = realloc(c->tx, cap);
        if (!p) return NULL;
        c->tx = p;
        c->tx_cap = cap;
    }
    uint8_t *at = c->tx + c->tx_len;
    WlbFrame f = {size, 0, 0, result, payload};
    memset(at + size - 8, 0, 8);
    memcpy(at, &f, sizeof f);
    c->tx_len += size;
    return at + sizeof f;
}

/* The arena is a POSIX shared memory object: on macOS its size can be set only once, so a client
 * that holds the descriptor cannot pull the pages away from under the server. */
static void make_arena(WlbConn *c, uint64_t want) {
    char name[32];
    static _Atomic unsigned serial;
    want = (want + 0xFFFF) & ~0xFFFFull;
    if (!want || want > ARENA_MAX) return;
    snprintf(name, sizeof name, "/cwgpu.%d.%u", (int)getpid(), serial++);
    int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return;
    shm_unlink(name);
    void *p = ftruncate(fd, (off_t)want) ? MAP_FAILED : mmap(NULL, want, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { close(fd); return; }
    c->arena = p;
    c->arena_len = want;
    c->arena_fd = fd;
}

static int hello(WlbConn *c, const uint64_t *a, int can_pass_fd) {
    if (c->greeted || a[0] != WLB_VERSION) return 1;
    c->greeted = 1;
    if (can_pass_fd) make_arena(c, a[1]);
    WlbHello h = {.version = WLB_VERSION, .arena = c->arena_len};
    snprintf(h.device, sizeof h.device, "%s", ms_device_name(cb_gpu_shim(c->g)));
    uint8_t *p = reply(c, 0, sizeof h);
    if (!p) return 1;
    memcpy(p, &h, sizeof h);
    return 0;
}

static uint32_t resolve(const WlbConn *c, uint64_t id) { return id < WLB_HANDLES ? c->reg[id] : 0; }

/* Handles inside a payload: bind group entries and render pass attachments. */
static void resolve_words(const WlbConn *c, uint8_t *pay, uint32_t len, uint64_t off, uint32_t first, uint32_t step, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        uint64_t at = off + ((uint64_t)first + (uint64_t)i * step) * 4;
        uint32_t v;
        if (at > len || len - at < 4) return;         /* the bounds check of the operation refuses it */
        memcpy(&v, pay + at, 4);
        v = resolve(c, v);
        memcpy(pay + at, &v, 4);
    }
}

/* One complete frame. `size` was checked against the signature's argument count. */
static int run_frame(WlbConn *c, const WlbFrame *f, const char *sig, uint8_t *args, uint8_t *pay) {
    uint64_t a[WLB_MAX_ARGS] = {0};
    uint32_t n = (uint32_t)(strchr(sig, ':') - sig), len = f->payload;
    for (uint32_t i = 0; i < n; i++) {
        memcpy(&a[i], args + i * 8, 8);
        if (sig[i] == 'h') a[i] = resolve(c, a[i]);
        if (sig[i] != 'I') a[i] = (uint32_t)a[i];
    }
    int makes = sig[n + 1] == 'h';
    if (makes && (f->ret == 0 || f->ret >= WLB_HANDLES)) return 1;
    uint32_t consumed = 0;                            /* the client's number that stops existing */
    uint8_t *mem = pay, *out = NULL;
    uint64_t mem_len = len;
    uint32_t wanted = 0;
    switch (f->op) {
    case WLB_create_bind_group: resolve_words(c, pay, len, a[1], 1, 4, a[2] > 32 ? 32 : (uint32_t)a[2]); break;
    case WLB_begin_render_pass:
        resolve_words(c, pay, len, a[1], 1, 1, 1);
        resolve_words(c, pay, len, a[1], 8, 8, 8);
        break;
    case WLB_map_guest_buffer: mem = c->arena; mem_len = c->arena_len; break;
    case WLB_write_buffer: case WLB_texture_write: case WLB_read_buffer:
        if (f->flags & WLB_F_ARENA) { mem = c->arena; mem_len = c->arena_len; c->stats.arena_transfers++; break; }
        if (f->op != WLB_read_buffer) break;
        wanted = (uint32_t)a[3];                      /* the data travels back in the reply */
        if (wanted > WLB_MAX_PAYLOAD || !(f->flags & WLB_F_REPLY)) return 1;
        if (!(out = reply(c, 0, wanted))) return 1;
        memset(out, 0, wanted);
        a[2] = 0;
        mem = out;
        mem_len = wanted;
        break;
    case WLB_destroy: case WLB_submit: case WLB_present: memcpy(&consumed, args, 4); break;
    default: break;
    }
    uint64_t r = cb_gpu_call(c->g, f->op, mem, mem_len, a);
    if (makes) c->reg[f->ret] = (uint32_t)r;
    if (consumed && consumed < WLB_HANDLES) c->reg[consumed] = 0;
    if (f->op == WLB_present) {
        c->stats.last = (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-9;
        if (++c->stats.presents == 100) c->stats.hundredth = c->stats.last;
    }
    if (out) { uint32_t v = (uint32_t)r; memcpy(out - sizeof(WlbFrame) + offsetof(WlbFrame, ret), &v, 4); return 0; }
    return f->flags & WLB_F_REPLY && !reply(c, (uint32_t)r, 0);
}

static int run(WlbConn *c, size_t received, int can_pass_fd) {
    size_t at = 0;
    c->rx_len += received;
    c->stats.bytes_in += received;
    while (c->rx_len - at >= sizeof(WlbFrame)) {
        WlbFrame f;
        memcpy(&f, c->rx + at, sizeof f);
        const char *sig = f.op == WLB_hello ? "iI:i" : cb_gpu_op_signature(f.op);
        if (!sig || (f.op != WLB_hello && !c->greeted)) return 1;
        uint32_t n = (uint32_t)(strchr(sig, ':') - sig);
        if (!cw_gpu_frame_ok(f.size, n, f.payload, (uint32_t)RX_CAP)) return 1;
        if (f.size > c->rx_len - at) break;
        uint8_t *args = c->rx + at + sizeof f;
        uint64_t a[2];
        if (f.op == WLB_hello) memcpy(a, args, sizeof a);
        if (f.op == WLB_hello ? hello(c, a, can_pass_fd) : run_frame(c, &f, sig, args, args + n * 8)) return 1;
        c->stats.frames++;
        at += f.size;                                 /* at least 16 */
    }
    memmove(c->rx, c->rx + at, c->rx_len - at);
    c->rx_len -= at;
    return 0;
}
int wlb_run(WlbConn *c, size_t received) { return run(c, received, 0); }

/* ---- Stream sockets ---- */

static int send_all(int fd, const uint8_t *p, size_t n, int pass) {
    while (n) {
        struct iovec v = {(void *)(uintptr_t)p, n};
        union { struct cmsghdr h; char room[CMSG_SPACE(sizeof(int))]; } u = {0};
        struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1};
        if (pass >= 0) {
            m.msg_control = &u;
            m.msg_controllen = sizeof u.room;
            struct cmsghdr *h = CMSG_FIRSTHDR(&m);
            h->cmsg_level = SOL_SOCKET;
            h->cmsg_type = SCM_RIGHTS;
            h->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(h), &pass, sizeof pass);
        }
        ssize_t k = sendmsg(fd, &m, 0);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 1;
        pass = -1;
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

int wlb_serve_fd(WlbConn *c, int fd) {
    int on = 1, passed = 0;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
    for (;;) {
        uint8_t *at;
        size_t room, n;
        wlb_rx(c, &at, &room);
        ssize_t k = recv(fd, at, room > 1u << 20 ? 1u << 20 : room, 0);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 0;
        if (run(c, (size_t)k, 1)) return 1;
        const uint8_t *out = wlb_tx(c, &n);
        if (n && send_all(fd, out, n, passed ? -1 : c->arena_fd)) return 0;
        passed |= n != 0;
        wlb_tx_clear(c);
    }
}

int wlb_listen_unix(const char *path) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof a.sun_path) return -1;
    strcpy(a.sun_path, path);
    struct stat st;
    if (!lstat(path, &st)) { if (!S_ISSOCK(st.st_mode)) return -1; unlink(path); }   /* never removes anything but an old socket */
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    mode_t old = umask(0177);
    int bad = fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 8);
    umask(old);
    if (bad && fd >= 0) close(fd);
    return bad ? -1 : fd;
}

/* ---- Ring file ---- */

int wlb_create_ring(const char *path) {
    uint64_t h[2] = {WLB_RING_MAGIC, WLB_RING_CAP};
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)(WLB_R_DATA + 2 * WLB_RING_CAP)) || pwrite(fd, h, sizeof h, 0) != sizeof h) { close(fd); return -1; }
    return fd;
}

static uint64_t counter(int fd, off_t at) { uint64_t v = 0; return pread(fd, &v, 8, at) == 8 ? v : 0; }

static int ring_copy(int fd, off_t base, uint64_t pos, uint8_t *p, size_t n, int put) {
    while (n) {
        uint64_t k = cw_gpu_ring_run(pos, n, WLB_RING_CAP);
        off_t at = base + (off_t)(pos & (WLB_RING_CAP - 1));
        if ((put ? pwrite(fd, p, k, at) : pread(fd, p, k, at)) != (ssize_t)k) return 1;
        pos += k; p += k; n -= k;
    }
    return 0;
}

/* Sleep a little longer the longer nothing happens: at most 50 us while a client is drawing. */
static void pause_for(unsigned idle) { if (idle > 64) usleep(idle > 20000 ? 1000 : 50); }

int wlb_serve_ring(WlbConn *c, int fd, const volatile int *stop) {
    uint64_t tail = 0, down = 0;
    unsigned idle = 0;
    while (!(stop && *stop)) {
        uint64_t head = counter(fd, WLB_R_UP_HEAD), n = head - tail;
        if (!cw_gpu_ring_ok(head, tail, WLB_RING_CAP)) return 1;
        if (!n) {
            if (counter(fd, WLB_R_CLOSED) && counter(fd, WLB_R_UP_HEAD) == tail) return 0;
            pause_for(idle++);
            continue;
        }
        idle = 0;
        uint8_t *at;
        size_t room, len;
        wlb_rx(c, &at, &room);
        if (n > room) n = room;
        if (ring_copy(fd, WLB_R_DATA, tail, at, n, 0)) return 1;
        tail += n;
        if (pwrite(fd, &tail, 8, WLB_R_UP_TAIL) != 8 || run(c, n, 0)) return 1;
        uint8_t *out = (uint8_t *)(uintptr_t)wlb_tx(c, &len);
        while (len) {
            uint64_t used = down - counter(fd, WLB_R_DOWN_TAIL);
            if (used > WLB_RING_CAP) return 1;
            uint64_t k = WLB_RING_CAP - used;
            if (k > len) k = len;
            if (!k) { if ((stop && *stop) || counter(fd, WLB_R_CLOSED)) return 0; pause_for(idle++); continue; }
            if (ring_copy(fd, WLB_R_DATA + (off_t)WLB_RING_CAP, down, out, k, 1)) return 1;
            down += k; out += k; len -= k;
            if (pwrite(fd, &down, 8, WLB_R_DOWN_HEAD) != 8) return 1;
        }
        wlb_tx_clear(c);
    }
    return 0;
}

/* ---- Command ---- */
#ifdef WLB_MAIN

static volatile int stop_all;
static void on_signal(int s) { (void)s; stop_all = 1; }

/* The signal may arrive in any thread, so waiting for a client looks at the flag now and then. */
static int next_client(int fd) {
    struct pollfd p = {.fd = fd, .events = POLLIN};
    while (!stop_all) if (poll(&p, 1, 100) > 0) return accept(fd, NULL, NULL);
    return -1;
}

typedef struct { CbGpu *g; int fd, ring, report; volatile int done; } Job;

static void *serve(void *arg) {
    Job *j = arg;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);     /* a frame waits for this thread */
    WlbConn *c = wlb_open(j->g);
    int rc = !c ? 1 : j->ring ? wlb_serve_ring(c, j->fd, &stop_all) : wlb_serve_fd(c, j->fd);
    if (c && j->report) {
        WlbStats s;
        MsStats m;
        wlb_stats(c, &s);
        ms_wait(cb_gpu_shim(j->g));
        ms_stats(cb_gpu_shim(j->g), &m);
        fprintf(stderr, "[wgpu] client left%s: %llu frames presented at %.1f fps, %llu shown at %.1f fps (both after the first 100), %llu commands, %.1f MiB in, %.1f MiB out, %llu GPU errors\n",
                rc ? " (protocol error)" : "", s.presents, s.presents > 100 ? (double)(s.presents - 100) / (s.last - s.hundredth) : 0, m.presented, m.steady_fps, s.frames, (double)s.bytes_in / 1048576, (double)s.bytes_out / 1048576, m.gpu_errors);
    }
    wlb_close(c);
    if (!j->ring) close(j->fd);
    j->done = 1;
    return NULL;
}

static void *serve_own_gpu(void *arg) { Job *j = arg; serve(j); cb_gpu_free(j->g); free(j); return NULL; }

int main(int argc, char **argv) {
    const char *path = NULL;
    int ring = 0, window = 0, once = 0;
    uint32_t w = 1920, h = 1080;
    uint64_t max = 1024;
    for (int i = 1; i < argc; i++) {
        if ((!strcmp(argv[i], "--unix") || !strcmp(argv[i], "--ring")) && i + 1 < argc) { ring = argv[i][2] == 'r'; path = argv[++i]; }
        else if (!strcmp(argv[i], "--size") && i + 1 < argc && sscanf(argv[i + 1], "%ux%u", &w, &h) == 2) i++;
        else if (!strcmp(argv[i], "--max-mb") && i + 1 < argc) max = strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--window")) window = 1;
        else if (!strcmp(argv[i], "--once")) once = 1;
        else { path = NULL; break; }
    }
    if (!path) { fprintf(stderr, "usage: cleverbox-wgpu (--unix PATH | --ring FILE) [--size WxH] [--window] [--once] [--max-mb N]\n"); return 2; }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    int fd = ring ? wlb_create_ring(path) : wlb_listen_unix(path);
    if (fd < 0) { perror(path); return 1; }
    fprintf(stderr, "[wgpu] serving %s\n", path);
    pthread_t t;
    if (ring || window || once) {           /* one client; AppKit wants the main thread */
        CbGpu *g = cb_gpu_create(max << 20);
        if (!g) { fprintf(stderr, "no Metal device\n"); return 1; }
        ms_surface_size(cb_gpu_shim(g), w, h);
        if (window && ms_window_open(cb_gpu_shim(g), w, h, "CleverBox WebGPU")) { fprintf(stderr, "no window\n"); return 1; }
        Job j = {g, fd, ring, 1, 0};
        if (!ring && (j.fd = next_client(fd)) < 0) { close(fd); unlink(path); return !stop_all; }
        if (pthread_create(&t, NULL, serve, &j)) return 1;
        while (!j.done && !stop_all) { ms_window_pump(cb_gpu_shim(g)); usleep(4000); }
        if (stop_all && !ring) shutdown(j.fd, SHUT_RDWR);
        pthread_join(t, NULL);
        cb_gpu_free(g);
    } else {
        while (!stop_all) {
            int k = next_client(fd);
            if (k < 0) continue;
            Job *j = calloc(1, sizeof *j);
            if (!j || !(j->g = cb_gpu_create(max << 20))) { free(j); close(k); continue; }
            j->fd = k;
            j->report = 1;
            ms_surface_size(cb_gpu_shim(j->g), w, h);
            if (pthread_create(&t, NULL, serve_own_gpu, j)) { cb_gpu_free(j->g); free(j); close(k); continue; }
            pthread_detach(t);
        }
    }
    close(fd);
    unlink(path);
    return 0;
}
#endif
