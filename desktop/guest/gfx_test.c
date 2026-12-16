/* Textures, blending, depth, stencil, indexed, indirect and multi-target drawing, one picture per
 * case. The same source is a Wasm guest (desktop/test_webgpu_metal.py calls gfx_case) and a Linux
 * or macOS program that sends its work through clever_wgpu_client.c:
 *
 *     gfx_test ring:/mnt/gpu/ring /mnt/gpu/results
 *
 * The expected pictures are computed on the host, from the rules of WebGPU and not from this code. */
#include "wgpu.h"

static const char src_gfx[] = {
#embed "../shaders/tests/gfx.wgsl"
};
static const char src_gfx_naga[] = {
#embed "../shaders/tests/gfx.naga.wgsl"
};
static const char src_tex[] = {
#embed "../shaders/tests/textures.wgsl"
};
static const char src_tex_naga[] = {
#embed "../shaders/tests/textures.naga.wgsl"
};

enum { TEXTURED, FILTERED, BLENDING, DEPTH, INDEXED, SCISSOR, TARGETS, STENCIL, HOSTILE, INDIRECT_ARGS, COPIES, FORMATS, VARYINGS, TEXTURES, CASES };
#define N 64u
#define IMAGE (N * N * 4u)

static uint8_t image[4 * IMAGE];
EXPORT(gfx_cases) uint32_t gfx_cases(void) { return CASES; }
EXPORT(gfx_image) uint8_t *gfx_image(void) { return image; }
EXPORT(gfx_image_size) uint32_t gfx_image_size(void) { return sizeof image; }

typedef struct { float pos[3], uv[2]; uint8_t tint[4]; } Vertex;
static Vertex verts[256];
static uint16_t idx[384];
static uint32_t nrects;
/* one instance buffer for all: half floats 0, 0.5, -0.5 */
static const uint16_t shifts[8] = {0, 0, 0x3800, 0, 0, 0xB800, 0x3800, 0xB800};
static const uint32_t layout[] = {2, sizeof(Vertex), 0, 3, 0, FLOAT3, 0, 1, FLOAT2, 12, 2, UNORM8X4, 20, 4, 1, 1, 3, HALF2, 0};

static uint32_t dev, shader, made[64], nmade, vb, ib, inst, target, readback;

static uint32_t keep(uint32_t h) { if (nmade < 64) made[nmade++] = h; return h; }

/* Pixel rectangle [x0, x1) x [y0, y1) at depth z, counter-clockwise; its indexes start at 6k. */
static uint32_t rect(float x0, float y0, float x1, float y1, float z, float u0, float v0, float u1, float v1, uint32_t rgba) {
    float l = x0 / 32 - 1, r = x1 / 32 - 1, t = 1 - y0 / 32, b = 1 - y1 / 32;
    const float p[4][4] = {{l, b, u0, v1}, {r, b, u1, v1}, {r, t, u1, v0}, {l, t, u0, v0}};
    static const uint8_t order[6] = {0, 1, 2, 0, 2, 3};
    uint32_t k = nrects++;
    for (uint32_t i = 0; i < 4; i++) {
        Vertex *v = &verts[k * 4 + i];
        v->pos[0] = p[i][0]; v->pos[1] = p[i][1]; v->pos[2] = z;
        v->uv[0] = p[i][2]; v->uv[1] = p[i][3];
        for (uint32_t c = 0; c < 4; c++) v->tint[c] = (uint8_t)(rgba >> (24 - 8 * c));
    }
    for (uint32_t i = 0; i < 6; i++) idx[k * 6 + i] = (uint16_t)(k * 4 + order[i]);
    return k;
}
static uint32_t flat(float x0, float y0, float x1, float y1, float z, uint32_t rgba) { return rect(x0, y0, x1, y1, z, 0, 0, 1, 1, rgba); }

static void upload(void) {
    wgpu_write_buffer(vb, 0, verts, nrects * 4 * sizeof(Vertex));
    wgpu_write_buffer(ib, 0, idx, (nrects * 12 + 3) & ~3u);
}

static WgpuPipelineDesc plain(uint32_t format) {
    WgpuPipelineDesc d = {.targets = 1};
    d.target[0].format = format;
    d.target[0].write_mask = 15;
    return d;
}
static uint32_t pipe_of(const char *fs, uint32_t len, const WgpuPipelineDesc *d) {
    return keep(wgpu_render_pipeline_create(shader, NAME("vs"), shader, fs, len, layout, sizeof layout / 4, d));
}
static uint32_t corner_pipe(const WgpuPipelineDesc *d) {
    static const uint32_t none = 0;
    return keep(wgpu_render_pipeline_create(shader, NAME("vs_corner"), shader, NAME("fs_white"), &none, 1, d));
}

static uint32_t begin(uint32_t enc, uint32_t tex, uint32_t depth, float clear_depth, float r, float g, float b, float a) {
    WgpuPassDesc p = {.colors = 1, .depth = depth, .depth_clear = clear_depth};
    p.color[0].texture = tex;
    p.color[0].clear[0] = r; p.color[0].clear[1] = g; p.color[0].clear[2] = b; p.color[0].clear[3] = a;
    uint32_t rc = wgpu_begin_render_pass(enc, &p);
    wgpu_set_vertex_buffer(enc, 0, vb, 0);
    wgpu_set_vertex_buffer(enc, 1, inst, 0);
    wgpu_set_index_buffer(enc, ib, INDEX_U16, 0, 0);
    return rc;
}
static void draw_rect(uint32_t enc, uint32_t k) { wgpu_draw_indexed(enc, 6, 1, k * 6, 0, 0); }

