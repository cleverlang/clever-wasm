/* See unkernel_net.h. One thread owns all state but the two frame queues; it sleeps in poll().
 * Every byte of a frame comes from the guest, so each length is checked before it is used. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE /* getaddrinfo, clock_gettime under -std=c11 */
#endif
#include "unkernel_net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/random.h>
#endif

#include "unkernel_smp.h"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0 /* macOS has SO_NOSIGPIPE instead */
#endif

enum { ARP = 0x0806, IPV4 = 0x0800, ICMP = 1, TCP = 6, UDP = 17 };
enum { FIN = 1, SYN = 2, RST = 4, PSH = 8, ACK = 16 };
enum { ETH = 14, IP = 20, L4 = ETH + IP };
#define NET 0x0a000200u
#define MASK 0xffffff00u
#define GATEWAY 0x0a000202u
#define DNS 0x0a000203u
#define GUEST 0x0a00020fu
#define FROM_GUEST (256u << 10) /* buffered for a socket before the guest's window closes */
#define TO_GUEST (512u << 10)   /* read from a socket before we stop reading */
#define WSCALE 4u
#define MAX_FRAME (ETH + 65535u)
#define MAX_QUEUED (16u << 20) /* bytes of frames waiting, each way */
#define MAX_TCP 1024u
#define MAX_UDP 256u
#define MAX_LOOKUPS 32u
#define UDP_IDLE 60000u
#define RTO 1000u
#define RTO_MAX 8000u
#define RETRIES 8u

static const uint8_t guest_mac[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
static const uint8_t host_mac[6] = {0x52, 0x55, 0x0a, 0x00, 0x02, 0x02};

typedef struct Frame {
    struct Frame *next;
    size_t n;
    uint8_t p[];
} Frame;

typedef struct {
    Frame *head, *tail;
    size_t bytes;
} Frames;

typedef struct {
    uint8_t *p;
    uint32_t cap, head, n; /* cap is a power of two */
} Ring;

typedef struct Tcp {
    struct Tcp *next;
    enum { CONNECTING, SYN_SENT, OPEN, CLOSED } state;
    int fd;
    uint32_t ip;
    uint16_t port, gport;
    uint32_t irs, rcv_nxt;         /* the guest's sequence numbers */
    uint32_t una, nxt, max, edge;  /* ours: oldest unacknowledged, next, highest sent, the window's end */
    uint32_t mss, told;            /* told: the window the guest last heard of */
    uint8_t snd_scale, rcv_scale;
    uint8_t eof, heard;            /* the socket ended; the guest knows */
    uint8_t guest_fin, shut;       /* the guest ended; the socket knows */
    Ring out, in;                  /* to the socket; to the guest, from `una` on */
    uint32_t rto, retries;
    uint64_t timer;                /* 0: off */
} Tcp;

typedef struct Udp {
    struct Udp *next;
    int fd; /* -1: closed */
    uint32_t ip;
    uint16_t port, gport;
    uint8_t quote[68]; /* the last datagram's headers, for ICMP errors */
    uint32_t nquote;
    uint64_t used;
} Udp;

typedef struct Lookup {
    struct Lookup *next;
    struct Resolver *r;
    uint32_t src, server, rcode, count, addr[16];
    uint16_t sport;
    uint32_t nquery;
    uint8_t query[12 + 255 + 4];
    char name[256];
} Lookup;

/* Shared with the threads that look names up, which may outlive the network: getaddrinfo()
 * cannot be interrupted. The last to leave frees it. */
typedef struct Resolver {
    pthread_mutex_t lock;
    Lookup *done;
    uint32_t refs;
    int wake[2];
} Resolver;

struct UsNet {
    pthread_mutex_t lock; /* tx, rx, woken, stop */
    Frames tx, rx;
    int woken, stop;
    Frames fresh; /* made in this turn, not yet in rx */
    pthread_t thread;
    Resolver *r;
    uint32_t lookups, ntcp, nudp;
    Tcp *tcp;
    Udp *udp;
    int host_loopback;
    uint8_t peer[6]; /* the guest's address, as it uses it */
    uint16_t ip_id;
    uint64_t now;
    void (*ready)(void *);
    void *arg;
    UsNetStats stats;
};

static uint32_t be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }
static uint32_t be32(const uint8_t *p) { return be16(p) << 16 | be16(p + 2); }
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { put16(p, v >> 16); put16(p + 2, v); }
static int32_t diff(uint32_t a, uint32_t b) { return (int32_t)(a - b); }
static uint32_t min32(uint32_t a, uint32_t b) { return a < b ? a : b; }

static uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static uint32_t random32(void) {
#if defined(__APPLE__)
    return arc4random();
#else
    uint32_t v = 0;
    while (getrandom(&v, sizeof v, 0) < 0 && errno == EINTR) {}
    return v;
#endif
}

static void nonblocking(int fd) {
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
}

static void wake(int fd) { while (write(fd, "", 1) < 0 && errno == EINTR) {} }

static void drain(int fd) {
    char b[64];
    while (read(fd, b, sizeof b) > 0) {}
}

