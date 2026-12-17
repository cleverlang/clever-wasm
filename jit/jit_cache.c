/* clever-wasm ARM64 JIT image cache.
 *
 * A compiled image depends only on the module bytes and the VM size (all instance state is reached through
 * the context register), so every instance of the same module shares one W^X image
 * (MAP_JIT on Apple Silicon macOS, mprotect R-X on Linux/Android AArch64).
 * Keyed by a 64-bit hash + length + full byte comparison; reference counted; thread-safe. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#elif !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "arm64_jit.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define CACHE_SLOTS 32

static CwJitImage *slots[CACHE_SLOTS];
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;

/* Every instantiation hashes the module. Four independent lanes of FNV-1a over 64-bit words
 * keep that far below the cost of mapping the instance. Equality is decided by memcmp. */
static uint64_t hash_bytes(const uint8_t *p, size_t n) {
    const uint64_t prime = UINT64_C(1099511628211);
    uint64_t h[4] = {UINT64_C(14695981039346656037), 1, 2, 3}, w[4], r;
    size_t i = 0;
    for (; n - i >= sizeof w; i += sizeof w) {
        memcpy(w, p + i, sizeof w);
        for (int k = 0; k < 4; k++) h[k] = (h[k] ^ w[k]) * prime;
    }
    r = n;
    for (int k = 0; k < 4; k++) r = (r ^ h[k] ^ (h[k] >> 32)) * prime;
    for (; i < n; i++) r = (r ^ p[i]) * prime;
    return r;
}

static int in_table(const CwJitImage *img) {
    for (int i = 0; i < CACHE_SLOTS; i++)
        if (slots[i] == img) return 1;
    return 0;
}

static void destroy(CwJitImage *img) {
    cw_jit_image_free(img);
    free(img->wasm_copy);
    free(img);
}

static const CwJitImage *cache_get(const uint8_t *wasm, size_t len, const uint64_t *vm, uint64_t vm_words, int loaded) {
    uint64_t h = hash_bytes(wasm, len);
    pthread_mutex_lock(&cache_lock);
    for (int i = 0; i < CACHE_SLOTS; i++) {
        CwJitImage *s = slots[i];
        if (s && s->hash == h && s->wasm_len == len && !memcmp(s->wasm_copy, wasm, len)) {
            s->refs++;
            pthread_mutex_unlock(&cache_lock);
            return s;
        }
    }
    CwJitImage *img = calloc(1, sizeof *img);
    if (!img || !(img->wasm_copy = malloc(len ? len : 1))) {
        free(img);
        pthread_mutex_unlock(&cache_lock);
        return NULL;
    }
    memcpy(img->wasm_copy, wasm, len);
    img->wasm_len = len;
    img->vm_words = vm_words;
    img->hash = h;
    img->refs = 1;
    /* status recorded in img->status */
    (loaded ? cw_jit_image_build_loaded : cw_jit_image_build)(img, wasm, len, vm, vm_words);
    for (int i = 0; i < CACHE_SLOTS; i++) {
        if (!slots[i]) {
            slots[i] = img;
            break;
        }
        if (slots[i]->refs == 0) {
            destroy(slots[i]);
            slots[i] = img;
            break;
        }
    }
    pthread_mutex_unlock(&cache_lock);
    return img;
}

const CwJitImage *cw_jit_cache_get(const uint8_t *wasm, size_t len, const uint64_t *vm, uint64_t vm_words) {
    return cache_get(wasm, len, vm, vm_words, 0);
}

const CwJitImage *cw_jit_cache_get_loaded(const uint8_t *wasm, size_t len, const uint64_t *vm, uint64_t vm_words) {
    return cache_get(wasm, len, vm, vm_words, 1);
}

void cw_jit_cache_release(const CwJitImage *cimg) {
    CwJitImage *img = (CwJitImage *)(uintptr_t)cimg;
    pthread_mutex_lock(&cache_lock);
    if (img->refs) img->refs--;
    if (img->refs == 0 && !in_table(img)) destroy(img);
    pthread_mutex_unlock(&cache_lock);
}

void cw_jit_cache_clear(void) {
    pthread_mutex_lock(&cache_lock);
    for (int i = 0; i < CACHE_SLOTS; i++) {
        if (slots[i] && slots[i]->refs == 0) {
            destroy(slots[i]);
            slots[i] = NULL;
        }
    }
    pthread_mutex_unlock(&cache_lock);
}