/* Copy a texture to slot `k` of the readback buffer and submit. */
static void copy_out(uint32_t enc, uint32_t tex, uint32_t k) { wgpu_copy_texture_to_buffer(enc, tex, readback, k * IMAGE, 256); }
static void finish(uint32_t enc) {
    wgpu_submit(enc);
    wgpu_read_buffer(readback, 0, image, sizeof image);
}

static uint32_t group(uint32_t n, const uint32_t *pairs) {
    uint32_t e[4 * 16] = {0};
    for (uint32_t i = 0; i < n; i++) { e[i * 4] = pairs[i * 2]; e[i * 4 + 1] = pairs[i * 2 + 1]; }
    return keep(wgpu_create_bind_group(dev, e, n));
}

/* 8x8 texels (32x + y, 32y, 16(x ^ y), 255) in three uploads, the first with padded rows. */
static uint32_t picture(uint32_t format) {
    static uint8_t px[4 * 64], pad[8 * 32];
    uint32_t t = keep(wgpu_texture_create(dev, 8, 8, format, TEX_COPY_DST | TEX_BINDING | TEX_COPY_SRC));
    for (uint32_t y = 0; y < 8; y++)
        for (uint32_t x = 0; x < 8; x++) {
            uint8_t *p = px + (y * 8 + x) * 4;
            p[0] = (uint8_t)(x * 32 + y); p[1] = (uint8_t)(y * 32); p[2] = (uint8_t)((x ^ y) * 16); p[3] = 255;
        }
    for (uint32_t i = 0; i < sizeof pad; i++) pad[i] = i % 64 < 32 ? px[i / 64 * 32 + i % 64] : 0xAA;
    wgpu_texture_write(t, 0, 0, 8, 4, pad, 3 * 64 + 32, 64);
    wgpu_texture_write(t, 0, 4, 3, 4, px + 4 * 32, 3 * 32 + 12, 32);
    wgpu_texture_write(t, 3, 4, 5, 4, px + 4 * 32 + 12, 3 * 32 + 20, 32);
    return t;
}

static void textured(uint32_t filtered) {
    WgpuPipelineDesc d = plain(RGBA8);
    uint32_t p = pipe_of(NAME("fs_textured"), &d), tex, s, g, g2, a, b;
    if (filtered) {
        static const uint8_t two[16] = {0, 0, 0, 255, 200, 0, 40, 255, 0, 100, 80, 255, 200, 100, 120, 255};
        tex = keep(wgpu_texture_create(dev, 2, 2, RGBA8, TEX_COPY_DST | TEX_BINDING));
        wgpu_texture_write(tex, 0, 0, 2, 2, two, 16, 8);
        s = keep(wgpu_sampler_create(dev, SAMP_LINEAR));
        g = group(2, (uint32_t[]){0, tex, 1, s});
        g2 = group(2, (uint32_t[]){1, keep(wgpu_sampler_create(dev, SAMP_LINEAR | SAMP_MIRROR)), 0, tex});
        a = rect(0, 0, 32, 64, 0, 0, 0, 1, 1, 0xFFFFFFFF);
        b = rect(32, 0, 64, 64, 0, 0, 0, 2, 2, 0xFFFFFFFF);
    } else {
        tex = picture(RGBA8);
        s = keep(wgpu_sampler_create(dev, SAMP_NEAREST));
        g = g2 = group(2, (uint32_t[]){0, tex, 1, s});
        a = rect(0, 0, 64, 64, 0, 0, 0, 1, 1, 0xFFFFFFFF);
        b = rect(8, 8, 40, 40, 0, 1, 0, 0, 1, 0x80FF40FF);       /* mirrored and tinted */
    }
    upload();
    uint32_t enc = wgpu_create_encoder(dev);
    begin(enc, target, 0, 0, 0, 0, 0, 0);
    wgpu_set_pipeline(enc, p);
    wgpu_set_bind_group(enc, 0, g);
    draw_rect(enc, a);
    wgpu_set_bind_group(enc, 0, g2);
    draw_rect(enc, b);
    wgpu_end_pass(enc);
    copy_out(enc, target, 0);
    finish(enc);
}

static void blending(void) {
    static const uint32_t words[8] = {
        BLEND_PREMULTIPLIED, BLEND_STRAIGHT, BLEND_ADDITIVE, BLEND(BF_DST, BF_ZERO, BO_ADD, BF_ONE, BF_ZERO, BO_ADD),
        BLEND(BF_ONE, BF_ONE, BO_MIN, BF_ONE, BF_ONE, BO_MAX), BLEND(BF_ONE, BF_ONE, BO_SUBTRACT, BF_ONE, BF_ONE, BO_REVERSE_SUBTRACT),
        BLEND(BF_CONSTANT, BF_ONE_MINUS_CONSTANT, BO_ADD, BF_ZERO, BF_ONE, BO_ADD), 0};
    uint32_t pipes[8];
    for (uint32_t i = 0; i < 8; i++) {
        WgpuPipelineDesc d = plain(RGBA8);
        d.target[0].blend = words[i];
        pipes[i] = pipe_of(NAME("fs_tint"), &d);
        flat((float)(i % 4 * 16), (float)(i / 4 * 32), (float)(i % 4 * 16 + 16), (float)(i / 4 * 32 + 32), 0, 0xC8643280);
    }
    upload();
    uint32_t enc = wgpu_create_encoder(dev);
    begin(enc, target, 0, 0, 64 / 255.0f, 128 / 255.0f, 192 / 255.0f, 100 / 255.0f);
    wgpu_set_blend_constant(enc, 0.25f, 0.5f, 0.75f, 1);
    for (uint32_t i = 0; i < 8; i++) { wgpu_set_pipeline(enc, pipes[i]); draw_rect(enc, i); }
    wgpu_end_pass(enc);
    copy_out(enc, target, 0);
    finish(enc);
}