/* ---- buffers ---- */
static void frames_add(Frames *q, Frame *f) {
    f->next = NULL;
    if (q->tail) q->tail->next = f;
    else q->head = f;
    q->tail = f;
    q->bytes += f->n;
}

static Frame *frames_take(Frames *q) {
    Frame *f = q->head;
    if (!f) return NULL;
    q->head = f->next;
    if (!q->head) q->tail = NULL;
    q->bytes -= f->n;
    return f;
}

static void frames_free(Frames *q) { for (Frame *f; (f = frames_take(q));) free(f); }

static uint32_t ring_free(const Ring *r) { return r->cap - r->n; }

/* The ring's bytes [at, at + n) as at most two pieces. */
static int ring_span(const Ring *r, uint32_t at, uint32_t n, struct iovec v[2]) {
    uint32_t from = (r->head + at) & (r->cap - 1), first = min32(n, r->cap - from);
    v[0] = (struct iovec){r->p + from, first};
    v[1] = (struct iovec){r->p, n - first};
    return n > first ? 2 : 1;
}

static void ring_put(Ring *r, const uint8_t *p, uint32_t n) {
    struct iovec v[2];
    ring_span(r, r->n, n, v);
    memcpy(v[0].iov_base, p, v[0].iov_len);
    memcpy(v[1].iov_base, p + v[0].iov_len, v[1].iov_len);
    r->n += n;
}

static void ring_drop(Ring *r, uint32_t n) {
    r->head = (r->head + n) & (r->cap - 1);
    r->n -= n;
}

/* ---- frames for the guest ---- */
static uint32_t sum(const uint8_t *p, size_t n, uint32_t s) {
    for (; n > 1; n -= 2, p += 2) s += be16(p);
    return n ? s + ((uint32_t)*p << 8) : s;
}
static uint32_t fold(uint32_t s) {
    s = (s & 0xffff) + (s >> 16);
    return ~(s + (s >> 16)) & 0xffff;
}

static Frame *frame_new(UsNet *n, size_t len, uint32_t type) {
    Frame *f = calloc(1, sizeof *f + len);
    if (!f) return NULL;
    f->n = len;
    memcpy(f->p, n->peer, 6);
    memcpy(f->p + 6, host_mac, 6);
    put16(f->p + 12, type);
    return f;
}

static Frame *ip_new(UsNet *n, uint32_t src, uint32_t dst, uint32_t proto, uint32_t len) {
    Frame *f = frame_new(n, L4 + len, IPV4);
    if (!f) return NULL;
    uint8_t *h = f->p + ETH;
    h[0] = 0x45;
    put16(h + 2, IP + len);
    put16(h + 4, ++n->ip_id);
    put16(h + 6, 0x4000); /* do not fragment */
    h[8] = 64;
    h[9] = (uint8_t)proto;
    put32(h + 12, src);
    put32(h + 16, dst);
    put16(h + 10, fold(sum(h, IP, 0)));
    return f;
}

/* Fill in the checksum of a finished TCP or UDP frame and queue it. */
static void l4_send(UsNet *n, Frame *f, uint32_t at) {
    const uint8_t *h = f->p + ETH;
    uint32_t len = (uint32_t)f->n - L4, s = fold(sum(f->p + L4, len, sum(h + 12, 8, h[9] + len)));
    put16(f->p + L4 + at, s ? s : 0xffff);
    frames_add(&n->fresh, f);
}

static void udp_send(UsNet *n, uint32_t src, uint32_t sport, uint32_t dst, uint32_t dport, const uint8_t *p, uint32_t len) {
    Frame *f = ip_new(n, src, dst, UDP, 8 + len);
    if (!f) return;
    if (dst == 0xffffffff) memset(f->p, 0xff, 6);
    uint8_t *u = f->p + L4;
    put16(u, sport);
    put16(u + 2, dport);
    put16(u + 4, 8 + len);
    if (len) memcpy(u + 8, p, len);
    l4_send(n, f, 6);
}

static void icmp_send(UsNet *n, uint32_t src, uint32_t type, uint32_t code, const uint8_t *body, uint32_t len) {
    Frame *f = ip_new(n, src, GUEST, ICMP, 4 + len); /* `body`: all after the checksum */
    if (!f) return;
    uint8_t *m = f->p + L4;
    m[0] = (uint8_t)type;
    m[1] = (uint8_t)code;
    memcpy(m + 4, body, len);
    put16(m + 2, fold(sum(m, 4 + len, 0)));
    frames_add(&n->fresh, f);
}

static void unreachable(UsNet *n, uint32_t src, uint32_t code, const uint8_t *quote, uint32_t len) {
    uint8_t b[4 + 68] = {0};
    memcpy(b + 4, quote, len);
    icmp_send(n, src, 3, code, b, 4 + len);
}

/* ---- where the guest may go ---- */
/* The host's address for one of the guest's destinations; 0: nowhere. */
static uint32_t route(const UsNet *n, uint32_t ip) {
    if (ip == GATEWAY) return n->host_loopback ? INADDR_LOOPBACK : 0;
    if ((ip & MASK) == NET || ip >> 24 == 0 || ip >> 24 == 127 || ip >> 28 >= 14) return 0;
    return ip;
}

