/* wasmdroid's side of the machine: a part of jit/unkernel_host.c, which includes it.
 *
 *   gl_*    virtio-gpu with VIRGL: its own thread runs both queues and the renderer
 *           (desktop/wasmdroid_virgl.c), so no virtual CPU waits for the GPU
 *   kws_*   reads a wasmdroid .kwsnap into a snapshot of ours
 *   tty_*   runs commands in the guest over vsock (its kwtty service), without a console
 *
 * Everything read from the guest or a .kwsnap is checked as untrusted input. */

enum {
    GL_CTX_CREATE = 0x200, GL_CTX_DESTROY, GL_CTX_ATTACH, GL_CTX_DETACH, GL_CREATE_3D, GL_TO_HOST, GL_FROM_HOST, GL_SUBMIT,
    GL_CAPSET_INFO = 0x108, GL_CAPSET = 0x109, GL_OK_CAPSET_INFO = 0x1102, GL_OK_CAPSET = 0x1103,
};
#define GL_CREATE_BYTES 72u
#define GL_CTX_BYTES 96u
#define GL_REPLY 2048u
#define GL_MAX_RES 65536u
#define GL_MAX_CTX 4096u

typedef struct GlRes {
    struct GlRes *next;
    uint32_t id, npages;
    GpuPage *pages;
    uint8_t create[GL_CREATE_BYTES]; /* RESOURCE_CREATE_3D as the guest sent it */
} GlRes;

typedef struct GlCtx {
    struct GlCtx *next;
    uint32_t id, nattached, cap;
    uint32_t *attached;
    uint8_t create[GL_CTX_BYTES];
} GlCtx;

typedef struct { uint32_t queue, head, written, need; } GlAnswer;

/* The renderer's state, made or read while its machine goes on. Shared by snapshots and machines. */
struct GpuBlob {
    int refs, state; /* 0: being made, 1: there, -1: failed */
    uint8_t *data;
    uint64_t len;
    double save_ms;
    pthread_mutex_t lock;
    pthread_cond_t done;
};

struct Gl {
    Sandbox *sb;
    WdVirgl *v;
    pthread_t thread;
    int started;
    pthread_mutex_t lock; /* the device: held while the thread works */
    pthread_mutex_t bell_lock;
    pthread_cond_t bell, idle;
    int rung, stop, quiesce, quiet, reset, used, dead;
    GlRes *res[256];
    GlCtx *ctx;
    uint32_t nres, nctx;
    uint32_t scan[5]; /* x, y, width, height, resource */
    GlAnswer wait[256];
    uint32_t nwait;
    uint32_t hold;   /* the last picture's fence */
    int drawing;     /* it has not been shown yet */
    GpuBlob *restore, *save;
    double t_start, t_ready, t_shown, t_touch;
    uint64_t pictures;
};

static GpuBlob *blob_new(void) {
    GpuBlob *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    b->refs = 1;
    pthread_mutex_init(&b->lock, NULL);
    pthread_cond_init(&b->done, NULL);
    return b;
}
static GpuBlob *blob_ref(GpuBlob *b) {
    if (b) __atomic_fetch_add(&b->refs, 1, __ATOMIC_SEQ_CST);
    return b;
}
static void blob_drop(GpuBlob *b) {
    if (!b || __atomic_fetch_sub(&b->refs, 1, __ATOMIC_SEQ_CST) != 1) return;
    if (b->data) munmap(b->data, b->len);
    free(b);
}
static void blob_finish(GpuBlob *b, int state) {
    pthread_mutex_lock(&b->lock);
    b->state = state;
    pthread_cond_broadcast(&b->done);
    pthread_mutex_unlock(&b->lock);
}
/* 0 when the blob is there. */
static int blob_wait(GpuBlob *b) {
    pthread_mutex_lock(&b->lock);
    while (!b->state) pthread_cond_wait(&b->done, &b->lock);
    int ok = b->state > 0;
    pthread_mutex_unlock(&b->lock);
    return ok ? 0 : -1;
}

static GpuBlob *blob_open(int fd, uint64_t off, uint64_t len) {
    GpuBlob *b = blob_new();
    void *p = b ? mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, (off_t)off) : MAP_FAILED;
    if (p == MAP_FAILED) { blob_drop(b); return NULL; }
    b->data = p;
    b->len = len;
    b->state = 1;
    return b;
}

/* ---- the device's tables ---- */
static GlRes *gl_res(const Gl *g, uint32_t id) {
    GlRes *r = g->res[id & 255];
    while (r && r->id != id) r = r->next;
    return r;
}
static GlCtx *gl_ctx(const Gl *g, uint32_t id) {
    GlCtx *c = g->ctx;
    while (c && c->id != id) c = c->next;
    return c;
}
static void gl_detach(GlCtx *c, uint32_t id) {
    for (uint32_t i = 0; i < c->nattached; i++)
        if (c->attached[i] == id) { c->attached[i] = c->attached[--c->nattached]; return; }
}
static int gl_attach(GlCtx *c, uint32_t id) {
    for (uint32_t i = 0; i < c->nattached; i++) if (c->attached[i] == id) return 0;
    if (c->nattached == c->cap) {
        uint32_t cap = c->cap ? c->cap * 2 : 16, *p = realloc(c->attached, cap * sizeof *p);
        if (!p) return -1;
        c->attached = p;
        c->cap = cap;
    }
    c->attached[c->nattached++] = id;
    return 0;
}
static GlRes *gl_res_add(Gl *g, const uint8_t create[GL_CREATE_BYTES]) {
    GlRes *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->id = get_u32(create + GPU_HDR);
    memcpy(r->create, create, GL_CREATE_BYTES);
    r->next = g->res[r->id & 255];
    g->res[r->id & 255] = r;
    g->nres++;
    return r;
}
static GlCtx *gl_ctx_add(Gl *g, const uint8_t *create, size_t n) {
    GlCtx *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    memcpy(c->create, create, n < GL_CTX_BYTES ? n : GL_CTX_BYTES);
    c->id = get_u32(create + 16);
    GlCtx **at = &g->ctx; /* keep their order */
    while (*at) at = &(*at)->next;
    *at = c;
    g->nctx++;
    return c;
}
static void gl_clear(Gl *g) {
    for (uint32_t i = 0; i < 256; i++)
        for (GlRes *r; (r = g->res[i]);) { g->res[i] = r->next; free(r->pages); free(r); }
    for (GlCtx *c; (c = g->ctx);) { g->ctx = c->next; free(c->attached); free(c); }
    g->nres = g->nctx = g->nwait = 0;
    g->drawing = 0;
    memset(g->scan, 0, sizeof g->scan);
}

