/* An Omarchy-style desktop drawn by a tiling compositor on WebGPU: wallpaper, Waybar, two tiled
 * windows and a floating 3D window, with rounded corners, glass blur, shadows and gradient borders.
 *
 * Clients draw into shared-memory surfaces, as with wl_shm: cells of text are rasterised on the CPU
 * and only the damaged rectangle is uploaded at commit. The 3D client renders into its own textures,
 * as with linux-dmabuf. Both are composed by desktop/shaders/compositor.wgsl. There is no Wayland
 * socket here; what is real is the rendering a Wayland compositor needs.
 *
 * The same file is a Wasm guest (exports below) and a Linux or macOS program:
 *
 *     compositor ring:/mnt/gpu/ring --frames 600          draw to the host's surface
 *     compositor ring:/mnt/gpu/ring --shots FILE W H      the test pictures of one size
 */
#include "wgpu.h"

static const char wgsl[] = {
#embed "../shaders/compositor.wgsl"
};
static const char listing[] = {          /* what the terminal shows: this file */
#embed "compositor.c"
};

#define MAX_W 3456u
#define MAX_H 2234u
#define SHOT_MAX (1920u * 1200u * 4u)
enum { SHOW_TILES = 1, SHOW_3D = 2, SHOW_BAR = 4, SHOW_ALL = 7, SOLID = 8 };

/* ---- Numbers without libm, so that every build computes the same bits ---- */

static float sine(float x) {
    float k = __builtin_floorf(x * 0.159154943f + 0.5f), y = x - k * 6.28318531f;
    if (y > 1.57079633f) y = 3.14159265f - y;
    if (y < -1.57079633f) y = -3.14159265f - y;
    float q = y * y;
    return y * (1 - q * (0.166666667f - q * (0.00833333333f - q * (0.000198412698f - q * 0.00000275573192f))));
}
static float cosine(float x) { return sine(x + 1.57079633f); }

typedef struct { float m[16]; } Mat;     /* columns */
static Mat mul(const Mat *a, const Mat *b) {
    Mat r;
    for (int c = 0; c < 4; c++)
        for (int i = 0; i < 4; i++) {
            float s = 0;
            for (int k = 0; k < 4; k++) s += a->m[k * 4 + i] * b->m[c * 4 + k];
            r.m[c * 4 + i] = s;
        }
    return r;
}

/* ---- Text surfaces: grids of 12x20 pixel cells with a 5x8 font at double size ---- */

static const uint8_t font[95][5] = {
    {0x00,0x00,0x00,0x00,0x00},{0x00,0x00,0x5F,0x00,0x00},{0x00,0x07,0x00,0x07,0x00},{0x14,0x7F,0x14,0x7F,0x14},{0x24,0x2A,0x7F,0x2A,0x12},
    {0x23,0x13,0x08,0x64,0x62},{0x36,0x49,0x56,0x20,0x50},{0x00,0x08,0x07,0x03,0x00},{0x00,0x1C,0x22,0x41,0x00},{0x00,0x41,0x22,0x1C,0x00},
    {0x2A,0x1C,0x7F,0x1C,0x2A},{0x08,0x08,0x3E,0x08,0x08},{0x00,0x80,0x70,0x30,0x00},{0x08,0x08,0x08,0x08,0x08},{0x00,0x00,0x60,0x60,0x00},
    {0x20,0x10,0x08,0x04,0x02},{0x3E,0x51,0x49,0x45,0x3E},{0x00,0x42,0x7F,0x40,0x00},{0x72,0x49,0x49,0x49,0x46},{0x21,0x41,0x49,0x4D,0x33},
    {0x18,0x14,0x12,0x7F,0x10},{0x27,0x45,0x45,0x45,0x39},{0x3C,0x4A,0x49,0x49,0x31},{0x41,0x21,0x11,0x09,0x07},{0x36,0x49,0x49,0x49,0x36},
    {0x46,0x49,0x49,0x29,0x1E},{0x00,0x00,0x14,0x00,0x00},{0x00,0x80,0x74,0x00,0x00},{0x00,0x08,0x14,0x22,0x41},{0x14,0x14,0x14,0x14,0x14},
    {0x00,0x41,0x22,0x14,0x08},{0x02,0x01,0x59,0x09,0x06},{0x3E,0x41,0x5D,0x59,0x4E},{0x7C,0x12,0x11,0x12,0x7C},{0x7F,0x49,0x49,0x49,0x36},
    {0x3E,0x41,0x41,0x41,0x22},{0x7F,0x41,0x41,0x41,0x3E},{0x7F,0x49,0x49,0x49,0x41},{0x7F,0x09,0x09,0x09,0x01},{0x3E,0x41,0x41,0x51,0x73},
    {0x7F,0x08,0x08,0x08,0x7F},{0x00,0x41,0x7F,0x41,0x00},{0x20,0x40,0x41,0x3F,0x01},{0x7F,0x08,0x14,0x22,0x41},{0x7F,0x40,0x40,0x40,0x40},
    {0x7F,0x02,0x1C,0x02,0x7F},{0x7F,0x04,0x08,0x10,0x7F},{0x3E,0x41,0x41,0x41,0x3E},{0x7F,0x09,0x09,0x09,0x06},{0x3E,0x41,0x51,0x21,0x5E},
    {0x7F,0x09,0x19,0x29,0x46},{0x26,0x49,0x49,0x49,0x32},{0x03,0x01,0x7F,0x01,0x03},{0x3F,0x40,0x40,0x40,0x3F},{0x1F,0x20,0x40,0x20,0x1F},
    {0x3F,0x40,0x38,0x40,0x3F},{0x63,0x14,0x08,0x14,0x63},{0x03,0x04,0x78,0x04,0x03},{0x61,0x59,0x49,0x4D,0x43},{0x00,0x7F,0x41,0x41,0x41},
    {0x02,0x04,0x08,0x10,0x20},{0x00,0x41,0x41,0x41,0x7F},{0x04,0x02,0x01,0x02,0x04},{0x40,0x40,0x40,0x40,0x40},{0x00,0x03,0x07,0x08,0x00},
    {0x20,0x54,0x54,0x78,0x40},{0x7F,0x28,0x44,0x44,0x38},{0x38,0x44,0x44,0x44,0x28},{0x38,0x44,0x44,0x28,0x7F},{0x38,0x54,0x54,0x54,0x18},
    {0x00,0x08,0x7E,0x09,0x02},{0x18,0xA4,0xA4,0x9C,0x78},{0x7F,0x08,0x04,0x04,0x78},{0x00,0x44,0x7D,0x40,0x00},{0x40,0x80,0x80,0x7A,0x00},
    {0x7F,0x10,0x28,0x44,0x00},{0x00,0x41,0x7F,0x40,0x00},{0x7C,0x04,0x78,0x04,0x78},{0x7C,0x08,0x04,0x04,0x78},{0x38,0x44,0x44,0x44,0x38},
    {0xFC,0x18,0x24,0x24,0x18},{0x18,0x24,0x24,0x18,0xFC},{0x7C,0x08,0x04,0x04,0x08},{0x48,0x54,0x54,0x54,0x24},{0x04,0x04,0x3F,0x44,0x24},
    {0x3C,0x40,0x40,0x20,0x7C},{0x1C,0x20,0x40,0x20,0x1C},{0x3C,0x40,0x30,0x40,0x3C},{0x44,0x28,0x10,0x28,0x44},{0x4C,0x90,0x90,0x90,0x7C},
    {0x44,0x64,0x54,0x4C,0x44},{0x00,0x08,0x36,0x41,0x00},{0x00,0x00,0x77,0x00,0x00},{0x00,0x41,0x36,0x08,0x00},{0x02,0x01,0x02,0x04,0x02}};