/* A column for each comparison against depth 0.5; the last rows test what depth writes leave behind. */
static void depth(uint32_t format) {
    uint32_t z = keep(wgpu_texture_create(dev, N, N, format, TEX_RENDER)), on[9], off[9];
    for (uint32_t c = 1; c <= 8; c++) {
        WgpuPipelineDesc d = plain(RGBA8);
        d.depth_format = format; d.depth_compare = c; d.depth_write = 1;
        on[c] = pipe_of(NAME("fs_tint"), &d);
        d.depth_write = 0;
        off[c] = pipe_of(NAME("fs_tint"), &d);
        float x = (float)(c * 8 - 8);
        flat(x, 0, x + 8, 16, 0.25f, 0xFF0000FF);
        flat(x, 16, x + 8, 32, 0.5f, 0x00FF00FF);
        flat(x, 32, x + 8, 48, 0.75f, 0x0000FFFF);
        flat(x, 48, x + 8, 64, 0.3f, 0x101010FF);           /* tested, not written */
        flat(x, 48, x + 8, 64, 0.25f, 0xFFFF00FF);          /* written where it passes */
        flat(x, 48, x + 8, 64, 0.4f, 0x00FFFFFF);
    }
    upload();
    uint32_t enc = wgpu_create_encoder(dev);
    begin(enc, target, z, 0.5f, 0, 0, 0, 1);
    for (uint32_t c = 1; c <= 8; c++)
        for (uint32_t i = 0; i < 6; i++) { wgpu_set_pipeline(enc, i == 3 ? off[c] : on[c]); draw_rect(enc, c * 6 - 6 + i); }
    wgpu_end_pass(enc);
    copy_out(enc, target, 0);
    finish(enc);
}

static void indexed(void) {
    static const uint32_t wide[] = {4, 5, 6, 4, 6, 7};
    static const uint16_t strip[] = {19, 16, 18, 17, 0xFFFF, 23, 20, 22, 21, 0};
    WgpuPipelineDesc d = plain(RGBA8);
    uint32_t list = pipe_of(NAME("fs_tint"), &d);
    d.topology = TRIANGLE_STRIP;
    uint32_t strips = pipe_of(NAME("fs_tint"), &d);
    uint32_t ib2 = keep(wgpu_create_buffer(dev, 1024, INDEX | COPY_DST));
    flat(0, 32, 8, 40, 0, 0xFF0000FF);          /* 0: three instances */
    flat(0, 0, 4, 4, 0, 0xFFFFFFFF);            /* 1: never drawn */
    flat(40, 40, 56, 56, 0, 0x00FF00FF);        /* 2: through the base vertex */
    flat(0, 0, 4, 4, 0, 0xFFFFFFFF);            /* 3: never drawn */
    flat(4, 4, 12, 12, 0, 0x0000FFFF);          /* 4, 5: one strip with a restart */
    flat(20, 4, 28, 28, 0, 0xFFFF00FF);
    upload();
    wgpu_write_buffer(ib2, 256, wide, sizeof wide);
    wgpu_write_buffer(ib2, 512, strip, sizeof strip);
    uint32_t enc = wgpu_create_encoder(dev);
    begin(enc, target, 0, 0, 0, 0, 0, 1);
    wgpu_set_pipeline(enc, list);
    wgpu_draw_indexed(enc, 6, 1, 6, 4, 0);                       /* indexes of rectangle 1, vertices of 2 */
    wgpu_set_index_buffer(enc, ib2, INDEX_U32, 256, sizeof wide);
    wgpu_draw_indexed(enc, 6, 3, 0, -4, 1);                      /* negative base; instances 1, 2, 3 */
    wgpu_set_pipeline(enc, strips);
    wgpu_set_index_buffer(enc, ib2, INDEX_U16, 512, 18);
    wgpu_draw_indexed(enc, 9, 1, 0, 0, 0);
    wgpu_end_pass(enc);
    copy_out(enc, target, 0);
    finish(enc);
}

static void scissor(uint32_t indirect) {
    static const uint32_t args[8] = {77, 77, 3, 1, 0, 0, 0, 0};
    WgpuPipelineDesc d = plain(RGBA8);
    uint32_t p = corner_pipe(&d), arg = keep(wgpu_create_buffer(dev, 32, INDIRECT | COPY_DST)), enc = wgpu_create_encoder(dev);
    wgpu_write_buffer(arg, 0, args, sizeof args);
    begin(enc, target, 0, 0, 0, 0, 0, 1);
    wgpu_set_pipeline(enc, p);
    if (indirect) {
        wgpu_set_scissor_rect(enc, 16, 16, 32, 8);
        wgpu_draw_indirect(enc, arg, 8);
    } else {
        wgpu_set_scissor_rect(enc, 8, 8, 16, 12);
        wgpu_draw(enc, 3, 1, 0, 0);
        wgpu_set_scissor_rect(enc, 48, 56, 1000, 0xFFFFFFFF);    /* limited to the target */
        wgpu_draw(enc, 3, 1, 0, 0);
        wgpu_set_scissor_rect(enc, 70, 0, 5, 5);                 /* nothing left */
        wgpu_draw(enc, 3, 1, 0, 0);
        wgpu_set_scissor_rect(enc, 0, 0, N, N);
        wgpu_set_viewport(enc, 32, 4, 16, 20, 0, 1);
        wgpu_draw(enc, 3, 1, 0, 0);
        wgpu_set_viewport(enc, -8, 40, 16, 16, 0, 1);            /* partly outside */
        wgpu_draw(enc, 3, 1, 0, 0);
    }
    wgpu_end_pass(enc);
    copy_out(enc, target, 0);
    finish(enc);
}