static int gl_pages(Vcpu *v, GlRes *r, const uint8_t *entries, uint32_t n) {
    GpuPage *p = malloc((n + 1ull) * sizeof *p);
    uint64_t total = 0;
    if (!p) return -1;
    for (uint32_t i = 0; i < n; i++) {
        p[i] = (GpuPage){get_u64(entries + 16ull * i), get_u32(entries + 16ull * i + 8), (uint32_t)total};
        total += p[i].len;
        if (!mem_ok(v, p[i].addr, p[i].len) || total > UINT32_MAX) { free(p); return -1; }
    }
    free(r->pages);
    r->pages = p;
    r->npages = n;
    return 0;
}

/* Copy between a resource's guest pages, from byte `off`, and `buf`. Past the last page the
 * guest reads as zeros and writes go nowhere. */
static void gl_copy(Vcpu *v, const GlRes *r, uint64_t off, uint8_t *buf, uint64_t n, int to_guest) {
    uint32_t lo = 0, hi = r->npages;
    while (lo < hi) { /* the first page that starts after `off` */
        uint32_t mid = (lo + hi) / 2;
        if (r->pages[mid].start <= off) lo = mid + 1;
        else hi = mid;
    }
    for (uint32_t i = lo ? lo - 1 : 0; n && i < r->npages; i++) {
        const GpuPage *p = &r->pages[i];
        uint64_t skip = off - p->start;
        if (off < p->start || skip >= p->len) continue;
        uint64_t k = p->len - skip < n ? p->len - skip : n;
        uint8_t *guest = v->jit.mem + p->addr + skip;
        if (to_guest) memcpy(guest, buf, k);
        else memcpy(buf, guest, k);
        off += k;
        buf += k;
        n -= k;
    }
    if (!to_guest) memset(buf, 0, n);
}

static uint32_t gl_minify(uint32_t n, uint32_t level) { n = level < 32 ? n >> level : 0; return n ? n : 1; }

/* TRANSFER_TO_HOST_3D, _FROM_HOST_3D: between the guest's layout and rows without gaps. */
static uint32_t gl_transfer(Vcpu *v, Gl *g, const uint8_t *c, size_t n, int to_host) {
    if (n < 72) return GPU_ERR_PARAMETER;
    const uint32_t w = get_u32(c + 36), h = get_u32(c + 40), d = get_u32(c + 44), level = get_u32(c + 60);
    const uint64_t offset = get_u64(c + 48);
    const GlRes *r = gl_res(g, get_u32(c + 56));
    uint8_t cmd[72];
    if (!r) return GPU_ERR_RESOURCE;
    const uint32_t target = get_u32(r->create + 28), format = get_u32(r->create + 32);
    uint64_t row = w, rows = 1, layers = 1, stride = 0, layer = 0;
    if (target) {
        uint32_t f = wd_format(g->v, format), bw = f & 255, bh = f >> 8 & 255, bytes = f >> 16;
        if (!bw || !bh || !bytes) return GPU_ERR_PARAMETER;
        uint64_t wide = gl_minify(get_u32(r->create + 40), level), high = gl_minify(get_u32(r->create + 44), level);
        row = ((w ? w : 1ull) + bw - 1) / bw * bytes;
        rows = ((h ? h : 1ull) + bh - 1) / bh;
        layers = d ? d : 1;
        stride = get_u32(c + 64) ? get_u32(c + 64) : (wide + bw - 1) / bw * bytes;
        layer = get_u32(c + 68) ? get_u32(c + 68) : (high + bh - 1) / bh * stride;
    }
    if (rows > 65536 || layers > 65536 || row > 1u << 28 || row * rows * layers > 1u << 28) return GPU_ERR_PARAMETER;
    const uint64_t total = row * rows * layers;
    uint8_t *buf = wd_buffer(g->v, (uint32_t)total);
    if (!buf) return GPU_ERR_MEMORY;
    memcpy(cmd, c, 72);
    put_u64(cmd + 48, 0);
    put_u32(cmd + 64, target ? (uint32_t)row : 0);
    put_u32(cmd + 68, target ? (uint32_t)(row * rows) : 0);
    uint32_t rc = 0;
    for (int pass = 0; pass < 2 && !rc; pass++) {
        if (pass == to_host) rc = wd_command(g->v, cmd, 72, (uint32_t)total);
        else if (!target || (stride == row && layers == 1)) gl_copy(v, r, offset, buf, total, !to_host);
        else
            for (uint64_t z = 0; z < layers; z++)
                for (uint64_t y = 0; y < rows; y++)
                    gl_copy(v, r, offset + z * layer + y * stride, buf + (z * rows + y) * row, row, !to_host);
    }
    return rc ? rc : GPU_OK;
}

/* ---- pictures ---- */
static int gl_passed(Gl *g, uint32_t fence) { return g->dead || (int32_t)(wd_fences_done(g->v) - fence) >= 0; }

static void gl_show(Gl *g) {
    Devices *d = &g->sb->dev;
    g->drawing = 0;
    if (!g->scan[4] || d->screen->width != g->scan[2] || d->screen->height != g->scan[3]) return;
    pthread_mutex_lock(&d->picture);
    int bad = wd_picture(g->v, (uint32_t *)(void *)((uint8_t *)d->screen + SCREEN_OFFSET), g->scan[2], g->scan[3]);
    pthread_mutex_unlock(&d->picture);
    if (bad) return;
    g->pictures++;
    d->flushes++;
    screen_changed(g->sb);
    uint64_t touched = __atomic_exchange_n(&d->touched, 0, __ATOMIC_SEQ_CST);
    if (!g->t_shown) {
        g->t_shown = now_ms();
        if (g->sb->o->note) g->sb->o->note(g->sb, NOTE_PICTURE, 0);
    }
    if (touched) {
        d->touch_ms = (double)(clock_ns(CLOCK_MONOTONIC) - touched) / 1e6;
        if (g->sb->o->note) g->sb->o->note(g->sb, NOTE_TOUCH, 0);
    }
}

