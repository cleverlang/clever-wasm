Test shaders of [Naga](https://github.com/gfx-rs/wgpu/tree/c1581b33f57e9fa48a2fa9dcaa2f7d367abd4951/naga/tests),
unchanged, by the gfx-rs developers, MIT or Apache-2.0. `X.wgsl` is an input, `X.naga.wgsl` is what
Naga's WGSL writer makes of it. `desktop/test_webgpu_metal.py` compiles each with our compiler and
with Apple's. This is the part that works; the result for all of Naga's shaders, and what is not
supported, is in `docs/CLEVERBOX_WEBGPU.md`.