static void targets(void) {
    uint32_t t1 = keep(wgpu_texture_create(dev, N, N, BGRA8, TEX_RENDER | TEX_COPY_SRC)), t2 = keep(wgpu_texture_create(dev, N, N, R32U, TEX_RENDER | TEX_COPY_SRC));
    WgpuPipelineDesc d = {.targets = 3, .target = {{RGBA8, 15, 0, 0}, {BGRA8, 1 | 8, 0, 0}, {R32U, 1, 0, 0}}};
    uint32_t p = pipe_of(NAME("fs_targets"), &d);
    flat(0, 0, 24, 32, 0, 0x11223344);
    upload();
    WgpuPassDesc r = {.colors = 3, .color = {{.texture = target}, {.texture = t1, .clear = {1, 1, 0, 0}}, {.texture = t2, .clear = {9}}}};
    uint32_t enc = wgpu_create_encoder(dev);
    wgpu_begin_render_pass(enc, &r);
    wgpu_set_pipeline(enc, p);
    wgpu_set_vertex_buffer(enc, 0, vb, 0);
    wgpu_set_vertex_buffer(enc, 1, inst, 0);
    wgpu_set_index_buffer(enc, ib, INDEX_U16, 0, 0);
    wgpu_draw_indexed(enc, 6, 2, 0, 0, 0);
    wgpu_end_pass(enc);
    copy_out(enc, target, 0);
    copy_out(enc, t1, 1);
    copy_out(enc, t2, 2);
    finish(enc);
}

static void stencil(void) {
    uint32_t z = keep(wgpu_texture_create(dev, N, N, DEPTH24PLUS_STENCIL8, TEX_RENDER));
    WgpuPipelineDesc d = plain(RGBA8);
    d.depth_format = DEPTH24PLUS_STENCIL8; d.depth_compare = CMP_ALWAYS; d.stencil_read = d.stencil_write = 255;
    d.target[0].write_mask = 0;
    d.stencil_front = d.stencil_back = STENCIL(CMP_ALWAYS, ST_KEEP, ST_KEEP, ST_REPLACE);
    uint32_t mark = pipe_of(NAME("fs_ring"), &d);
    d.stencil_front = d.stencil_back = STENCIL(CMP_ALWAYS, ST_KEEP, ST_KEEP, ST_INC_WRAP);
    uint32_t count = pipe_of(NAME("fs_tint"), &d);
    d.target[0].write_mask = 15;
    d.stencil_front = d.stencil_back = STENCIL(CMP_EQUAL, ST_KEEP, ST_KEEP, ST_KEEP);
    uint32_t show = pipe_of(NAME("fs_tint"), &d);
    flat(0, 0, 64, 64, 0, 0xFFFFFFFF);
    flat(16, 16, 48, 48, 0, 0xFFFFFFFF);
    flat(0, 0, 64, 64, 0, 0xFF0000FF);
    flat(0, 0, 64, 64, 0, 0x00FF00FF);
    flat(0, 0, 64, 64, 0, 0x0000FFFF);
    upload();
    uint32_t enc = wgpu_create_encoder(dev);
    begin(enc, target, z, 1, 0, 0, 0, 1);
    wgpu_set_stencil_reference(enc, 255);
    wgpu_set_pipeline(enc, mark);
    draw_rect(enc, 0);
    wgpu_set_pipeline(enc, count);
    draw_rect(enc, 1);
    wgpu_set_pipeline(enc, show);
    draw_rect(enc, 2);                                           /* 255: ring outside the square */
    wgpu_set_stencil_reference(enc, 1);
    draw_rect(enc, 3);                                           /* 1: square outside the ring */
    wgpu_end_pass(enc);
    copy_out(enc, target, 0);
    finish(enc);
}

/* Index values that point anywhere: every one of them must read the last vertex instead. */
static void hostile(void) {
    static const uint32_t bad[] = {4, 5, 0xFFFFFFFF, 4, 5, 0x80000000, 4, 5, 8, 0, 1, 2};
    static const uint16_t bad16[] = {4, 5, 0xFFFE, 4, 5, 8};
    WgpuPipelineDesc d = plain(RGBA8);
    uint32_t p = pipe_of(NAME("fs_tint"), &d), exact, ib2 = keep(wgpu_create_buffer(dev, 256, INDEX | COPY_DST));
    flat(0, 0, 16, 16, 0, 0xFF0000FF);
    flat(32, 32, 64, 64, 0, 0x00FF00FF);
    exact = keep(wgpu_create_buffer(dev, 8 * sizeof(Vertex), VERTEX | COPY_DST));       /* 8 vertices and not a byte more */
    upload();
    wgpu_write_buffer(exact, 0, verts, 8 * sizeof(Vertex));
    wgpu_write_buffer(ib2, 0, bad, sizeof bad);
    wgpu_write_buffer(ib2, 128, bad16, sizeof bad16);
    uint32_t enc = wgpu_create_encoder(dev);
    begin(enc, target, 0, 0, 0, 0, 0, 1);
    wgpu_set_pipeline(enc, p);
    wgpu_set_vertex_buffer(enc, 0, exact, 0);
    wgpu_set_index_buffer(enc, ib2, INDEX_U32, 0, sizeof bad);
    wgpu_draw_indexed(enc, 9, 1, 0, 0, 0);
    wgpu_draw_indexed(enc, 3, 1, 9, 0x7FFFFFFF, 0);              /* all three become the last vertex: no area */
    wgpu_draw_indexed(enc, 3, 1, 9, -1000, 0);
    wgpu_set_index_buffer(enc, ib2, INDEX_U16, 128, sizeof bad16);
    wgpu_draw_indexed(enc, 6, 1, 0, 0, 0);
    wgpu_end_pass(enc);
    copy_out(enc, target, 0);
    finish(enc);
}

