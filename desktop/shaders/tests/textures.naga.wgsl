@group(0) @binding(0)
var grid: texture_2d<f32>;
@group(0) @binding(1)
var near_clamp: sampler;
@group(0) @binding(2)
var linear_repeat: sampler;
@group(0) @binding(3)
var shadow: texture_depth_2d;
@group(0) @binding(4)
var shadow_less: sampler_comparison;
@group(0) @binding(5)
var ids: texture_2d<u32>;
@group(0) @binding(6)
var painted: texture_storage_2d<rgba8unorm,write>;
@group(0) @binding(7)
var<storage, read_write> result: array<u32>;
@group(0) @binding(8)
var counter: texture_storage_2d<r32uint,read_write>;
var<workgroup> shared_size: vec2<u32>;
var<workgroup> ticket: atomic<u32>;

fn put(i: u32, v: f32) {
    result[i] = u32(round((v * 1000f)));
    return;
}

fn texel(t: texture_2d<f32>, p: vec2<i32>) -> f32 {
    let _e3 = textureLoad(t, p, 0i);
    return round((_e3.z * 255f));
}

fn sampled(t_1: texture_2d<f32>, s: sampler, p_1: vec2<f32>) -> vec4<f32> {
    let _e4 = textureSampleLevel(t_1, s, p_1, 0f);
    return _e4;
}

@compute @workgroup_size(1, 1, 1)
fn textures() {
    var y: i32 = 0i;
    var x: i32;

    let _e3 = textureDimensions(grid);
    let _e9 = textureDimensions(grid, 0i);
    result[0] = ((_e3.x * 10u) + _e9.y);
    let _e15 = textureNumLevels(grid);
    result[1] = _e15;
    let _e21 = texel(grid, vec2<i32>(2i, 1i));
    put(2u, _e21);
    let _e27 = texel(grid, vec2<i32>(-5i, 99i));
    put(3u, _e27);
    let _e34 = sampled(grid, near_clamp, vec2<f32>(0.6f, 0.1f));
    put(4u, (_e34.x * 255f));
    let _e44 = sampled(grid, near_clamp, vec2<f32>(9f, 9f));
    put(5u, (_e44.z * 255f));
    let _e54 = sampled(grid, linear_repeat, vec2<f32>(0.5f, 0.125f));
    put(6u, (_e54.x * 255f));
    let _e64 = sampled(grid, linear_repeat, vec2<f32>(1.125f, 0.125f));
    put(7u, (_e64.x * 255f));
    let _e74 = sampled(grid, linear_repeat, vec2<f32>(0f, 0.125f));
    put(8u, (_e74.x * 255f));
    let _e83 = textureGather(2, grid, near_clamp, vec2<f32>(0.5f, 0.5f));
    let g = (_e83 * 255f);
    put(9u, g.x);
    put(10u, g.y);
    put(11u, g.z);
    put(12u, g.w);
    let _e101 = textureSampleCompareLevel(shadow, shadow_less, vec2<f32>(0.1f, 0.5f), 0.5f);
    put(13u, _e101);
    let _e109 = textureSampleCompareLevel(shadow, shadow_less, vec2<f32>(0.9f, 0.5f), 0.5f);
    put(14u, _e109);
    let _e116 = textureLoad(shadow, vec2<u32>(3u, 3u), 0i);
    put(15u, _e116);
    let _e124 = textureLoad(ids, vec2<i32>(3i, 2i), 0i);
    result[16] = _e124.x;
    let _e133 = textureLoad(ids, vec2<i32>(4000i, 1i), 0i);
    result[17] = _e133.x;
    loop {
        let _e137 = y;
        if (_e137 < 4i) {
        } else {
            break;
        }
        {
            x = 0i;
            loop {
                let _e142 = x;
                if (_e142 < 4i) {
                } else {
                    break;
                }
                {
                    let _e146 = x;
                    let _e147 = y;
                    let _e149 = x;
                    let _e153 = y;
                    let _e157 = x;
                    let _e158 = y;
                    textureStore(painted, vec2<i32>(_e146, _e147), vec4<f32>((f32(_e149) / 255f), (f32(_e153) / 255f), (f32((_e157 * _e158)) / 255f), 1f));
                }
                continuing {
                    let _e166 = x;
                    x = (_e166 + 1i);
                }
            }
        }
        continuing {
            let _e169 = y;
            y = (_e169 + 1i);
        }
    }
    textureStore(painted, vec2<i32>(-1i, 0i), vec4(1f));
    textureStore(painted, vec2<i32>(4i, 4i), vec4(1f));
    let _e191 = textureLoad(counter, vec2<i32>(1i, 1i));
    textureStore(counter, vec2<i32>(1i, 1i), vec4<u32>((_e191.x + 5u), 0u, 0u, 0u));
    textureBarrier();
    let _e205 = textureLoad(counter, vec2<i32>(1i, 1i));
    result[18] = _e205.x;
    let m = modf(vec2<f32>(2.75f, -1.5f));
    put(19u, m.fract.x);
    put(20u, m.whole.x);
    put(21u, -(m.whole.y));
    put(22u, -(m.fract.y));
    let f = frexp(12f);
    put(23u, f.fract);
    result[24] = u32(f.exp);
    put(25u, ldexp(0.75f, 4i));
    result[26] = 704u;
    result[27] = 18u;
    result[28] = 4080u;
    result[29] = pack4x8snorm(vec4<f32>(1f, -1f, 0f, 0.5f));
    result[30] = pack2x16float(vec2<f32>(1f, -2f));
    put(31u, unpack2x16float(15360u).x);
    result[32] = 10u;
    let _e270 = atomicCompareExchangeWeak((&ticket), 0u, 7u);
    let _e280 = atomicLoad((&ticket));
    result[33] = ((_e270.old_value + select(0u, 100u, _e270.exchanged)) + (_e280 * 1000u));
    let q = m.fract.x;
    put(34u, smoothstep(0f, 1f, q));
    put(35u, pow(2f, (q + 2.75f)));
    put(36u, exp((q + 0.25f)));
    put(37u, log((q + 9.25f)));
    put(38u, floor((q + 2f)));
    put(39u, ceil((q + 2f)));
    put(40u, fract((q + 2.5f)));
    put(41u, select(1f, 2f, (q > 0.5f)));
    let t_2 = vec3<f32>(14f, 25f, 36f);
    put(42u, t_2.x);
    put(43u, t_2.y);
    put(44u, t_2.z);
    let _e333 = textureDimensions(grid);
    shared_size = _e333;
    let _e337 = workgroupUniformLoad((&shared_size));
    result[45] = _e337.y;
    put(46u, quantizeToF16(0.1f));
    result[47] = 24589u;
    return;
}
