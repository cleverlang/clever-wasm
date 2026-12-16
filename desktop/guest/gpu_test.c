/* Guest half of desktop/test_webgpu_metal.py: real WebGPU work and deliberate attacks, issued from
 * inside the sandbox. Exports return 0 for success unless stated otherwise. */
#include "wgpu.h"

#define PAGE 16384
static const char semantics[] = {
#embed "../shaders/tests/semantics.wgsl"
};
static const char semantics_naga[] = {
#embed "../shaders/tests/semantics.naga.wgsl"
};
static const char pipeline[] = {
#embed "../shaders/tests/pipeline.wgsl"
};
static const char pipeline_naga[] = {
#embed "../shaders/tests/pipeline.naga.wgsl"
};
static const char bulk[] =
    "@group(0) @binding(0) var<storage, read_write> data: array<u32>;\n"
    "@compute @workgroup_size(256) fn mixer(@builtin(global_invocation_id) id: vec3<u32>) {\n"
    "  var h = data[id.x] ^ id.x;\n"
    "  for (var r = 0u; r < 4u; r++) { h = (h ^ (h >> 16u)) * 0x45d9f3bu; h = h + (h << 3u) + r; }\n"
    "  data[id.x] = h ^ (h >> 16u);\n"
    "}\n";

#define BULK_WORDS (1u << 20)
_Alignas(PAGE) static uint32_t input[PAGE / 4];
_Alignas(PAGE) static uint32_t output[PAGE / 4];
_Alignas(PAGE) static uint32_t logbuf[PAGE / 4];
_Alignas(PAGE) static uint32_t words[BULK_WORDS];
_Alignas(PAGE) static uint8_t image[PAGE * 2];

static uint32_t group1(uint32_t dev, uint32_t binding, uint32_t buf) {
    uint32_t e[4] = {binding, buf, 0, 0};
    return wgpu_create_bind_group(dev, e, 1);
}

EXPORT(output_ptr) uint32_t *output_ptr(void) { return output; }
EXPORT(log_ptr) uint32_t *log_ptr(void) { return logbuf; }
EXPORT(words_ptr) uint32_t *words_ptr(void) { return words; }
EXPORT(image_ptr) uint8_t *image_ptr(void) { return image; }
EXPORT(error_pos) uint32_t error_pos(void) { return wgpu_shader_error_pos(); }

/* desktop/shaders/tests/semantics.wgsl on 2x2 workgroups; results land in `output` with no copy. */
EXPORT(run_semantics) uint32_t run_semantics(uint32_t naga) {
    uint32_t dev = wgpu_device();
    static struct {
        uint32_t seed, p0[3];
        float axis[3], gain;
        struct { uint32_t flag, p[3]; float dir[3], q; } inner[2];
        float m[12];
        int32_t tail[2], p1[2];
    } p = {5, {0}, {1.5f, 2.5f, -3.25f}, 0.1f, {{7, {0}, {1, 2, 3}, 0}, {0xABCD, {0}, {4, 5, 6.5f}, 0}},
           {1, 2, 3, 0, 4, 5, 6, 0, 7, 8, 9, 0}, {-30, 72}, {0}};
    for (uint32_t i = 0; i < PAGE / 4; i++) { input[i] = i * 3 + 1; output[i] = 0xDEADBEEF; logbuf[i] = 0; }
    uint32_t sh = naga ? wgpu_create_shader(dev, semantics_naga, sizeof semantics_naga) : wgpu_create_shader(dev, semantics, sizeof semantics);
    uint32_t pipe = wgpu_create_compute_pipeline(sh, NAME("semantics"));
    uint32_t ub = wgpu_create_buffer(dev, 256, UNIFORM | COPY_DST);
    uint32_t in = wgpu_map_guest_buffer(dev, input, PAGE, STORAGE), out = wgpu_map_guest_buffer(dev, output, PAGE, STORAGE);
    uint32_t lg = wgpu_map_guest_buffer(dev, logbuf, PAGE, STORAGE);
    wgpu_write_buffer(ub, 0, &p, sizeof p);
    /* bind only 400 bytes of `input`: arrayLength and index clamping must follow the binding */
    uint32_t e[12] = {0, ub, 0, 0, 1, in, 0, 400, 2, out, 0, 0};
    uint32_t g0 = wgpu_create_bind_group(dev, e, 3), g1 = group1(dev, 7, lg);
    uint32_t enc = wgpu_create_encoder(dev);
    wgpu_begin_compute(enc);
    wgpu_set_pipeline(enc, pipe);
    wgpu_set_bind_group(enc, 0, g0);
    wgpu_set_bind_group(enc, 1, g1);
    wgpu_dispatch(enc, 2, 2, 1);
    wgpu_end_pass(enc);
    wgpu_submit(enc);
    wgpu_wait();
    uint32_t all[] = {g0, g1, pipe, sh, ub, in, out, lg};
    for (uint32_t i = 0; i < 8; i++) wgpu_destroy(all[i]);
    return wgpu_last_error();
}

