/* clever-wasm ARM64 JIT image cache.
 *
 * A compiled image depends only on the module bytes and the VM size (all instance state is reached through
 * the context register), so every instance of the same module shares one W^X image
 * (MAP_JIT on Apple Silicon macOS, mprotect R-X on Linux/Android AArch64).
 * Keyed by the VM size, FNV-1a 64 + length + full byte comparison; reference counted; thread-safe. */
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

static uint64_t fnv1a64(const uint8_t *p, size_t n) {
    uint64_t h = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * UINT64_C(1099511628211);
    return h;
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

const CwJitImage *cw_jit_cache_get(const uint8_t *wasm, size_t len, const uint64_t *vm, uint64_t vm_words) {
    uint64_t h = fnv1a64(wasm, len);
    pthread_mutex_lock(&cache_lock);
    for (int i = 0; i < CACHE_SLOTS; i++) {
        CwJitImage *s = slots[i];
        if (s && s->hash == h && s->wasm_len == len && s->vm_words == vm_words && !memcmp(s->wasm_copy, wasm, len)) {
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
    cw_jit_image_build(img, wasm, len, vm, vm_words); /* status recorded in img->status */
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
