// Vertex buffers, instancing, varyings (including integer ones), discard and depth of the
// rasteriser path.
struct VIn { @location(0) pos: vec3f, @location(1) colour: vec4f, @builtin(instance_index) inst: u32, @location(3) tag: u32 }
struct VOut { @builtin(position) clip: vec4f, @location(0) colour: vec4f, @location(1) @interpolate(flat) tag: u32, @location(2) n: vec3f }
struct Cam { offset: array<vec4f, 4> }
@group(0) @binding(0) var<uniform> cam: Cam;
@vertex fn vs(v: VIn) -> VOut {
  var o: VOut;
  o.clip = vec4f(v.pos, 1.0) + cam.offset[v.inst];
  o.colour = v.colour;
  o.tag = v.tag + v.inst;
  o.n = v.pos;
  return o;
}
@fragment fn fs(@location(0) colour: vec4f, @location(1) @interpolate(flat) tag: u32, @builtin(position) at: vec4f, @location(2) n: vec3f, @builtin(front_facing) ff: bool) -> @location(0) vec4f {
  if tag == 9u || n.x > 1e6 { discard; }
  if !ff { return vec4f(1.0, 0.0, 1.0, 1.0); }
  if (u32(at.x) + u32(at.y)) % 2u == 0u && tag > 100u { return vec4f(0.0); }
  return colour;
}