/* A socket that connects to ip:port, or -1. */
static int dial(int type, uint32_t ip, uint32_t port) {
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(ip)};
    int fd = socket(AF_INET, type, 0), on = 1;
    if (fd < 0) return -1;
    nonblocking(fd);
#if defined(SO_NOSIGPIPE)
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
    if (type == SOCK_STREAM) {
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof on);
    }
    if (!connect(fd, (struct sockaddr *)&a, sizeof a) || errno == EINPROGRESS) return fd;
    close(fd);
    return -1;
}

/* ---- TCP ---- */
static void tcp_send(UsNet *n, Tcp *c, uint32_t flags, uint32_t seq, uint32_t len, int options) {
    uint32_t head = options ? (c->rcv_scale ? 28 : 24) : 20;
    Frame *f = ip_new(n, c->ip, GUEST, TCP, head + len);
    if (!f) return;
    uint8_t *t = f->p + L4;
    uint32_t window = c->out.cap ? min32(ring_free(&c->out) >> c->rcv_scale, 0xffff) : 0;
    c->told = window << c->rcv_scale;
    put16(t, c->port);
    put16(t + 2, c->gport);
    put32(t + 4, seq);
    put32(t + 8, flags & ACK ? c->rcv_nxt : 0);
    t[12] = (uint8_t)(head / 4 << 4);
    t[13] = (uint8_t)flags;
    put16(t + 14, window);
    if (options) {
        static const uint8_t o[8] = {2, 4, 1460 >> 8, 1460 & 255, 1, 3, 3, WSCALE};
        memcpy(t + 20, o, head - 20);
    }
    if (len) {
        struct iovec v[2];
        ring_span(&c->in, seq - c->una, len, v);
        memcpy(t + head, v[0].iov_base, v[0].iov_len);
        memcpy(t + head + v[0].iov_len, v[1].iov_base, v[1].iov_len);
    }
    l4_send(n, f, 16);
}

static void tcp_ack(UsNet *n, Tcp *c) { tcp_send(n, c, ACK, c->nxt, 0, 0); }

static void tcp_close(Tcp *c) { /* freed at the end of the turn */
    c->state = CLOSED;
    c->timer = 0;
}

static void tcp_reset(UsNet *n, Tcp *c) {
    tcp_send(n, c, RST | ACK, c->state == CONNECTING ? 0 : c->nxt, 0, 0);
    tcp_close(c);
}

static void tcp_arm(UsNet *n, Tcp *c) { if (!c->timer) c->timer = n->now + c->rto; }

static void tcp_advance(Tcp *c, uint32_t len) {
    c->nxt += len;
    if (diff(c->nxt, c->max) > 0) c->max = c->nxt;
}

static void tcp_syn_ack(UsNet *n, Tcp *c) {
    c->nxt = c->una;
    tcp_send(n, c, SYN | ACK, c->una, 0, 1);
    tcp_advance(c, 1);
    tcp_arm(n, c);
}

/* Send what the guest's window allows, and then the end. */
static void tcp_flush(UsNet *n, Tcp *c) {
    if (c->state != OPEN) return;
    int sent = 0;
    for (;;) {
        int32_t unsent = diff(c->una + c->in.n, c->nxt), room = diff(c->edge, c->nxt);
        if (unsent <= 0 || room <= 0) break;
        uint32_t len = min32(min32((uint32_t)unsent, (uint32_t)room), c->mss);
        tcp_send(n, c, ACK | PSH, c->nxt, len, 0);
        tcp_advance(c, len);
        sent = 1;
    }
    if (c->eof && !c->heard && c->nxt == c->una + c->in.n) {
        tcp_send(n, c, FIN | ACK, c->nxt, 0, 0);
        tcp_advance(c, 1);
        sent = 1;
    }
    if (sent || (c->in.n && diff(c->edge, c->nxt) <= 0)) tcp_arm(n, c);
}

static void tcp_timer(UsNet *n, Tcp *c) {
    c->timer = 0;
    if (++c->retries > RETRIES) {
        tcp_reset(n, c);
        return;
    }
    c->rto = min32(c->rto * 2, RTO_MAX);
    if (c->state == SYN_SENT) tcp_syn_ack(n, c);
    else if (c->nxt != c->una) { /* go back: the guest dropped frames, or is slow */
        c->nxt = c->una;
        if (c->in.n && diff(c->edge, c->nxt) <= 0) tcp_send(n, c, ACK, c->una - 1, 0, 0);
        tcp_flush(n, c);
        tcp_arm(n, c);
    } else if (c->in.n) { /* a segment before its window makes the guest say how large that is now */
        tcp_send(n, c, ACK, c->una - 1, 0, 0);
        tcp_arm(n, c);
    }
}

static void tcp_done(Tcp *c) {
    if (c->guest_fin && c->shut && c->eof && c->heard) tcp_close(c);
}