/* Hash a 4 MiB zero-copy array on the GPU, then check all of it in WebAssembly.
 * Returns the number of wrong words, or 0x80000000 | error. */
EXPORT(run_bulk) uint32_t run_bulk(uint32_t seed) {
    uint32_t dev = wgpu_device(), s = seed;
    for (uint32_t i = 0; i < BULK_WORDS; i++) { s ^= s << 13; s ^= s >> 17; s ^= s << 5; words[i] = s; }
    uint32_t sh = wgpu_create_shader(dev, bulk, sizeof bulk - 1), pipe = wgpu_create_compute_pipeline(sh, NAME("mixer"));
    uint32_t buf = wgpu_map_guest_buffer(dev, words, sizeof words, STORAGE), g = group1(dev, 0, buf), enc = wgpu_create_encoder(dev);
    wgpu_begin_compute(enc);
    wgpu_set_pipeline(enc, pipe);
    wgpu_set_bind_group(enc, 0, g);
    wgpu_dispatch(enc, BULK_WORDS / 256, 1, 1);
    wgpu_end_pass(enc);
    wgpu_submit(enc);
    wgpu_wait();
    uint32_t bad = 0;
    s = seed;
    for (uint32_t i = 0; i < BULK_WORDS; i++) {
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;
        uint32_t h = s ^ i;
        for (uint32_t r = 0; r < 4; r++) { h = (h ^ (h >> 16)) * 0x45d9f3bu; h = h + (h << 3) + r; }
        bad += words[i] != (h ^ (h >> 16));
    }
    wgpu_destroy(g); wgpu_destroy(buf); wgpu_destroy(pipe); wgpu_destroy(sh);
    uint32_t err = wgpu_last_error();
    return err ? 0x80000000u | err : bad;
}

struct vertex { float pos[3]; float colour[4]; uint32_t tag; };
static const struct vertex quad[6] = {
    {{-1, -1, 0}, {1, 0, 0, 1}, 1}, {{0, -1, 0}, {1, 0, 0, 1}, 1}, {{-1, 0, 0}, {1, 0, 0, 1}, 1},
    {{0, 0, 0}, {0, 1, 0, 1}, 8}, {{0, 1, 0}, {0, 1, 0, 1}, 8}, {{1, 0, 0}, {0, 1, 0, 1}, 8}};
static const uint32_t quad_layout[] = {1, sizeof(struct vertex), 0, 3, 0, FLOAT3, 0, 1, FLOAT4, 12, 3, UINT1, 28};

