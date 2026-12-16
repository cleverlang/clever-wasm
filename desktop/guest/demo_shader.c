/* CleverBox demo guest: an animated WGSL scene, driven frame by frame from WebAssembly.
 * Build: tools/build_cleverbox.sh guests  ->  desktop/demo_shader.wasm */
#include "wgpu.h"

static const char wgsl[] = {
#embed "../shaders/plasma.wgsl"
};

static struct {
    float resolution[2], time;
    uint32_t frame;
    float light[3], exposure;
    float camera[16];
} u;

static uint32_t dev, uniform, pipeline, group, frames;

/* sin and cos good to about 1e-4: enough for a camera path, and no libm in the guest */
static float sine(float x) {
    float k = x * 0.15915494f;
    k -= __builtin_floorf(k + 0.5f);
    float y = k * (8.0f - 16.0f * __builtin_fabsf(k));
    return y * (0.775f + 0.225f * __builtin_fabsf(y));
}
static float cosine(float x) { return sine(x + 1.57079633f); }

EXPORT(demo_init) uint32_t demo_init(void) {
    dev = wgpu_device();
    uint32_t shader = wgpu_create_shader(dev, wgsl, sizeof wgsl), layout = 0;
    if (!shader) { LOG("demo: shader rejected"); return wgpu_last_error(); }
    uniform = wgpu_create_buffer(dev, 256, UNIFORM | COPY_DST);
    pipeline = wgpu_create_render_pipeline(shader, NAME("vs_main"), shader, NAME("fs_main"), &layout, 1, BGRA8);
    uint32_t entry[4] = {0, uniform, 0, 0};
    group = wgpu_create_bind_group(dev, entry, 1);
    return wgpu_last_error();
}

static void look(float t) {
    /* camera to world: orbit around the origin, looking at it */
    float a = t * 0.25f, y = 0.9f + 0.5f * sine(t * 0.31f), d = 4.6f + 0.6f * sine(t * 0.17f);
    float eye[3] = {sine(a) * d, y, cosine(a) * d};
    float n = 1.0f / __builtin_sqrtf(eye[0] * eye[0] + eye[1] * eye[1] + eye[2] * eye[2]);
    float z[3] = {eye[0] * n, eye[1] * n, eye[2] * n};
    float m = 1.0f / __builtin_sqrtf(z[0] * z[0] + z[2] * z[2]);
    float x[3] = {z[2] * m, 0, -z[0] * m};
    float v[3] = {z[1] * x[2] - z[2] * x[1], z[2] * x[0] - z[0] * x[2], z[0] * x[1] - z[1] * x[0]};
    float c[16] = {x[0], x[1], x[2], 0, v[0], v[1], v[2], 0, z[0], z[1], z[2], 0, eye[0], eye[1], eye[2], 1};
    for (int i = 0; i < 16; i++) u.camera[i] = c[i];
}

/* One frame at time `t` seconds. Returns 0, or 1 when the display had no drawable to give. */
EXPORT(demo_frame) uint32_t demo_frame(float t) {
    uint32_t target = wgpu_surface_acquire(dev);
    if (!target) { wgpu_last_error(); return 1; }
    uint32_t size = wgpu_surface_size();
    u.resolution[0] = (float)(size >> 16);
    u.resolution[1] = (float)(size & 0xFFFF);
    u.time = t;
    u.frame = frames++;
    u.light[0] = 0.6f * cosine(t * 0.4f); u.light[1] = 0.9f; u.light[2] = 0.6f * sine(t * 0.4f);
    u.exposure = 1.35f;
    look(t);
    wgpu_write_buffer(uniform, 0, &u, sizeof u);
    uint32_t enc = wgpu_create_encoder(dev);
    wgpu_begin_render(enc, target, 0, 0, 0, 0, 1);
    wgpu_set_pipeline(enc, pipeline);
    wgpu_set_bind_group(enc, 0, group);
    wgpu_draw(enc, 3, 1, 0, 0);
    wgpu_end_pass(enc);
    wgpu_submit(enc);
    wgpu_present(target);
    return wgpu_last_error();
}

EXPORT(demo_frames) uint32_t demo_frames(void) { return frames; }
