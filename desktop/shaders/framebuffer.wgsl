// Draws a Linux XRGB8888 framebuffer, letterboxed, from the memory shared with the machine. At whole
// scales a pixel stays a block of pixels; in between, only the seams between blocks are blended, so
// that text has even strokes at every window size.
struct Screen { width: u32, height: u32, stride: u32, base: u32, view: vec2<f32> }

@group(0) @binding(0) var<uniform> screen: Screen;
@group(0) @binding(1) var<storage, read> pixels: array<u32>;

@vertex
fn vs_main(@builtin(vertex_index) i: u32) -> @builtin(position) vec4<f32> {
  let x = f32((i << 1u) & 2u);
  let y = f32(i & 2u);
  return vec4<f32>(x * 2.0 - 1.0, 1.0 - y * 2.0, 0.0, 1.0);
}

fn pixel(x: i32, y: i32) -> vec3<f32> {
  let cx = u32(clamp(x, 0, i32(screen.width) - 1));
  let cy = u32(clamp(y, 0, i32(screen.height) - 1));
  let c = pixels[screen.base + cy * (screen.stride / 4u) + cx];
  return vec3<f32>(f32((c >> 16u) & 255u), f32((c >> 8u) & 255u), f32(c & 255u)) / 255.0;
}

@fragment
fn fs_main(@builtin(position) at: vec4<f32>) -> @location(0) vec4<f32> {
  let size = vec2<f32>(f32(screen.width), f32(screen.height));
  let scale = min(screen.view.x / size.x, screen.view.y / size.y);
  let p = (at.xy - (screen.view - size * scale) * 0.5) / scale;
  if (p.x < 0.0 || p.y < 0.0 || p.x >= size.x || p.y >= size.y) { return vec4<f32>(0.02, 0.02, 0.03, 1.0); }
  let q = p - vec2<f32>(0.5);
  let corner = floor(q);
  let t = clamp((q - corner - vec2<f32>(0.5)) * max(scale, 1.0) + vec2<f32>(0.5), vec2<f32>(0.0), vec2<f32>(1.0));
  let x = i32(corner.x);
  let y = i32(corner.y);
  let top = mix(pixel(x, y), pixel(x + 1, y), t.x);
  let bottom = mix(pixel(x, y + 1), pixel(x + 1, y + 1), t.x);
  return vec4<f32>(mix(top, bottom, t.y), 1.0);
}