static void gl_present(Gl *g) {
    while (g->drawing) {
        if (gl_passed(g, g->hold)) gl_show(g);
        else usleep(50);
    }
    g->hold = wd_present(g->v, g->scan[4], g->scan[0], g->scan[1], g->scan[2], g->scan[3]);
    g->drawing = g->hold != 0;
}

/* ---- commands ---- */
static uint32_t gl_command(Vcpu *v, Gl *g, const uint8_t *c, size_t n, uint8_t *out, uint32_t *out_len) {
    const uint32_t type = get_u32(c), a = n >= GPU_HDR + 4 ? get_u32(c + GPU_HDR) : 0;
    GlRes *r;
    GlCtx *x;
    uint32_t rc;
    if (g->dead && type >= GL_CTX_CREATE && type <= GL_SUBMIT) return GPU_ERR;
    switch (type) {
    case GL_CAPSET_INFO: {
        static const uint32_t info[2][3] = {{1, 1, 308}, {2, 2, 1408}};
        if (a < 2) memcpy(out + GPU_HDR, info[a], 12);
        *out_len = GPU_HDR + 16;
        return GL_OK_CAPSET_INFO;
    }
    case GL_CAPSET: {
        uint32_t len = g->dead ? 0 : wd_capset(g->v, a, out + GPU_HDR, GL_REPLY - GPU_HDR);
        if (!len) return GPU_ERR_PARAMETER;
        *out_len = GPU_HDR + len;
        return GL_OK_CAPSET;
    }
    case GL_CTX_CREATE: {
        uint32_t id = get_u32(c + 16);
        if (n < GL_CTX_BYTES || !id || gl_ctx(g, id) || g->nctx == GL_MAX_CTX) return GPU_ERR_PARAMETER;
        if ((rc = wd_command(g->v, c, GL_CTX_BYTES, 0))) return rc;
        return gl_ctx_add(g, c, n) ? GPU_OK : GPU_ERR_MEMORY;
    }
    case GL_CTX_DESTROY:
        for (GlCtx **at = &g->ctx; (x = *at); at = &x->next) {
            if (x->id != get_u32(c + 16)) continue;
            *at = x->next;
            free(x->attached);
            free(x);
            g->nctx--;
            break;
        }
        rc = wd_command(g->v, c, (uint32_t)n, 0);
        return rc ? rc : GPU_OK;
    case GL_CTX_ATTACH: case GL_CTX_DETACH:
        if (n < GPU_HDR + 8 || !(x = gl_ctx(g, get_u32(c + 16)))) return GPU_ERR_PARAMETER;
        if (!gl_res(g, a)) return GPU_OK; /* a 2D resource: the renderer does not know it */
        if ((rc = wd_command(g->v, c, (uint32_t)n, 0))) return rc;
        if (type == GL_CTX_DETACH) gl_detach(x, a);
        else if (gl_attach(x, a)) return GPU_ERR_MEMORY;
        return GPU_OK;
    case GL_CREATE_3D:
        if (n < GL_CREATE_BYTES || !a || gl_res(g, a) || gpu_res(g->sb, a)) return GPU_ERR_RESOURCE;
        if (g->nres == GL_MAX_RES) return GPU_ERR_MEMORY;
        if ((rc = wd_command(g->v, c, GL_CREATE_BYTES, 0))) return rc;
        return gl_res_add(g, c) ? GPU_OK : GPU_ERR_MEMORY;
    case GPU_UNREF:
        if (!gl_res(g, a)) break;
        if (g->scan[4] == a) {
            memset(g->scan, 0, sizeof g->scan);
            g->drawing = 0;
            gpu_scan_mode(g->sb, 0, 0);
        }
        for (x = g->ctx; x; x = x->next) gl_detach(x, a);
        rc = wd_command(g->v, c, (uint32_t)n, 0);
        for (GlRes **at = &g->res[a & 255]; (r = *at); at = &r->next) {
            if (r->id != a) continue;
            *at = r->next;
            free(r->pages);
            free(r);
            g->nres--;
            break;
        }
        return rc ? rc : GPU_OK;
    case GPU_ATTACH: {
        if (!(r = gl_res(g, a))) break;
        uint32_t count = n >= GPU_HDR + 8 ? get_u32(c + GPU_HDR + 4) : UINT32_MAX;
        if (n < GPU_HDR + 8 || count > (n - GPU_HDR - 8) / 16) return GPU_ERR_PARAMETER;
        return gl_pages(v, r, c + GPU_HDR + 8, count) ? GPU_ERR_PARAMETER : GPU_OK;
    }
    case GPU_DETACH:
        if (!(r = gl_res(g, a))) break;
        r->npages = 0;
        return GPU_OK;
    case GL_TO_HOST: case GL_FROM_HOST: return gl_transfer(v, g, c, n, type == GL_TO_HOST);
    case GL_SUBMIT:
        g->used = 1;
        rc = wd_command(g->v, c, (uint32_t)n, 0);
        return rc ? rc : GPU_OK;
    case GPU_SET_SCANOUT: {
        uint32_t s[6] = {0};
        for (uint32_t i = 0; i < 6 && GPU_HDR + 4 * i + 4 <= n; i++) s[i] = get_u32(c + GPU_HDR + 4 * i);
        if (s[4]) return GPU_ERR_SCANOUT;
        if (!s[5] || !s[2] || !s[3] || !(r = gl_res(g, s[5]))) {
            g->drawing = 0;
            memset(g->scan, 0, sizeof g->scan);
            break;
        }
        uint32_t w = get_u32(r->create + 40), h = get_u32(r->create + 44);
        if (s[2] > 16384 || s[3] > 16384 || s[0] > w || s[2] > w - s[0] || s[1] > h || s[3] > h - s[1] ||
            (uint64_t)s[2] * s[3] * 4 > SCREEN_MAX_BYTES) return GPU_ERR_PARAMETER;
        g->sb->dev.s.scan_id = 0;
        memcpy(g->scan, s, 16);
        g->scan[4] = s[5];
        gpu_scan_mode(g->sb, s[2], s[3]);
        return GPU_OK;
    }
    case GPU_FLUSH: {
        uint32_t id = n >= GPU_HDR + 20 ? get_u32(c + GPU_HDR + 16) : 0;
        if (!gl_res(g, id)) break;
        if (id == g->scan[4] && !g->dead) gl_present(g);
        return GPU_OK;
    }
    default: break;
    }
    return gpu_command(v, c, n, out, out_len); /* 2D, and what both have */
}

