#!/usr/bin/env bash
# Run Geekbench 6 for Linux on ARM64 inside the Omarchy machine of clever-unkernel.
#
#   tools/run_omarchy_geekbench.sh [--net] [--cpus "1 4 8 16"] [--mem MIB] [--timeout S] [--out DIR] [--fetch-only]
#
# Geekbench is downloaded once to ~/.cache/clever-wasm/geekbench, checked against a pinned sha256,
# and shared with the guest read-only. It is never part of this repository.
#
# SCORES. Primate Labs' free build for Linux on ARM is a preview: it gets its scores by uploading
# each result to browser.geekbench.com, where ANYONE can see it. Hence three ways to run this:
#   --net        the guest gets a network, Geekbench uploads, and this prints its scores and
#                the address of the public result. Opt-in, because it publishes.
#   a licence    of Geekbench 6 Pro, in GEEKBENCH_EMAIL and GEEKBENCH_KEY: scores without an upload.
#   neither      every workload runs to its end, but Geekbench prints no score and exits with 255.
#                This script then reports how long each workload took: times, NOT scores.
set -euo pipefail
cd "$(dirname "$0")/.."
version=6.7.3
name=Geekbench-$version-LinuxARMPreview
sha256=b4fc07767290e4a57392ae31211a6bfb888e8f78a90bc289d1dfca366c7e140b
cache=${XDG_CACHE_HOME:-$HOME/.cache}/clever-wasm
image=${OMARCHY_IMAGE:-$cache/omarchy/omarchy-arm64.erofs}
kernel=${UNKERNEL_WASM:-/private/tmp/unkernel-inspect/npm-pkg/latest/package/dist/unkernel.wasm}
runner=${UNKERNEL_HOST:-out/unkernel_host}
cpus="1 4 8 16" mem=3500 timeout=7200 out=$cache/geekbench/results fetch=0 net=0
die() { echo "run_omarchy_geekbench: $*" >&2; exit 2; }
while (($#)); do
  case $1 in
    --cpus) cpus=${2:?}; shift ;;
    --mem) mem=${2:?}; shift ;;
    --timeout) timeout=${2:?}; shift ;;
    --out) out=${2:?}; shift ;;
    --fetch-only) fetch=1 ;;
    --net) net=1 ;;
    -h|--help) sed -n '2,/^set -euo/p' "$0" | sed '$d; s/^# \{0,1\}//'; exit 0 ;;
    *) die "unknown option $1" ;;
  esac
  shift
done

dir=$cache/geekbench
mkdir -p "$dir" "$out"
if [[ ! -x $dir/$name/geekbench6 ]]; then
  archive=$dir/$name.tar.gz
  [[ -f $archive ]] || { curl -fL --retry 3 -o "$archive.part" "https://cdn.geekbench.com/$name.tar.gz"; mv "$archive.part" "$archive"; }
  [[ $(shasum -a 256 "$archive" | cut -d' ' -f1) == "$sha256" ]] || die "$archive has another checksum than $name"
  tar -xzf "$archive" -C "$dir"
fi
[[ $fetch == 0 ]] || { echo "$dir/$name"; exit 0; }
[[ -x $runner ]] || die "no $runner: run tools/build_unkernel.sh"
[[ -f $kernel ]] || die "no kernel: set UNKERNEL_WASM"
[[ -f $image ]] || die "no $image: run tools/build_omarchy_rootfs.sh"

# The licence reaches the guest in a file, so that it shows on no command line and in no log.
private=$(mktemp -d)
trap 'rm -rf "$private"' EXIT
chmod 700 "$private"
if [[ -n ${GEEKBENCH_EMAIL:-} && -n ${GEEKBENCH_KEY:-} ]]; then
  printf 'mail=%q key=%q\n' "$GEEKBENCH_EMAIL" "$GEEKBENCH_KEY" >"$private/licence"
