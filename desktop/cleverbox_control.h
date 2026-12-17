/* The lines that a helper sends to the app. Included after jit/unkernel_host.c by each helper. */
#ifndef CLEVERBOX_CONTROL_H
#define CLEVERBOX_CONTROL_H

static int control = -1;

static void __attribute__((format(printf, 1, 2))) say(const char *fmt, ...) {
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof b - 2) n = sizeof b - 2;
    b[n++] = '\n';
    write_all(control, b, (size_t)n);
}

/* Base64 of `n` bytes into `b`, which has room for 4 * ((n + 2) / 3) + 1. */
static void base64(const uint8_t *p, size_t n, char *b) {
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t at = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t x = (uint32_t)p[i] << 16 | (i + 1 < n ? (uint32_t)p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
        b[at++] = digits[x >> 18];
        b[at++] = digits[x >> 12 & 63];
        b[at++] = i + 1 < n ? digits[x >> 6 & 63] : '=';
        b[at++] = i + 2 < n ? digits[x & 63] : '=';
    }
    b[at] = 0;
}
#endif
