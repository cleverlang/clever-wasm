// Texture and builtin semantics, read back as numbers (desktop/guest/gfx_test.c, case TEXTURES).
@group(0) @binding(0) var grid: texture_2d<f32>;        // 4x4 rgba8unorm, texel (x, y) = (x * 10, y * 10, x + 4y, 255)
@group(0) @binding(1) var near_clamp: sampler;
@group(0) @binding(2) var linear_repeat: sampler;
@group(0) @binding(3) var shadow: texture_depth_2d;     // 4x4, left half 0.25, right half 0.75
@group(0) @binding(4) var shadow_less: sampler_comparison;
@group(0) @binding(5) var ids: texture_2d<u32>;         // 4x4 r32uint, texel = x + 100 y
@group(0) @binding(6) var painted: texture_storage_2d<rgba8unorm, write>;
@group(0) @binding(7) var<storage, read_write> result: array<u32>;
@group(0) @binding(8) var counter: texture_storage_2d<r32uint, read_write>;

var<workgroup> shared_size: vec2u;
var<workgroup> ticket: atomic<u32>;

fn put(i: u32, v: f32) { result[i] = u32(round(v * 1000)); }
fn texel(t: texture_2d<f32>, p: vec2i) -> f32 { return round(textureLoad(t, p, 0).b * 255); }
fn sampled(t: texture_2d<f32>, s: sampler, p: vec2f) -> vec4f { return textureSampleLevel(t, s, p, 0); }

@compute @workgroup_size(1)
fn textures() {
    result[0] = textureDimensions(grid).x * 10 + textureDimensions(grid, 0).y;
    result[1] = textureNumLevels(grid);
    put(2, texel(grid, vec2i(2, 1)));                   // 6
    put(3, texel(grid, vec2i(-5, 99)));                 // outside: the last texel, 15
    put(4, sampled(grid, near_clamp, vec2f(0.6, 0.1)).r * 255);       // texel (2, 0): 20
    put(5, sampled(grid, near_clamp, vec2f(9, 9)).b * 255);           // 15
    put(6, sampled(grid, linear_repeat, vec2f(0.5, 0.125)).r * 255);  // between 10 and 20
    put(7, sampled(grid, linear_repeat, vec2f(1.125, 0.125)).r * 255); // repeats: texel 0
    put(8, sampled(grid, linear_repeat, vec2f(0, 0.125)).r * 255);    // between 30 and 0
    let g = textureGather(2, grid, near_clamp, vec2f(0.5, 0.5)) * 255; // (1,2) (2,2) (2,1) (1,1)
    put(9, g.x); put(10, g.y); put(11, g.z); put(12, g.w);
    put(13, textureSampleCompareLevel(shadow, shadow_less, vec2f(0.1, 0.5), 0.5));  // 0.5 < 0.25: 0
    put(14, textureSampleCompareLevel(shadow, shadow_less, vec2f(0.9, 0.5), 0.5));  // 0.5 < 0.75: 1
    put(15, textureLoad(shadow, vec2u(3, 3), 0));
    result[16] = textureLoad(ids, vec2i(3, 2), 0).r;    // 203
    result[17] = textureLoad(ids, vec2i(4000, 1), 0).r; // 103
    for (var y = 0; y < 4; y++) {
        for (var x = 0; x < 4; x++) {
            textureStore(painted, vec2i(x, y), vec4f(f32(x) / 255, f32(y) / 255, f32(x * y) / 255, 1));
        }
    }
    textureStore(painted, vec2i(-1, 0), vec4f(1));      // outside: no effect
    textureStore(painted, vec2i(4, 4), vec4f(1));
    textureStore(counter, vec2i(1, 1), vec4u(textureLoad(counter, vec2i(1, 1)).r + 5, 0, 0, 0));
    textureBarrier();
    result[18] = textureLoad(counter, vec2i(1, 1)).r;   // 5
    let m = modf(vec2f(2.75, -1.5));
    put(19, m.fract.x); put(20, m.whole.x); put(21, -m.whole.y); put(22, -m.fract.y);
    let f = frexp(12.0);
    put(23, f.fract); result[24] = u32(f.exp);          // 0.75, 4
    put(25, ldexp(0.75, 4));
    result[26] = firstLeadingBit(0x00F0u) * 100 + firstTrailingBit(0x00F0u);
    result[27] = extractBits(0xABCD1234u, 8, 8);
    result[28] = insertBits(0u, 0xFFu, 4, 8);
    result[29] = pack4x8snorm(vec4f(1, -1, 0, 0.5));
    result[30] = pack2x16float(vec2f(1, -2));
    put(31, unpack2x16float(0x3C00u).x);
    result[32] = dot4U8Packed(0x01020304u, 0x01010101u);
    let r = atomicCompareExchangeWeak(&ticket, 0, 7);
    result[33] = r.old_value + select(0u, 100u, r.exchanged) + atomicLoad(&ticket) * 1000;
    let q = m.fract.x;                                  // 0.75
    put(34, smoothstep(0.0, 1.0, q)); put(35, pow(2.0, q + 2.75)); put(36, exp(q + 0.25)); put(37, log(q + 9.25));
    put(38, floor(q + 2)); put(39, ceil(q + 2)); put(40, fract(q + 2.5)); put(41, select(1.0, 2.0, q > 0.5));
    let t = mat2x3f(1, 2, 3, 4, 5, 6) * vec2f(10, 1);   // 14, 25, 36
    put(42, t.x); put(43, t.y); put(44, t.z);
    shared_size = textureDimensions(grid);
    result[45] = workgroupUniformLoad(&shared_size).y;
    put(46, quantizeToF16(0.1));                        // 0.0999755859375
    result[47] = 0x600Du;
}