/* Tokyo Night. Colour 0 is transparent: the glass shows. */
enum { CLEAR, FG, DIM, BLUE, CYAN, GREEN, MAGENTA, ORANGE, RED, YELLOW, DARK };
static const uint32_t palette[] = {0, 0xC0CAF5, 0x565F89, 0x7AA2F7, 0x7DCFFF, 0x9ECE6A, 0xBB9AF7, 0xFF9E64, 0xF7768E, 0xE0AF68, 0x1A1B26};

#define CELL_W 12u
#define CELL_H 20u
#define COLS (MAX_W / CELL_W)
#define ROWS (MAX_H / CELL_H)
#define BLOCK 128u                       /* character BLOCK + k: the lower k eighths filled */
typedef struct { uint8_t ch, fg, bg, drawn; } Cell;
typedef struct {
    uint32_t w, h, cols, rows, tex, *px;
    Cell now[ROWS][COLS], old[ROWS][COLS];
} Surface;

static Surface term, mon, bar;
static _Alignas(16) uint32_t pool[MAX_W * MAX_H];        /* surfaces never cover more than the screen */
static uint32_t pool_used, frames;
static uint64_t uploaded;               /* bytes */

static uint32_t rgba(uint32_t c) {       /* palette entry as R, G, B, A bytes */
    uint32_t v = palette[c];
    return c ? 0xFF000000u | (v & 255) << 16 | (v & 0xFF00) | v >> 16 : 0;
}

static void surface_clear(Surface *s) {
    for (uint32_t y = 0; y < s->rows; y++)
        for (uint32_t x = 0; x < s->cols; x++) s->now[y][x] = (Cell){' ', FG, CLEAR, 1};
}
static void put(Surface *s, uint32_t x, uint32_t y, uint32_t ch, uint32_t fg, uint32_t bg) {
    if (x < s->cols && y < s->rows) s->now[y][x] = (Cell){(uint8_t)ch, (uint8_t)fg, (uint8_t)bg, 1};
}
static uint32_t text(Surface *s, uint32_t x, uint32_t y, const char *t, uint32_t fg) {
    while (*t) put(s, x++, y, (uint8_t)*t++, fg, CLEAR);
    return x;
}
static uint32_t number(Surface *s, uint32_t x, uint32_t y, uint32_t v, uint32_t digits, uint32_t fg) {
    for (uint32_t i = digits; i--; v /= 10) put(s, x + i, y, '0' + v % 10, fg, CLEAR);
    return x + digits;
}