static void copies(void) {
    static uint32_t grad[N * 8];
    uint32_t a = picture(RGBA8), t = keep(wgpu_texture_create(dev, N, N, RGBA8, TEX_COPY_SRC | TEX_COPY_DST)), buf = keep(wgpu_create_buffer(dev, sizeof grad, COPY_SRC | COPY_DST));
    for (uint32_t i = 0; i < N * 8; i++) grad[i] = 0xFF000000u | i * 0x010203u;
    wgpu_write_buffer(buf, 0, grad, sizeof grad);
    uint32_t enc = wgpu_create_encoder(dev);
    wgpu_copy_buffer_to_texture(enc, buf, 256, 256, t, 10, 20, 30, 5);
    wgpu_copy_texture_to_texture(enc, a, 2, 1, t, 50, 40, 6, 7);
    copy_out(enc, t, 0);                                         /* the rest must be zero */
    finish(enc);
}

/* One clear colour in every colour format, raw bytes; then reading and sampling what was rendered. */
static void formats(void) {
    static const uint32_t f[7] = {RGBA16F, R8, RG8, RGB10A2, RGBA8_SRGB, BGRA8, R32F};
    uint32_t enc = wgpu_create_encoder(dev);
    for (uint32_t i = 0; i < 7; i++) {
        uint32_t t = keep(wgpu_texture_create(dev, 4, 4, f[i], TEX_RENDER | TEX_COPY_SRC));
        wgpu_begin_render(enc, t, 0, 0.4f, 0.2f, 0.75f, 1);
        wgpu_end_pass(enc);
        wgpu_copy_texture_to_buffer(enc, t, readback, i * 1024, 256);
    }
    finish(enc);
}

static void varyings(void) {
    uint32_t z = keep(wgpu_texture_create(dev, N, N, DEPTH32F, TEX_RENDER | TEX_COPY_SRC));
    WgpuPipelineDesc d = plain(RGBA8);
    uint32_t p = pipe_of(NAME("fs_varying"), &d);
    d.depth_format = DEPTH32F; d.depth_compare = CMP_LESS; d.depth_write = 1;
    uint32_t pd = pipe_of(NAME("fs_depth"), &d);
    d.cull = CULL_BACK;
    uint32_t culled = pipe_of(NAME("fs_depth"), &d), t1 = keep(wgpu_texture_create(dev, N, N, RGBA8, TEX_RENDER | TEX_COPY_SRC));
    flat(0, 0, 64, 64, 0, 0);
    flat(0, 0, 64, 32, 0.9f, 0x00FF00FF);
    flat(64, 32, 0, 64, 0.9f, 0x00FF00FF);                       /* wound the other way, u runs right to left */
    flat(64, 48, 0, 64, 0.9f, 0x00FF00FF);                       /* culled */
    upload();
    uint32_t enc = wgpu_create_encoder(dev);
    begin(enc, target, 0, 0, 0, 0, 0, 1);
    wgpu_set_pipeline(enc, p);
    wgpu_draw_indexed(enc, 6, 1, 0, 0, 0);
    wgpu_end_pass(enc);
    begin(enc, t1, z, 0.5f, 0, 0, 0, 1);
    wgpu_set_pipeline(enc, pd);
    draw_rect(enc, 1);
    draw_rect(enc, 2);
    wgpu_set_pipeline(enc, culled);
    draw_rect(enc, 3);
    wgpu_end_pass(enc);
    copy_out(enc, target, 0);
    copy_out(enc, t1, 1);
    copy_out(enc, z, 2);
    finish(enc);
}

static void textures(uint32_t naga) {
    static const uint32_t args[4] = {1, 1, 1, 0};
    static uint8_t grid[64];
    static uint32_t ids[16];
    for (uint32_t i = 0; i < 16; i++) {
        uint32_t x = i % 4, y = i / 4;
        grid[i * 4] = (uint8_t)(x * 10); grid[i * 4 + 1] = (uint8_t)(y * 10); grid[i * 4 + 2] = (uint8_t)(x + 4 * y); grid[i * 4 + 3] = 255;
        ids[i] = x + 100 * y;
    }
    uint32_t sh = keep(naga ? wgpu_create_shader(dev, src_tex_naga, sizeof src_tex_naga) : wgpu_create_shader(dev, src_tex, sizeof src_tex));
    uint32_t p = keep(wgpu_create_compute_pipeline(sh, NAME("textures"))), arg = keep(wgpu_create_buffer(dev, 16, INDIRECT | COPY_DST));
    uint32_t g = keep(wgpu_texture_create(dev, 4, 4, RGBA8, TEX_COPY_DST | TEX_BINDING)), id = keep(wgpu_texture_create(dev, 4, 4, R32U, TEX_COPY_DST | TEX_BINDING));
    uint32_t z = keep(wgpu_texture_create(dev, 4, 4, DEPTH32F, TEX_RENDER | TEX_BINDING)), paint = keep(wgpu_texture_create(dev, 4, 4, RGBA8, TEX_STORAGE | TEX_COPY_SRC));
    uint32_t cnt = keep(wgpu_texture_create(dev, 4, 4, R32U, TEX_STORAGE)), res = keep(wgpu_create_buffer(dev, 256, STORAGE | COPY_SRC));
    wgpu_texture_write(g, 0, 0, 4, 4, grid, sizeof grid, 16);
    wgpu_texture_write(id, 0, 0, 4, 4, ids, sizeof ids, 16);
    wgpu_write_buffer(arg, 0, args, sizeof args);
    uint32_t bg = group(9, (uint32_t[]){0, g, 1, keep(wgpu_sampler_create(dev, SAMP_NEAREST)), 2, keep(wgpu_sampler_create(dev, SAMP_LINEAR | SAMP_REPEAT)), 3, z,
                                        4, keep(wgpu_sampler_create(dev, SAMP_COMPARE(CMP_LESS))), 5, id, 6, paint, 7, res, 8, cnt});
    /* the depth texture is drawn: 0.25 on the left, 0.75 on the right */
    WgpuPipelineDesc d = {.depth_format = DEPTH32F, .depth_compare = CMP_ALWAYS, .depth_write = 1};
    uint32_t dp = pipe_of(NAME("fs_white"), &d);
    flat(0, 0, 32, 64, 0.25f, 0);
    flat(32, 0, 64, 64, 0.75f, 0);
    upload();
    WgpuPassDesc r = {.depth = z, .depth_clear = 1};
    uint32_t enc = wgpu_create_encoder(dev);
    wgpu_begin_render_pass(enc, &r);
    wgpu_set_pipeline(enc, dp);
    wgpu_set_vertex_buffer(enc, 0, vb, 0);
    wgpu_set_vertex_buffer(enc, 1, inst, 0);
    wgpu_set_index_buffer(enc, ib, INDEX_U16, 0, 0);
    wgpu_draw_indexed(enc, 12, 1, 0, 0, 0);
    wgpu_end_pass(enc);
    wgpu_begin_compute(enc);
    wgpu_set_pipeline(enc, p);
    wgpu_set_bind_group(enc, 0, bg);
    wgpu_dispatch_indirect(enc, arg, 0);
    wgpu_end_pass(enc);
    wgpu_copy_texture_to_buffer(enc, paint, readback, 1024, 256);
    wgpu_submit(enc);
    wgpu_read_buffer(readback, 0, image, sizeof image);
    wgpu_read_buffer(res, 0, image, 256);
}

