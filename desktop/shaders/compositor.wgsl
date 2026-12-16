// Shaders of the Omarchy-style compositor, desktop/guest/compositor.c. Every picture is composed in
// premultiplied alpha; positions and sizes are pixels of the output.

struct Frame {
    size: vec2f,
    time: f32,
    solid: f32,                 // 1: glass shows its tint only (the tests compute that picture)
}

struct Quad {
    rect: vec4f,                // x, y, width, height
    tint: vec4f,                // glass colour, its alpha is how much of the blur it hides
    edge_a: vec4f,              // border gradient
    edge_b: vec4f,
    radius: f32,
    border: f32,
    reach: f32,                 // shadow: how far it spreads; 0 for windows
    opacity: f32,
    inner: vec2f,               // offset of the surface in the window
    angle: vec2f,               // direction of the border gradient
}

@group(0) @binding(0) var<uniform> frame: Frame;
@group(0) @binding(1) var<storage, read> quads: array<Quad>;
@group(1) @binding(0) var source: texture_2d<f32>;
@group(1) @binding(1) var smooth_clamp: sampler;
@group(1) @binding(2) var behind: texture_2d<f32>;      // blurred backdrop
@group(1) @binding(3) var faces: texture_2d<f32>;       // face numbers of the 3D window

// ---- Full-screen passes ----

struct Screen {
    @builtin(position) pos: vec4f,
    @location(0) uv: vec2f,
}

@vertex
fn vs_screen(@builtin(vertex_index) i: u32) -> Screen {
    let uv = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
    return Screen(vec4f(uv * vec2f(2, -2) + vec2f(-1, 1), 0, 1), uv);
}

@fragment
fn fs_copy(@builtin(position) pos: vec4f) -> @location(0) vec4f {
    return textureLoad(source, vec2i(pos.xy), 0);
}

// Dual Kawase blur, as in Hyprland: five taps down, eight taps up.
@fragment
fn fs_down(in: Screen) -> @location(0) vec4f {
    let h = 0.5 / vec2f(textureDimensions(source)) * 2.0;
    var c = textureSampleLevel(source, smooth_clamp, in.uv, 0) * 4;
    for (var i = 0u; i < 4u; i++) {
        let s = vec2f(select(-1.0, 1.0, (i & 1u) != 0u), select(-1.0, 1.0, (i & 2u) != 0u));
        c += textureSampleLevel(source, smooth_clamp, in.uv + s * h, 0);
    }
    return c / 8;
}

@fragment
fn fs_up(in: Screen) -> @location(0) vec4f {
    let h = 0.5 / vec2f(textureDimensions(source));
    const ring = array(vec2f(-2, 0), vec2f(-1, 1), vec2f(0, 2), vec2f(1, 1), vec2f(2, 0), vec2f(1, -1), vec2f(0, -2), vec2f(-1, -1));
    var c = vec4f(0);
    for (var i = 0; i < 8; i++) {
        c += textureSampleLevel(source, smooth_clamp, in.uv + ring[i] * h, 0) * f32(1 + (i & 1));
    }
    return c / 12;
}

// ---- Windows ----

struct Window {
    @builtin(position) pos: vec4f,
    @location(0) @interpolate(flat) quad: u32,
}

@vertex
fn vs_window(@builtin(vertex_index) i: u32, @builtin(instance_index) quad: u32) -> Window {
    let q = quads[quad];
    let corner = vec2f(f32(i & 1u), f32(i >> 1u));
    let p = q.rect.xy - q.reach + corner * (q.rect.zw + 2 * q.reach);
    return Window(vec4f(p / frame.size * vec2f(2, -2) + vec2f(-1, 1), 0, 1), quad);
}

// Signed distance to a rounded rectangle around the origin, negative inside.
fn rounded(p: vec2f, half_size: vec2f, radius: f32) -> f32 {
    let q = abs(p) - half_size + radius;
    return length(max(q, vec2f(0))) + min(max(q.x, q.y), 0) - radius;
}

