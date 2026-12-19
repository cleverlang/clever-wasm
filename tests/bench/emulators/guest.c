/* Guest program of the emulator benchmarks: bare-metal RV32IMA or RV64GC at 0x80000000. Integer kernels
 * whose checksums fold into one word, which goes to the console port before the machine is halted. */
#include <stdint.h>
#ifndef ROUNDS
#define ROUNDS 4
#endif
#define PORT (*(volatile uint32_t *)0x10000000)
#define HALT (*(volatile uint32_t *)0x11100000)

__attribute__((naked, section(".text.start"))) void _start(void) {
    __asm__ volatile("lui sp, 0x80400\n slli sp, sp, 0\n"
#if __riscv_xlen == 64
                     "slli sp, sp, 32\n srli sp, sp, 32\n"
#endif
                     "j guest_main");
}

static uint8_t sieve[1 << 16];
static uint32_t words[4096], crc_table[256];
static int32_t a[24][24], b[24][24], c[24][24];
static uint32_t seed = 12345;

void *memset(void *d, int v, __SIZE_TYPE__ n) {
    uint8_t *p = d;
    while (n--) *p++ = (uint8_t)v;
    return d;
}

static uint32_t rnd(void) { return seed = seed * 1103515245u + 12345u; }

static void sort(uint32_t *v, int lo, int hi) {
    while (lo < hi) {
        uint32_t p = v[(lo + hi) >> 1];
        int i = lo, j = hi;
        while (i <= j) {
            while (v[i] < p) i++;
            while (v[j] > p) j--;
            if (i <= j) { uint32_t t = v[i]; v[i++] = v[j]; v[j--] = t; }
        }
        if (j - lo < hi - i) { sort(v, lo, j); lo = i; } else { sort(v, i, hi); hi = j; }
    }
}

static uint32_t round_(uint32_t h) {
    uint32_t n = 0;
    memset(sieve, 1, sizeof sieve);
    for (uint32_t i = 2; i < sizeof sieve; i++)
        if (sieve[i]) {
            n++;
            for (uint32_t k = i * 2; k < sizeof sieve; k += i) sieve[k] = 0;
        }
    h = h * 31 + n;
    for (int i = 0; i < 4096; i++) words[i] = rnd();
    sort(words, 0, 4095);
    for (int i = 0; i < 4096; i += 7) h = h * 31 + words[i];
    uint32_t crc = ~0u;
    for (uint32_t i = 0; i < 16384; i++) crc = crc_table[(crc ^ ((uint8_t *)words)[i]) & 255] ^ (crc >> 8);
    h ^= crc;
    for (int i = 0; i < 24; i++)
        for (int j = 0; j < 24; j++) a[i][j] = (int32_t)rnd() >> 20, b[i][j] = (int32_t)rnd() >> 20;
    for (int i = 0; i < 24; i++)
        for (int j = 0; j < 24; j++) {
            int32_t s = 0;
            for (int k = 0; k < 24; k++) s += a[i][k] * b[k][j];
            c[i][j] = s;
            h = h * 31 + (uint32_t)s;
        }
    for (int i = 1; i < 2000; i++) h += rnd() / (uint32_t)i + (uint32_t)((int32_t)rnd() % i);
    return h;
}

__attribute__((used)) void guest_main(void) {
    uint32_t h = 1;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t x = i;
        for (int k = 0; k < 8; k++) x = x & 1 ? 0xEDB88320u ^ (x >> 1) : x >> 1;
        crc_table[i] = x;
    }
    for (int i = 0; i < ROUNDS; i++) h = round_(h);
    PORT = h;
    HALT = 0x5555;
    for (;;) {}
}