/* Draw case `k` with the hand-written (0) or Naga's (1) version of the shaders. Returns the first
 * error; the picture is in gfx_image. Nothing stays behind in the resource table. */
EXPORT(gfx_case) uint32_t gfx_case(uint32_t k, uint32_t naga) {
    dev = wgpu_device();
    nmade = nrects = 0;
    for (uint32_t i = 0; i < sizeof image; i++) image[i] = 0xEE;
    shader = keep(naga ? wgpu_create_shader(dev, src_gfx_naga, sizeof src_gfx_naga) : wgpu_create_shader(dev, src_gfx, sizeof src_gfx));
    vb = keep(wgpu_create_buffer(dev, sizeof verts, VERTEX | COPY_DST));
    ib = keep(wgpu_create_buffer(dev, sizeof idx, INDEX | COPY_DST));
    inst = keep(wgpu_create_buffer(dev, sizeof shifts, VERTEX | COPY_DST));
    wgpu_write_buffer(inst, 0, shifts, sizeof shifts);
    target = keep(wgpu_texture_create(dev, N, N, RGBA8, TEX_RENDER | TEX_COPY_SRC));
    readback = keep(wgpu_create_buffer(dev, sizeof image, COPY_DST | COPY_SRC));
    switch (k) {
    case TEXTURED: textured(0); break;
    case FILTERED: textured(1); break;
    case BLENDING: blending(); break;
    case DEPTH: depth(naga ? DEPTH32F : DEPTH24PLUS); break;
    case INDEXED: indexed(); break;
    case SCISSOR: scissor(0); break;
    case TARGETS: targets(); break;
    case STENCIL: stencil(); break;
    case HOSTILE: hostile(); break;
    case INDIRECT_ARGS: scissor(1); break;
    case COPIES: copies(); break;
    case FORMATS: formats(); break;
    case VARYINGS: varyings(); break;
    case TEXTURES: textures(naga); break;
    default: return 999;
    }
    for (uint32_t i = 0; i < nmade; i++) wgpu_destroy(made[i]);
    return wgpu_last_error();
}

/* ---- Attacks on the drawing interface. Each must be refused; returns the error. ---- */

/* An encoder inside a pass that could draw rectangle 0 with fs_textured. */
static uint32_t armed(uint32_t pipe, uint32_t bg) {
    uint32_t enc = wgpu_create_encoder(dev);
    begin(enc, target, 0, 0, 0, 0, 0, 1);
    if (pipe) wgpu_set_pipeline(enc, pipe);
    if (bg) wgpu_set_bind_group(enc, 0, bg);
    return enc;
}
static uint32_t tex_of(uint32_t w, uint32_t h, uint32_t format, uint32_t usage) { return wgpu_texture_create(dev, w, h, format, usage); }

