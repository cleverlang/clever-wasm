/* Throws broken and hostile frames at jit/unkernel_net.c (built with sanitizers by
 * test_unkernel_net.py) and checks that it still answers afterwards. Its only destination is a
 * closed or listening port of this host's loopback, through --net=host's gateway.
 *   unkernel_net_fuzz SEED FRAMES PORT */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "unkernel_net.h"

static uint64_t state;
static uint32_t rnd(uint32_t n) {
    state ^= state << 13, state ^= state >> 7, state ^= state << 17;
    return (uint32_t)(state >> 32) % n;
}
static void p16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8), p[1] = (uint8_t)v; }
static void p32(uint8_t *p, uint32_t v) { p16(p, v >> 16), p16(p + 2, v); }
static void ready(void *arg) { (void)arg; }

static uint32_t heard_seq[8], heard_ack[8]; /* by guest port, so that some segments are in order */

static size_t make(uint8_t *f, uint32_t port) {
    static const uint32_t to[] = {0x0a000202, 0x0a000203, 0x0a00020f, 0x0a000263, 0x7f000001, 0, 0xffffffff, 0xe0000001};
    uint32_t len = rnd(8) ? rnd(200) : rnd(1400), k = rnd(8), kind = rnd(10);
    for (uint32_t i = 0; i < 1600; i++) f[i] = (uint8_t)rnd(256);
    p16(f + 12, kind ? 0x0800 : 0x0806);
    if (!kind) {
        p16(f + 20, 1);
        p32(f + 38, 0x0a000200 + rnd(256));
        return rnd(4) ? 42 : rnd(60);
    }
    uint8_t *h = f + 14, *t = h + 20;
    h[0] = rnd(20) ? 0x45 : (uint8_t)rnd(256);
    p16(h + 6, rnd(20) ? 0x4000 : rnd(65536));
    h[9] = kind < 6 ? 6 : kind < 9 ? 17 : 1;
    p32(h + 12, rnd(20) ? 0x0a00020f : rnd(2) ? 0 : 0x0a000210);
    p32(h + 16, to[rnd(3) ? 0 : rnd(8)]);
    if (h[9] == 6) {
        static const uint8_t flags[] = {2, 2, 16, 16, 24, 17, 4, 0, 18, 1};
        p16(t, 40000 + k);
        p16(t + 2, rnd(4) ? port : 1 + rnd(3));
        if (rnd(5)) p32(t + 4, heard_ack[k] + (rnd(4) ? 0 : rnd(2000) - 1000)), p32(t + 8, heard_seq[k] + (rnd(4) ? 0 : rnd(2000) - 1000));
        t[12] = rnd(12) ? (uint8_t)((5 + rnd(3)) << 4) : (uint8_t)rnd(256);
        t[13] = rnd(20) ? flags[rnd(sizeof flags)] : (uint8_t)rnd(256);
        for (uint32_t i = 20; i < 40; i++) if (rnd(2)) t[i] = (uint8_t)rnd(5);
        len += 20;
    } else if (h[9] == 17) {
        p16(t, 30000 + rnd(400));
        p16(t + 2, rnd(3) == 0 ? 53 : rnd(2) ? 67 : 1 + rnd(3));
        p16(t + 4, rnd(8) ? 8 + len : rnd(65536));
        uint8_t *d = t + 8;
        if (t[3] == 53 && rnd(4)) { /* a query; types other than A ask no server */
            d[2] &= 0x7f, p16(d + 4, 1);
            uint32_t at = 12;
            for (uint32_t n = rnd(6); n; n--) { uint32_t l = rnd(20) ? 1 + rnd(20) : rnd(256); d[at] = (uint8_t)l; at += l + 1; if (at > 1200) break; }
            d[at] = 0, p16(d + at + 1, 28), p16(d + at + 3, 1);
            len = at + (rnd(8) ? 5 : rnd(6));
        } else if (t[3] == 67 && rnd(4)) {
            d[0] = 1, p32(d + 236, 0x63825363), d[240] = 53, d[241] = (uint8_t)rnd(3), d[242] = (uint8_t)(1 + rnd(8));
            len = 240 + rnd(20);
        } else if (t[3] == 53) d[2] |= 0x80;
        if (rnd(8)) p16(t + 4, 8 + len);
        len += 8;
    } else if (rnd(4)) t[0] = 8;
    p16(h + 2, rnd(12) ? 20 + len : rnd(65536));
    return rnd(12) ? 34 + len : rnd(34 + len);
}

static void listen_to(UsNet *n, uint32_t *answers) {
    static uint8_t b[70000];
    for (size_t len; (len = us_net_recv(n, b, rnd(50) ? sizeof b : rnd(100)));) {
        if (len > sizeof b) abort();
        if (len < 54 || b[23] != 6) { *answers += len >= 42; continue; }
        uint32_t k = ((uint32_t)b[36] << 8 | b[37]) - 40000, s, a;
        if (k >= 8) continue;
        memcpy(&s, b + 38, 4), memcpy(&a, b + 42, 4);
        heard_seq[k] = __builtin_bswap32(s) + (uint32_t)len - 34 - (b[46] >> 4) * 4 + !!(b[47] & 3);
        if (a) heard_ack[k] = __builtin_bswap32(a);
        ++*answers;
    }
}

int main(int argc, char **argv) {
    if (argc != 4) return 2;
    state = strtoull(argv[1], NULL, 0) * 0x9e3779b97f4a7c15u | 1;
    uint32_t frames = (uint32_t)atoi(argv[2]), port = (uint32_t)atoi(argv[3]), answers = 0;
    UsNet *n = us_net_create(1, ready, NULL);
    static uint8_t f[4096];
    if (!n) return 2;
    for (uint32_t i = 0; i < frames; i++) {
        us_net_send(n, f, make(f, port));
        if (i % 64 == 63) { usleep(300); listen_to(n, &answers); }
    }
    for (int i = 0; i < 100; i++) { usleep(2000); listen_to(n, &answers); }
    /* Still there: who has 10.0.2.2? */
    uint8_t arp[42] = {[12] = 8, 6, 0, 1, 8, 0, 6, 4, 0, 1};
    p32(arp + 28, 0x0a00020f), p32(arp + 38, 0x0a000202);
    us_net_send(n, arp, sizeof arp);
    int alive = 0;
    for (int i = 0; i < 500 && !alive; i++) {
        uint8_t b[2048];
        usleep(2000);
        while (!alive && us_net_rx_len(n)) alive = us_net_recv(n, b, sizeof b) == 42 && b[13] == 6 && b[21] == 2;
    }
    UsNetStats st;
    us_net_destroy(n, &st);
    printf("%u frames, %u answers, %llu TCP, %llu UDP, %llu DNS, %s\n", frames, answers, (unsigned long long)st.tcp,
           (unsigned long long)st.udp, (unsigned long long)st.dns, alive ? "alive" : "DEAD");
    return !alive;
}
