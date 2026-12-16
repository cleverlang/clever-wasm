#!/usr/bin/env bash
# Run Geekbench 6 for Linux on ARM64 in the Omarchy machine on Hypervisor.framework (out/cleverbox_hv).
#
#   tools/run_omarchy_hv_geekbench.sh [--cpus "8 16"] [--mem MIB] [--timeout S] [--out DIR]
#
# The machine boots the same Omarchy image as tools/run_omarchy_geekbench.sh (the wasm mode) and
# reaches Primate Labs' server through --net (jit/unkernel_net.c). Geekbench's free Linux/ARM
# build is a preview: it computes its scores only online and publishes each result on
# browser.geekbench.com. This script prints the scores and the result's URL, and writes them to
# DIR/geekbench-hv-NCPU.json next to the full log. Geekbench comes from
# tools/run_omarchy_geekbench.sh --fetch-only (pinned sha256), cached outside the repository.
set -euo pipefail
cd "$(dirname "$0")/.."
cache=${XDG_CACHE_HOME:-$HOME/.cache}/clever-wasm
runner=${CLEVERBOX_HV:-out/cleverbox_hv}
image=${OMARCHY_IMAGE:-$cache/omarchy/omarchy-arm64.erofs}
cpus="8 16" mem=12288 timeout=1800 out=$cache/geekbench/results-hv
die() { echo "run_omarchy_hv_geekbench: $*" >&2; exit 2; }
while (($#)); do
  case $1 in
    --cpus) cpus=${2:?}; shift ;;
    --mem) mem=${2:?}; shift ;;
    --timeout) timeout=${2:?}; shift ;;
    --out) out=${2:?}; shift ;;
    -h|--help) sed -n '2,/^set -euo/p' "$0" | sed '$d; s/^# \{0,1\}//'; exit 0 ;;
    *) die "unknown option $1" ;;
  esac
  shift
done
[[ -x $runner ]] || die "no $runner: run tools/build_hv.sh"
[[ -f $image ]] || die "no $image: run tools/build_omarchy_rootfs.sh"
gb=$(bash tools/run_omarchy_geekbench.sh --fetch-only)
mkdir -p "$out"

# Geekbench keeps its licence and state next to the program: run a copy in a writable folder.
# Its workload archives are copied too (to RAM), so that the run reads nothing from the host.
guest='mkdir -p /run/geekbench && cd /run/geekbench && cp /gb/*.plar /gb/geekbench6 /gb/geekbench_aarch64 . && sync
./geekbench6 --cpu
echo "geekbench exit status $?"'

for n in $cpus; do
  log=$out/geekbench-hv-${n}cpu.log
  echo "== $n vCPUs on Hypervisor.framework (log: $log)"
  start=$(python3 -c 'import time; print(time.time())')
  set +e
  "$runner" --exec-mode hv --cpus "$n" --mem "$mem" --timeout "$timeout" --disk "$image" --net \
    --mount "$gb:/gb:ro" --cmd "$guest" >"$log" 2>&1
  status=$?
  set -e
  python3 -I - "$log" "${log%.log}.json" "$n" "$status" "$start" <<'REPORT'
import json, os, re, sys, time
log, report, cpus, status, start = sys.argv[1:]
text = open(log, encoding="utf8", errors="replace").read()
scores = {k.lower(): int(v) for k, v in re.findall(r"(Single|Multi)-Core Score\s+(\d+)", text)}
url = re.search(r"https://browser\.geekbench\.com/v6/cpu/\d+(?!/claim)", text)
boot = re.search(r"boot-to-prompt:\s+([\d.]+) ms", text)
rss = re.search(r"peak RSS:\s+([\d.]+) MiB", text)
gb = re.search(r"geekbench exit status (\d+)", text)
r = {"exec_mode": "hv", "cpus": int(cpus), "scores": scores or None, "url": url[0] if url else None,
     "geekbench_exit_status": int(gb[1]) if gb else None, "host_exit_status": int(status),
     "boot_to_prompt_ms": float(boot[1]) if boot else None, "peak_rss_mib": float(rss[1]) if rss else None,
     "wall_seconds": round(time.time() - float(start), 1), "host_load": os.getloadavg()}
json.dump(r, open(report, "w"), indent=1)
print(f"  wall {r['wall_seconds']} s, boot-to-prompt {r['boot_to_prompt_ms']} ms, peak RSS {r['peak_rss_mib']} MiB")
if scores and url:
    print(f"  SCORES: single-core {scores.get('single')}, multi-core {scores.get('multi')}   {url[0]}")
else:
    sys.exit(f"  no scores: Geekbench exit status {r['geekbench_exit_status']}, host exit status {status}; see {log}")
REPORT
done