static void tcp_write(UsNet *n, Tcp *c) {
    while (c->out.n) {
        struct iovec v[2];
        struct msghdr m = {.msg_iov = v};
        m.msg_iovlen = (__typeof__(m.msg_iovlen))ring_span(&c->out, 0, c->out.n, v);
        ssize_t k = sendmsg(c->fd, &m, MSG_NOSIGNAL);
        if (k < 0 && errno == EINTR) continue;
        if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS)) break;
        if (k < 0) {
            tcp_reset(n, c);
            return;
        }
        ring_drop(&c->out, (uint32_t)k);
    }
    if (c->guest_fin && !c->out.n && !c->shut) {
        shutdown(c->fd, SHUT_WR);
        c->shut = 1;
    }
    if (!c->guest_fin && c->told < FROM_GUEST / 2 && ring_free(&c->out) >= FROM_GUEST / 2) tcp_ack(n, c);
}

static void tcp_read(UsNet *n, Tcp *c) {
    while (!c->eof && ring_free(&c->in)) {
        struct iovec v[2];
        int k = ring_span(&c->in, c->in.n, ring_free(&c->in), v);
        ssize_t got = readv(c->fd, v, k);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (got < 0) {
            tcp_reset(n, c);
            return;
        }
        if (!got) c->eof = 1;
        c->in.n += (uint32_t)got;
    }
    tcp_flush(n, c);
}

static void tcp_event(UsNet *n, Tcp *c, short what) {
    if (c->state == CONNECTING) {
        int error = 0;
        socklen_t len = sizeof error;
        if (getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &error, &len) || error) tcp_reset(n, c);
        else {
            c->state = SYN_SENT;
            tcp_syn_ack(n, c);
        }
        return;
    }
    if (c->out.n && what & (POLLOUT | POLLERR | POLLHUP)) tcp_write(n, c);
    if (c->state == OPEN && what & (POLLIN | POLLERR | POLLHUP)) tcp_read(n, c);
    tcp_done(c);
}

/* A segment of a known connection. */
static void tcp_segment(UsNet *n, Tcp *c, const uint8_t *t, const uint8_t *p, uint32_t len) {
    uint32_t flags = t[13], seq = be32(t + 4), ack = be32(t + 8), fin = flags & FIN;
    if (flags & RST) {
        tcp_close(c);
        return;
    }
    if (flags & SYN) { /* again: it has not heard our answer, if there was one */
        if (c->state == SYN_SENT) tcp_syn_ack(n, c);
        return;
    }
    if (!(flags & ACK) || c->state == CONNECTING) return;
    if (diff(ack, c->una) > 0 && diff(ack, c->max) <= 0) {
        uint32_t got = ack - c->una;
        if (c->state == SYN_SENT) {
            c->state = OPEN;
            got--;
        }
        if (got > c->in.n) { /* the end is one more than the data */
            got = c->in.n;
            c->heard = 1;
        }
        ring_drop(&c->in, got);
        c->una = ack;
        if (diff(c->nxt, ack) < 0) c->nxt = ack;
        c->retries = 0;
        c->rto = RTO;
        c->timer = 0;
        if (c->una != c->nxt) tcp_arm(n, c);
    }
    if (c->state != OPEN) return;
    if (diff(ack, c->una) >= 0 && diff(ack, c->max) <= 0) c->edge = ack + (be16(t + 14) << c->snd_scale);
    if (c->una == c->nxt) c->retries = 0; /* it answered a probe */
    int answer = len || fin || seq != c->rcv_nxt; /* the last: is the connection alive? */
    if (answer) { /* in order only; anything else is answered with what we expect */
        int32_t skip = diff(c->rcv_nxt, seq);
        if (skip < 0 || (uint32_t)skip > len || ((uint32_t)skip == len && !fin) || c->guest_fin) len = fin = 0;
        else p += skip, len -= (uint32_t)skip;
        uint32_t take = min32(len, ring_free(&c->out));
        if (take) ring_put(&c->out, p, take);
        c->rcv_nxt += take;
        if (fin && take == len) {
            c->guest_fin = 1;
            c->rcv_nxt++;
        }
        if (take || fin) tcp_write(n, c);
        if (c->state != OPEN) return;
    }
    uint32_t sent = c->nxt;
    tcp_flush(n, c);
    if (answer && c->nxt == sent) tcp_ack(n, c);
    tcp_done(c);
}

