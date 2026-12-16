// Exercises every translation rule that differs between WGSL and MSL. The results are compared
// with values computed on the CPU by desktop/test_webgpu_metal.py.
alias Word = u32;
const COUNT: u32 = HALF * 2u;       // use before declaration
const HALF = 64u;
const SCALE = 4;                    // abstract: used as i32, u32 and f32 below

struct Inner { flag: u32, dir: vec3<f32>, }
struct Params {
  seed: u32,
  axis: vec3<f32>,                  // offset 16
  gain: f32,                        // offset 28, packed behind the vec3
  inner: array<Inner, 2>,           // stride 32
  m: mat3x3<f32>,
  tail: vec2<i32>,
}
struct Log { used: atomic<u32>, words: array<u32>, }

@group(0) @binding(0) var<uniform> params: Params;
@group(0) @binding(1) var<storage, read> input: array<u32>;
@group(0) @binding(2) var<storage, read_write> out: array<u32>;
@group(1) @binding(7) var<storage, read_write> log: Log;

var<private> counter: i32 = -3;
var<workgroup> shared_sum: atomic<u32>;
var<workgroup> scratch: array<vec3<u32>, 4>;

fn put(i: u32, v: Word) { out[i] = v; }
fn bump(p: ptr<function, i32>, by: i32) -> i32 { *p += by; return *p; }
fn next_private() -> i32 { counter++; return counter; }
fn zero_i() -> i32 { return i32(params.seed) - i32(params.seed); }
fn later(x: f32) -> f32 { return earlier(x) + 1.0; }
fn earlier(x: f32) -> f32 { return x * f32(SCALE); }

fn collatz(n0: u32) -> u32 {
  var n = n0;
  var steps = 0u;
  loop {
    if n == 1u { break; }
    if (n & 1u) == 0u { n >>= 1u; continue; }
    n = 3u * n + 1u;
    continuing { steps += 1u; }
  }
  return steps;
}

fn classify(x: i32) -> u32 {
  var r = 0u;
  switch x {
    case 0 { r = 10u; }
    case 1, 2: { r = 20u; if x == 2 { break; } r = 21u; }
    case -7: { r = 77u; }
    default: { r = 99u; }
  }
  return r;
}

@compute @workgroup_size(4, 2, 1)
fn semantics(@builtin(global_invocation_id) gid: vec3<u32>,
             @builtin(local_invocation_index) lix: u32,
             @builtin(workgroup_id) wid: vec3<u32>,
             @builtin(num_workgroups) nwg: vec3<u32>) {
  let z = zero_i();
  let zu = u32(z);
  if gid.x == 0u && gid.y == 0u {
    // integer division, remainder and overflow are total in WGSL
    put(0u, 7u / zu);
    put(1u, 7u % zu);
    put(2u, u32((-2147483647 - 1 + z) / (z - 1)));
    put(3u, u32((-2147483647 - 1 + z) % (z - 1)));
    put(4u, u32(2147483647 + (z + 1)));
    put(5u, u32(-7 / (z + 2)));
    put(6u, u32(-7 % (z + 2)));
    put(7u, 1u << (zu + 33u));
    // conversions saturate
    put(8u, u32(i32(f32(z) + 1e20)));
    put(9u, u32(f32(z) - 5.0));
    put(10u, u32(i32(f32(z) - 3.75)));
    // uniform layout
    put(11u, bitcast<u32>(params.gain));
    put(12u, bitcast<u32>(params.axis.z));
    put(13u, params.inner[1].flag);
    put(14u, bitcast<u32>(params.inner[1].dir[zu + 2u]));
    put(15u, bitcast<u32>((params.m * vec3(1.0, 2.0, 3.0)).y));
    put(16u, u32(params.tail.x + params.tail.y));
    // out-of-range indices are clamped, never out of the binding
    put(17u, input[zu + 4000000000u]);
    var local = array(1, 2, 3, 4);
    local[z + 1] += 5;
    put(18u, u32(local[z - 1] * 100 + local[1]));
    put(19u, arrayLength(&input));
    put(20u, arrayLength(&log.words));
    // control flow
    put(21u, collatz(27u + zu));
    put(22u, classify(z) + 1000u * classify(z + 1) + 100000u * classify(z + 2));
    put(23u, classify(z - 7) * 1000u + classify(z + 50));
    // pointers, private state, scoping
    var v = 5;
    put(24u, u32(bump(&v, 3) * 10 + v));
    let a = next_private();
    put(25u, u32(a * 10 + next_private() + 100));
    let x = 3u;
    { let x = x + 4u; put(26u, x); }
    put(27u, x);
    // vectors
    var q = vec4<u32>(1u, 2u, 3u, 4u);
    q.y = 9u;
    q[zu + 2u] = 8u;
    q.w *= 2u;
    put(28u, q.x * 1000u + q.y * 100u + q.z * 10u + q.w);
    put(29u, dot(q.xyz, vec3(1u, 10u, 100u)));
    let cmp = q.xy < vec2(5u, 5u);
    put(30u, select(0u, 1u, cmp.x) + select(0u, 2u, cmp.y) + select(0u, 4u, any(cmp)) + select(0u, 8u, all(cmp)));
    put(31u, bitcast<u32>(later(1.5) + 7.5 % 2.0 + round(2.5)));
    put(32u, countOneBits(0xF0F0u + zu) + (countLeadingZeros(1u + zu) << 8u) + (countTrailingZeros(8u + zu) << 16u) + (reverseBits(1u + zu) >> 31u << 24u));
    put(33u, u32(sign(z - 5) + 2) + u32(abs(z - 9)) * 10u);
    put(34u, u32(clamp(z + 50, -3, 12) + min(z, 4) + max(z, SCALE)));
    put(35u, pack4x8unorm(vec4(0.0, 1.0, 0.5, 1.0)));
    put(36u, u32(dot(vec3(z + 1, -2, 3), vec3(4, 5, 6))));
    put(37u, COUNT);
    var s = Inner(3u, vec3(1.0, 2.0, 3.0));
    s.dir.y += 4.0;
    s.dir *= 2.0;
    put(38u, bitcast<u32>(s.dir.x + s.dir.y * 10.0 + s.dir.z * 100.0 + f32(s.flag) * 1000.0));
    put(39u, u32(vec2<i32>(-1, 5).x) + nwg.x * nwg.y);
    let b = (z == 0) & (zu < 1u);
    put(40u, select(5u, 6u, b));
    var nested: array<array<u32, 3>, 2>;
    nested[1][2] = 4u; nested[zu][1] = 3u;
    put(41u, nested[1][2] * 10u + nested[0][1] + nested[0][0]);
    put(42u, u32(1.0 / 2.0 + 0.5) + 1 / 2);
  }
  // workgroup memory, atomics, barriers
  atomicAdd(&shared_sum, lix + 1u);
  if lix < 4u { scratch[lix] = vec3<u32>(lix, lix * lix, 7u); }
  workgroupBarrier();
  if lix == 0u {
    let base = 64u + (wid.y * nwg.x + wid.x) * 2u;
    put(base, atomicLoad(&shared_sum));
    put(base + 1u, scratch[0].y + scratch[1].y + scratch[2].y + scratch[3].y + scratch[3].z);
  }
  let slot = atomicAdd(&log.used, 1u);
  log.words[slot] = 1u;
}
