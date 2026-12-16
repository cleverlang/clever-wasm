// Raymarched, animated scene of the CleverBox demo: a torus knot field over a plasma floor.
struct Frame {
  resolution: vec2<f32>,
  time: f32,
  frame: u32,
  light: vec3<f32>,
  exposure: f32,
  camera: mat4x4<f32>,
}

struct VertexOut {
  @builtin(position) position: vec4<f32>,
  @location(0) uv: vec2<f32>,
}

const MAX_STEPS: i32 = 72;
const FAR = 18.0;
const TAU = 6.2831853;

@group(0) @binding(0) var<uniform> frame: Frame;

@vertex
fn vs_main(@builtin(vertex_index) index: u32) -> VertexOut {
  // one triangle that covers the viewport
  var corners = array<vec2<f32>, 3>(vec2<f32>(-1.0, -1.0), vec2<f32>(3.0, -1.0), vec2<f32>(-1.0, 3.0));
  var out: VertexOut;
  let p = corners[index];
  out.position = vec4<f32>(p, 0.0, 1.0);
  out.uv = p * 0.5 + vec2<f32>(0.5);
  return out;
}

fn rotate(p: vec2<f32>, angle: f32) -> vec2<f32> {
  let c = cos(angle);
  let s = sin(angle);
  return vec2<f32>(c * p.x - s * p.y, s * p.x + c * p.y);
}

fn smin(a: f32, b: f32, k: f32) -> f32 {
  let h = clamp(0.5 + 0.5 * (b - a) / k, 0.0, 1.0);
  return mix(b, a, h) - k * h * (1.0 - h);
}

fn torus(p: vec3<f32>, r: vec2<f32>) -> f32 {
  let q = vec2<f32>(length(p.xz) - r.x, p.y);
  return length(q) - r.y;
}

fn scene(p: vec3<f32>) -> f32 {
  var q = p;
  let spun = rotate(q.xz, frame.time * 0.6);
  q = vec3<f32>(spun.x, q.y, spun.y);
  let tilted = rotate(q.xy, 0.9 + 0.35 * sin(frame.time * 0.7));
  q = vec3<f32>(tilted, q.z);
  var d = torus(q, vec2<f32>(1.25, 0.34));
  for (var i = 0u; i < 4u; i++) {
    let a = frame.time * 1.1 + f32(i) * TAU / 4.0;
    let c = vec3<f32>(cos(a) * 1.25, 0.45 * sin(a * 2.0), sin(a) * 1.25);
    d = smin(d, length(p - c) - 0.36, 0.35);
  }
  let floor_height = p.y + 1.55 + 0.08 * sin(p.x * 2.2 + frame.time) * cos(p.z * 2.0 - frame.time * 0.8);
  return min(d, floor_height);
}

fn normal_at(p: vec3<f32>) -> vec3<f32> {
  let e = vec2<f32>(0.0012, 0.0);
  return normalize(vec3<f32>(
    scene(p + e.xyy) - scene(p - e.xyy),
    scene(p + e.yxy) - scene(p - e.yxy),
    scene(p + e.yyx) - scene(p - e.yyx)));
}

fn palette(t: f32) -> vec3<f32> {
  return vec3<f32>(0.55, 0.42, 0.62) + vec3<f32>(0.45, 0.38, 0.38) * cos(TAU * (vec3<f32>(1.0) * t + vec3<f32>(0.02, 0.28, 0.55)));
}

@fragment
fn fs_main(in: VertexOut) -> @location(0) vec4<f32> {
  let aspect = frame.resolution.x / max(frame.resolution.y, 1.0);
  let ndc = (in.uv * 2.0 - 1.0) * vec2<f32>(aspect, 1.0);
  let origin = (frame.camera * vec4<f32>(0.0, 0.0, 0.0, 1.0)).xyz;
  let ray = normalize((frame.camera * vec4<f32>(ndc, -1.7, 0.0)).xyz);

  var travelled = 0.0;
  var glow = 0.0;
  var hit = false;
  for (var i: i32 = 0; i < MAX_STEPS; i++) {
    let d = scene(origin + ray * travelled);
    glow += 0.018 / (0.05 + abs(d));
    if (d < 0.0015 * (1.0 + travelled)) {
      hit = true;
      break;
    }
    travelled += d * 0.85;
    if (travelled > FAR) { break; }
  }

  let plasma = sin(ndc.x * 3.0 + frame.time) + sin(ndc.y * 4.0 - frame.time * 1.3) + sin(length(ndc) * 6.0 - frame.time * 2.0);
  var colour = palette(plasma * 0.12 + frame.time * 0.03) * 0.16;
  if (hit) {
    let p = origin + ray * travelled;
    let n = normal_at(p);
    let l = normalize(frame.light);
    let diffuse = max(dot(n, l), 0.0);
    let half_way = normalize(l - ray);
    let specular = pow(max(dot(n, half_way), 0.0), 48.0);
    let rim = pow(1.0 - max(dot(n, -ray), 0.0), 3.0);
    let base = palette(length(p) * 0.22 + frame.time * 0.05);
    let lit = base * (0.18 + 0.82 * diffuse) + vec3<f32>(specular) + rim * vec3<f32>(0.25, 0.45, 0.9);
    let fog = exp(-0.045 * travelled * travelled);
    colour = mix(colour, lit, fog);
  }
  colour += glow * 0.012 * vec3<f32>(0.4, 0.55, 1.0);
  colour = colour * frame.exposure;
  colour = colour / (colour + vec3<f32>(1.0));
  return vec4<f32>(pow(colour, vec3<f32>(1.0 / 2.2)), 1.0);
}