/* Cells drawn before are kept as tiles, as terminals do with glyphs. */
typedef struct { Cell key; uint32_t px[CELL_H][CELL_W]; } Tile;
static void raster(Surface *s, uint32_t cx, uint32_t cy, Cell c) {
    static Tile tiles[1024];
    Tile *t = &tiles[(c.ch + c.fg * 137u + c.bg * 411u) % 1024];
    if (!t->key.drawn || t->key.ch != c.ch || t->key.fg != c.fg || t->key.bg != c.bg) {
        uint32_t fg = rgba(c.fg), bg = rgba(c.bg);
        uint32_t glyph = c.ch > 32 && c.ch < 127, full = c.ch >= BLOCK ? (c.ch - BLOCK) * CELL_H / 8 : 0;
        for (uint32_t y = 0; y < CELL_H; y++) {
            uint32_t row = (y - 2) / 2, solid = y >= CELL_H - full ? fg : bg;
            for (uint32_t x = 0; x < CELL_W; x++) t->px[y][x] = x < CELL_W - 2 ? solid : bg;
            if (glyph && y >= 2 && y < 18)
                for (uint32_t k = 0; k < 5; k++) if (font[c.ch - 32][k] >> row & 1) t->px[y][1 + 2 * k] = t->px[y][2 + 2 * k] = fg;
        }
        t->key = c;
    }
    uint32_t *p = s->px + cy * CELL_H * s->w + cx * CELL_W;
    for (uint32_t y = 0; y < CELL_H; y++, p += s->w) __builtin_memcpy(p, t->px[y], sizeof t->px[y]);
}

/* Draw the changed cells and upload the damage: one rectangle for each row of text. */
static void commit(Surface *s) {
    for (uint32_t y = 0; y < s->rows; y++) {
        uint32_t x0 = s->cols, x1 = 0;
        for (uint32_t x = 0; x < s->cols; x++) {
            Cell a = s->now[y][x], b = s->old[y][x];
            if (a.ch == b.ch && a.fg == b.fg && a.bg == b.bg && b.drawn) continue;
            raster(s, x, y, a);
            s->old[y][x] = a;
            if (x < x0) x0 = x;
            x1 = x + 1;
        }
        if (x1 <= x0) continue;
        uint32_t w = (x1 - x0) * CELL_W;
        wgpu_texture_write(s->tex, x0 * CELL_W, y * CELL_H, w, CELL_H, s->px + y * CELL_H * s->w + x0 * CELL_W, ((CELL_H - 1) * s->w + w) * 4, s->w * 4);
        uploaded += w * CELL_H * 4;
    }
}

/* ---- GPU objects ---- */

typedef struct { float rect[4], tint[4], edge_a[4], edge_b[4], radius, border, reach, opacity, inner[2], angle[2]; } Quad;
typedef struct { Mat clip, turn; float tint[4]; } Solid;
typedef struct { float pos[3], normal[3], uv[2]; uint32_t face; } CubeVertex;
enum { Q_SHADOW_TERM, Q_TERM, Q_SHADOW_MON, Q_MON, Q_SHADOW_3D, Q_3D, Q_BAR, QUADS };

static uint32_t dev, shader, width, height, sampler, cube_w, cube_h;
static uint32_t p_copy, p_down, p_up, p_shadow, p_window, p_3d, p_cube, p_paper;
static uint32_t u_frame, b_quads, u_solids, vb, ib, g_frame;
enum { T_PAPER, T_SCENE, T_HALF, T_QUARTER, T_EIGHTH, T_QUARTER2, T_PAPER_BLUR, T_SCENE_BLUR, T_CUBE, T_FACES, T_DEPTH, SIZED_TEXTURES };
static uint32_t tex[SIZED_TEXTURES], from[SIZED_TEXTURES];           /* `from`: a bind group that reads the texture */
static uint32_t g_paper, g_term, g_mon, g_bar, g_3d, g_cube, paper_done;
static uint32_t shot_tex, shot_buf, shot_w, shot_h;
static uint32_t shot[SHOT_MAX / 4];
static Quad quads[QUADS];

static uint32_t group(uint32_t n, const uint32_t (*e)[2]) {
    uint32_t w[16] = {0};
    for (uint32_t i = 0; i < n; i++) { w[i * 4] = e[i][0]; w[i * 4 + 1] = e[i][1]; }
    return wgpu_create_bind_group(dev, w, n);
}
#define GROUP(...) group(sizeof((uint32_t[][2]){__VA_ARGS__}) / 8, (const uint32_t[][2]){__VA_ARGS__})

static uint32_t pipeline(const char *vs, uint32_t vn, const char *fs, uint32_t fn, uint32_t topology, uint32_t blend) {
    static const uint32_t none = 0;
    WgpuPipelineDesc d = {.targets = 1, .topology = topology, .target = {{BGRA8, 15, blend, 0}}};
    return wgpu_render_pipeline_create(shader, vs, vn, shader, fs, fn, &none, 1, &d);
}

