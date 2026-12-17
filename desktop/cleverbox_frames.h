/* Whole pictures for the app. Included before jit/unkernel_host.c by each helper.
 *
 * The runner draws in its screen memory while the app's GPU reads it, so a reader of that memory
 * could see half of a change. Here the runner draws in memory of its own, and each time it counts a
 * frame the picture is copied to one of three slots of the shared memory: never to the newest one,
 * which the app may take next, and never to the one that the app says it is reading.
 *
 *   shared memory    a header page: Screen (the runner's, for the newest picture), then Frames
 *                    three slots of SCREEN_MAX_BYTES each, from SCREEN_OFFSET on
 *
 * With shared memory for one picture only, as desktop/test_linux.py makes it, the runner draws there.
 *
 * The runner counts a frame in one place, with __atomic_fetch_add() on Screen.frame, after the last
 * pixel is written. That is the hook: the macro below adds one comparison to each such addition. */
#ifndef CLEVERBOX_FRAMES_H
#define CLEVERBOX_FRAMES_H
#include <pthread.h>
#include <stdint.h>

static void frame_counted(const volatile void *counter);
#define __atomic_fetch_add(p, v, o) (frame_counted(p), __atomic_fetch_add(p, v, o))

#define FRAMES_AT 64u
#define FRAME_SLOTS 3u
typedef struct {
    uint32_t slots, front, reading, pad; /* front: the helper writes it, reading: the app */
    struct { uint32_t width, height, stride, pad; } of[FRAME_SLOTS];
} Frames;
#endif

/* The second part, after the runner, which has the types. */
#if defined(SCREEN_OFFSET) && !defined(CLEVERBOX_FRAMES_READY)
#define CLEVERBOX_FRAMES_READY
#define FRAMES_BYTES (SCREEN_OFFSET + FRAME_SLOTS * (size_t)SCREEN_MAX_BYTES)
static Screen *frames_drawn, *frames_shared; /* where the runner draws, and what the app sees */
static pthread_mutex_t frames_lock = PTHREAD_MUTEX_INITIALIZER;

static void frames_publish(void) {
    pthread_mutex_lock(&frames_lock);
    Frames *f = (Frames *)(void *)((uint8_t *)frames_shared + FRAMES_AT);
    const uint32_t w = frames_drawn->width, h = frames_drawn->height, stride = frames_drawn->stride;
    const size_t bytes = (size_t)stride * h;
    if (w && bytes <= SCREEN_MAX_BYTES) {
        const uint32_t front = __atomic_load_n(&f->front, __ATOMIC_SEQ_CST), reading = __atomic_load_n(&f->reading, __ATOMIC_SEQ_CST);
        uint32_t to = 0;
        while (to == front || to == reading) to++; /* two are taken at most */
        memcpy((uint8_t *)frames_shared + SCREEN_OFFSET + to * (size_t)SCREEN_MAX_BYTES, (const uint8_t *)frames_drawn + SCREEN_OFFSET, bytes);
        f->of[to].width = w;
        f->of[to].height = h;
        f->of[to].stride = stride;
        __atomic_store_n(&f->front, to, __ATOMIC_SEQ_CST);
    }
    frames_shared->height = h;
    frames_shared->stride = stride;
    __atomic_store_n(&frames_shared->width, w, __ATOMIC_SEQ_CST);
    __atomic_store_n(&frames_shared->frame, frames_shared->frame + 1, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&frames_lock);
}

static void frame_counted(const volatile void *counter) {
    if (frames_drawn && counter == &frames_drawn->frame) frames_publish();
}

/* The memory that the runner draws in, for the shared memory `fd`. NULL: it cannot be mapped. */
static Screen *frames_open(int fd) {
    struct stat st;
    if (fstat(fd, &st)) return NULL;
    const int slots = (size_t)st.st_size >= FRAMES_BYTES;
    void *shared = mmap(NULL, slots ? FRAMES_BYTES : SCREEN_OFFSET + (size_t)SCREEN_MAX_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (shared == MAP_FAILED) return NULL;
    Screen *s = shared;
    s->magic = SCREEN_MAGIC;
    if (!slots) return s;
    void *own = mmap(NULL, SCREEN_OFFSET + (size_t)SCREEN_MAX_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (own == MAP_FAILED) return NULL;
    frames_shared = s;
    Frames *f = (Frames *)(void *)((uint8_t *)shared + FRAMES_AT);
    if (f->slots != FRAME_SLOTS) { f->front = 0; f->reading = 1; f->slots = FRAME_SLOTS; } /* else: from before a restore */
    frames_drawn = own;
    frames_drawn->magic = SCREEN_MAGIC;
    return frames_drawn;
}
#endif