@fragment
fn fs_shadow(in: Window) -> @location(0) vec4f {
    let q = quads[in.quad];
    let d = rounded(in.pos.xy - q.rect.xy - q.rect.zw / 2, q.rect.zw / 2, q.radius);
    let fall = 1 - clamp(d / q.reach, 0, 1);
    return vec4f(0, 0, 0, q.opacity * fall * fall);
}

// Glass, client surface, border and rounded coverage. `top` is the premultiplied client pixel.
fn finish(q: Quad, pos: vec2f, top: vec4f) -> vec4f {
    let center = pos - q.rect.xy - q.rect.zw / 2;
    let d = rounded(center, q.rect.zw / 2, q.radius);
    let blur = textureSampleLevel(behind, smooth_clamp, pos / frame.size, 0).rgb;
    let glass = mix(blur, q.tint.rgb, max(q.tint.a, frame.solid));
    var c = top.rgb + glass * (1 - top.a);
    let along = clamp(dot(center / q.rect.zw, q.angle) + 0.5, 0, 1);
    c = mix(c, mix(q.edge_a.rgb, q.edge_b.rgb, along), clamp(d + q.border + 0.5, 0, 1) * min(q.border, 1));
    return vec4f(c, 1) * (clamp(0.5 - d, 0, 1) * q.opacity);
}

// A client texel, transparent outside the surface.
fn client(q: Quad, pos: vec2f) -> vec4f {
    let p = vec2i(floor(pos - q.rect.xy - q.inner));
    let inside = all(p >= vec2i(0)) && all(p < vec2i(textureDimensions(source)));
    return select(vec4f(0), textureLoad(source, p, 0), inside);
}

@fragment
fn fs_window(in: Window) -> @location(0) vec4f {
    let q = quads[in.quad];
    return finish(q, in.pos.xy, client(q, in.pos.xy));
}

// The 3D window also draws an outline where the face number changes.
@fragment
fn fs_window_3d(in: Window) -> @location(0) vec4f {
    let q = quads[in.quad];
    let p = vec2i(floor(in.pos.xy - q.rect.xy - q.inner));
    let last = vec2i(textureDimensions(faces)) - 1;
    let here = textureLoad(faces, clamp(p, vec2i(0), last), 0).r;
    let right = textureLoad(faces, clamp(p + vec2i(2, 0), vec2i(0), last), 0).r;
    let below = textureLoad(faces, clamp(p + vec2i(0, 2), vec2i(0), last), 0).r;
    var top = client(q, in.pos.xy);
    if here != right || here != below {
        top = vec4f(0.49, 0.81, 1, 1);
    }
    return finish(q, in.pos.xy, top);
}

// ---- 3D client: indexed cubes, depth test, two targets ----

struct Solid {
    clip: mat4x4f,
    turn: mat4x4f,
    tint: vec4f,
}

@group(0) @binding(2) var<uniform> solids: array<Solid, 2>;

struct Corner {
    @builtin(position) pos: vec4f,
    @location(0) normal: vec3f,
    @location(1) uv: vec2f,
    @location(2) @interpolate(flat) number: u32,
}

@vertex
fn vs_cube(@location(0) pos: vec3f, @location(1) normal: vec3f, @location(2) uv: vec2f, @location(3) face: u32, @builtin(instance_index) i: u32) -> Corner {
    let s = solids[i];
    return Corner(s.clip * vec4f(pos, 1), (s.turn * vec4f(normal, 0)).xyz, uv, i * 6 + face);
}

struct Lit {
    @location(0) colour: vec4f,
    @location(1) number: vec4f,
}