EXPORT(gfx_attack) uint32_t gfx_attack(uint32_t k) {
    static uint8_t px[4096];
    static const uint32_t inside[4] = {3, 1, 0, 0};
    dev = wgpu_device();
    nmade = nrects = 0;
    shader = wgpu_create_shader(dev, src_gfx, sizeof src_gfx);
    vb = wgpu_create_buffer(dev, sizeof verts, VERTEX | COPY_DST);
    ib = wgpu_create_buffer(dev, 12, INDEX | COPY_DST);
    inst = wgpu_create_buffer(dev, sizeof shifts, VERTEX | COPY_DST);
    target = tex_of(N, N, RGBA8, TEX_RENDER | TEX_COPY_SRC | TEX_BINDING);
    readback = wgpu_create_buffer(dev, sizeof image, COPY_DST | COPY_SRC);
    WgpuPipelineDesc d = plain(RGBA8);
    WgpuPassDesc r = {.colors = 1, .color = {{.texture = target}}};
    uint32_t tint = pipe_of(NAME("fs_tint"), &d), drawn = pipe_of(NAME("fs_textured"), &d);
    uint32_t t = tex_of(8, 8, RGBA8, TEX_COPY_DST | TEX_BINDING), s = wgpu_sampler_create(dev, SAMP_LINEAR);
    uint32_t ids = tex_of(8, 8, R32U, TEX_COPY_DST | TEX_BINDING), z = tex_of(N, N, DEPTH32F, TEX_RENDER), small = tex_of(32, 32, RGBA8, TEX_RENDER);
    uint32_t arg = wgpu_create_buffer(dev, 16, INDIRECT | COPY_DST), g = group(2, (uint32_t[]){0, t, 1, s}), enc = wgpu_create_encoder(dev);
    flat(0, 0, 64, 64, 0, 0xFFFFFFFF);
    wgpu_write_buffer(vb, 0, verts, 4 * sizeof(Vertex));
    wgpu_write_buffer(ib, 0, idx, 12);
    wgpu_write_buffer(arg, 0, inside, sizeof inside);
    if (wgpu_last_error()) return 999;
    switch (k) {
    case 0: wgpu_texture_write(t, 5, 0, 4, 1, px, 16, 16); break;                          /* past the right edge */
    case 1: wgpu_texture_write(t, 0xFFFFFFFC, 0, 8, 1, px, 32, 32); break;                 /* x + w wraps */
    case 2: wgpu_texture_write(t, 0, 0, 8, 8, px, 252, 32); break;                         /* rows past the source */
    case 3: wgpu_texture_write(t, 0, 0, 8, 2, px, 4096, 16); break;                        /* rows overlap */
    case 4: wgpu_texture_write(t, 0, 0, 8, 2, px, 4096, 0xFFFFFFE0); break;                /* pitch times height wraps */
    case 5: wgpu_texture_write(target, 0, 0, 1, 1, px, 4, 4); break;                       /* no COPY_DST */
    case 6: wgpu_texture_write(vb, 0, 0, 1, 1, px, 4, 4); break;                           /* type confusion */
    case 7: wgpu_destroy(t); wgpu_texture_write(t, 0, 0, 1, 1, px, 4, 4); break;           /* use after free */
    case 8: tex_of(8, 8, 14, TEX_BINDING); break;                                          /* unknown format */
    case 9: tex_of(8, 8, RGBA8, 32); break;                                                /* unknown usage */
    case 10: tex_of(8, 8, RGBA8_SRGB, TEX_STORAGE); break;                                 /* sRGB cannot be stored */
    case 11: tex_of(8, 8, DEPTH32F, TEX_COPY_DST); break;                                  /* depth comes from rendering only */
    case 12: wgpu_sampler_create(dev, 3 << 2); break;                                      /* address mode 3 */
    case 13: wgpu_sampler_create(dev, 0xFFFFFFFF); break;
    case 14: wgpu_draw_indexed(armed(tint, 0), 7, 1, 0, 0, 0); break;                      /* one index too many */
    case 15: wgpu_draw_indexed(armed(tint, 0), 1, 1, 0xFFFFFFFF, 0, 0); break;
    case 16: wgpu_draw_indexed(armed(tint, 0), 6, 5, 0, 0, 0); break;                      /* fifth instance does not exist */
    case 17: enc = armed(tint, 0); wgpu_set_index_buffer(enc, ib, INDEX_U16, 8, 8); break; /* range past the buffer */
    case 18: enc = armed(tint, 0); wgpu_set_index_buffer(enc, vb, INDEX_U16, 0, 0); break; /* not an index buffer */
    case 19: enc = armed(tint, 0); wgpu_destroy(ib); wgpu_draw_indexed(enc, 6, 1, 0, 0, 0); break;
    case 20: wgpu_draw_indexed(armed(drawn, 0), 6, 1, 0, 0, 0); break;                     /* nothing bound */
    case 21: wgpu_draw_indexed(armed(drawn, group(2, (uint32_t[]){0, s, 1, t})), 6, 1, 0, 0, 0); break;      /* swapped */
    case 22: wgpu_draw_indexed(armed(drawn, group(2, (uint32_t[]){0, ids, 1, s})), 6, 1, 0, 0, 0); break;    /* integers sampled as floats */
    case 23: wgpu_draw_indexed(armed(drawn, group(2, (uint32_t[]){0, t, 1, wgpu_sampler_create(dev, SAMP_COMPARE(CMP_LESS))})), 6, 1, 0, 0, 0); break;
    case 24: wgpu_draw_indexed(armed(drawn, group(2, (uint32_t[]){0, target, 1, s})), 6, 1, 0, 0, 0); break; /* reads its own target */
    case 25: enc = armed(drawn, g); wgpu_destroy(t); wgpu_draw_indexed(enc, 6, 1, 0, 0, 0); break;           /* texture freed while bound */
    case 26: wgpu_draw_indirect(armed(tint, 0), arg, 4); break;                            /* arguments past the buffer */
    case 27: wgpu_draw_indirect(armed(tint, 0), vb, 0); break;                             /* not an indirect buffer */
    case 28: wgpu_draw_indirect(armed(tint, 0), arg, 0xFFFFFFFFFFFFFFF0ull); break;
    case 29: r.depth = small; wgpu_begin_render_pass(enc, &r); break;                      /* colour texture as depth */
    case 30: r.depth = z; r.colors = 2; r.color[1].texture = target; wgpu_begin_render_pass(enc, &r); break; /* one texture twice */
    case 31: r.colors = 2; r.color[1].texture = small; wgpu_begin_render_pass(enc, &r); break;               /* sizes differ */
    case 32: r.colors = 9; wgpu_begin_render_pass(enc, &r); break;
    case 33: r.colors = 0xFFFFFFFF; wgpu_begin_render_pass(enc, &r); break;
    case 34: r.depth = z; r.depth_clear = 2; wgpu_begin_render_pass(enc, &r); break;
    case 35: r.depth = z; wgpu_begin_render_pass(enc, &r); wgpu_set_pipeline(enc, tint); break;              /* pipeline without depth */
    case 36: d.targets = 9; pipe_of(NAME("fs_tint"), &d); break;
    case 37: d.target[0].blend = BLEND(13, 0, 0, 0, 0, 0); pipe_of(NAME("fs_tint"), &d); break;              /* no such factor */
    case 38: d.target[0].format = R32U; pipe_of(NAME("fs_tint"), &d); break;                                 /* floats into integers */
    case 39: d.target[0].format = R32F; d.target[0].blend = BLEND_ADDITIVE; pipe_of(NAME("fs_tint"), &d); break;
    case 40: d.depth_format = DEPTH32F; d.depth_compare = 9; pipe_of(NAME("fs_tint"), &d); break;
    case 41: d.depth_format = DEPTH32F; d.depth_compare = 8; d.stencil_front = d.stencil_back = STENCIL(1, 0, 0, 0); pipe_of(NAME("fs_tint"), &d); break;
    case 42: wgpu_set_viewport(armed(tint, 0), 0, 0, __builtin_nanf(""), 8, 0, 1); break;
    case 43: wgpu_set_viewport(armed(tint, 0), 0, 0, 8, 8, 0, 2); break;
    case 44: wgpu_copy_buffer_to_texture(enc, readback, 0, 256, t, 4, 4, 5, 1); break;     /* past the texture */
    case 45: wgpu_copy_buffer_to_texture(enc, readback, sizeof image - 4, 256, t, 0, 0, 2, 1); break;        /* past the buffer */
    case 46: wgpu_copy_buffer_to_texture(enc, readback, 0, 100, t, 0, 0, 2, 2); break;     /* pitch not a multiple of 256 */
    case 47: wgpu_copy_texture_to_texture(enc, target, 60, 0, t, 0, 0, 8, 8); break;       /* past the source */
    case 48: wgpu_copy_texture_to_texture(enc, target, 0, 0, ids, 0, 0, 8, 8); break;      /* other format */
    case 49: wgpu_copy_texture_to_buffer(enc, z, readback, 0, 256); break;                 /* no COPY_SRC */
    case 50: wgpu_set_scissor_rect(enc, 0, 0, 1, 1); break;                                /* outside a pass */
    case 51: group(2, (uint32_t[]){0, t, 0, s}); break;                                    /* one binding twice */
    case 52: group(1, (uint32_t[]){0, z}); break;                                          /* texture without BINDING usage */
    case 53: enc = armed(tint, 0); wgpu_destroy(target); wgpu_draw_indexed(enc, 6, 1, 0, 0, 0); wgpu_end_pass(enc); wgpu_submit(enc); break;
    case 54: wgpu_begin_render_pass(enc, (void *)~(uintptr_t)255); break;                  /* descriptor outside memory */
    default: return 997;
    }
    return wgpu_last_error();
}
EXPORT(gfx_attacks) uint32_t gfx_attacks(void) { return 55; }

