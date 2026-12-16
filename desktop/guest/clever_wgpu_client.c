#define _GNU_SOURCE
#include "wgpu.h"
#include "../wgpu_linux_bridge.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/vm_sockets.h>
#endif

#define OUT_CAP (1u << 20)
#define ARENA_WANTED (64ull << 20)

static struct {
    int fd, ring, lost, connected;
    uint64_t head, up_tail, down;               /* ring counters */
    uint8_t *out;
    size_t used;
    uint32_t free[WLB_HANDLES], nfree;          /* numbers to give out, oldest first */
    uint32_t next_free;
    uint32_t surface;                           /* acquired and not presented */
    uint8_t *arena;
    size_t arena_len, arena_used;
    WlbHello host;
} G = {.fd = -1};

static void lose(void) { G.lost = 1; }

/* ---- Transport ---- */

static uint64_t counter(off_t at) {
    uint64_t v = 0;
    if (pread(G.fd, &v, 8, at) != 8) lose();
    return v;
}
static void publish(off_t at, uint64_t v) { if (pwrite(G.fd, &v, 8, at) != 8) lose(); }

static void ring_copy(off_t base, uint64_t pos, uint8_t *p, size_t n, int put) {
    while (n && !G.lost) {
        size_t at = pos & (WLB_RING_CAP - 1), k = WLB_RING_CAP - at < n ? WLB_RING_CAP - at : n;
        ssize_t r = put ? pwrite(G.fd, p, k, base + (off_t)at) : pread(G.fd, p, k, base + (off_t)at);
        if (r <= 0) { lose(); return; }
        pos += (size_t)r; p += r; n -= (size_t)r;
    }
}

static void send_bytes(const uint8_t *p, size_t n) {
    while (n && !G.lost) {
        size_t k = n;
        if (G.ring) {
            size_t room = WLB_RING_CAP - (size_t)(G.head - G.up_tail);
            if (room < n && room < WLB_RING_CAP / 2) { G.up_tail = counter(WLB_R_UP_TAIL); room = WLB_RING_CAP - (size_t)(G.head - G.up_tail); }
            if (room > WLB_RING_CAP) { lose(); return; }
            if (!room) { sched_yield(); continue; }
            if (k > room) k = room;
            ring_copy(WLB_R_DATA, G.head, (uint8_t *)(uintptr_t)p, k, 1);
            G.head += k;
            publish(WLB_R_UP_HEAD, G.head);
        } else {
            ssize_t r = write(G.fd, p, n);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) { lose(); return; }
            k = (size_t)r;
        }
        p += k; n -= k;
    }
}

static void flush(void) { send_bytes(G.out, G.used); G.used = 0; }

/* The first bytes that a Unix socket delivers may carry the descriptor of the arena. */
static void take_arena(struct msghdr *m) {
    struct cmsghdr *h = CMSG_FIRSTHDR(m);
    int fd;
    if (!h || h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_RIGHTS || h->cmsg_len != CMSG_LEN(sizeof fd)) return;
    memcpy(&fd, CMSG_DATA(h), sizeof fd);
    void *q = mmap(NULL, ARENA_WANTED, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (q != MAP_FAILED) { G.arena = q; G.arena_len = ARENA_WANTED; }
    close(fd);
}

static void receive(uint8_t *p, size_t n) {
    while (n && !G.lost) {
        size_t k;
        if (G.ring) {
            uint64_t ready = counter(WLB_R_DOWN_HEAD) - G.down;
            if (ready > WLB_RING_CAP) { lose(); return; }
            if (!ready) { sched_yield(); continue; }
            k = ready < n ? (size_t)ready : n;
            ring_copy(WLB_R_DATA + (off_t)WLB_RING_CAP, G.down, p, k, 0);
            G.down += k;
            publish(WLB_R_DOWN_TAIL, G.down);
        } else {
            union { struct cmsghdr h; char room[CMSG_SPACE(sizeof(int))]; } u;
            struct iovec v = {p, n};
            struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = &u, .msg_controllen = sizeof u.room};
            ssize_t r = recvmsg(G.fd, &m, 0);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) { lose(); return; }
            if (!G.arena && m.msg_controllen) take_arena(&m);
            k = (size_t)r;
        }
        p += k; n -= k;
    }
}

/* ---- Frames ---- */