/* Run what the driver queued. Returns 1 if something was done. */
static int gl_work(Gl *g) {
    Vcpu *v = &g->sb->cpu[0];
    DevState *s = &g->sb->dev.s;
    int did = 0, pushed[2] = {0, 0};
    for (uint32_t index = 0; index < 2; index++) {
        Virtq *q = &s->q[index];
        while (g->nwait < 256 && !__atomic_load_n(&g->stop, __ATOMIC_RELAXED)) {
            if (g->drawing && gl_passed(g, g->hold)) gl_show(g);
            uint32_t done = 0;
            while (done < g->nwait && gl_passed(g, g->wait[done].need)) {
                GlAnswer *w = &g->wait[done++];
                virtq_push(v, &s->q[w->queue], w->head, w->written);
                pushed[w->queue] = 1;
            }
            if (done) memmove(g->wait, g->wait + done, (g->nwait -= done) * sizeof *g->wait);
            Request r;
            int got = virtq_pop(v, q, &r);
            if (got < 0) {
                log_err("the virtio-gpu driver broke its queue %u; the display stops", index);
                s->q[0] = s->q[1] = (Virtq){0};
                g->nwait = 0;
                return 1;
            }
            if (!got) break;
            did = 1;
            uint32_t written = 0, fenced = 0;
            if (index == 1) gpu_cursor(v, r.in, r.n);
            else if (r.n >= GPU_HDR) {
                uint8_t reply[GL_REPLY] = {0};
                uint32_t len = GPU_HDR, type = get_u32(r.in);
                put_u32(reply, gl_command(v, g, r.in, r.n, reply, &len));
                fenced = get_u32(r.in + 4) & 3;
                if (fenced & 1) {
                    put_u32(reply + 4, fenced);
                    memcpy(reply + 8, r.in + 8, 13);
                }
                if (type == GL_FROM_HOST) fenced = 0; /* the pixels are there */
                written = virtq_reply(v, &r, reply, len);
            }
            /* A finished command is answered at once, but its program waits for the last picture:
             * that paces the guest to what the GPU draws. Answers keep their order. */
            if (index == 0 && (g->nwait || (fenced & 1 && g->drawing && !gl_passed(g, g->hold))))
                g->wait[g->nwait++] = (GlAnswer){index, r.head, written, g->hold};
            else {
                virtq_push(v, q, r.head, written);
                pushed[index] = 1;
                virtq_interrupt(v, q);
            }
            request_free(&r);
        }
    }
    for (uint32_t i = 0; i < 2; i++) if (pushed[i]) virtq_interrupt(v, &s->q[i]);
    return did;
}

/* ---- the thread ---- */
static void gl_ring(Gl *g) {
    pthread_mutex_lock(&g->bell_lock);
    g->rung = 1;
    pthread_cond_signal(&g->bell);
    pthread_mutex_unlock(&g->bell_lock);
}

static void gl_log(const char *line) { log_err("%s", line); }

static int gl_open(Gl *g) {
    char why[512];
    WdConfig cfg = {.virgl_wasm = g->sb->o->virgl, .log = gl_log};
    if ((g->v = wd_create(&cfg, why, sizeof why))) return 0;
    log_err("no 3D: %s", why);
    g->dead = 1;
    return -1;
}

/* Make what the guest has made again, then fill it. */
static int gl_restore(Gl *g) {
    uint8_t cmd[GPU_HDR + 8];
    int bad = 0;
    for (GlCtx *x = g->ctx; x; x = x->next) {
        put_u32(x->create + 4, get_u32(x->create + 4) & ~1u);
        bad |= wd_command(g->v, x->create, GL_CTX_BYTES, 0) != 0;
    }
    for (uint32_t i = 0; i < 256; i++)
        for (GlRes *r = g->res[i]; r; r = r->next) {
            put_u32(r->create + 4, get_u32(r->create + 4) & ~1u);
            bad |= wd_command(g->v, r->create, GL_CREATE_BYTES, 0) != 0;
        }
    for (GlCtx *x = g->ctx; x; x = x->next)
        for (uint32_t i = 0; i < x->nattached; i++) {
            memset(cmd, 0, sizeof cmd);
            put_u32(cmd, GL_CTX_ATTACH);
            put_u32(cmd + 16, x->id);
            put_u32(cmd + GPU_HDR, x->attached[i]);
            bad |= wd_command(g->v, cmd, sizeof cmd, 0) != 0;
        }
    if (!bad) bad = blob_wait(g->restore) || wd_restore(g->v, g->restore->data, g->restore->len);
    if (!bad && g->scan[4]) gl_present(g);
    return bad ? -1 : 0;
}

static void gl_save(Gl *g) {
    GpuBlob *b = g->save;
    int rc = -1;
    double end = now_ms() + 2000;
    if (g->v && !g->dead)
        while ((rc = wd_save(g->v, &b->data, &b->len)) == 1 && now_ms() < end) {
            wd_fences_done(g->v);
            usleep(1000);
        }
    b->save_ms = g->v ? wd_stats(g->v)->save_ms : 0;
    if (rc) log_err("the GPU's state cannot be saved%s", rc == 1 ? ": a query is still open" : "");
    g->save = NULL;
    blob_finish(b, rc ? -1 : 1);
    blob_drop(b);
}