fi
cat >"$private/run" <<'GUEST'
# Geekbench keeps a licence next to its program: give it a folder that it can write to.
mkdir -p /run/geekbench && cd /run/geekbench && ln -sf /gb/*.plar . && cp /gb/geekbench* . 2>/dev/null
options=--cpu
if [ -e /sys/class/net/eth0 ]; then # better now than after half an hour
  /usr/lib/kw/net wait
  curl -s -o /dev/null --retry 3 --max-time 30 https://browser.geekbench.com/ || { echo "geekbench exit status 254: browser.geekbench.com does not answer"; exit; }
fi
if [ -f /private/licence ]; then
  . /private/licence
  ./geekbench6 --unlock "$mail" "$key" >/dev/null 2>&1 && options="--cpu --no-upload" || echo "Geekbench did not take the licence"
fi
./geekbench6 $options
echo "geekbench exit status $?"
GUEST

online=()
((!net)) || online=(--net)
for n in $cpus; do
  log=$out/geekbench-$version-${n}cpu.log
  echo "== $n CPUs (log: $log)"
  python3 -I - "$log" "${log%.log}.json" "$n" "$runner" "$kernel" --cpus "$n" --mem "$mem" --timeout "$timeout" --disk "$image" \
    --append omarchy.boot=text ${online[@]+"${online[@]}"} --mount "$dir/$name:/gb:ro" --mount "$private:/private:ro" --cmd "bash /private/run" <<'WATCH'
import ctypes, json, os, re, subprocess, sys, time

log, report, cpus, *command = sys.argv[1:]


class Usage(ctypes.Structure):  # struct rusage_info_v4
    _fields_ = [("uuid", ctypes.c_uint8 * 16)] + [(f"f{i}", ctypes.c_uint64) for i in range(64)]


def usage(pid):
    """CPU seconds and cycles of the sandbox so far (macOS), which other programs disturb less than time."""
    if sys.platform != "darwin":
        return 0.0, 0
    u, base = Usage(), (ctypes.c_uint32 * 2)()
    ctypes.CDLL("/usr/lib/libproc.dylib").proc_pid_rusage(pid, 4, ctypes.byref(u))
    ctypes.CDLL(None).mach_timebase_info(base)
    return (u.f0 + u.f1) * base[0] / base[1] / 1e9, u.f30


p = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
start, section, current, rows, scores, status, url = time.time(), "single", None, [], {}, None, None


def end():
    global current
    if current:
        name, t, (cpu, cycles) = current
        now = usage(p.pid)
        rows.append({"section": section, "workload": name, "seconds": round(time.time() - t, 2), "cpu_seconds": round(now[0] - cpu, 2),
                     "gcycles": round((now[1] - cycles) / 1e9, 1)})
        r = rows[-1]
        print(f"  {section:6}  {name:24} {r['seconds']:9.2f} s  {r['cpu_seconds']:9.2f} CPU s", flush=True)
    current = None


with open(log, "w") as f:
    for line in p.stdout:
        line = line.decode("utf8", "replace").rstrip()
        f.write(f"{time.time() - start:9.3f} {line}\n")
        f.flush()
        if m := re.search(r"Running (.+?)\s*$", line):
            end()
            current = (m[1], time.time(), usage(p.pid))
        elif line.strip() == "Multi-Core":
            end()
            section = "multi"
        elif m := re.search(r"(Single|Multi)-Core Score\s+(\d+)", line):
            end()
            scores[m[1].lower()] = int(m[2])
        elif m := re.search(r"(https://browser\.geekbench\.com/v6/cpu/\d+)\s*$", line):
            end()
            url = m[1]  # the other address, with a key, lets its reader claim the result: only in the log
        elif m := re.search(r"geekbench exit status (\d+)", line):
            end()
            status = int(m[1])
        elif re.search(r"Upload|requires|only available|did not take", line):
            end()
            print("  Geekbench: " + line.strip())
p.wait()
total = {s: round(sum(r["seconds"] for r in rows if r["section"] == s), 1) for s in ("single", "multi")}
count = {s: sum(r["section"] == s for r in rows) for s in ("single", "multi")}
with open(report, "w") as f:
    json.dump({"cpus": int(cpus), "scores": scores or None, "url": url, "geekbench_exit_status": status, "host_exit_status": p.returncode,
               "host_load": os.getloadavg(), "total_seconds": total, "workloads": rows}, f, indent=1)
print(f"  {count['single']} single-core workloads: {total['single']} s, {count['multi']} multi-core workloads: {total['multi']} s, "
      f"host load average {os.getloadavg()[2]:.0f}")
if url:
    print(f"  RESULT: {url}")
if scores:
    print(f"  SCORES: single-core {scores.get('single')}, multi-core {scores.get('multi')}")
elif url:
    print("  Geekbench shows this result's scores on that page only.")
elif count["multi"] >= 16:
    print("  No scores: this Geekbench build gives them only with --net or a Pro licence (see the top of this script).")
else:
    sys.exit(f"  incomplete: Geekbench exit status {status}, sandbox exit status {p.returncode}; see {log}")
WATCH
done