static void cube_mesh(void) {
    static const int8_t axis[6][9] = {       /* normal, right, up; right x up = normal */
        {0, 0, 1, 1, 0, 0, 0, 1, 0}, {0, 0, -1, -1, 0, 0, 0, 1, 0}, {1, 0, 0, 0, 0, -1, 0, 1, 0},
        {-1, 0, 0, 0, 0, 1, 0, 1, 0}, {0, 1, 0, 1, 0, 0, 0, 0, -1}, {0, -1, 0, 1, 0, 0, 0, 0, 1}};
    static CubeVertex v[24];
    static uint16_t index[36];
    for (uint32_t f = 0; f < 6; f++) {
        const int8_t *a = axis[f];
        for (uint32_t i = 0; i < 4; i++) {
            float u = i == 1 || i == 2 ? 1 : -1, w = i >= 2 ? 1 : -1;
            CubeVertex *c = &v[f * 4 + i];
            for (int k = 0; k < 3; k++) { c->normal[k] = a[k]; c->pos[k] = a[k] + u * a[3 + k] + w * a[6 + k]; }
            c->uv[0] = u * 0.5f + 0.5f;
            c->uv[1] = 0.5f - w * 0.5f;
            c->face = f;
        }
        static const uint8_t two[6] = {0, 1, 2, 0, 2, 3};
        for (uint32_t i = 0; i < 6; i++) index[f * 6 + i] = (uint16_t)(f * 4 + two[i]);
    }
    vb = wgpu_create_buffer(dev, sizeof v, VERTEX | COPY_DST);
    ib = wgpu_create_buffer(dev, sizeof index, INDEX | COPY_DST);
    wgpu_write_buffer(vb, 0, v, sizeof v);
    wgpu_write_buffer(ib, 0, index, sizeof index);
}

EXPORT(compositor_init) uint32_t compositor_init(void) {
    static const uint32_t layout[] = {1, sizeof(CubeVertex), 0, 4, 0, FLOAT3, 0, 1, FLOAT3, 12, 2, FLOAT2, 24, 3, UINT1, 32};
    dev = wgpu_device();
    shader = wgpu_create_shader(dev, wgsl, sizeof wgsl);
    p_copy = pipeline(NAME("vs_screen"), NAME("fs_copy"), TRIANGLES, 0);
    p_down = pipeline(NAME("vs_screen"), NAME("fs_down"), TRIANGLES, 0);
    p_up = pipeline(NAME("vs_screen"), NAME("fs_up"), TRIANGLES, 0);
    p_shadow = pipeline(NAME("vs_window"), NAME("fs_shadow"), TRIANGLE_STRIP, BLEND_PREMULTIPLIED);
    p_window = pipeline(NAME("vs_window"), NAME("fs_window"), TRIANGLE_STRIP, BLEND_PREMULTIPLIED);
    p_3d = pipeline(NAME("vs_window"), NAME("fs_window_3d"), TRIANGLE_STRIP, BLEND_PREMULTIPLIED);
    WgpuPipelineDesc d = {.targets = 2, .depth_format = DEPTH24PLUS, .depth_write = 1, .depth_compare = CMP_LESS, .target = {{BGRA8, 15, 0, 0}, {R8, 1, 0, 0}}};
    p_cube = wgpu_render_pipeline_create(shader, NAME("vs_cube"), shader, NAME("fs_cube"), layout, sizeof layout / 4, &d);
    p_paper = wgpu_create_compute_pipeline(shader, NAME("wallpaper"));
    sampler = wgpu_sampler_create(dev, SAMP_LINEAR);
    u_frame = wgpu_create_buffer(dev, 256, UNIFORM | COPY_DST);
    b_quads = wgpu_create_buffer(dev, sizeof quads, STORAGE | COPY_DST);
    u_solids = wgpu_create_buffer(dev, 2 * sizeof(Solid), UNIFORM | COPY_DST);
    g_frame = GROUP({0, u_frame}, {1, b_quads}, {2, u_solids});
    cube_mesh();
    return wgpu_last_error();
}

static void surface_make(Surface *s, uint32_t w, uint32_t h) {
    s->cols = w / CELL_W;
    s->rows = h / CELL_H;
    s->w = s->cols * CELL_W;
    s->h = s->rows * CELL_H;
    s->px = pool + pool_used;
    pool_used += s->w * s->h;
    for (uint32_t y = 0; y < s->rows; y++)
        for (uint32_t x = 0; x < s->cols; x++) s->old[y][x].drawn = 0;
    s->tex = wgpu_texture_create(dev, s->w, s->h, RGBA8, TEX_COPY_DST | TEX_BINDING);
}

static void window_at(uint32_t q, float x, float y, float w, float h) {
    Quad *win = &quads[q];
    win->rect[0] = x; win->rect[1] = y; win->rect[2] = w; win->rect[3] = h;
}
static void look(uint32_t q, uint32_t tint, float hide, uint32_t a, uint32_t b, float radius, float border, float opacity) {
    Quad *w = &quads[q];
    for (int i = 0; i < 3; i++) {
        w->tint[i] = (float)(palette[tint] >> (16 - 8 * i) & 255) / 255;
        w->edge_a[i] = (float)(palette[a] >> (16 - 8 * i) & 255) / 255;
        w->edge_b[i] = (float)(palette[b] >> (16 - 8 * i) & 255) / 255;
    }
    w->tint[3] = hide;
    w->radius = radius; w->border = border; w->opacity = opacity; w->reach = 0;
    w->angle[0] = 0.6f; w->angle[1] = 0.8f;
}
static void shadow_of(uint32_t q, uint32_t window) {
    Quad *s = &quads[q], *w = &quads[window];
    for (int i = 0; i < 4; i++) s->rect[i] = w->rect[i];
    s->rect[1] += 6;
    s->radius = w->radius; s->reach = 28; s->opacity = 0.55f;
}

#define BAR_H 34u
#define GAP 14u