/* desktop/shaders/tests/pipeline.wgsl into a 64x64 target, read back through a zero-copy buffer. */
EXPORT(run_render) uint32_t run_render(uint32_t naga) {
    uint32_t dev = wgpu_device();
    static const float cam[16] = {0, 0, 0, 0, 0.5f, 0, 0, 0};
    uint32_t sh = naga ? wgpu_create_shader(dev, pipeline_naga, sizeof pipeline_naga) : wgpu_create_shader(dev, pipeline, sizeof pipeline);
    uint32_t pipe = wgpu_create_render_pipeline(sh, NAME("vs"), sh, NAME("fs"), quad_layout, sizeof quad_layout / 4, RGBA8);
    uint32_t vb = wgpu_create_buffer(dev, sizeof quad, VERTEX | COPY_DST), ub = wgpu_create_buffer(dev, 256, UNIFORM | COPY_DST);
    uint32_t out = wgpu_map_guest_buffer(dev, image, PAGE, COPY_DST), tex = wgpu_create_texture(dev, 64, 64, RGBA8);
    wgpu_write_buffer(vb, 0, quad, sizeof quad);
    wgpu_write_buffer(ub, 0, cam, sizeof cam);
    uint32_t g = group1(dev, 0, ub), enc = wgpu_create_encoder(dev);
    wgpu_begin_render(enc, tex, 0, 0, 0, 1, 1);
    wgpu_set_pipeline(enc, pipe);
    wgpu_set_bind_group(enc, 0, g);
    wgpu_set_vertex_buffer(enc, 0, vb, 0);
    wgpu_draw(enc, 6, 2, 0, 0);
    wgpu_end_pass(enc);
    wgpu_copy_texture_to_buffer(enc, tex, out, 0, 256);
    wgpu_submit(enc);
    wgpu_wait();
    uint32_t all[] = {g, pipe, sh, vb, ub, out, tex};
    for (uint32_t i = 0; i < 7; i++) wgpu_destroy(all[i]);
    return wgpu_last_error();
}

/* The demo's scene at a fixed time and camera, 128x128, into `image` (4 pages). */
_Alignas(PAGE) static uint8_t scene_image[PAGE * 4];
_Alignas(16) static char scene_source[65536];
EXPORT(scene_ptr) uint8_t *scene_ptr(void) { return scene_image; }
EXPORT(source_ptr) char *source_ptr(void) { return scene_source; }
EXPORT(run_scene) uint32_t run_scene(uint32_t len) {     /* len 0: plasma.wgsl, else WGSL in scene_source */
    static const char plasma[] = {
#embed "../shaders/plasma.wgsl"
    };
    static const struct { float res[2], time; uint32_t frame; float light[3], exposure, camera[16]; } u = {
        {128, 128}, 1, 0, {0.6f, 0.9f, 0.3f}, 1.35f, {1, 0, 0, 0, 0, 0.98f, -0.199f, 0, 0, 0.199f, 0.98f, 0, 0, 0.95f, 4.7f, 1}};
    uint32_t dev = wgpu_device(), none = 0;
    uint32_t sh = len ? wgpu_create_shader(dev, scene_source, len) : wgpu_create_shader(dev, plasma, sizeof plasma);
    uint32_t pipe = wgpu_create_render_pipeline(sh, NAME("vs_main"), sh, NAME("fs_main"), &none, 1, RGBA8);
    uint32_t ub = wgpu_create_buffer(dev, 256, UNIFORM | COPY_DST), tex = wgpu_create_texture(dev, 128, 128, RGBA8);
    uint32_t out = wgpu_map_guest_buffer(dev, scene_image, sizeof scene_image, COPY_DST);
    wgpu_write_buffer(ub, 0, &u, sizeof u);
    uint32_t g = group1(dev, 0, ub), enc = wgpu_create_encoder(dev);
    wgpu_begin_render(enc, tex, 0, 0, 0, 0, 1);
    wgpu_set_pipeline(enc, pipe);
    wgpu_set_bind_group(enc, 0, g);
    wgpu_draw(enc, 3, 1, 0, 0);
    wgpu_end_pass(enc);
    wgpu_copy_texture_to_buffer(enc, tex, out, 0, 512);
    wgpu_submit(enc);
    wgpu_wait();
    uint32_t all[] = {g, pipe, sh, ub, out, tex};
    for (uint32_t i = 0; i < 6; i++) wgpu_destroy(all[i]);
    return wgpu_last_error();
}

