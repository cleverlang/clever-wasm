struct Vertex {
    @location(0) pos: vec3<f32>,
    @location(1) uv: vec2<f32>,
    @location(2) tint: vec4<f32>,
    @location(3) shift: vec2<f32>,
}

struct Varying {
    @builtin(position) pos: vec4<f32>,
    @location(0) uv: vec2<f32>,
    @location(1) tint: vec4<f32>,
    @location(2) @interpolate(flat) instance: u32,
    @location(3) @interpolate(linear) screen: vec2<f32>,
}

struct Targets {
    @location(0) colour: vec4<f32>,
    @location(1) swapped: vec4<f32>,
    @location(2) number: u32,
}

struct DepthOut {
    @builtin(frag_depth) depth: f32,
    @location(0) colour: vec4<f32>,
}

@group(0) @binding(0)
var image: texture_2d<f32>;
@group(0) @binding(1)
var samp: sampler;

@vertex
fn vs(v: Vertex, @builtin(instance_index) instance: u32) -> Varying {
    var o: Varying;

    o.pos = vec4<f32>((v.pos.xy + v.shift), v.pos.z, 1f);
    o.uv = v.uv;
    o.tint = v.tint;
    o.instance = instance;
    o.screen = v.uv;
    let _e19 = o;
    return _e19;
}

@fragment
fn fs_tint(v_1: Varying) -> @location(0) vec4<f32> {
    return v_1.tint;
}

@fragment
fn fs_textured(v_2: Varying) -> @location(0) vec4<f32> {
    let _e4 = textureSample(image, samp, v_2.uv);
    return (_e4 * v_2.tint);
}

@fragment
fn fs_load(v_3: Varying) -> @location(0) vec4<f32> {
    let size = textureDimensions(image);
    let _e9 = textureLoad(image, vec2<i32>((v_3.uv * vec2<f32>(size))), 0i);
    return _e9;
}

@fragment
fn fs_targets(v_4: Varying) -> Targets {
    let p = vec2<u32>(v_4.pos.xy);
    return Targets(v_4.tint, v_4.tint.wzyx, (((p.y << 16u) | (p.x << 4u)) | v_4.instance));
}

@fragment
fn fs_ring(v_5: Varying) -> @location(0) vec4<f32> {
    var local: bool;

    let r = distance(v_5.uv, vec2(0.5f));
    if !((r > 0.5f)) {
        local = (r < 0.25f);
    } else {
        local = true;
    }
    let _e13 = local;
    if _e13 {
        discard;
    }
    return vec4<f32>(v_5.tint.xyz, 1f);
}

@fragment
fn fs_depth(v_6: Varying, @builtin(front_facing) front: bool) -> DepthOut {
    return DepthOut(v_6.uv.x, select(vec4<f32>(1f, 0f, 1f, 1f), v_6.tint, front));
}

@fragment
fn fs_varying(v_7: Varying) -> @location(0) vec4<f32> {
    let half_sum = (f16(v_7.uv.x) + f16(v_7.screen.y));
    return vec4<f32>(v_7.uv.x, v_7.screen.y, (f32(half_sum) * 0.5f), (f32(v_7.instance) / 255f));
}

@vertex
fn vs_corner(@builtin(vertex_index) i: u32) -> @builtin(position) vec4<f32> {
    return vec4<f32>(array<vec2<f32>, 3>(vec2<f32>(-1f, -1f), vec2<f32>(3f, -1f), vec2<f32>(-1f, 3f))[(i % 3u)], 0.5f, 1f);
}

@fragment
fn fs_white() -> @location(0) vec4<f32> {
    return vec4(1f);
}