/* Lay the screen out and make everything whose size depends on it. Returns 0 or an error. */
static uint32_t resize(uint32_t w, uint32_t h) {
    if (w == width && h == height) return 0;
    if (w < 480 || h < 320 || w > MAX_W || h > MAX_H) return 1000;
    if (width) {
        uint32_t all[] = {g_paper, g_term, g_mon, g_bar, g_3d, g_cube, term.tex, mon.tex, bar.tex};
        for (uint32_t i = 0; i < sizeof all / 4; i++) wgpu_destroy(all[i]);
        for (uint32_t i = 0; i < SIZED_TEXTURES; i++) { wgpu_destroy(tex[i]); if (from[i]) wgpu_destroy(from[i]); }
    }
    width = w; height = h;
    pool_used = paper_done = 0;
    uint32_t top = BAR_H + GAP, tile_h = h - top - GAP, left = (w - 3 * GAP) * 58 / 100, right = w - 3 * GAP - left;
    window_at(Q_TERM, GAP, (float)top, (float)left, (float)tile_h);
    window_at(Q_MON, (float)(2 * GAP + left), (float)top, (float)right, (float)tile_h);
    window_at(Q_BAR, 0, 0, (float)w, BAR_H);
    look(Q_TERM, DARK, 0.66f, CYAN, GREEN, 12, 2, 1);
    look(Q_MON, DARK, 0.5f, DIM, DIM, 12, 2, 1);
    look(Q_3D, DARK, 0.35f, MAGENTA, BLUE, 16, 3, 0.96f);
    look(Q_BAR, DARK, 0.55f, DARK, DARK, 0, 0, 1);
    surface_make(&term, left - 24, tile_h - 20);
    surface_make(&mon, right - 24, tile_h - 20);
    surface_make(&bar, w - 16, BAR_H - 6);
    for (uint32_t q = Q_TERM; q <= Q_MON; q += 2) { quads[q].inner[0] = 12; quads[q].inner[1] = 10; }
    quads[Q_BAR].inner[0] = 8; quads[Q_BAR].inner[1] = 7;
    quads[Q_3D].inner[0] = quads[Q_3D].inner[1] = 3;
    cube_w = w * 36 / 100; cube_h = h * 46 / 100;
    for (uint32_t i = 0; i < SIZED_TEXTURES; i++) {
        static const uint8_t shift[SIZED_TEXTURES] = {0, 0, 1, 2, 3, 2, 1, 1, 0, 0, 0}, format[SIZED_TEXTURES] = {RGBA8, BGRA8, BGRA8, BGRA8, BGRA8, BGRA8, BGRA8, BGRA8, BGRA8, R8, DEPTH24PLUS};
        uint32_t tw = i >= T_CUBE ? cube_w : (w + (1u << shift[i]) - 1) >> shift[i], th = i >= T_CUBE ? cube_h : (h + (1u << shift[i]) - 1) >> shift[i];
        tex[i] = wgpu_texture_create(dev, tw, th, format[i], i == T_PAPER ? TEX_STORAGE | TEX_BINDING : i == T_DEPTH ? TEX_RENDER : TEX_RENDER | TEX_BINDING | TEX_COPY_SRC);
        from[i] = i == T_DEPTH ? 0 : GROUP({0, tex[i]}, {1, sampler});
    }
    g_paper = GROUP({3, tex[T_PAPER]});
    g_term = GROUP({0, term.tex}, {1, sampler}, {2, tex[T_PAPER_BLUR]});
    g_mon = GROUP({0, mon.tex}, {1, sampler}, {2, tex[T_PAPER_BLUR]});
    g_bar = GROUP({0, bar.tex}, {1, sampler}, {2, tex[T_SCENE_BLUR]});
    g_3d = GROUP({0, tex[T_CUBE]}, {1, sampler}, {2, tex[T_SCENE_BLUR]}, {3, tex[T_FACES]});
    g_cube = GROUP({0, term.tex}, {1, sampler});
    return 0;
}

/* ---- The clients ---- */

static uint32_t colour_of(const char *line, uint32_t i, uint32_t n, int *quoted, int *comment) {
    char c = line[i];
    if (*comment) { if (c == '/' && i && line[i - 1] == '*') *comment = 0; return DIM; }
    if (c == '/' && i + 1 < n && line[i + 1] == '*') { *comment = 1; return DIM; }
    if (c == '"') { *quoted = !*quoted; return GREEN; }
    if (*quoted) return GREEN;
    if (c == '#') return MAGENTA;
    if (c >= '0' && c <= '9') return ORANGE;
    if (c == '(' || c == ')' || c == '{' || c == '}' || c == ';' || c == ',') return BLUE;
    if (c == '=' || c == '*' || c == '+' || c == '-' || c == '<' || c == '>' || c == '&') return CYAN;
    return FG;
}

/* One line of C from `p` on row `y` (or nowhere, to follow the comments). Returns the next line. */
static const char *draw_line(const char *p, const char *end, uint32_t y, int *comment) {
    const char *q = p;
    while (q < end && *q != '\n') q++;
    uint32_t len = (uint32_t)(q - p);
    int quoted = 0;
    for (uint32_t i = 0; i < len; i++) {
        uint32_t c = colour_of(p, i, len, &quoted, comment);
        if (y < term.rows) put(&term, 5 + i, y, (uint8_t)p[i], c, CLEAR);
    }
    return q + 1;
}