@fragment
fn fs_cube(in: Corner) -> Lit {
    let n = normalize(in.normal);
    let light = 0.35 + 0.65 * max(dot(n, normalize(vec3f(0.4, 0.7, 0.8))), 0);
    let screen = textureSample(source, smooth_clamp, in.uv);              // the terminal's live surface
    let edge = max(abs(in.uv.x - 0.5), abs(in.uv.y - 0.5));
    let base = solids[in.number / 6].tint.rgb;
    var c = base * light * 0.45 * (1 - screen.a) + screen.rgb;
    c = mix(c, base * light * 1.3, smoothstep(0.46, 0.475, edge));
    return Lit(vec4f(c, 1), vec4f(f32(in.number + 1) / 255, 0, 0, 1));
}

// ---- Wallpaper: one compute dispatch into a storage texture ----

@group(0) @binding(3) var paper: texture_storage_2d<rgba8unorm, write>;

fn hash(p: vec2u) -> f32 {
    var h = p.x * 0x9E3779B1u ^ p.y * 0x85EBCA77u;
    h = (h ^ (h >> 15u)) * 0x2C1B3C6Du;
    h ^= h >> 12u;
    return f32(h & 0xFFFFu) / 65535;
}

fn noise(x: f32, seed: u32) -> f32 {
    let i = floor(x);
    let f = x - i;
    let k = u32(i32(i) + 4096);
    return mix(hash(vec2u(k, seed)), hash(vec2u(k + 1u, seed)), f * f * (3 - 2 * f));
}

fn ridge(x: f32, seed: u32) -> f32 {
    return noise(x * 3, seed) * 0.55 + noise(x * 7, seed + 1u) * 0.28 + noise(x * 17, seed + 2u) * 0.12 + noise(x * 41, seed + 3u) * 0.05;
}

@compute @workgroup_size(8, 8)
fn wallpaper(@builtin(global_invocation_id) id: vec3u) {
    let size = textureDimensions(paper);
    if any(id.xy >= size) { return; }
    let uv = (vec2f(id.xy) + 0.5) / vec2f(size);
    let wide = vec2f(uv.x * f32(size.x) / f32(size.y), uv.y);
    // night sky, from #1a1b26 to the magenta and orange of dusk
    var c = mix(vec3f(0.06, 0.065, 0.12), vec3f(0.26, 0.2, 0.42), smoothstep(0.0, 0.55, uv.y));
    c = mix(c, vec3f(0.73, 0.42, 0.55), smoothstep(0.4, 0.78, uv.y) * 0.8);
    c = mix(c, vec3f(1.0, 0.62, 0.39), smoothstep(0.62, 0.86, uv.y) * 0.65);
    let star = hash(id.xy / 2u);
    c += vec3f(0.8, 0.87, 1) * select(0.0, hash(id.yx / 2u + 77u) * 0.9, star > 0.9988) * (1 - smoothstep(0.2, 0.6, uv.y));
    let sun = distance(wide, vec2f(f32(size.x) / f32(size.y) * 0.64, 0.6));
    c = mix(c, vec3f(1.0, 0.83, 0.62), 1 - smoothstep(0.118, 0.121, sun));
    c += vec3f(0.9, 0.4, 0.35) * exp(-sun * 5) * 0.35;
    // five ranges of mountains, the near ones darker
    for (var k = 0u; k < 5u; k++) {
        let f = f32(k) / 4;
        let top = 0.55 + f * 0.3 - ridge(wide.x * (0.6 + f) + f32(k) * 3.7, k * 8u + 1u) * (0.28 - 0.1 * f);
        let near = mix(vec3f(0.47, 0.32, 0.5), vec3f(0.06, 0.065, 0.11), pow(f, 0.7));
        let haze = mix(near, vec3f(0.85, 0.5, 0.5), clamp((uv.y - top) * 1.6, 0, 1) * (1 - f) * 0.6);
        c = mix(c, haze, clamp((uv.y - top) * f32(size.y) + 0.5, 0, 1));
    }
    textureStore(paper, id.xy, vec4f(clamp(c, vec3f(0), vec3f(1)), 1));
}