static void *gl_thread(void *arg) {
    Gl *g = arg;
    us_thread_setup("gpu");
    pthread_mutex_lock(&g->lock);
    if (!gl_open(g) && g->restore) {
        if (gl_restore(g)) {
            log_err("the GPU's state was not restored; the display stays as it is");
            g->dead = 1;
        }
        g->used = 1;
    }
    blob_drop(g->restore);
    g->restore = NULL;
    g->t_ready = now_ms();
    while (!__atomic_load_n(&g->stop, __ATOMIC_ACQUIRE)) {
        if (g->save) gl_save(g);
        if (g->reset) { /* the driver starts over */
            g->reset = 0;
            if (g->used || g->dead) { wd_destroy(g->v); g->v = NULL; g->dead = g->used = 0; gl_open(g); }
        }
        if (!g->dead && g->v && wd_dead(g->v)) g->dead = 1;
        int did = gl_work(g), busy = g->drawing || g->nwait;
        g->quiet = !did && !busy;
        if (g->quiet && g->quiesce) pthread_cond_broadcast(&g->idle);
        pthread_mutex_unlock(&g->lock);
        pthread_mutex_lock(&g->bell_lock);
        if (!g->rung && !did && !g->stop) {
            if (busy) pthread_cond_timedwait_relative_np(&g->bell, &g->bell_lock, &(struct timespec){.tv_nsec = 100000});
            else pthread_cond_wait(&g->bell, &g->bell_lock);
        }
        g->rung = 0;
        pthread_mutex_unlock(&g->bell_lock);
        pthread_mutex_lock(&g->lock);
    }
    if (g->save) gl_save(g);
    pthread_mutex_unlock(&g->lock);
    if (g->v && !g->sb->o->quiet) {
        const WdStats *w = wd_stats(g->v);
        log_err("3D on %s: %u/%u native, load %.0f ms, JIT %.0f ms, GL %.0f ms, restore %.0f ms, first picture %.0f ms after the start; "
                "%llu pictures, %llu commands, %llu GL calls", w->renderer, w->native, w->total, w->load_ms, w->jit_ms, w->gl_ms,
                w->restore_ms, g->t_shown ? g->t_shown - g->t_start : 0.0, (unsigned long long)g->pictures,
                (unsigned long long)w->commands, (unsigned long long)w->gl_calls);
    }
    wd_destroy(g->v);
    return NULL;
}

static int gl_create(Sandbox *sb) {
    Gl *g = calloc(1, sizeof *g);
    if (!g) return -1;
    g->sb = sb;
    g->t_start = now_ms();
    pthread_mutex_init(&g->lock, NULL);
    pthread_mutex_init(&g->bell_lock, NULL);
    pthread_cond_init(&g->bell, NULL);
    pthread_cond_init(&g->idle, NULL);
    sb->dev.gl = g;
    return 0;
}
/* Start the thread, once the tables hold what a snapshot had. */
static int gl_start(Sandbox *sb) {
    Gl *g = sb->dev.gl;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16u << 20); /* the renderer runs on it, as compiled code */
    g->started = !pthread_create(&g->thread, &attr, gl_thread, g);
    pthread_attr_destroy(&attr);
    return g->started ? 0 : -1;
}
static void gl_destroy(Sandbox *sb) {
    Gl *g = sb->dev.gl;
    if (!g) return;
    if (g->started) {
        __atomic_store_n(&g->stop, 1, __ATOMIC_RELEASE);
        gl_ring(g);
        pthread_join(g->thread, NULL);
    }
    blob_drop(g->restore);
    gl_clear(g);
    free(g);
    sb->dev.gl = NULL;
}

static void gl_lock(Gl *g) { pthread_mutex_lock(&g->lock); }
static void gl_unlock(Gl *g) { pthread_mutex_unlock(&g->lock); }
static void gl_restore_from(Gl *g, GpuBlob *b) {
    g->restore = blob_ref(b);
    if (g->scan[4]) gpu_scan_mode(g->sb, g->scan[2], g->scan[3]);
}

/* The driver resets the device. On CPU 0, with g->lock. */
static void gl_reset(Gl *g) {
    gl_clear(g);
    g->reset = 1;
}

/* ---- snapshots ---- */
/* Finish what is queued and stop at the next command: then the guest's memory, the device's
 * tables and the renderer agree. The renderer is saved after gl_resume(), before it runs
 * anything else, while the guest goes on. */
static void gl_pause(Gl *g) {
    pthread_mutex_lock(&g->lock);
    g->quiesce = 1;
    g->quiet = 0;
    gl_ring(g);
    while (!g->quiet) pthread_cond_wait(&g->idle, &g->lock);
    g->quiesce = 0;
}
static void gl_resume(Gl *g, GpuBlob *save) {
    g->save = blob_ref(save);
    pthread_mutex_unlock(&g->lock);
    gl_ring(g);
}

static int gl_tables_save(const Gl *g, Buffer *b) {
    uint32_t head[2] = {g->nctx, g->nres};
    int bad = buffer_add(b, head, sizeof head) || buffer_add(b, g->scan, sizeof g->scan);
    for (const GlCtx *x = g->ctx; x; x = x->next)
        bad |= buffer_add(b, x->create, GL_CTX_BYTES) || buffer_add(b, &x->nattached, 4) || buffer_add(b, x->attached, x->nattached * 4ull);
    for (uint32_t i = 0; i < 256; i++)
        for (const GlRes *r = g->res[i]; r; r = r->next)
            bad |= buffer_add(b, r->create, GL_CREATE_BYTES) || buffer_add(b, &r->npages, 4) ||
                   buffer_add(b, r->pages, r->npages * sizeof *r->pages);
    return bad;
}