/* Scrolls through this file, eight lines a second, with a status line like an editor's. */
static void draw_terminal(uint32_t ms) {
    static uint32_t total, top = ~0u;        /* line `top` starts at `at`, inside a comment or not */
    static const char *at;
    static int inside;
    const char *end = listing + sizeof listing;
    if (!total) for (uint32_t i = 0; i < sizeof listing; i++) total += listing[i] == '\n';
    uint32_t lines = term.rows - 2, skip = ms / 125 % total;
    if (skip < top) { top = 0; at = listing; inside = 0; }
    for (; top < skip; top++) at = draw_line(at, end, ~0u, &inside);
    surface_clear(&term);
    const char *p = at;
    int comment = inside;
    for (uint32_t y = 0; y < lines && p < end; y++) {
        number(&term, 0, y, skip + y + 1, 4, DIM);
        p = draw_line(p, end, y, &comment);
    }
    for (uint32_t x = 0; x < term.cols; x++) put(&term, x, term.rows - 2, ' ', DARK, DIM);
    const char *name = " compositor.c ";
    for (uint32_t x = 0; name[x]; x++) put(&term, x, term.rows - 2, (uint8_t)name[x], DARK, BLUE);
    static const char typed[] = ":set background=tokyonight";
    uint32_t shown = ms / 90 % 60;
    if (shown > sizeof typed - 1) shown = sizeof typed - 1;
    for (uint32_t i = 0; i < shown; i++) put(&term, i, term.rows - 1, (uint8_t)typed[i], FG, CLEAR);
    if (ms / 500 % 2 == 0) put(&term, shown, term.rows - 1, ' ', FG, FG);
    commit(&term);
}

/* Bars that change on every frame, and counters. */
static void draw_monitor(float t) {
    surface_clear(&mon);
    text(&mon, 1, 0, "surfaces", BLUE);
    text(&mon, 1, 2, "frame", DIM); number(&mon, 11, 2, frames, 8, FG);
    text(&mon, 1, 3, "uploads", DIM); number(&mon, 11, 3, (uint32_t)(uploaded >> 10), 8, FG); text(&mon, 20, 3, "KiB", DIM);
    text(&mon, 1, 4, "output", DIM); number(&mon, 11, 4, width, 4, FG); text(&mon, 15, 4, "x", DIM); number(&mon, 16, 4, height, 4, FG);
    uint32_t tall = mon.rows / 4;
    for (uint32_t x = 1; x + 1 < mon.cols; x++) {
        float f = (float)x, v = 0.5f + 0.25f * sine(f * 0.31f + t * 2.1f) + 0.2f * sine(f * 0.13f - t * 3.3f);
        uint32_t level = (uint32_t)(v * (float)(tall * 8)), colour = v > 0.75f ? RED : v > 0.5f ? ORANGE : v > 0.3f ? GREEN : CYAN;
        for (uint32_t y = 0; y < tall; y++) {
            uint32_t low = y * 8, k = level <= low ? 0 : level - low > 8 ? 8 : level - low;
            if (k) put(&mon, x, 6 + tall - 1 - y, BLOCK + k, colour, CLEAR);
        }
    }
    for (uint32_t c = FG; c <= YELLOW; c++) { put(&mon, c * 3 - 2, 7 + tall, ' ', FG, c); put(&mon, c * 3 - 1, 7 + tall, ' ', FG, c); }
    commit(&mon);
}

static void draw_bar(uint32_t ms) {
    surface_clear(&bar);
    for (uint32_t i = 0; i < 5; i++) {
        uint32_t on = i == ms / 4000 % 5;
        for (uint32_t k = 0; k < 3; k++) put(&bar, i * 4 + k, 0, k == 1 ? '1' + i : ' ', on ? DARK : FG, on ? BLUE : CLEAR);
    }
    uint32_t s = 9 * 3600 + 41 * 60 + ms / 1000, x = bar.cols / 2 - 4;
    x = number(&bar, x, 0, s / 3600 % 24, 2, FG); put(&bar, x++, 0, ':', DIM, CLEAR);
    x = number(&bar, x, 0, s / 60 % 60, 2, FG); put(&bar, x++, 0, ':', DIM, CLEAR);
    number(&bar, x, 0, s % 60, 2, FG);
    text(&bar, bar.cols - 15, 0, "frame", MAGENTA);
    number(&bar, bar.cols - 9, 0, frames, 8, FG);
    commit(&bar);
}

static Mat spin(float a, float b, float size, float x, float y, float z) {
    float ca = cosine(a), sa = sine(a), cb = cosine(b), sb = sine(b);
    return (Mat){{ca * size, 0, -sa * size, 0, sa * sb * size, cb * size, ca * sb * size, 0, sa * cb * size, -sb * size, ca * cb * size, 0, x, y, z, 1}};
}

static void turn_cubes(float t) {
    static Solid s[2];
    float f = 2.4f, near = 1, far = 12, aspect = (float)cube_w / (float)cube_h;
    Mat view = {{f / aspect, 0, 0, 0, 0, f, 0, 0, 0, 0, far / (near - far), -1, 0, 0, near * far / (near - far) + 6 * far / (far - near), 6}};
    for (int i = 0; i < 2; i++) {
        float a = t * 1.3f;
        s[i].turn = i ? spin(-t * 1.7f, t * 0.8f, 0.5f, 1.3f * cosine(a), 0.5f * sine(t * 0.9f), 1.3f * sine(a)) : spin(t * 0.7f, 0.5f + 0.4f * sine(t * 0.5f), 1, 0, 0, 0);
        s[i].clip = mul(&view, &s[i].turn);
        uint32_t c = palette[i ? ORANGE : BLUE];
        for (int k = 0; k < 3; k++) s[i].tint[k] = (float)(c >> (16 - 8 * k) & 255) / 255;
        s[i].tint[3] = 1;
    }
    wgpu_write_buffer(u_solids, 0, s, sizeof s);
}

