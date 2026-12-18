# Standalone Wasm build and host-call regression

`dist/clever_wasm.wasm` is a checked-in distribution artifact. Rebuild it from `src/api.clvr` with the pinned compiler and SDK below; the build script also runs the Node regression against the resulting file.

## Pinned inputs

- clever-wasm runtime source: `147067f2f5544e5c4baaac1b458be2cbc56baca6` (the `main` commit used for this change)
- CleverLang compiler release: `v0.3.0`, source tag commit `aa85206e5dc80b357669f3a156e0e5ed2f6d8035`; release reports Clever `4d595c58f39e7ac61fc7d9ab144564a35e9e0b95` and cleverc `e725e9685626e7a1d72e57f56f698d2d15904f5a`
- Clever release archive SHA-256: `6d893d63ff084882714215c791c977895a7525a8bdf8a16814d6be67a6e72fdf`
- wasi-sdk: `wasi-sdk-24.0-x86_64-linux.tar.gz`, SHA-256 `c6c38aab56e5de88adf6c1ebc9c3ae8da72f88ec2b656fb024eda8d4167a0bc5` (Clang 18.1.2-wasi-sdk, LLD 18.1.2)

Unpack the verified archives, then set `CLEVER_BIN` to the release's `bin/clever` and `WASI_SDK_ROOT` to the SDK directory:

```sh
CLEVER_BIN=/path/to/clever-0.3.0-linux-x86_64/bin/clever \
WASI_SDK_ROOT=/path/to/wasi-sdk-24.0-x86_64-linux \
tools/build-standalone-wasm.sh
node tests/wasm/standalone-host.mjs dist/clever_wasm.wasm
HOST_GUEST_OUT=/tmp/cw-host.wasm HOST_GUEST_DIRECT_OUT=/tmp/cw-host-direct.wasm \
  node tests/wasm/standalone-host.mjs dist/clever_wasm.wasm --plain-only
cc -O2 -std=c11 -I. dist/clever_wasm.c tests/wasm/standalone-host-native.c -lm -o /tmp/cw-native-host
/tmp/cw-native-host /tmp/cw-host.wasm 47
/tmp/cw-native-host /tmp/cw-host-direct.wasm 40
```

The compatibility wrapper removes only `--no-wasm-opt`, an option passed by Clever 0.3.0's Wasm driver that wasi-sdk Clang 18.1.2 rejects. The first unwrapped compile failed on this option; the wrapper enabled the pinned cloud build. The script checks compiler and Clang versions, builds `dist/clever_wasm.wasm`, runs the Node checks, and prints the artifact SHA-256.

## Verification

At the base commit, `dist/clever_wasm.wasm` was 214,034 bytes and omitted `clever_wasm_throw_host` and `clever_wasm_resume_host`, despite both declarations in the checked-in header. The rebuilt artifact is 559,005 bytes, a delta of 344,971 bytes (+161.2%), and exports both APIs with zero Wasm imports. SHA-256: `15e8e50670f611e2e1e340ee51c8f09f709067c32916343c69eb3d301182f84c`.

The Node regression checks a plain guest (result 42), a guest function that calls an imported function (host result 40, guest result 47), and a guest that directly exports the imported function (result 40). It writes the host result to `vmBuf[OFF_VSTACK + HDR_HOST_BASE]`, matching `jit/jit_host_imports.h` and `src/vm_layout.clvr`. Native C embedding of the same guests gives the same results and fuel: nested import returns status 24 at suspension then status 0/result 47 with fuel `1000→999→996`; direct import returns 40 with fuel `1000→1000→999`.

Host throw is untested. These checks cover only the benign host callback return and resume path; they do not establish Nomad adoption, JIT/CLI behavior, or broader host-call compatibility.