/* Compute shader `exprs` of `len` bytes in scene_source: binding 0 reads `input`, 1 writes `output`. */
EXPORT(input_ptr) uint32_t *input_ptr(void) { return input; }
EXPORT(run_exprs) uint32_t run_exprs(uint32_t len) {
    uint32_t dev = wgpu_device(), sh = wgpu_create_shader(dev, scene_source, len), pipe = wgpu_create_compute_pipeline(sh, NAME("exprs"));
    uint32_t in = wgpu_map_guest_buffer(dev, input, PAGE, STORAGE), out = wgpu_map_guest_buffer(dev, output, PAGE, STORAGE);
    uint32_t e[8] = {0, in, 0, 0, 1, out, 0, 0}, g = wgpu_create_bind_group(dev, e, 2), enc = wgpu_create_encoder(dev);
    wgpu_begin_compute(enc);
    wgpu_set_pipeline(enc, pipe);
    wgpu_set_bind_group(enc, 0, g);
    wgpu_dispatch(enc, 1, 1, 1);
    wgpu_end_pass(enc);
    wgpu_submit(enc);
    wgpu_wait();
    uint32_t all[] = {g, pipe, sh, in, out};
    for (uint32_t i = 0; i < 5; i++) wgpu_destroy(all[i]);
    return wgpu_last_error();
}

/* ---- Attacks: each must be refused. Returns the error code the host reported. ---- */

static uint32_t enc_with(uint32_t dev, uint32_t pipe, uint32_t group) {
    uint32_t enc = wgpu_create_encoder(dev);
    wgpu_begin_compute(enc);
    wgpu_set_pipeline(enc, pipe);
    if (group) wgpu_set_bind_group(enc, 0, group);
    return enc;
}