/* ---- One frame ---- */

static void pass(uint32_t enc, uint32_t target) {
    WgpuPassDesc d = {.colors = 1, .color = {{.texture = target}}};
    wgpu_begin_render_pass(enc, &d);
    wgpu_set_bind_group(enc, 0, g_frame);
}
static void cover(uint32_t enc, uint32_t pipe, uint32_t grp) {
    wgpu_set_pipeline(enc, pipe);
    wgpu_set_bind_group(enc, 1, grp);
    wgpu_draw(enc, 3, 1, 0, 0);
}
static void quad(uint32_t enc, uint32_t pipe, uint32_t grp, uint32_t q) {
    wgpu_set_pipeline(enc, pipe);
    if (grp) wgpu_set_bind_group(enc, 1, grp);
    wgpu_draw(enc, 4, 1, 0, q);
}
static void blur(uint32_t enc, uint32_t src, uint32_t dst) {
    const uint32_t step[5][3] = {{src, T_HALF, 0}, {T_HALF, T_QUARTER, 0}, {T_QUARTER, T_EIGHTH, 0}, {T_EIGHTH, T_QUARTER2, 1}, {T_QUARTER2, dst, 1}};
    for (int i = 0; i < 5; i++) {
        pass(enc, tex[step[i][1]]);
        cover(enc, step[i][2] ? p_up : p_down, from[step[i][0]]);
        wgpu_end_pass(enc);
    }
}

/* What happens before the output is needed: the clients draw and commit. */
static void clients(uint32_t us) {
    uint32_t ms = us / 1000;
    float t = (float)us * 1e-6f;
    draw_monitor(t);                     /* first: it shows what the frames before this one uploaded */
    draw_terminal(ms);
    draw_bar(ms);
    turn_cubes(t);
}

static void compose(uint32_t enc, uint32_t target, uint32_t us, uint32_t show) {
    float t = (float)us * 1e-6f;
    float fx = __builtin_floorf((float)width * 0.4f + (float)width * 0.05f * sine(t * 0.7f)), fy = __builtin_floorf((float)height * 0.47f + (float)height * 0.02f * sine(t * 1.1f));
    window_at(Q_3D, fx, fy, (float)cube_w + 6, (float)cube_h + 6);
    shadow_of(Q_SHADOW_TERM, Q_TERM);
    shadow_of(Q_SHADOW_MON, Q_MON);
    shadow_of(Q_SHADOW_3D, Q_3D);
    const float frame[4] = {(float)width, (float)height, t, show & SOLID ? 1 : 0};
    wgpu_write_buffer(u_frame, 0, frame, sizeof frame);
    wgpu_write_buffer(b_quads, 0, quads, sizeof quads);

    if (!paper_done) {
        wgpu_begin_compute(enc);
        wgpu_set_pipeline(enc, p_paper);
        wgpu_set_bind_group(enc, 0, g_paper);
        wgpu_dispatch(enc, (width + 7) / 8, (height + 7) / 8, 1);
        wgpu_end_pass(enc);
        blur(enc, T_PAPER, T_PAPER_BLUR);
        paper_done = 1;
    }
    /* the 3D client renders into its own buffers */
    WgpuPassDesc d = {.colors = 2, .depth = tex[T_DEPTH], .depth_clear = 1, .color = {{.texture = tex[T_CUBE]}, {.texture = tex[T_FACES]}}};
    wgpu_begin_render_pass(enc, &d);
    wgpu_set_pipeline(enc, p_cube);
    wgpu_set_bind_group(enc, 0, g_frame);
    wgpu_set_bind_group(enc, 1, g_cube);
    wgpu_set_vertex_buffer(enc, 0, vb, 0);
    wgpu_set_index_buffer(enc, ib, INDEX_U16, 0, 0);
    wgpu_draw_indexed(enc, 36, 2, 0, 0, 0);
    wgpu_end_pass(enc);
    /* wallpaper and tiled windows; their glass shows the wallpaper */
    pass(enc, tex[T_SCENE]);
    cover(enc, p_copy, from[T_PAPER]);
    if (show & SHOW_TILES) {
        quad(enc, p_shadow, 0, Q_SHADOW_TERM);
        quad(enc, p_shadow, 0, Q_SHADOW_MON);
        quad(enc, p_window, g_mon, Q_MON);
        quad(enc, p_window, g_term, Q_TERM);
    }
    wgpu_end_pass(enc);
    /* what floats above them has glass that shows the windows */
    blur(enc, T_SCENE, T_SCENE_BLUR);
    pass(enc, target);
    cover(enc, p_copy, from[T_SCENE]);
    if (show & SHOW_BAR) quad(enc, p_window, g_bar, Q_BAR);
    if (show & SHOW_3D) {
        quad(enc, p_shadow, 0, Q_SHADOW_3D);
        quad(enc, p_3d, g_3d, Q_3D);
    }
    wgpu_end_pass(enc);
    frames++;
}