static int gl_tables_load(Vcpu *v, Gl *g, const uint8_t *p, const uint8_t *end) {
#define NEED(n) if ((uint64_t)(end - p) < (uint64_t)(n)) return -1
    NEED(8 + sizeof g->scan);
    uint32_t nctx = get_u32(p), nres = get_u32(p + 4);
    memcpy(g->scan, p + 8, sizeof g->scan);
    p += 8 + sizeof g->scan;
    if (nctx > GL_MAX_CTX || nres > GL_MAX_RES) return -1;
    while (nctx--) {
        NEED(GL_CTX_BYTES + 4);
        GlCtx *x = gl_ctx_add(g, p, GL_CTX_BYTES);
        uint32_t n = get_u32(p + GL_CTX_BYTES);
        p += GL_CTX_BYTES + 4;
        NEED(n * 4ull);
        for (uint32_t i = 0; x && i < n; i++) if (gl_attach(x, get_u32(p + 4ull * i))) return -1;
        if (!x) return -1;
        p += n * 4ull;
    }
    while (nres--) {
        NEED(GL_CREATE_BYTES + 4);
        if (gl_res(g, get_u32(p + GPU_HDR))) return -1;
        GlRes *r = gl_res_add(g, p);
        uint32_t n = get_u32(p + GL_CREATE_BYTES);
        p += GL_CREATE_BYTES + 4;
        NEED(n * (uint64_t)sizeof *r->pages);
        if (!r || !(r->pages = malloc((n + 1ull) * sizeof *r->pages))) return -1;
        memcpy(r->pages, p, n * sizeof *r->pages);
        r->npages = n;
        p += n * sizeof *r->pages;
        uint64_t at = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (!mem_ok(v, r->pages[i].addr, r->pages[i].len) || r->pages[i].start != at) return -1;
            at += r->pages[i].len;
        }
    }
#undef NEED
    const GlRes *r = g->scan[4] ? gl_res(g, g->scan[4]) : NULL;
    if (!g->scan[4]) return 0;
    uint32_t w = r ? get_u32(r->create + 40) : 0, h = r ? get_u32(r->create + 44) : 0;
    return !r || g->scan[0] > w || g->scan[2] > w - g->scan[0] || g->scan[1] > h || g->scan[3] > h - g->scan[1] ||
           !g->scan[2] || !g->scan[3] || (uint64_t)g->scan[2] * g->scan[3] * 4 > SCREEN_MAX_BYTES ? -1 : 0;
}

/* ---- .kwsnap (KWSNAP1, decompressed): JSON about the devices, the GPU's blob, then the RAM
 * that is not zero in chunks of 64 KiB ---- */
#define KWS_CHUNK 65536u