EXPORT(attack) uint32_t attack(uint32_t k) {
    uint32_t dev = wgpu_device(), mem = (uint32_t)__builtin_wasm_memory_size(0) * 65536u, layout0 = 0;
    uint32_t sh = wgpu_create_shader(dev, bulk, sizeof bulk - 1), pipe = wgpu_create_compute_pipeline(sh, NAME("mixer"));
    uint32_t buf = wgpu_create_buffer(dev, 1024, STORAGE | COPY_SRC | COPY_DST), g = group1(dev, 0, buf);
    uint32_t enc = 0, x = 0, e[4] = {0, buf, 0, 0}, r;
    if (wgpu_last_error()) return 999;
    switch (k) {
    case 0: wgpu_map_guest_buffer(dev, (void *)mem, PAGE, STORAGE); break;                /* past linear memory */
    case 1: wgpu_map_guest_buffer(dev, (void *)(mem - PAGE), 2 * PAGE, STORAGE); break;   /* straddles the end */
    case 2: wgpu_map_guest_buffer(dev, (void *)0xFFFFC000u, 0xFFFFC000u, STORAGE); break; /* ptr + len wraps */
    case 3: wgpu_map_guest_buffer(dev, (uint8_t *)input + 4096, PAGE, STORAGE); break;    /* not a host page */
    case 4: wgpu_map_guest_buffer(dev, input, 4096, STORAGE); break;                      /* part of a page */
    case 5: wgpu_write_buffer(buf, 1020, input, 8); break;                                /* past the buffer */
    case 6: wgpu_write_buffer(buf, 0xFFFFFFFFFFFFFFFCull, input, 8); break;               /* offset wraps */
    case 7: wgpu_write_buffer(buf, 0, (void *)(mem - 4), 8); break;                       /* source out of memory */
    case 8: wgpu_read_buffer(buf, 0, (void *)(mem - 4), 8); break;
    case 9: wgpu_write_buffer(buf, 2, input, 4); break;                                   /* misaligned */
    case 10: wgpu_destroy(buf); wgpu_write_buffer(buf, 0, input, 4); break;               /* use after free */
    case 11: wgpu_destroy(buf); r = wgpu_create_buffer(dev, 1024, COPY_DST); wgpu_write_buffer(buf, 0, input, 4); wgpu_destroy(r); break; /* slot reused */
    case 12: wgpu_destroy(buf); wgpu_destroy(buf); break;                                 /* double free */
    case 13: wgpu_write_buffer(buf ^ 0x10000u, 0, input, 4); break;                       /* forged generation */
    case 14: wgpu_create_compute_pipeline(buf, NAME("mixer")); break;                     /* type confusion */
    case 15: wgpu_destroy(dev); break;
    case 16: enc = enc_with(dev, pipe, 0); wgpu_dispatch(enc, 1, 1, 1); break;            /* binding missing */
    case 17: enc = enc_with(dev, pipe, g); wgpu_destroy(buf); wgpu_dispatch(enc, 1, 1, 1); break; /* freed while bound */
    case 18: enc = enc_with(dev, pipe, g); wgpu_dispatch(enc, 70000, 1, 1); break;
    case 19: enc = enc_with(dev, pipe, g); wgpu_submit(enc); break;                       /* pass still open */
    case 20: enc = wgpu_create_encoder(dev); wgpu_submit(enc); wgpu_submit(enc); break;   /* submitted twice */
    case 21: enc = wgpu_create_encoder(dev); wgpu_dispatch(enc, 1, 1, 1); break;          /* no pass */
    case 22: e[2] = 256; e[3] = 1024; wgpu_create_bind_group(dev, e, 1); break;           /* range past the buffer */
    case 23: wgpu_create_compute_pipeline(sh, NAME("nope")); break;
    case 24: x = wgpu_create_shader(dev, NAME("@compute @workgroup_size(1) fn f() { let a = ; }")); break;
    case 25: x = wgpu_create_shader(dev, (const char *)(mem - 8), 4096); break;           /* source out of memory */
    case 26: wgpu_create_buffer(dev, 0x4000000000ull, STORAGE); break;                    /* 256 GiB */
    case 27: while (wgpu_create_buffer(dev, 1u << 28, STORAGE)) {} break;                 /* exhaust the budget */
    case 28: while (wgpu_create_texture(dev, 8192, 8192, RGBA8)) {} break;
    case 29: { /* vertex fetch past the end of the buffer */
        uint32_t ps = wgpu_create_shader(dev, pipeline, sizeof pipeline), t = wgpu_create_texture(dev, 64, 64, RGBA8);
        uint32_t rp = wgpu_create_render_pipeline(ps, NAME("vs"), ps, NAME("fs"), quad_layout, sizeof quad_layout / 4, RGBA8);
        uint32_t vb = wgpu_create_buffer(dev, sizeof quad, VERTEX), ub = wgpu_create_buffer(dev, 256, UNIFORM), ug = group1(dev, 0, ub);
        enc = wgpu_create_encoder(dev);
        wgpu_begin_render(enc, t, 0, 0, 0, 0, 0);
        wgpu_set_pipeline(enc, rp);
        wgpu_set_bind_group(enc, 0, ug);
        wgpu_set_vertex_buffer(enc, 0, vb, 0);
        if (wgpu_draw(enc, 6, 1, 0, 0)) return 998;
        wgpu_draw(enc, 7, 1, 0, 0);
        break;
    }
    case 30: { /* vertex layout that does not match the shader */
        uint32_t ps = wgpu_create_shader(dev, pipeline, sizeof pipeline);
        wgpu_create_render_pipeline(ps, NAME("vs"), ps, NAME("fs"), &layout0, 1, RGBA8);
        break;
    }
    case 31: wgpu_present(wgpu_create_texture(dev, 64, 64, BGRA8)); break;                /* not the surface */
    case 32: while (wgpu_create_encoder(dev)) {} break;                                   /* table full, queue not blocked */
    case 33: wgpu_create_shader(dev, (const char *)input, 0x7FFFFFFF); break;
    case 34: { /* uniform binding smaller than the shader's struct */
        uint32_t ps = wgpu_create_shader(dev, pipeline, sizeof pipeline), t = wgpu_create_texture(dev, 64, 64, RGBA8);
        uint32_t rp = wgpu_create_render_pipeline(ps, NAME("vs"), ps, NAME("fs"), quad_layout, sizeof quad_layout / 4, RGBA8);
        uint32_t vb = wgpu_create_buffer(dev, sizeof quad, VERTEX), ub = wgpu_create_buffer(dev, 16, UNIFORM), ug = group1(dev, 0, ub);
        enc = wgpu_create_encoder(dev);
        wgpu_begin_render(enc, t, 0, 0, 0, 0, 0);
        wgpu_set_pipeline(enc, rp);
        wgpu_set_bind_group(enc, 0, ug);
        wgpu_set_vertex_buffer(enc, 0, vb, 0);
        wgpu_draw(enc, 6, 1, 0, 0);
        break;
    }
    default: return 997;
    }
    (void)x;
    return wgpu_last_error();
}
#define ATTACKS 35
EXPORT(attack_count) uint32_t attack_count(void) { return ATTACKS; }
