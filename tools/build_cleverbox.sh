#!/usr/bin/env bash
# Build CleverBox.app (macOS, Apple Silicon). No Xcode project: clever + clang + swiftc.
#
#   tools/build_cleverbox.sh             out/CleverBox.app
#   tools/build_cleverbox.sh lib         only out/cleverbox/{libcleverbox.dylib,wgslc,cleverbox-{linux,aot,hv},*.wasm} (tests)
#   tools/build_cleverbox.sh guests      rebuild desktop/demo_shader.wasm from source (needs zig)
#   tools/build_cleverbox.sh test        build, prove, and run every CleverBox test
#
# Environment:
#   CLEVER_BIN     CleverLang 0.3.2 compiler
#   UNKERNEL_WASM  Linux kernel image to bundle (unkernel.wasm, not part of this repository).
#                  Without it the app still builds; its Linux sandbox reports that it has no kernel.
#   CLEVERBOX_AOT  the kernel compiled ahead of time: the aot/ folder of a cleverbox-ios checkout, whose
#                  macOS library is linked and not copied here. Without it there is no AOT mode.
#   HV_GUEST       native kernel and initramfs to bundle, made by desktop/hv/build_guest.sh.
#   VIRGL_WASM     virglrenderer as WebAssembly, which draws the guests' OpenGL (tools/fetch_wasmdroid.sh
#                  downloads it). Without it, or without ANGLE, the guests' own CPUs draw.
#   ANGLE_DIR      a folder with ANGLE's libEGL.dylib and libGLESv2.dylib. Default: from an Electron app
#                  in /Applications. Copied into the app.
#   ZIG            zig compiler for the guests (default: zig)
set -euo pipefail
cd "$(dirname "$0")/.."
: "${CLEVER_BIN:=/Users/betterclever/projects/clever/worktrees/cleverlang-032-switch/.lake/build/bin/clever}"
: "${UNKERNEL_WASM:=/private/tmp/unkernel-inspect/npm-pkg/latest/package/dist/unkernel.wasm}"
: "${CLEVERBOX_AOT:=/Users/betterclever/projects/clever/cleverbox-ios/aot}"
: "${HV_GUEST:=$HOME/.cache/clever-wasm/hv/desktop}"
newest() { ls -dt "$@" 2>/dev/null | head -1 || true; }
: "${VIRGL_WASM:=$(newest "$HOME"/.cache/clever-wasm/wasmdroid/page/assets/virgl-*/virgl.wasm)}"
: "${ANGLE_DIR:=$(dirname "$(newest "/Applications/Visual Studio Code.app/Contents/Frameworks/Electron Framework.framework/Versions/A/Libraries/libGLESv2.dylib" \
  /Applications/*.app/Contents/Frameworks/"Electron Framework.framework/Versions/A/Libraries/libGLESv2.dylib")")}"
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
# One helper process for each engine. All take the same commands (desktop/cleverbox_linux.c).
run=(-std=c11 "-DCW_UNK_BUILD_ID=\"$(cat out/jit/unkernel.id)\"")
fwh=(-framework IOSurface -framework CoreFoundation)
machine=(out/jit/unkernel_smp.o out/jit/unkernel_net.o out/jit/fiber_arm64.o)
clang "${flags[@]}" "${run[@]}" desktop/cleverbox_linux.c "${jit[@]}" "${machine[@]}" out/jit/unkernel_kwemu_jit.o out/jit/wasmdroid_virgl.o "${fwh[@]}" -o "$o/cleverbox-linux"
# Hypervisor.framework. Its interrupt controller is called deprecated by a newer interface that older systems lack.
clang "${flags[@]}" "${run[@]}" -Wno-deprecated-declarations desktop/cleverbox_hv.c "${jit[@]}" "${machine[@]}" out/jit/unkernel_kwemu_jit.o out/jit/wasmdroid_virgl.o "${fwh[@]}" \
  -framework Hypervisor -Wl,-e,_cleverbox_hv_main -o "$o/cleverbox-hv"
# virglrenderer as C, for the helper that cannot compile it at run time: out/cleverbox/virgl-aot/libvirgl_aot.a.
virglib=$o/virgl-aot/libvirgl_aot.a
virgl_aot() { # virgl_aot <wasm2c runtime headers>
  local g=$o/virgl-aot id unit pids=()
  local rt=(-isystem "$1" -DWASM_RT_MEMCHECK_BOUNDS_CHECK=1 -DWASM_RT_NONCONFORMING_UNCHECKED_STACK_EXHAUSTION=1 -DWASM_RT_TRAP_HANDLER=cbx_wasm_trap)
  [[ -f $VIRGL_WASM ]] || { echo "build_cleverbox: the AOT mode needs VIRGL_WASM" >&2; exit 1; }
  id="$(shasum -a 256 <"$VIRGL_WASM") $(wasm2c --version) $(clang --version | head -1)"
  if [[ $(cat "$g/units.id" 2>/dev/null) != "$id" ]]; then
    rm -rf "$g" && mkdir -p "$g"
    wasm2c "$VIRGL_WASM" -n virgl --num-outputs=8 -o "$g/virgl.c"
    # The kernel's imports have these names too, in the same program.
    sed -i '' -e 's/w2c_wasi__snapshot__preview1/w2c_virgl_wasi/g' -e 's/w2c_env/w2c_virgl_env/g' "$g"/virgl*.[ch]
    for unit in "$g"/virgl_*.c; do clang -O3 -mcpu=native -mmacosx-version-min=$min -w "-I$g" "${rt[@]}" -c "$unit" -o "${unit%.c}.o" & pids+=($!); done
    for unit in "${pids[@]}"; do wait "$unit"; done
    echo "$id" >"$g/units.id"
  fi
  python3 desktop/aot_imports.py --virgl "$g/virgl.h" "$g/virgl_imports.inc"
  clang "${flags[@]}" -std=c11 -isystem "$g" "${rt[@]}" -c desktop/cleverbox_virgl_aot.c -o "$g/virgl_glue.o"
  rm -f "$virglib"
  libtool -static -o "$virglib" "$g"/virgl_*.o
}
# The kernel as C, compiled before the app ships: nothing in this helper can make code.
rm -f "$o/cleverbox-aot"
aotlib=$CLEVERBOX_AOT/out/macos/libunkernel_aot.a
aotgen=$(newest "$HOME"/.cache/cleverbox-ios/aot/gen-smp-*)
if [[ -f $aotlib && -f $aotgen/unk.h ]]; then
  python3 desktop/aot_imports.py "$aotgen/unk.h" "$o/aot_imports.inc"
  virgl_aot "$CLEVERBOX_AOT/third_party/wasm2c"
  clang "${flags[@]}" "${run[@]}" -isystem "$aotgen" -isystem "$CLEVERBOX_AOT/third_party/wasm2c" -DWASM_RT_MEMCHECK_GUARD_PAGES=1 -DWASM_RT_SKIP_SIGNAL_RECOVERY=1 \
    -DWASM_RT_NONCONFORMING_UNCHECKED_STACK_EXHAUSTION=1 -DWASM_RT_TRAP_HANDLER=cbx_wasm_trap desktop/cleverbox_aot.c "${machine[@]}" "$virglib" "$aotlib" "${fwh[@]}" -o "$o/cleverbox-aot"
else
  echo "build_cleverbox: no $aotlib; building without the AOT mode" >&2
fi
# ANGLE draws OpenGL with Metal. The helpers look for it beside themselves, then in their app.
rm -rf "$o/angle"
if [[ -f $ANGLE_DIR/libEGL.dylib && -f $ANGLE_DIR/libGLESv2.dylib ]]; then
  mkdir "$o/angle"
  cp "$ANGLE_DIR/libEGL.dylib" "$ANGLE_DIR/libGLESv2.dylib" "$o/angle/"
  chmod u+w "$o/angle/"*
  codesign --force --sign - "$o/angle/"*.dylib 2>/dev/null
  cp desktop/angle.LICENSE.txt "$o/angle/LICENSE.txt"
else
  echo "build_cleverbox: no ANGLE in ANGLE_DIR=$ANGLE_DIR; the guests will draw with their CPUs" >&2
fi
# The JIT needs allow-jit, and all need disable-library-validation for ANGLE, which no team has signed here.
sign() { codesign --force --sign - --options runtime "$@" 2>/dev/null; }
sign --entitlements desktop/cleverbox_jit.entitlements "$o/cleverbox-linux"
sign --entitlements desktop/cleverbox_hv.entitlements "$o/cleverbox-hv"
[[ ! -f $o/cleverbox-aot ]] || sign --entitlements desktop/cleverbox_aot.entitlements "$o/cleverbox-aot"     # no allow-jit: macOS refuses it executable memory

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
  -warnings-as-errors desktop/*.swift "${objs[@]}" \
  -framework AppKit -framework SwiftUI -framework Metal -framework QuartzCore -o "$app/Contents/MacOS/CleverBox"
for h in linux hv aot; do [[ ! -f $o/cleverbox-$h ]] || cp "$o/cleverbox-$h" "$app/Contents/MacOS/"; done
if [[ -f $VIRGL_WASM && -d $o/angle ]]; then
  cp "$VIRGL_WASM" "$app/Contents/Resources/virgl.wasm"
  mkdir -p "$app/Contents/Frameworks/angle"
  cp "$o/angle/"*.dylib "$app/Contents/Frameworks/angle/"
  cp "$o/angle/LICENSE.txt" "$app/Contents/Resources/angle.LICENSE.txt"
  echo "virgl.wasm: virglrenderer, MIT (https://gitlab.freedesktop.org/virgl/virglrenderer), as built for wasmdroid." >"$app/Contents/Resources/virgl.LICENSE.txt"
else
  echo "build_cleverbox: no 3D renderer at VIRGL_WASM=$VIRGL_WASM; run tools/fetch_wasmdroid.sh" >&2
fi
if [[ -f $HV_GUEST/Image && -f $HV_GUEST/initrd.cpio.gz ]]; then
  mkdir "$app/Contents/Resources/hv"
  cp -L "$HV_GUEST/Image" "$HV_GUEST/initrd.cpio.gz" "$app/Contents/Resources/hv/"
  echo "Linux and BusyBox, GPL-2.0. Built from the pinned sources in desktop/hv/build_guest.sh." >"$app/Contents/Resources/hv/LICENSE.txt"
else
  echo "build_cleverbox: no native kernel in HV_GUEST=$HV_GUEST; run desktop/hv/build_guest.sh for the Hypervisor mode" >&2
fi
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
sign --entitlements desktop/cleverbox_jit.entitlements "$app"        # the helpers inside keep their own signatures
codesign --verify --deep --strict "$app"
echo "build_cleverbox: ok -> $app ($(du -sh "$app" | cut -f1 | tr -d ' '); $traps trap sites, $unsafe unsafe, $proven/$laws laws proven)"

if [[ $what == test ]]; then
  bash tools/verify_all_proofs.sh src/webgpu_laws.clvr
  "$o/wgslc" --metal --fuzz 2000 desktop/shaders/*.wgsl desktop/shaders/tests/*.wgsl
  python3 desktop/test_webgpu_metal.py
  python3 desktop/test_omarchy_compositor_webgpu.py
  if [[ -f $UNKERNEL_WASM ]]; then
    export CLEVERBOX_KERNEL=$UNKERNEL_WASM
    python3 desktop/test_linux.py
    python3 desktop/test_modes.py
    home=$(mktemp -d)
    trap 'rm -rf "$home"' EXIT
    CLEVERBOX_HOME=$home "$app/Contents/MacOS/CleverBox" --smoke-test
  fi
fi