/* Just enough JSON: values are found, not checked for style. All return NULL at the end. */
static const char *js_space(const char *p, const char *end) {
    while (p && p < end && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++;
    return p && p < end ? p : NULL;
}
static const char *js_skip(const char *p, const char *end) {
    int depth = 0;
    if (!(p = js_space(p, end))) return NULL;
    do {
        if (*p == '"') {
            for (p++; p < end && *p != '"'; p++) if (*p == '\\') p++;
            if (p >= end) return NULL;
            p++;
        } else if (*p == '{' || *p == '[') depth++, p++;
        else if (*p == '}' || *p == ']') depth--, p++;
        else if (depth) p++;
        else while (p < end && !strchr(",]} \r\n\t", *p)) p++;
    } while (depth > 0 && p < end);
    return p <= end && !depth ? p : NULL;
}
static const char *js_key(const char *obj, const char *end, const char *key) {
    const char *p = js_space(obj, end);
    if (!p || *p++ != '{') return NULL;
    for (;;) {
        if (!(p = js_space(p, end)) || *p != '"') return NULL;
        const char *name = p + 1, *after = js_skip(p, end);
        if (!after || !(p = js_space(after, end)) || *p++ != ':') return NULL;
        if ((size_t)(after - 1 - name) == strlen(key) && !memcmp(name, key, strlen(key))) return js_space(p, end);
        if (!(p = js_skip(p, end)) || !(p = js_space(p, end)) || *p++ != ',') return NULL;
    }
}
/* The next item of an array: start with *at = NULL. */
static const char *js_item(const char *array, const char *end, const char **at) {
    const char *p;
    if (!*at) {
        p = js_space(array, end);
        if (!p || *p++ != '[' || !(p = js_space(p, end)) || *p == ']') return NULL;
    } else if (!(p = js_space(*at, end)) || *p++ != ',' || !(p = js_space(p, end))) return NULL;
    return (*at = js_skip(p, end)) ? p : NULL;
}
static double js_number(const char *p, const char *end) {
    char b[40] = "";
    if (p && *p == '"') p++; /* bigints are strings */
    for (size_t i = 0; p && i < sizeof b - 1 && p + i < end && strchr("0123456789+-.eE", p[i]); i++) b[i] = p[i];
    return strtod(b, NULL);
}
static size_t js_base64(const char *p, const char *end, uint8_t *out, size_t cap) {
    uint32_t bits = 0, have = 0;
    size_t n = 0;
    if (!p || *p != '"') return 0;
    for (p++; p < end && *p != '"' && *p != '='; p++) {
        const char *set = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/", *k = strchr(set, *p);
        if (!k || !*k) return 0;
        bits = bits << 6 | (uint32_t)(k - set);
        if ((have += 6) < 8) continue;
        have -= 8;
        if (n == cap) return 0;
        out[n++] = (uint8_t)(bits >> have);
    }
    return n;
}

static int kws_read(FILE *f, void *p, size_t n) { return fread(p, 1, n, f) == n ? 0 : -1; }

/* The devices of `json` as devices_save() would have written them. */
static const char *kws_devices(const char *json, const char *end, const RunOptions *o, SnapHeader *h, Buffer *out) {
    const char *dev = js_key(json, end, "devices"), *gpu = js_key(dev, end, "gpu"), *virgl = js_key(gpu, end, "virgl"), *at = NULL;
    const char *vs = js_key(dev, end, "vsock"), *port = js_item(js_key(gpu, end, "transport"), end, &at);
    if (!virgl || *virgl != '{' || !port || !vs) return "it has no virgl GPU";
    h->vsock_cid = (uint32_t)js_number(js_key(vs, end, "guestCid"), end);
    h->vsock_rx_max = (uint32_t)js_number(js_key(vs, end, "rxMax"), end);
    if (h->vsock_rx_max <= VS_HEADER || h->vsock_rx_max > 1u << 20) return "its vsock is not one";
    DevState s = {.display = 1, .ndisks = o->ndisks, .gl = 1};
    uint32_t disks = 0;
    for (at = NULL; js_item(js_key(json, end, "disks"), end, &at);) disks++;
    if (disks != o->ndisks) return "give its disks with --disk, in their order";
    for (uint32_t i = 0; i < o->ndisks; i++) s.disk_id[i] = o->disks[i].id;
    s.status = (uint32_t)js_number(js_key(port, end, "status"), end);
    s.isr = (uint32_t)js_number(js_key(port, end, "isr"), end);
    s.features = (uint64_t)js_number(js_key(port, end, "features"), end);
    s.input_open = (uint32_t)js_number(js_key(js_key(dev, end, "input"), end, "mask"), end) & 7;
    at = NULL;
    for (uint32_t i = 0; i < 2; i++) {
        const char *q = js_item(js_key(port, end, "queues"), end, &at);
        if (!q) return "its GPU has no queues";
        s.q[i] = (Virtq){(uint32_t)js_number(js_key(q, end, "num"), end), (uint32_t)js_number(js_key(q, end, "lastAvail"), end) & 0xffff,
                         (uint64_t)js_number(js_key(q, end, "desc"), end), (uint64_t)js_number(js_key(q, end, "avail"), end),
                         (uint64_t)js_number(js_key(q, end, "used"), end)};
    }
    uint8_t scan[64] = {0};
    js_base64(js_key(virgl, end, "scanout"), end, scan, sizeof scan);
    s.want_w = get_u32(scan + GPU_HDR + 8);
    s.want_h = get_u32(scan + GPU_HDR + 12);
    if (buffer_add(out, &s, sizeof s)) return "out of memory";
    const size_t counts = out->n;
    uint32_t head[7] = {0, 0, get_u32(scan + 24), get_u32(scan + 28), s.want_w, s.want_h, get_u32(scan + 44)};
    if (buffer_add(out, head, sizeof head)) return "out of memory";
    uint8_t zero[GL_CTX_BYTES] = {0};
    at = NULL;
    for (const char *c; (c = js_item(js_key(virgl, end, "contexts"), end, &at)); head[0]++) {
        uint8_t create[GL_CTX_BYTES] = {0};
        if (js_base64(js_key(c, end, "create"), end, create, sizeof create) < GPU_HDR) return "a context is damaged";
        size_t where = out->n + GL_CTX_BYTES;
        uint32_t n = 0;
        if (buffer_add(out, create, sizeof create) || buffer_add(out, &n, 4)) return "out of memory";
        const char *k = NULL;
        for (const char *i; (i = js_item(js_key(c, end, "attached"), end, &k)); n++) wr32(out, (uint32_t)js_number(i, end));
        put_u32(out->p + where, n);
    }
    at = NULL;
    for (const char *c; (c = js_item(js_key(virgl, end, "resources"), end, &at)); head[1]++) {
        if (js_base64(js_key(c, end, "create"), end, zero, sizeof zero) != GL_CREATE_BYTES) return "a resource is damaged";
        size_t where = out->n + GL_CREATE_BYTES;
        uint32_t n = 0;
        uint64_t start = 0;
        if (buffer_add(out, zero, GL_CREATE_BYTES) || buffer_add(out, &n, 4)) return "out of memory";
        const char *k = NULL;
        for (const char *i; (i = js_item(js_key(c, end, "backing"), end, &k)); n++) {
            const char *e = NULL, *addr = js_item(i, end, &e), *len = addr ? js_item(i, end, &e) : NULL;
            GpuPage p = {(uint64_t)js_number(addr, end), (uint32_t)js_number(len, end), (uint32_t)start};
            if (!len || buffer_add(out, &p, sizeof p)) return "a resource is damaged";
            start += p.len;
        }
        put_u32(out->p + where, n);
    }
    memcpy(out->p + counts, head, sizeof head);
    return NULL;
}

/* Read a .kwsnap stream and write the snapshot file `path`. */
static int kws_import(FILE *f, const char *path, const Module *m, const RunOptions *o) {
    const double t = now_ms();
    char magic[8], tmp[PATH_MAX];
    uint32_t len = 0;
    uint8_t *json = NULL, *chunk = malloc(KWS_CHUNK);
    Buffer dev = {0};
    int fd = -1;
    const char *why = "it is damaged";
    SnapHeader h = {.magic = SNAP_MAGIC, .version = SNAP_VERSION, .header_bytes = sizeof h, .smp = m->h.smp, .ram_off = ALIGN_FILE};
    memcpy(h.sha, m->h.sha, 32);
    snprintf(tmp, sizeof tmp, "%s.%ld.tmp", path, (long)getpid());
    if (!chunk || kws_read(f, magic, 8) || memcmp(magic, "KWSNAP1\n", 8)) { why = "it is not a .kwsnap"; goto out; }
    if (kws_read(f, &len, 4) || !len || len > 64u << 20 || !(json = malloc(len)) || kws_read(f, json, len)) goto out;
    const char *j = (const char *)json, *end = j + len;
    const uint64_t memory = (uint64_t)js_number(js_key(j, end, "memoryBytes"), end);
    const double gpu = js_number(js_key(j, end, "gpuBytes"), end), input = js_number(js_key(j, end, "inputBytes"), end);
    uint32_t chunks = (uint32_t)js_number(js_key(j, end, "chunks"), end);
    h.cpus = (uint32_t)js_number(js_key(j, end, "cpus"), end);
    h.pages = (uint32_t)(memory / WASM_PAGE);
    h.mono_ns = (uint64_t)(js_number(js_key(j, end, "monotonicMs"), end) * 1e6);
    if (js_number(js_key(j, end, "version"), end) != 2) { why = "its version is not 2"; goto out; }
    if (!h.cpus || h.cpus > MAX_CPUS || (h.cpus > 1) != (h.smp != 0)) { why = "give its number of CPUs with --cpus"; goto out; }
    if (memory % WASM_PAGE || h.pages < m->h.init_pages || h.pages > m->h.max_pages || h.pages > 65536 ||
        !(gpu > 0 && gpu < 1u << 30) || !(input >= 0 && input < 1u << 20)) goto out;
    if ((why = kws_devices(j, end, o, &h, &dev))) goto out;
    why = "it is damaged";
    h.dev_bytes = dev.n;
    h.dev_check = fnv1a(dev.p, dev.n);
    h.gpu_bytes = (uint64_t)gpu;
    h.gpu_off = align_up((size_t)(h.ram_off + memory + h.dev_bytes), ALIGN_FILE);
    for (uint64_t left = (uint64_t)input; left--;) if (getc(f) == EOF) goto out;
    if ((fd = open(tmp, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) < 0 || ftruncate(fd, (off_t)(h.gpu_off + h.gpu_bytes))) {
        why = strerror(errno);
        goto out;
    }
    for (uint64_t at = 0; at < h.gpu_bytes;) {
        size_t n = h.gpu_bytes - at < KWS_CHUNK ? (size_t)(h.gpu_bytes - at) : KWS_CHUNK;
        if (kws_read(f, chunk, n)) goto out;
        if (write_at(fd, chunk, n, (off_t)(h.gpu_off + at))) { why = strerror(errno); goto out; }
        at += n;
    }
    while (chunks--) {
        uint32_t index;
        if (kws_read(f, &index, 4) || index >= memory / KWS_CHUNK || kws_read(f, chunk, KWS_CHUNK)) goto out;
        int64_t n = write_sparse(fd, chunk, KWS_CHUNK, (off_t)(h.ram_off + (uint64_t)index * KWS_CHUNK), NULL, 0);
        if (n < 0) { why = strerror(errno); goto out; }
        h.stored_bytes += (uint64_t)n;
    }
    h.check = fnv1a(&h, offsetof(SnapHeader, check));
    if (write_at(fd, dev.p, dev.n, (off_t)(h.ram_off + memory)) || write_at(fd, &h, sizeof h, 0) || rename(tmp, path)) {
        why = strerror(errno);
        goto out;
    }
    why = NULL;
    fprintf(stderr, "clever-unkernel: imported %u CPUs, %.0f of %.0f MiB of memory and %.0f MiB of GPU state in %.2f s\n", h.cpus,
            (double)h.stored_bytes / 1048576, (double)memory / 1048576, gpu / 1048576, (now_ms() - t) / 1e3);
out:
    if (why) log_err("cannot import the .kwsnap: %s", why);
    if (fd >= 0) { close(fd); if (why) unlink(tmp); }
    free(json);
    free(chunk);
    buffer_free(&dev);
    return why ? -1 : 0;
}

/* ---- commands in the guest ----
 * Frames over a vsock connection to kwtty: u8 type, u8 flags, u16 length, data. */
#define TTY_PORT 1022u
enum { TTY_OPEN = 1, TTY_OPENED = 1, TTY_DATA = 2, TTY_EXIT = 4, TTY_ERROR = 5, TTY_EOF = 7, TTY_STDERR = 8 };

/* With vs_lock. */
static void tty_report(Sandbox *sb, Conn *c, int status, const char *error) {
    if (c->tty_done) return;
    c->tty_done = 1;
    if (sb->o->exec_done) sb->o->exec_done(sb, c->tty_id, status, error);
}

/* Data of a command's connection. Nonzero ends it. */
static int tty_serve(Sandbox *sb, Conn *c) {
    size_t at = 0;
    while (c->in.n - at >= 4) {
        const uint8_t *f = c->in.p + at;
        uint32_t n = get_u16(f + 2);
        if (c->in.n - at < 4 + n) break;
        if ((f[0] == TTY_DATA || f[0] == TTY_STDERR) && n && sb->o->exec_output) sb->o->exec_output(sb, c->tty_id, f + 4, n);
        else if (f[0] == TTY_EXIT && n >= 2) tty_report(sb, c, f[4] ? 128 + f[5] : f[5], NULL); /* how, code or signal */
        else if (f[0] == TTY_ERROR) {
            char text[200];
            snprintf(text, sizeof text, "%.*s", (int)n, (const char *)f + 4);
            tty_report(sb, c, 255, text);
        }
        at += 4 + n;
    }
    memmove(c->in.p, c->in.p + at, c->in.n -= at);
    return c->tty_done;
}

static void tty_option(Buffer *b, uint32_t tag, const char *text) {
    wr8(b, tag);
    wr16(b, (uint32_t)strlen(text));
    buffer_add(b, text, strlen(text));
}

/* The guest took the connection: say what to run. */
static void tty_open(Sandbox *sb, Conn *c) {
    Buffer b = {0};
    wr8(&c->out, TTY_OPEN);
    wr8(&c->out, 0);
    wr16(&b, 1);
    for (int i = 0; i < 4; i++) wr16(&b, i == 0 ? 50 : i == 1 ? 200 : 0);
    tty_option(&b, 0x83, "/bin/sh"); /* Android has it too. 0x80: refuse what you do not know */
    tty_option(&b, 0x83, "-c");
    tty_option(&b, 0x83, c->tty_cmd);
    tty_option(&b, 0x85, ""); /* pipes, no terminal */
    wr16(&c->out, (uint32_t)b.n);
    buffer_add(&c->out, b.p, b.n);
    buffer_free(&b);
    const uint8_t eof[4] = {TTY_EOF};
    buffer_add(&c->out, eof, 4);
    vs_flush(sb, c);
}

/* Run `cmd` in the guest. Any thread; o->exec_output and o->exec_done tell of it. */
static int tty_exec(Sandbox *sb, uint32_t id, const char *cmd) {
    static uint32_t next_port;
    if (strlen(cmd) > 60000) return -1;
    Conn *c = calloc(1, sizeof *c);
    if (!c || !(c->tty_cmd = strdup(cmd))) { free(c); return -1; }
    c->guest_port = TTY_PORT;
    c->host_port = 50000 + __atomic_fetch_add(&next_port, 1, __ATOMIC_SEQ_CST) % 10000;
    c->tty_id = id;
    pthread_mutex_lock(&sb->vs_lock);
    c->next = sb->conns;
    sb->conns = c;
    vs_send(sb, c, VS_REQUEST, 0, NULL, 0);
    pthread_mutex_unlock(&sb->vs_lock);
    wake_cpu0(sb);
    return 0;
}