/* Queue a frame; `parts` are the pieces of its payload. */
typedef struct { const void *p; uint32_t len; } Part;
static void frame(uint32_t op, uint32_t flags, uint32_t ret, const uint64_t *args, uint32_t nargs, const Part *parts, uint32_t nparts) {
    uint32_t pay = 0;
    if (G.lost || !G.connected) return;
    for (uint32_t i = 0; i < nparts; i++) pay += parts[i].len;
    uint32_t size = (uint32_t)((sizeof(WlbFrame) + nargs * 8u + pay + 7u) & ~7u);
    WlbFrame f = {size, (uint16_t)op, (uint16_t)flags, ret, pay};
    static const uint8_t zero[8];
    if (pay > WLB_MAX_PAYLOAD) { lose(); return; }
    if (G.used + size > OUT_CAP) flush();
    if (size > OUT_CAP) {                         /* large uploads go out directly */
        send_bytes((const uint8_t *)&f, sizeof f);
        send_bytes((const uint8_t *)args, nargs * 8u);
        for (uint32_t i = 0; i < nparts; i++) send_bytes(parts[i].p, parts[i].len);
        send_bytes(zero, size - sizeof f - nargs * 8u - pay);
        return;
    }
    uint8_t *at = G.out + G.used;
    memcpy(at, &f, sizeof f); at += sizeof f;
    if (nargs) memcpy(at, args, nargs * 8u);
    at += nargs * 8u;
    for (uint32_t i = 0; i < nparts; i++) { if (parts[i].len) memcpy(at, parts[i].p, parts[i].len); at += parts[i].len; }
    memset(at, 0, (size_t)(G.out + G.used + size - at));
    G.used += size;
}

/* Send everything and wait for the reply of the last frame; its payload goes to `dst`. */
static uint32_t answer(void *dst, uint32_t len) {
    WlbFrame f = {0};
    uint8_t pad[8];
    flush();
    receive((uint8_t *)&f, sizeof f);
    if (G.lost || !G.connected) { if (dst) memset(dst, 0, len); return 0; }
    if (f.payload != len || f.size != ((sizeof f + len + 7u) & ~7u)) { lose(); return 0; }
    receive(dst, len);
    receive(pad, f.size - sizeof f - len);
    return f.ret;
}

/* Numbers are reused as late as possible, so that a stale one is noticed by the host. */
static uint32_t number(void) {
    if (!G.nfree) return 0;
    uint32_t h = G.free[G.next_free];
    G.next_free = (G.next_free + 1) % WLB_HANDLES;
    G.nfree--;
    return h;
}
static void retire(uint32_t h) {
    if (!h || h >= WLB_HANDLES || G.nfree >= WLB_HANDLES - 1) return;
    G.free[(G.next_free + G.nfree++) % WLB_HANDLES] = h;
}

/* Number for a new resource. 0 (too many) makes the host refuse the stream, so send nothing. */
static uint32_t make(uint32_t op, const uint64_t *args, uint32_t nargs, const Part *parts, uint32_t nparts) {
    uint32_t h = number();
    if (h) frame(op, 0, h, args, nargs, parts, nparts);
    return h;
}
#define A(...) (const uint64_t[]){__VA_ARGS__}, (uint32_t)(sizeof((const uint64_t[]){__VA_ARGS__}) / 8)
#define CMD(op, ...) (frame(WLB_##op, 0, 0, A(__VA_ARGS__), NULL, 0), 0u)

static uint64_t bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static int shared(const void *p, uint32_t len) {
    return G.arena && (const uint8_t *)p >= G.arena && len <= G.arena_len && (size_t)((const uint8_t *)p - G.arena) <= G.arena_len - len;
}

/* ---- Connection ---- */