/* Draw the desktop at `us` microseconds on the host's surface. 0 done, 1 no drawable, else error. */
EXPORT(compositor_frame) uint32_t compositor_frame(uint32_t us) {
    uint32_t size = wgpu_surface_size(), bad = resize(size >> 16, size & 0xFFFF);
    if (bad) return bad;
    clients(us);
    uint32_t target = wgpu_surface_acquire(dev);
    if (!target) { wgpu_last_error(); return 1; }
    uint32_t enc = wgpu_create_encoder(dev);
    compose(enc, target, us, SHOW_ALL);
    wgpu_submit(enc);
    wgpu_present(target);
    return 0;
}
EXPORT(compositor_error) uint32_t compositor_error(void) { return wgpu_last_error(); }

/* Draw into memory instead: BGRA rows of compositor_pitch(w) bytes, then the 3D client's face numbers. */
static uint32_t pitch_of(uint32_t w, uint32_t bpp) { return (w * bpp + 255) & ~255u; }
EXPORT(compositor_shot) uint32_t compositor_shot(uint32_t w, uint32_t h, uint32_t us, uint32_t show, uint32_t faces) {
    uint32_t bad = resize(w, h), bytes = faces ? pitch_of(cube_w, 1) * cube_h : pitch_of(w, 4) * h;
    if (bad || bytes > SHOT_MAX) return bad ? bad : 1001;
    if (!shot_buf) shot_buf = wgpu_create_buffer(dev, SHOT_MAX, COPY_DST | COPY_SRC);
    if (shot_w != w || shot_h != h) {
        if (shot_tex) wgpu_destroy(shot_tex);
        shot_tex = wgpu_texture_create(dev, w, h, BGRA8, TEX_RENDER | TEX_COPY_SRC);
        shot_w = w; shot_h = h;
    }
    frames = 4242;                       /* pictures depend on the arguments only */
    uploaded = 0;
    clients(us);
    uint32_t enc = wgpu_create_encoder(dev);
    compose(enc, shot_tex, us, show);
    if (faces) wgpu_copy_texture_to_buffer(enc, tex[T_FACES], shot_buf, 0, pitch_of(cube_w, 1));
    else wgpu_copy_texture_to_buffer(enc, shot_tex, shot_buf, 0, pitch_of(w, 4));
    wgpu_submit(enc);
    wgpu_read_buffer(shot_buf, 0, shot, bytes);
    return wgpu_last_error();
}
EXPORT(compositor_pixels) uint32_t *compositor_pixels(void) { return shot; }
EXPORT(compositor_quad) float *compositor_quad(uint32_t k) { return quads[k % QUADS].rect; }
EXPORT(compositor_surface) uint32_t *compositor_surface(uint32_t k) { Surface *s = k == 0 ? &term : k == 1 ? &mon : &bar; return &s->w; }
EXPORT(compositor_uploaded) uint32_t compositor_uploaded(void) { return (uint32_t)uploaded; }
EXPORT(compositor_shader_error) uint32_t compositor_shader_error(void) { return wgpu_shader_error_pos(); }

#ifndef __wasm__
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec * 1e-9; }

int main(int argc, char **argv) {
    if (argc < 4 || wgpu_connect(argv[1])) { fprintf(stderr, "usage: compositor (ring:FILE | unix:PATH) (--frames N | --shots FILE W H)\n"); return 2; }
    printf("compositor: drawing on %s\n", wgpu_host_device());
    uint32_t err = compositor_init();
    if (err) { fprintf(stderr, "compositor: error %u at %#x\n", err, wgpu_shader_error_pos()); return 3; }
    if (!strcmp(argv[2], "--shots") && argc == 6) {
        static const uint32_t at[3] = {0, 1234567, 7654321};
        uint32_t w = (uint32_t)atoi(argv[4]), h = (uint32_t)atoi(argv[5]);
        FILE *f = fopen(argv[3], "wb");
        if (!f) return 4;
        for (int i = 0; i < 3 && !err; i++) {
            err = compositor_shot(w, h, at[i], SHOW_ALL, 0);
            fwrite(shot, 1, pitch_of(w, 4) * h, f);
        }
        if (fclose(f)) return 4;
    } else {
        /* the rate is measured after the first 100 frames: opening the window takes a moment */
        enum { WARM = 100 };
        uint32_t n = (uint32_t)atoi(argv[3]), missed = 0, late = 0;
        double start = now(), first = start, last = start, longest = 0;
        for (uint32_t i = 0; i < n + WARM; ) {
            err = compositor_frame((uint32_t)((now() - start) * 1e6));
            if (err > 1 || (err == 1 && ++missed > 10000)) break;
            if (err == 1) continue;
            double t = now(), gap = t - last;
            last = t;
            if (++i == WARM) { wgpu_wait(); first = last = now(); uploaded = 0; }
            if (i > WARM && gap > longest) longest = gap;
            late += i > WARM && gap > 1.5 / 120;
        }
        wgpu_wait();
        double s = now() - first;
        if (err < 2) err = wgpu_last_error();
        printf("compositor: %u frames in %.3f s = %.1f fps, %u intervals over 12.5 ms, longest %.1f ms, %.1f KiB of surfaces uploaded per frame, error %u\n",
               n, s, n / s, late, longest * 1e3, (double)uploaded / 1024 / n, err);
    }
    int lost = wgpu_connection_lost();
    wgpu_disconnect();
    return err ? 5 : lost;
}
#endif