static void tcp_input(UsNet *n, uint32_t dst, const uint8_t *t, uint32_t len) {
    if (len < 20) return;
    uint32_t head = (uint32_t)(t[12] >> 4) * 4, sport = be16(t), dport = be16(t + 2), flags = t[13];
    if (head < 20 || head > len) return;
    Tcp *c = n->tcp;
    while (c && (c->state == CLOSED || c->gport != sport || c->ip != dst || c->port != dport)) c = c->next;
    if (c && (flags & (SYN | ACK)) == SYN && c->irs != be32(t + 4)) { /* the port is used again */
        tcp_close(c);
        c = NULL;
    }
    if (c) {
        tcp_segment(n, c, t, t + head, len - head);
        return;
    }
    if (flags & RST) return;
    Tcp fake = {.state = CONNECTING, .ip = dst, .port = (uint16_t)dport, .gport = (uint16_t)sport};
    if ((flags & (SYN | ACK)) != SYN) { /* of no connection */
        fake.rcv_nxt = be32(t + 4) + (len - head) + (flags & FIN);
        if (flags & ACK) tcp_send(n, &fake, RST, be32(t + 8), 0, 0);
        else tcp_send(n, &fake, RST | ACK, 0, 0, 0);
        return;
    }
    fake.irs = be32(t + 4);
    fake.rcv_nxt = fake.irs + 1;
    uint32_t to = route(n, dst);
    uint8_t *buffers = NULL;
    int fd = to && n->ntcp < MAX_TCP ? dial(SOCK_STREAM, to, dport) : -1;
    if (fd < 0 || !(c = malloc(sizeof *c)) || !(buffers = malloc(FROM_GUEST + TO_GUEST))) {
        if (fd >= 0) close(fd);
        free(c);
        tcp_send(n, &fake, RST | ACK, 0, 0, 0);
        return;
    }
    *c = fake;
    c->fd = fd;
    c->mss = 536;
    for (uint32_t i = 20; i < head && t[i];) {
        uint32_t size = t[i] == 1 ? 1 : i + 1 < head ? t[i + 1] : 0;
        if (!size || size > head - i || (t[i] != 1 && size < 2)) break;
        if (t[i] == 2 && size == 4) c->mss = be16(t + i + 2);
        if (t[i] == 3 && size == 3) c->snd_scale = t[i + 2] < 14 ? t[i + 2] : 14, c->rcv_scale = WSCALE;
        i += size;
    }
    c->mss = c->mss < 64 ? 64 : min32(c->mss, 1460);
    c->out = (Ring){.p = buffers, .cap = FROM_GUEST};
    c->in = (Ring){.p = buffers + FROM_GUEST, .cap = TO_GUEST};
    c->una = c->nxt = c->max = random32();
    c->edge = c->una + 1 + be16(t + 14);
    c->rto = RTO;
    c->next = n->tcp;
    n->tcp = c;
    n->ntcp++;
    n->stats.tcp++;
}

/* ---- DHCP and DNS ---- */
static void dhcp(UsNet *n, const uint8_t *p, uint32_t len) {
    if (len < 240 || p[0] != 1 || be32(p + 236) != 0x63825363) return;
    uint32_t type = 0;
    for (uint32_t i = 240; i < len && p[i] != 255;) {
        if (!p[i]) { i++; continue; }
        if (i + 2 > len || i + 2 + p[i + 1] > len) break;
        if (p[i] == 53 && p[i + 1]) type = p[i + 2];
        i += 2u + p[i + 1];
    }
    if (type != 1 && type != 3 && type != 8) return; /* discover, request, inform */
    uint8_t r[300] = {2, 1, 6}, *o = r + 240;
    memcpy(r + 4, p + 4, 4);
    memcpy(r + 10, p + 10, 6); /* flags, the client's address */
    if (type != 8) put32(r + 16, GUEST);
    put32(r + 20, GATEWAY);
    memcpy(r + 28, p + 28, 16);
    put32(r + 236, 0x63825363);
    *o++ = 53, *o++ = 1, *o++ = type == 1 ? 2 : 5;
    const uint32_t options[][2] = {{54, GATEWAY}, {51, 86400}, {1, MASK}, {3, GATEWAY}, {6, DNS}, {28, NET | ~MASK}};
    for (size_t i = 0; i < sizeof options / sizeof *options; i++) {
        if (options[i][0] == 51 && type == 8) continue;
        *o++ = (uint8_t)options[i][0], *o++ = 4;
        put32(o, options[i][1]);
        o += 4;
    }
    *o = 255;
    udp_send(n, GATEWAY, 67, 0xffffffff, 68, r, sizeof r);
}

static void resolver_leave(Resolver *r) {
    pthread_mutex_lock(&r->lock);
    uint32_t left = --r->refs;
    pthread_mutex_unlock(&r->lock);
    if (left) return;
    for (Lookup *l; (l = r->done);) { r->done = l->next; free(l); }
    close(r->wake[0]);
    close(r->wake[1]);
    pthread_mutex_destroy(&r->lock);
    free(r);
}

static void *lookup_main(void *arg) {
    Lookup *l = arg;
    Resolver *r = l->r;
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *list = NULL;
    us_thread_setup("dns");
    int rc = getaddrinfo(l->name, NULL, &hints, &list);
    for (struct addrinfo *a = list; !rc && a && l->count < 16; a = a->ai_next)
        if (a->ai_family == AF_INET) l->addr[l->count++] = ntohl(((struct sockaddr_in *)(void *)a->ai_addr)->sin_addr.s_addr);
    if (list) freeaddrinfo(list);
    l->rcode = !rc ? 0 : rc == EAI_NONAME ? 3 : 2; /* no such name; the server failed */
    pthread_mutex_lock(&r->lock);
    l->next = r->done;
    r->done = l;
    pthread_mutex_unlock(&r->lock);
    wake(r->wake[1]);
    resolver_leave(r);
    return NULL;
}