int wgpu_connect(const char *where) {
    if (G.connected) return 1;
    if (!where) where = getenv("CLEVER_WGPU");
    if (!where) return 1;
    memset(&G, 0, sizeof G);
    G.fd = -1;
    if (!strncmp(where, "ring:", 5)) {
        int flags = O_RDWR | O_CLOEXEC;
#ifdef O_DIRECT
        flags |= O_DIRECT;                        /* 9P would otherwise answer reads from the guest's page cache */
#endif
        G.fd = open(where + 5, flags);
        if (G.fd < 0) G.fd = open(where + 5, O_RDWR | O_CLOEXEC);
        G.ring = 1;
        if (G.fd >= 0 && (counter(WLB_R_MAGIC) != WLB_RING_MAGIC || counter(WLB_R_CAP) != WLB_RING_CAP || counter(WLB_R_UP_HEAD))) { close(G.fd); G.fd = -1; }
    } else if (!strncmp(where, "unix:", 5)) {
        struct sockaddr_un a = {.sun_family = AF_UNIX};
        if (strlen(where + 5) >= sizeof a.sun_path) return 1;
        strcpy(a.sun_path, where + 5);
        G.fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (G.fd >= 0 && connect(G.fd, (struct sockaddr *)&a, sizeof a)) { close(G.fd); G.fd = -1; }
#ifdef __linux__
    } else if (!strncmp(where, "vsock:", 6)) {
        struct sockaddr_vm a = {.svm_family = AF_VSOCK, .svm_cid = VMADDR_CID_HOST, .svm_port = (unsigned)strtoul(where + 6, NULL, 10)};
        G.fd = socket(AF_VSOCK, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (G.fd >= 0 && connect(G.fd, (struct sockaddr *)&a, sizeof a)) { close(G.fd); G.fd = -1; }
#endif
    }
    if (G.fd < 0 || !(G.out = malloc(OUT_CAP))) return 1;
    for (uint32_t i = 1; i < WLB_HANDLES; i++) G.free[G.nfree++] = i;
    G.lost = 0;
    G.connected = 1;
    frame(WLB_hello, WLB_F_REPLY, 0, A(WLB_VERSION, G.ring ? 0 : ARENA_WANTED), NULL, 0);
    answer(&G.host, sizeof G.host);
    G.host.device[sizeof G.host.device - 1] = 0;
    if (G.lost || G.host.version != WLB_VERSION) { wgpu_disconnect(); return 1; }
    if (G.arena_len > G.host.arena) G.arena_len = (size_t)G.host.arena;
    return 0;
}

void wgpu_disconnect(void) {
    if (!G.connected) return;
    flush();
    if (G.ring && !G.lost) publish(WLB_R_CLOSED, 1);
    if (G.arena) munmap(G.arena, G.arena_len);
    close(G.fd);
    free(G.out);
    G.connected = 0;
    G.lost = 1;
    G.arena = NULL;
    G.out = NULL;
    G.used = 0;
}

int wgpu_connection_lost(void) { return G.lost || !G.connected; }
const char *wgpu_host_device(void) { return G.host.device; }

void *wgpu_shared_alloc(size_t bytes) {
    size_t n = (bytes + 0x3FFF) & ~(size_t)0x3FFF;
    if (!G.arena || !n || n < bytes || n > G.arena_len - G.arena_used) return NULL;
    void *p = G.arena + G.arena_used;
    G.arena_used += n;
    return p;
}

void host_log(const char *s, uint32_t len) { fprintf(stderr, "[guest] %.*s\n", (int)len, s); }

/* ---- wgpu.h ---- */

uint32_t wgpu_device(void) { return make(WLB_device, NULL, 0, NULL, 0); }
uint32_t wgpu_create_buffer(uint32_t dev, uint64_t size, uint32_t usage) { return make(WLB_create_buffer, A(dev, size, usage), NULL, 0); }

uint32_t wgpu_map_guest_buffer(uint32_t dev, const void *ptr, uint32_t len, uint32_t usage) {
    if (!shared(ptr, len)) return 0;
    return make(WLB_map_guest_buffer, A(dev, (uint64_t)((const uint8_t *)ptr - G.arena), len, usage), NULL, 0);
}

uint32_t wgpu_write_buffer(uint32_t buf, uint64_t off, const void *src, uint32_t len) {
    if (shared(src, len) && len > 4096) {         /* the host copies: wait, the caller may reuse the memory */
        frame(WLB_write_buffer, WLB_F_ARENA | WLB_F_REPLY, 0, A(buf, off, (uint64_t)((const uint8_t *)src - G.arena), len), NULL, 0);
        return answer(NULL, 0);
    }
    frame(WLB_write_buffer, 0, 0, A(buf, off, 0, len), &(Part){src, len}, 1);
    return 0;
}

uint32_t wgpu_read_buffer(uint32_t buf, uint64_t off, void *dst, uint32_t len) {
    frame(WLB_read_buffer, WLB_F_REPLY, 0, A(buf, off, 0, len), NULL, 0);
    return answer(dst, len);
}

uint32_t wgpu_create_texture(uint32_t dev, uint32_t w, uint32_t h, uint32_t format) { return make(WLB_create_texture, A(dev, w, h, format), NULL, 0); }
uint32_t wgpu_create_shader(uint32_t dev, const char *wgsl, uint32_t len) { return make(WLB_create_shader, A(dev, 0, len), &(Part){wgsl, len}, 1); }
uint32_t wgpu_create_compute_pipeline(uint32_t shader, const char *name, uint32_t len) {
    return make(WLB_create_compute_pipeline, A(shader, 0, len), &(Part){name, len}, 1);
}

/* Payload: descriptor, layout, names; the first two need alignment. */
static uint32_t pipeline(uint32_t op, uint32_t vs, const char *vn, uint32_t vl, uint32_t fs, const char *fn, uint32_t fl, const uint32_t *layout,
                         uint32_t words, const WgpuPipelineDesc *desc, uint32_t last) {
    uint32_t d = desc ? sizeof *desc : 0, l = words * 4u;
    return make(op, A(vs, d + l, vl, fs, d + l + vl, fl, d, words, last), (Part[]){{desc, d}, {layout, l}, {vn, vl}, {fn, fl}}, 4);
}
uint32_t wgpu_create_render_pipeline(uint32_t vs, const char *vn, uint32_t vl, uint32_t fs, const char *fn, uint32_t fl, const uint32_t *layout, uint32_t words, uint32_t format) {
    return pipeline(WLB_create_render_pipeline, vs, vn, vl, fs, fn, fl, layout, words, NULL, format);
}
uint32_t wgpu_render_pipeline_create(uint32_t vs, const char *vn, uint32_t vl, uint32_t fs, const char *fn, uint32_t fl, const uint32_t *layout, uint32_t words, const WgpuPipelineDesc *desc) {
    return pipeline(WLB_render_pipeline_create, vs, vn, vl, fs, fn, fl, layout, words, desc, 0);
}

uint32_t wgpu_create_bind_group(uint32_t dev, const uint32_t *entries, uint32_t count) {
    return make(WLB_create_bind_group, A(dev, 0, count), &(Part){entries, count * 16u}, 1);
}
uint32_t wgpu_create_encoder(uint32_t dev) { return make(WLB_create_encoder, A(dev), NULL, 0); }
uint32_t wgpu_begin_compute(uint32_t enc) { return CMD(begin_compute, enc); }
uint32_t wgpu_begin_render(uint32_t enc, uint32_t tex, uint32_t load, float r, float g, float b, float a) {
    return CMD(begin_render, enc, tex, load, bits(r), bits(g), bits(b), bits(a));
}
uint32_t wgpu_begin_render_pass(uint32_t enc, const WgpuPassDesc *desc) { frame(WLB_begin_render_pass, 0, 0, A(enc, 0), &(Part){desc, sizeof *desc}, 1); return 0; }
uint32_t wgpu_end_pass(uint32_t enc) { return CMD(end_pass, enc); }
uint32_t wgpu_set_pipeline(uint32_t enc, uint32_t pipe) { return CMD(set_pipeline, enc, pipe); }
uint32_t wgpu_set_bind_group(uint32_t enc, uint32_t index, uint32_t group) { return CMD(set_bind_group, enc, index, group); }
uint32_t wgpu_set_vertex_buffer(uint32_t enc, uint32_t index, uint32_t buf, uint64_t off) { return CMD(set_vertex_buffer, enc, index, buf, off); }
uint32_t wgpu_set_index_buffer(uint32_t enc, uint32_t buf, uint32_t format, uint64_t off, uint64_t size) { return CMD(set_index_buffer, enc, buf, format, off, size); }
uint32_t wgpu_set_viewport(uint32_t enc, float x, float y, float w, float h, float z0, float z1) {
    return CMD(set_viewport, enc, bits(x), bits(y), bits(w), bits(h), bits(z0), bits(z1));
}
uint32_t wgpu_set_scissor_rect(uint32_t enc, uint32_t x, uint32_t y, uint32_t w, uint32_t h) { return CMD(set_scissor_rect, enc, x, y, w, h); }
uint32_t wgpu_set_blend_constant(uint32_t enc, float r, float g, float b, float a) { return CMD(set_blend_constant, enc, bits(r), bits(g), bits(b), bits(a)); }
uint32_t wgpu_set_stencil_reference(uint32_t enc, uint32_t v) { return CMD(set_stencil_reference, enc, v); }
uint32_t wgpu_dispatch(uint32_t enc, uint32_t x, uint32_t y, uint32_t z) { return CMD(dispatch, enc, x, y, z); }
uint32_t wgpu_dispatch_indirect(uint32_t enc, uint32_t buf, uint64_t off) { return CMD(dispatch_indirect, enc, buf, off); }
uint32_t wgpu_draw(uint32_t enc, uint32_t v, uint32_t n, uint32_t fv, uint32_t fi) { return CMD(draw, enc, v, n, fv, fi); }
uint32_t wgpu_draw_indexed(uint32_t enc, uint32_t i, uint32_t n, uint32_t first, int32_t base, uint32_t fi) { return CMD(draw_indexed, enc, i, n, first, (uint32_t)base, fi); }
uint32_t wgpu_draw_indirect(uint32_t enc, uint32_t buf, uint64_t off) { return CMD(draw_indirect, enc, buf, off); }
uint32_t wgpu_copy_texture_to_buffer(uint32_t enc, uint32_t tex, uint32_t buf, uint64_t off, uint32_t pitch) { return CMD(copy_texture_to_buffer, enc, tex, buf, off, pitch); }
uint32_t wgpu_copy_buffer_to_texture(uint32_t enc, uint32_t buf, uint64_t off, uint32_t pitch, uint32_t tex, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    return CMD(copy_buffer_to_texture, enc, buf, off, pitch, tex, x, y, w, h);
}
uint32_t wgpu_copy_texture_to_texture(uint32_t enc, uint32_t from, uint32_t fx, uint32_t fy, uint32_t to, uint32_t tx, uint32_t ty, uint32_t w, uint32_t h) {
    return CMD(copy_texture_to_texture, enc, from, fx, fy, to, tx, ty, w, h);
}

uint32_t wgpu_texture_create(uint32_t dev, uint32_t w, uint32_t h, uint32_t format, uint32_t usage) { return make(WLB_texture_create, A(dev, w, h, format, usage), NULL, 0); }

uint32_t wgpu_texture_write(uint32_t tex, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void *src, uint32_t len, uint32_t pitch) {
    if (shared(src, len) && len > 4096) {
        frame(WLB_texture_write, WLB_F_ARENA | WLB_F_REPLY, 0, A(tex, x, y, w, h, (uint64_t)((const uint8_t *)src - G.arena), len, pitch), NULL, 0);
        return answer(NULL, 0);
    }
    /* Send the rows without the gaps between them. A `len` that is not "full rows, then the last one"
     * goes out as it is, and the host decides. */
    uint64_t before = h ? (uint64_t)pitch * (h - 1) : 0;
    uint32_t row = before < len ? (uint32_t)(len - before) : 0;
    if (h > 1 && row && row < pitch) {
        uint32_t packed = row * h;                /* less than len */
        uint8_t *p = malloc(packed);
        if (p) {
            for (uint32_t i = 0; i < h; i++) memcpy(p + (size_t)i * row, (const uint8_t *)src + (size_t)i * pitch, row);
            frame(WLB_texture_write, 0, 0, A(tex, x, y, w, h, 0, packed, row), &(Part){p, packed}, 1);
            free(p);
            return 0;
        }
    }
    frame(WLB_texture_write, 0, 0, A(tex, x, y, w, h, 0, len, pitch), &(Part){src, len}, 1);
    return 0;
}
uint32_t wgpu_sampler_create(uint32_t dev, uint32_t desc) { return make(WLB_sampler_create, A(dev, desc), NULL, 0); }

uint32_t wgpu_submit(uint32_t enc) { frame(WLB_submit, 0, 0, A(enc), NULL, 0); retire(enc); flush(); return 0; }
uint32_t wgpu_wait(void) { frame(WLB_wait, WLB_F_REPLY, 0, NULL, 0, NULL, 0); return answer(NULL, 0); }

/* Answers with the host's handle, 0 when there is no drawable: this is what paces the guest. */
uint32_t wgpu_surface_acquire(uint32_t dev) {
    if (G.surface) return G.surface;
    uint32_t h = number();
    if (!h) return 0;
    frame(WLB_surface_acquire, WLB_F_REPLY, h, A(dev), NULL, 0);
    if (!answer(NULL, 0)) { retire(h); return 0; }
    return G.surface = h;
}
uint32_t wgpu_present(uint32_t tex) {
    frame(WLB_present, 0, 0, A(tex), NULL, 0);
    retire(tex);
    if (tex == G.surface) G.surface = 0;
    flush();
    return 0;
}
uint32_t wgpu_destroy(uint32_t h) { frame(WLB_destroy, 0, 0, A(h), NULL, 0); retire(h); if (h == G.surface) G.surface = 0; return 0; }

static uint32_t ask(uint32_t op) { frame(op, WLB_F_REPLY, 0, NULL, 0, NULL, 0); return answer(NULL, 0); }
uint32_t wgpu_surface_size(void) { return ask(WLB_surface_size); }
uint32_t wgpu_last_error(void) { return wgpu_connection_lost() ? 1 : ask(WLB_last_error); }
uint32_t wgpu_shader_error_pos(void) { return ask(WLB_shader_error_pos); }
