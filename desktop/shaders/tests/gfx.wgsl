// Shaders of desktop/guest/gfx_test.c: textured, blended, depth-tested, indexed and multi-target
// drawing. desktop/test_webgpu_metal.py holds the CPU model of every picture.
enable f16;
requires pointer_composite_access;

struct Vertex {
    @location(0) pos: vec3f,
    @location(1) uv: vec2f,
    @location(2) tint: vec4f,          // unorm8x4 in memory
    @location(3) shift: vec2f,         // float16x2, per instance
}

struct Varying {
    @builtin(position) pos: vec4f,
    @location(0) uv: vec2f,
    @location(1) tint: vec4f,
    @location(2) @interpolate(flat) instance: u32,
    @location(3) @interpolate(linear) screen: vec2f,
}

@group(0) @binding(0) var image: texture_2d<f32>;
@group(0) @binding(1) var samp: sampler;

@vertex
fn vs(v: Vertex, @builtin(instance_index) instance: u32) -> Varying {
    var o: Varying;
    o.pos = vec4f(v.pos.xy + v.shift, v.pos.z, 1);
    o.uv = v.uv;
    o.tint = v.tint;
    o.instance = instance;
    o.screen = v.uv;
    return o;
}

@fragment
fn fs_tint(v: Varying) -> @location(0) vec4f {
    return v.tint;
}

@fragment
fn fs_textured(v: Varying) -> @location(0) vec4f {
    return textureSample(image, samp, v.uv) * v.tint;
}

@fragment
fn fs_load(v: Varying) -> @location(0) vec4f {
    let size = textureDimensions(image);
    return textureLoad(image, vec2i(v.uv * vec2f(size)), 0);
}

struct Targets {
    @location(0) colour: vec4f,
    @location(1) swapped: vec4f,
    @location(2) number: u32,
}

@fragment
fn fs_targets(v: Varying) -> Targets {
    let p = vec2u(v.pos.xy);
    return Targets(v.tint, v.tint.wzyx, (p.y << 16u) | (p.x << 4u) | v.instance);
}

@fragment
fn fs_ring(v: Varying) -> @location(0) vec4f {
    let r = distance(v.uv, vec2f(0.5));
    if r > 0.5 || r < 0.25 {
        discard;
    }
    return vec4f(v.tint.rgb, 1);
}

struct DepthOut {
    @builtin(frag_depth) depth: f32,
    @location(0) colour: vec4f,
}

@fragment
fn fs_depth(v: Varying, @builtin(front_facing) front: bool) -> DepthOut {
    return DepthOut(v.uv.x, select(vec4f(1, 0, 1, 1), v.tint, front));
}

@fragment
fn fs_varying(v: Varying) -> @location(0) vec4f {
    let half_sum = f16(v.uv.x) + f16(v.screen.y);
    return vec4f(v.uv.x, v.screen.y, f32(half_sum) * 0.5, f32(v.instance) / 255);
}

// Nothing is bound and no vertex buffer is used: positions come from the index alone.
@vertex
fn vs_corner(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
    const corners = array(vec2f(-1, -1), vec2f(3, -1), vec2f(-1, 3));
    return vec4f(corners[i % 3], 0.5, 1);
}

@fragment
fn fs_white() -> @location(0) vec4f {
    return vec4f(1);
}