static void dns_reply(UsNet *n, const Lookup *l) {
    uint8_t r[sizeof l->query + 16 * 16];
    uint32_t at = l->nquery;
    memcpy(r, l->query, at);
    put16(r + 2, 0x8080u | (uint32_t)(l->query[2] & 1) << 8 | l->rcode);
    put16(r + 6, l->count);
    put32(r + 8, 0);
    for (uint32_t i = 0; i < l->count; i++, at += 16) {
        put16(r + at, 0xc00c); /* the question's name */
        put32(r + at + 2, 1u << 16 | 1);
        put32(r + at + 6, 60);
        put16(r + at + 10, 4);
        put32(r + at + 12, l->addr[i]);
    }
    udp_send(n, l->server, 53, l->src, l->sport, r, at);
}

static void dns(UsNet *n, uint32_t src, uint32_t sport, uint32_t server, const uint8_t *q, uint32_t len) {
    if (len < 12 || q[2] & 0x80 || be16(q + 4) != 1) return; /* queries with one question */
    Lookup *l = calloc(1, sizeof *l);
    if (!l) return;
    uint32_t i = 12, at = 0;
    int bad = 0;
    while (i < len && q[i]) {
        uint32_t k = q[i++];
        if (k > 63 || k > len - i || at + k + 1 > 254) { free(l); return; }
        for (; k; k--, i++) {
            bad |= q[i] <= ' ' || q[i] >= 127 || q[i] == '.';
            l->name[at++] = (char)q[i];
        }
        l->name[at++] = '.';
    }
    if (i + 5 > len) { free(l); return; }
    if (at) l->name[at - 1] = 0;
    l->nquery = i + 5;
    memcpy(l->query, q, l->nquery);
    l->src = src;
    l->sport = (uint16_t)sport;
    l->server = server;
    n->stats.dns++;
    if (be32(q + i + 1) == (1u << 16 | 1) && at && !bad) { /* type A, class IN; others have no answer */
        pthread_attr_t detached;
        pthread_t t;
        pthread_attr_init(&detached);
        pthread_attr_setdetachstate(&detached, PTHREAD_CREATE_DETACHED);
        l->r = n->r;
        pthread_mutex_lock(&n->r->lock);
        n->r->refs++;
        pthread_mutex_unlock(&n->r->lock);
        int started = n->lookups < MAX_LOOKUPS && !pthread_create(&t, &detached, lookup_main, l);
        pthread_attr_destroy(&detached);
        if (started) {
            n->lookups++;
            return;
        }
        resolver_leave(n->r); /* ours remains */
        l->rcode = 2;
    } else if (bad || !at) l->rcode = bad ? 3 : 0;
    dns_reply(n, l);
    free(l);
}

static void dns_done(UsNet *n) {
    drain(n->r->wake[0]);
    pthread_mutex_lock(&n->r->lock);
    Lookup *l = n->r->done;
    n->r->done = NULL;
    pthread_mutex_unlock(&n->r->lock);
    for (Lookup *next; l; l = next) {
        next = l->next;
        n->lookups--;
        dns_reply(n, l);
        free(l);
    }
}

/* ---- UDP ---- */
static void udp_close(Udp *u) { /* freed at the end of the turn */
    if (u->fd >= 0) close(u->fd);
    u->fd = -1;
}

static void udp_failed(UsNet *n, Udp *u) {
    if (errno == ECONNREFUSED) unreachable(n, u->ip, 3, u->quote, u->nquote);
    udp_close(u);
}

static void udp_event(UsNet *n, Udp *u) {
    uint8_t b[65536];
    for (int i = 0; i < 64 && u->fd >= 0; i++) {
        ssize_t k = recv(u->fd, b, sizeof b, 0);
        if (k < 0 && errno == EINTR) continue;
        if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (k < 0) udp_failed(n, u);
        else if (k <= 65507) {
            u->used = n->now;
            udp_send(n, u->ip, u->port, GUEST, u->gport, b, (uint32_t)k);
        }
    }
}

