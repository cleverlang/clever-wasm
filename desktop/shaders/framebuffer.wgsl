// Draws a Linux XRGB8888 framebuffer, letterboxed, from the buffer the kernel writes.
struct Screen { width: u32, height: u32, stride: u32, pad: u32, view: vec2<f32> }

@group(0) @binding(0) var<uniform> screen: Screen;
@group(0) @binding(1) var<storage, read> pixels: array<u32>;

@vertex
fn vs_main(@builtin(vertex_index) i: u32) -> @builtin(position) vec4<f32> {
  let x = f32((i << 1u) & 2u);
  let y = f32(i & 2u);
  return vec4<f32>(x * 2.0 - 1.0, 1.0 - y * 2.0, 0.0, 1.0);
}

@fragment
fn fs_main(@builtin(position) at: vec4<f32>) -> @location(0) vec4<f32> {
  let size = vec2<f32>(f32(screen.width), f32(screen.height));
  let scale = min(screen.view.x / size.x, screen.view.y / size.y);
  let p = (at.xy - (screen.view - size * scale) * 0.5) / scale;
  if (p.x < 0.0 || p.y < 0.0 || p.x >= size.x || p.y >= size.y) { return vec4<f32>(0.02, 0.02, 0.03, 1.0); }
  let c = pixels[u32(p.y) * (screen.stride / 4u) + u32(p.x)];
  return vec4<f32>(f32((c >> 16u) & 255u), f32((c >> 8u) & 255u), f32(c & 255u), 255.0) / 255.0;
}