EXPORT(gfx_error_pos) uint32_t gfx_error_pos(void) { return wgpu_shader_error_pos(); }

#ifndef __wasm__
#include <stdio.h>
/* Memory shared with the host: uploads and reads by offset, and a buffer that aliases it.
 * 1 right, 0 wrong, -1 there is none on this transport. */
static int shared_memory(void) {
    enum { PAGE = 16384 };
    uint8_t *m = wgpu_shared_alloc(3 * PAGE);
    if (!m) return -1;
    uint32_t d = wgpu_device();
    uint32_t t = wgpu_texture_create(d, N, N, RGBA8, TEX_COPY_DST | TEX_COPY_SRC), own = wgpu_create_buffer(d, IMAGE, COPY_DST | COPY_SRC);
    uint32_t alias = wgpu_map_guest_buffer(d, m + 2 * PAGE, PAGE, COPY_DST | COPY_SRC), enc = wgpu_create_encoder(d);
    for (uint32_t i = 0; i < IMAGE; i++) { m[i] = (uint8_t)(i * 7 + i / 251); m[i + PAGE] = m[i + 2 * PAGE] = 0; }
    wgpu_texture_write(t, 0, 0, N, N, m, IMAGE, 256);
    wgpu_copy_texture_to_buffer(enc, t, alias, 0, 256);          /* lands in our memory without a transfer */
    wgpu_copy_texture_to_buffer(enc, t, own, 0, 256);
    wgpu_submit(enc);
    wgpu_wait();
    wgpu_read_buffer(own, 0, m + PAGE, IMAGE);
    int ok = !wgpu_last_error();
    for (uint32_t i = 0; i < IMAGE; i++) ok &= m[i] == (uint8_t)(i * 7 + i / 251) && m[i + PAGE] == m[i] && m[i + 2 * PAGE] == m[i];
    wgpu_destroy(t); wgpu_destroy(own); wgpu_destroy(alias);
    return ok;
}

/* Results: for each case and shader version, the error and the picture. */
int main(int argc, char **argv) {
    if (argc != 3 || wgpu_connect(argv[1])) { fprintf(stderr, "usage: gfx_test (ring:FILE | unix:PATH) RESULTS\n"); return 2; }
    printf("gfx_test: connected to %s\n", wgpu_host_device());
    FILE *f = fopen(argv[2], "wb");
    if (!f) return 3;
    for (uint32_t k = 0; k < CASES; k++)
        for (uint32_t naga = 0; naga < 2; naga++) {
            uint32_t err = gfx_case(k, naga);
            fwrite(&err, 4, 1, f);
            fwrite(image, 1, sizeof image, f);
        }
    static const char *const word[] = {"none", "wrong", "right"};
    printf("gfx_test: shared memory %s\n", word[shared_memory() + 1]);
    int lost = wgpu_connection_lost();
    wgpu_disconnect();
    return fclose(f) || lost;
}
#endif