static void udp_input(UsNet *n, uint32_t src, uint32_t dst, const uint8_t *ip, uint32_t head, uint32_t len) {
    const uint8_t *h = ip + head;
    if (len < 8) return;
    uint32_t sport = be16(h), dport = be16(h + 2), n8 = be16(h + 4);
    if (n8 < 8 || n8 > len) return;
    if (dport == 67) {
        dhcp(n, h + 8, n8 - 8);
        return;
    }
    if (dport == 53 && (dst == DNS || dst == GATEWAY)) {
        dns(n, src, sport, dst, h + 8, n8 - 8);
        return;
    }
    if (dst >> 28 >= 14) return; /* multicast and broadcast */
    Udp *u = n->udp, *oldest = NULL;
    for (; u; u = u->next) {
        if (u->fd < 0) continue;
        if (u->gport == sport && u->ip == dst && u->port == dport) break;
        if (!oldest || u->used < oldest->used) oldest = u;
    }
    if (!u) {
        uint32_t to = route(n, dst);
        if (!to) {
            unreachable(n, dst, 3, ip, head + 8);
            return;
        }
        if (n->nudp >= MAX_UDP && oldest) udp_close(oldest);
        int fd = dial(SOCK_DGRAM, to, dport);
        if (fd < 0 || !(u = calloc(1, sizeof *u))) {
            if (fd >= 0) close(fd);
            unreachable(n, GATEWAY, 1, ip, head + 8);
            return;
        }
        *u = (Udp){.next = n->udp, .fd = fd, .ip = dst, .port = (uint16_t)dport, .gport = (uint16_t)sport};
        n->udp = u;
        n->nudp++;
        n->stats.udp++;
    }
    u->used = n->now;
    u->nquote = head + 8;
    memcpy(u->quote, ip, u->nquote);
    if (send(u->fd, h + 8, n8 - 8, MSG_NOSIGNAL) < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != ENOBUFS && errno != EMSGSIZE)
        udp_failed(n, u);
}

/* ---- frames from the guest ---- */
static void input(UsNet *n, const uint8_t *f, size_t size) {
    if (size >= 42 && be16(f + 12) == ARP) {
        uint32_t from = be32(f + 28), ip = be32(f + 38);
        if (be16(f + 20) != 1 || ip == from || ip == GUEST || (ip & MASK) != NET) return; /* who has ip? */
        memcpy(n->peer, f + 22, 6);
        Frame *r = frame_new(n, 42, ARP);
        if (!r) return;
        memcpy(r->p + 14, (const uint8_t[]){0, 1, 8, 0, 6, 4, 0, 2}, 8);
        memcpy(r->p + 22, host_mac, 6);
        put32(r->p + 28, ip);
        memcpy(r->p + 32, f + 22, 10); /* its two addresses */
        frames_add(&n->fresh, r);
        return;
    }
    if (size < L4 || be16(f + 12) != IPV4 || f[ETH] >> 4 != 4) return;
    const uint8_t *ip = f + ETH;
    uint32_t head = (uint32_t)(ip[0] & 15) * 4, total = be16(ip + 2), len = (uint32_t)size - ETH;
    if (total && total < len) len = total;
    if (head < IP || len < head || be16(ip + 6) & 0x3fff) return; /* fragments are not put together */
    memcpy(n->peer, f + 6, 6);
    uint32_t src = be32(ip + 12), dst = be32(ip + 16);
    if (src != GUEST && src) return; /* replies go to the one guest; 0: it has no address yet */
    const uint8_t *p = ip + head;
    len -= head;
    if (ip[9] == UDP) udp_input(n, src, dst, ip, head, len);
    else if (!src) return;
    else if (ip[9] == TCP) tcp_input(n, dst, p, len);
    else if (ip[9] == ICMP && len >= 8 && p[0] == 8) { /* ping: only of this end */
        if (dst == GATEWAY || dst == DNS) icmp_send(n, dst, 0, 0, p + 4, len - 4);
        else if (route(n, dst)) unreachable(n, GATEWAY, 13, ip, head + 8);
    }
}

/* ---- the thread ---- */
static void sweep(UsNet *n) {
    for (Tcp **at = &n->tcp, *c; (c = *at);) {
        if (c->state != CLOSED) { at = &c->next; continue; }
        *at = c->next;
        close(c->fd);
        free(c->out.p);
        free(c);
        n->ntcp--;
    }
    for (Udp **at = &n->udp, *u; (u = *at);) {
        if (u->fd >= 0) { at = &u->next; continue; }
        *at = u->next;
        free(u);
        n->nudp--;
    }
}

