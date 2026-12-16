#!/usr/bin/env bash
# Android 17 (wasmdroid) on cleverWASM: resume the 4- or 8-CPU phone and do something with it.
#
#   tools/run_wasmdroid.sh [--cpus 4|8] exec 'COMMAND' [PNG]   run a command as root, keep the last picture
#   tools/run_wasmdroid.sh [--cpus 4|8] info                   uname, nproc, Android properties, services
#   tools/run_wasmdroid.sh [--cpus 4|8] demo [DIR]             home, app drawer, an app, Back, Home: a PNG of each
#   tools/run_wasmdroid.sh [--cpus 4|8] bench [RUNS]           resume, snapshots, scaling, memory, latency (JSON)
#   tools/run_wasmdroid.sh [--cpus 1..8] boot [PNG]            a cold boot from the disk image instead
#
# Needs tools/build_unkernel.sh; demo and bench also tools/build_cleverbox.sh lib.
# Every run writes to a copy of the data disk that ends with it.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
cpus=4
[ "${1:-}" = --cpus ] && { cpus=$2; shift 2; }
what=${1:-info}; shift || true
host="${UNKERNEL_HOST:-$root/out/unkernel_host}"
[ -x "$host" ] || { echo "run_wasmdroid: no $host: run tools/build_unkernel.sh" >&2; exit 2; }
image=$cpus; [ "$what" = boot ] && [ "$cpus" != 8 ] && image=4
dir=$("$root/tools/fetch_wasmdroid.sh" --cpus "$image" | tail -1)
virgl=$(echo "$dir"/page/assets/virgl-*/virgl.wasm)
kernel=$dir/page/_android/unkernel.wasm
machine=(--display 1080x1920 --virgl "$virgl" --disk "$dir/android.img" --disk "$dir/data-1080-$image.img:cow")

case "$what" in
  exec)
    shot=(); [ -n "${2:-}" ] && shot=(--screenshot "$2")
    exec "$host" "$kernel" --restore "$dir/phone-1080-$cpus.snap" "${machine[@]}" --quiet ${shot[@]+"${shot[@]}"} --exec "${1:?a command}" ;;
  info)
    exec "$host" "$kernel" --restore "$dir/phone-1080-$cpus.snap" "${machine[@]}" --quiet --exec '
      uname -a; echo "nproc: $(nproc)"
      for p in ro.build.version.release ro.product.cpu.abi ro.lineage.version ro.build.fingerprint; do echo "$p: $(getprop $p)"; done
      service list | head -1; dumpsys SurfaceFlinger | grep -m1 activeMode' ;;
  demo|bench)
    exec python3 "$root/desktop/wasmdroid_drive.py" "$what" --cpus "$cpus" --dir "$dir" "$@" ;;
  boot)
    shot=(); [ -n "${1:-}" ] && shot=(--screenshot "$1")
    exec "$host" "$kernel" --cpus "$cpus" --mem 2048 "${machine[@]}" --timeout "${BOOT_TIMEOUT:-600}" ${shot[@]+"${shot[@]}"} \
      --cmdline "console=hvc0 rdinit=/init printk.devkmsg=on kwinput.touch=1$([ "$cpus" = 1 ] || echo ' kw.smp=boot') -- androidboot.hardware=virtio androidboot.selinux=permissive androidboot.verifiedbootstate=orange androidboot.lcd_density=480 androidboot.hwui_renderer=skiagl androidboot.nobootanim=1 androidboot.kw_look=light" \
      --exec 't=0; while [ "$(getprop sys.boot_completed)" != 1 ]; do sleep 0.2; done; echo "boot completed after $(cut -d" " -f1 /proc/uptime) s of guest uptime"' \
      --exec 'for i in $(seq 100); do dumpsys window | grep -q "mCurrentFocus=.*[lL]auncher" && break; sleep 0.2; done; sleep 3; echo "home after $(cut -d" " -f1 /proc/uptime) s"; nproc; getprop ro.build.version.release' ;;
  *) sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'; exit 2 ;;
esac
