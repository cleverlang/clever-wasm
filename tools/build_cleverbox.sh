#!/usr/bin/env bash
# Build CleverBox.app (macOS, Apple Silicon). No Xcode project: clever + clang + swiftc.
#
#   tools/build_cleverbox.sh             out/CleverBox.app
#   tools/build_cleverbox.sh lib         only out/cleverbox/{libcleverbox.dylib,wgslc,cleverbox-linux,*.wasm} (tests)
#   tools/build_cleverbox.sh guests      rebuild desktop/demo_shader.wasm from source (needs zig)
#   tools/build_cleverbox.sh test        build, prove, and run every CleverBox test
#
# Environment:
#   CLEVER_BIN     CleverLang 0.3.2 compiler
#   UNKERNEL_WASM  Linux kernel image to bundle (unkernel.wasm, not part of this repository).
#                  Without it the app still builds; its Linux sandbox reports that it has no kernel.
#   ZIG            zig compiler for the guests (default: zig)
set -euo pipefail
cd "$(dirname "$0")/.."
: "${CLEVER_BIN:=/Users/betterclever/projects/clever/worktrees/cleverlang-032-switch/.lake/build/bin/clever}"
: "${UNKERNEL_WASM:=/private/tmp/unkernel-inspect/npm-pkg/latest/package/dist/unkernel.wasm}"
export CLEVER_BIN CLEVER_TV=strict
[[ $(uname -s)/$(uname -m) == Darwin/arm64 ]] || { echo "build_cleverbox: needs macOS on Apple Silicon" >&2; exit 2; }
what=${1:-app}
# The JIT objects are compiled for this machine (-mcpu=native), so the app targets its OS release.
min=$(sw_vers -productVersion | cut -d. -f1).0
o=out/cleverbox
mkdir -p "$o"

guest() { # guest <name> <output>
  "${ZIG:-zig}" cc -target wasm32-freestanding -std=c23 -O2 -nostdlib -mcpu=generic+bulk_memory+sign_ext+nontrapping_fptoint -Wall -Wextra -Werror \
    -Wl,--no-entry -Wl,--strip-all -Wl,-z,stack-size=65536 "desktop/guest/$1.c" -o "$2"
}
if [[ $what == guests ]]; then
  guest demo_shader desktop/demo_shader.wasm
  echo "build_cleverbox: desktop/demo_shader.wasm ($(stat -f %z desktop/demo_shader.wasm) bytes)"
  exit 0
fi

# ---- Verified core: no trap sites, no unsafe ----
traps=0 unsafe=0
core() { # core <source> <output name>
  "$CLEVER_BIN" c "src/$1.clvr" --require-noabort -o "$o/$2.c" >"$o/$2.log" 2>&1 || { grep -v ': proven' "$o/$2.log" | head -20 >&2; exit 1; }
  "$CLEVER_BIN" header "src/$1.clvr" -o "$o/$2.h" >/dev/null
  local sites blocks
  sites=$("$CLEVER_BIN" checks "src/$1.clvr" 2>/dev/null | sed -n 's/^total: \([0-9]*\) sites.*/\1/p')
  blocks=$(sed 's@//.*@@' "src/$1.clvr" | grep -cw unsafe || true)
  traps=$((traps + ${sites:?no trap site count}))
  unsafe=$((unsafe + blocks))
}
core webgpu_state cw_gpu
core webgpu_wgsl_msl cw_wgsl
[[ $traps == 0 && $unsafe == 0 ]] || { echo "build_cleverbox: $traps trap sites, $unsafe unsafe blocks in the WebGPU core" >&2; exit 1; }

# ---- JIT, Metal shim, bridge, Linux host ----
if [[ ! -x out/unkernel_host || ! -s out/jit/unkernel.id || -n $(find src jit desktop/wasmdroid_* -newer out/unkernel_host -type f ! -name 'webgpu_*' | head -1) ]]; then
  bash tools/build_unkernel.sh
fi
inc=("-I$o" -Iout/jit -Ijit -Idesktop)
flags=(-O3 -mcpu=native -mmacosx-version-min=$min -Wall -Wextra -Werror "${inc[@]}")
for m in cw_gpu cw_wgsl; do clang -O2 -mmacosx-version-min=$min -w -c "$o/$m.c" -o "$o/$m.o"; done
clang "${flags[@]}" -fobjc-arc -c desktop/metal_shim.m -o "$o/metal_shim.o"
clang "${flags[@]}" -std=c23 -c desktop/cleverbox_bridge.c -o "$o/cleverbox_bridge.o"
jit=(out/jit/cw_interp.o out/jit/cw_jit.o out/jit/jit_host.o out/jit/jit_cache.o)
objs=("$o/cw_gpu.o" "$o/cw_wgsl.o" "$o/metal_shim.o" "$o/cleverbox_bridge.o" "${jit[@]}")
clang "${flags[@]}" -std=c11 "-DCW_UNK_BUILD_ID=\"$(cat out/jit/unkernel.id)\"" desktop/cleverbox_linux.c "${jit[@]}" \
  out/jit/unkernel_smp.o out/jit/unkernel_net.o out/jit/unkernel_kwemu_jit.o out/jit/fiber_arm64.o out/jit/wasmdroid_virgl.o \
  -framework IOSurface -framework CoreFoundation -o "$o/cleverbox-linux"