static void *net_main(void *arg) {
    UsNet *n = arg;
    struct pollfd fds[1 + MAX_TCP + MAX_UDP + 1];
    void *who[1 + MAX_TCP + MAX_UDP + 1];
    us_thread_setup("net");
    for (;;) {
        nfds_t k = 0, ntcp;
        uint64_t next = UINT64_MAX;
        fds[k++] = (struct pollfd){.fd = n->r->wake[0], .events = POLLIN};
        for (Tcp *c = n->tcp; c; c = c->next) {
            short want = 0;
            if (c->state == CONNECTING || c->out.n) want |= POLLOUT;
            if (c->state == OPEN && !c->eof && ring_free(&c->in)) want |= POLLIN;
            if (c->timer && c->timer < next) next = c->timer;
            who[k] = c;
            fds[k++] = (struct pollfd){.fd = want ? c->fd : -1, .events = want};
        }
        ntcp = k;
        for (Udp *u = n->udp; u; u = u->next) {
            if (u->used + UDP_IDLE < next) next = u->used + UDP_IDLE;
            who[k] = u;
            fds[k++] = (struct pollfd){.fd = u->fd, .events = POLLIN};
        }
        n->now = now_ms();
        int wait = next == UINT64_MAX ? -1 : next <= n->now ? 0 : (int)(next - n->now);
        if (poll(fds, k, wait) < 0) for (nfds_t i = 0; i < k; i++) fds[i].revents = 0; /* a signal */
        n->now = now_ms();
        if (fds[0].revents) dns_done(n);
        for (nfds_t i = 1; i < k; i++) {
            if (!fds[i].revents) continue;
            if (i < ntcp) tcp_event(n, who[i], fds[i].revents);
            else udp_event(n, who[i]);
        }
        pthread_mutex_lock(&n->lock);
        Frames got = n->tx;
        n->tx = (Frames){0};
        n->woken = 0;
        int stop = n->stop;
        pthread_mutex_unlock(&n->lock);
        for (Frame *f; (f = frames_take(&got)); free(f)) {
            if (stop) continue;
            n->stats.tx_frames++;
            input(n, f->p, f->n);
            sweep(n); /* keeps the number of sockets within the arrays above */
        }
        for (Tcp *c = n->tcp; c; c = c->next)
            if (c->timer && c->timer <= n->now) tcp_timer(n, c);
        for (Udp *u = n->udp; u; u = u->next)
            if (u->used + UDP_IDLE <= n->now) udp_close(u);
        sweep(n);
        if (stop) break;
        if (!n->fresh.head) continue;
        pthread_mutex_lock(&n->lock);
        for (Frame *f; (f = frames_take(&n->fresh));) {
            n->stats.rx_frames++;
            if (n->rx.bytes + f->n <= MAX_QUEUED) frames_add(&n->rx, f);
            else {
                n->stats.dropped++;
                free(f);
            }
        }
        pthread_mutex_unlock(&n->lock);
        n->ready(n->arg);
    }
    for (Tcp *c = n->tcp; c; c = c->next) tcp_close(c);
    for (Udp *u = n->udp; u; u = u->next) udp_close(u);
    sweep(n);
    frames_free(&n->fresh);
    return NULL;
}

/* ---- the sandbox's side ---- */
UsNet *us_net_create(int host_loopback, void (*ready)(void *), void *arg) {
    UsNet *n = calloc(1, sizeof *n);
    Resolver *r = calloc(1, sizeof *r);
    struct rlimit files;
    if (!n || !r || pipe(r->wake)) {
        free(n);
        free(r);
        return NULL;
    }
    /* Every connection is a descriptor, and macOS starts programs with 256 of them. */
    if (!getrlimit(RLIMIT_NOFILE, &files) && files.rlim_cur < 4096) {
        files.rlim_cur = files.rlim_max < 4096 ? files.rlim_max : 4096;
        setrlimit(RLIMIT_NOFILE, &files);
    }
    nonblocking(r->wake[0]);
    nonblocking(r->wake[1]);
    pthread_mutex_init(&r->lock, NULL);
    pthread_mutex_init(&n->lock, NULL);
    r->refs = 1;
    n->r = r;
    n->host_loopback = host_loopback;
    n->ready = ready;
    n->arg = arg;
    memcpy(n->peer, guest_mac, 6);
    if (pthread_create(&n->thread, NULL, net_main, n)) {
        resolver_leave(r);
        pthread_mutex_destroy(&n->lock);
        free(n);
        return NULL;
    }
    return n;
}

void us_net_destroy(UsNet *n, UsNetStats *stats) {
    if (!n) return;
    pthread_mutex_lock(&n->lock);
    n->stop = 1;
    pthread_mutex_unlock(&n->lock);
    wake(n->r->wake[1]);
    pthread_join(n->thread, NULL);
    resolver_leave(n->r);
    frames_free(&n->tx);
    frames_free(&n->rx);
    pthread_mutex_destroy(&n->lock);
    if (stats) *stats = n->stats;
    free(n);
}

void us_net_mac(uint8_t mac[6]) { memcpy(mac, guest_mac, 6); }

void us_net_send(UsNet *n, const uint8_t *frame, size_t len) {
    Frame *f = len <= MAX_FRAME ? malloc(sizeof *f + len) : NULL;
    if (!f) return;
    f->n = len;
    memcpy(f->p, frame, len);
    pthread_mutex_lock(&n->lock);
    int full = n->tx.bytes + len > MAX_QUEUED, poke = !full && !n->woken;
    if (!full) frames_add(&n->tx, f);
    if (poke) n->woken = 1;
    pthread_mutex_unlock(&n->lock);
    if (full) free(f);
    if (poke) wake(n->r->wake[1]);
}

size_t us_net_rx_len(UsNet *n) {
    pthread_mutex_lock(&n->lock);
    size_t len = n->rx.head ? n->rx.head->n : 0;
    pthread_mutex_unlock(&n->lock);
    return len;
}

size_t us_net_recv(UsNet *n, uint8_t *buf, size_t max) {
    pthread_mutex_lock(&n->lock);
    Frame *f = frames_take(&n->rx);
    pthread_mutex_unlock(&n->lock);
    if (!f) return 0;
    size_t len = f->n;
    if (buf) memcpy(buf, f->p, len < max ? len : max);
    free(f);
    return len;
}