if [[ $what == lib || $what == test ]]; then
  fw=(-framework Foundation -framework Metal -framework QuartzCore)
  clang -mmacosx-version-min=$min -dynamiclib "${objs[@]}" "${fw[@]}" -o "$o/libcleverbox.dylib"
  clang "${flags[@]}" -fobjc-arc desktop/wgslc.m "$o/cw_wgsl.o" "${fw[@]}" -framework CoreGraphics -o "$o/wgslc"
  guest gpu_test "$o/gpu_test.wasm"
  cp desktop/demo_shader.wasm "$o/"
  echo "build_cleverbox: ok -> $o"
  [[ $what == test ]] || exit 0
fi

# ---- App bundle ----
app=out/CleverBox.app
rm -rf "$app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"
swiftc -O -swift-version 5 -target arm64-apple-macosx$min -import-objc-header desktop/CleverBox-Bridging-Header.h "${inc[@]}" \
  desktop/CleverBoxApp.swift desktop/Machines.swift desktop/Terminal.swift "${objs[@]}" \
  -framework AppKit -framework SwiftUI -framework Metal -framework QuartzCore -o "$app/Contents/MacOS/CleverBox"
cp "$o/cleverbox-linux" "$app/Contents/MacOS/"
cp desktop/demo_shader.wasm "$app/Contents/Resources/"
if [[ -f $UNKERNEL_WASM ]]; then
  cp "$UNKERNEL_WASM" "$app/Contents/Resources/unkernel.wasm"
  echo "unkernel.wasm: the Linux kernel and its initramfs, GPL-2.0 (sources: https://unkernel.dev); host interfaces MIT." >"$app/Contents/Resources/unkernel.LICENSE.txt"
else
  echo "build_cleverbox: no kernel at UNKERNEL_WASM=$UNKERNEL_WASM; building without Linux" >&2
fi
laws=$(grep -c '^law ' src/webgpu_laws.clvr)
proven=0
if [[ -f out/proofs/webgpu_laws.proofs.json && ! src/webgpu_laws.clvr -nt out/proofs/webgpu_laws.proofs.json && ! src/webgpu_state.clvr -nt out/proofs/webgpu_laws.proofs.json ]]; then
  proven=$(python3 -c 'import json,sys; print(sum(l.get("kind") == "law" and l["status"].startswith("proven") for l in json.load(open(sys.argv[1]))["laws"]))' out/proofs/webgpu_laws.proofs.json)
fi
echo "{\"trap_sites\": $traps, \"unsafe_blocks\": $unsafe, \"laws_proven\": $proven, \"laws_total\": $laws}" >"$app/Contents/Resources/build.json"
cat >"$app/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleIdentifier</key><string>dev.cleverwasm.cleverbox</string>
  <key>CFBundleName</key><string>CleverBox</string>
  <key>CFBundleExecutable</key><string>CleverBox</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>1.0</string>
  <key>CFBundleVersion</key><string>1</string>
  <key>LSMinimumSystemVersion</key><string>$min</string>
  <key>NSHighResolutionCapable</key><true/>
  <key>NSSupportsAutomaticGraphicsSwitching</key><true/>
</dict></plist>
PLIST
cat >"$o/entitlements.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict><key>com.apple.security.cs.allow-jit</key><true/></dict></plist>
PLIST
# The helper draws Android's 3D with the ANGLE of an installed Chromium or Electron app, which another team signed.
sed 's@</dict>@<key>com.apple.security.cs.disable-library-validation</key><true/></dict>@' "$o/entitlements.plist" >"$o/helper.plist"
codesign --force --sign - --options runtime --entitlements "$o/helper.plist" "$app/Contents/MacOS/cleverbox-linux" 2>/dev/null
codesign --force --sign - --options runtime --entitlements "$o/entitlements.plist" "$app" 2>/dev/null
codesign --verify --deep --strict "$app"
echo "build_cleverbox: ok -> $app ($(du -sh "$app" | cut -f1 | tr -d ' '); $traps trap sites, $unsafe unsafe, $proven/$laws laws proven)"

if [[ $what == test ]]; then
  bash tools/verify_all_proofs.sh src/webgpu_laws.clvr
  "$o/wgslc" --metal --fuzz 2000 desktop/shaders/*.wgsl desktop/shaders/tests/*.wgsl
  python3 desktop/test_webgpu_metal.py
  [[ ! -f $UNKERNEL_WASM ]] || CLEVERBOX_KERNEL=$UNKERNEL_WASM python3 desktop/test_linux.py
  "$app/Contents/MacOS/CleverBox" --smoke-test
fi
