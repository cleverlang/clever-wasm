#!/usr/bin/env python3
"""Tests of CleverBox's Hypervisor.framework mode: `out/cleverbox_hv --exec-mode hv` (jit/unkernel_hv.c).

    python3 tests/conformance/test_hv.py [--cpus 1 8 16] [--online] [--json FILE]

Boots the real Omarchy ARM64 image (tools/build_omarchy_rootfs.sh) on the kernel and initramfs of
tools/build_hv.sh and checks, for each number of vCPUs:
  * the machine: Linux arm64 on as many CPUs as asked, the Omarchy root, a ready mark in time;
  * the CPUs run in parallel (a busy loop on every vCPU takes about as long as on one);
  * the guest's exit status, --timeout and the shares over virtio-9p, read-only and read-write;
  * --net (jit/unkernel_net.c): a download from a server on this host's loopback, checked byte
    for byte, and no eth0 without it; with --online also https://example.com;
  * the signature: without com.apple.security.hypervisor the runner says so and stops;
  * --exec-mode wasm still runs unkernel.wasm, when a kernel bundle is there.
Skips on other hosts than macOS on Apple silicon, or without the runner, kernel or image.
"""
import argparse
import hashlib
import http.server
import json
import os
import platform
import re
import shutil
import socketserver
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "../.."))
CACHE = os.path.join(os.environ.get("XDG_CACHE_HOME") or os.path.expanduser("~/.cache"), "clever-wasm")
RUNNER = os.environ.get("CLEVERBOX_HV", f"{ROOT}/out/cleverbox_hv")
IMAGE = os.environ.get("OMARCHY_IMAGE", f"{CACHE}/omarchy/omarchy-arm64.erofs")
NEEDED = [RUNNER, f"{CACHE}/hv/Image", f"{CACHE}/hv/initrd.cpio.gz", IMAGE]
WASM_KERNELS = [os.environ.get("UNKERNEL_WASM"), f"{ROOT}/unkernel.wasm", f"{CACHE}/unkernel/unkernel.wasm",
                "/private/tmp/unkernel-inspect/npm-pkg/latest/package/dist/unkernel.wasm"]
BIG = bytes(hashlib.shake_256(b"hv").digest(24 << 20))
TROUBLE = r"BUG:|Oops|panic|segfault|cannot handle|unexpected exception|malformed"


class Web(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.send_response(200)
        self.send_header("Content-Length", str(len(BIG)))
        self.end_headers()
        self.wfile.write(BIG)

    def log_message(self, *args):
        pass


class Suite:
    def __init__(self, cpus):
        self.cpus = cpus
        self.boot_ms = []

    def run(self, cmd, *extra, timeout=120, mem=2048):
        p = subprocess.run([RUNNER, "--exec-mode", "hv", "--cpus", str(self.cpus), "--mem", str(mem), "--timeout", str(timeout),
                            "--disk", IMAGE, *extra, "--cmd", cmd], stdin=subprocess.DEVNULL, capture_output=True, text=True,
                           timeout=timeout + 30)
        out = p.stdout + p.stderr
        assert not re.search(TROUBLE, out), out[-1500:]
        if m := re.search(r"boot-to-prompt:\s+([\d.]+) ms", out):
            self.boot_ms.append(float(m[1]))
        return p.returncode, p.stdout, out

    def guest(self, cmd, *extra, **kw):
        code, stdout, out = self.run(cmd, *extra, **kw)
        assert code == 0, f"exit {code}\n{out[-1500:]}"
        return stdout

    def machine(self):
        """uname, nproc and the Omarchy root"""
        out = self.guest("uname -srm; nproc; . /etc/os-release; echo $ID; findmnt -no FSTYPE /; "
                         "grep -c ^processor /proc/cpuinfo")
        assert re.search(r"Linux \S+-cleverbox-hv aarch64", out), out
        assert re.search(rf"^{self.cpus}$", out, re.M), out
        assert "omarchy" in out and "overlay" in out, out

    def parallel(self):
        """a busy loop on every vCPU takes about as long as on one"""
        loop = "i=0; while [ $i -lt 400000 ]; do i=$((i+1)); done"
        cmd = (f"t0=$(date +%s%N); ({loop}); t1=$(date +%s%N); "
               f"for k in $(seq {self.cpus}); do ({loop}) & done; wait; t2=$(date +%s%N); "
               "echo one=$(( (t1-t0)/1000000 )) all=$(( (t2-t1)/1000000 ))")
        out = self.guest(cmd)
        one, all_ = map(int, re.search(r"one=(\d+) all=(\d+)", out).groups())
        speedup = self.cpus * one / max(all_, 1)
        print(f"     {self.cpus} loops: one {one} ms, all {all_} ms, {speedup:.1f}x of {self.cpus}")
        assert speedup >= (0.6 if self.cpus == 1 else 0.4 * self.cpus), f"one {one} ms, {self.cpus} at once {all_} ms"

    def status(self):
        """the command's exit status is the runner's, --timeout ends the machine with 124"""
        code, _, out = self.run("exit 7")
        assert code == 7, out[-800:]
        code, _, out = self.run("sleep 60", timeout=3)
        assert code == 124 and "timeout" in out, out[-800:]

    def shares(self):
        """--mount over virtio-9p: read-only and read-write"""
        with tempfile.TemporaryDirectory() as ro, tempfile.TemporaryDirectory() as rw:
            open(f"{ro}/hello.txt", "w").write("from the host\n")
            open(f"{ro}/big", "wb").write(BIG[: 3 << 20])
            out = self.guest("cat /mnt/ro/hello.txt; sha256sum /mnt/ro/big; touch /mnt/ro/x 2>&1; "
                             "echo from the guest > /mnt/rw/out.txt; mkdir /mnt/rw/d; head -c 1000000 /dev/zero > /mnt/rw/d/zero; "
                             "mv /mnt/rw/d/zero /mnt/rw/d/zero2; ls /mnt/rw/d",
                             "--mount", f"{ro}:/mnt/ro:ro", "--mount", f"{rw}:/mnt/rw")
            assert "from the host" in out and hashlib.sha256(BIG[: 3 << 20]).hexdigest() in out, out
            assert "Read-only file system" in out, out
            assert open(f"{rw}/out.txt").read() == "from the guest\n"
            assert os.path.getsize(f"{rw}/d/zero2") == 1000000 and not os.path.exists(f"{rw}/d/zero")
            assert not os.path.exists(f"{ro}/x")

    def network(self):
        """--net=host: a download from this host's loopback, byte for byte; no eth0 without --net"""
        server = socketserver.ThreadingTCPServer(("127.0.0.1", 0), Web)
        server.daemon_threads = True
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            port = server.server_address[1]
            out = self.guest(f"curl -fsS http://10.0.2.2:{port}/big | sha256sum; ip -color=never -o -4 addr show dev eth0", "--net=host")
            assert hashlib.sha256(BIG).hexdigest() in out, out
            assert "10.0.2.15/24" in out, out
        finally:
            server.shutdown()
        out = self.guest("ls /sys/class/net | tr '\\n' ,; echo")
        assert "eth0" not in out, out

    def online(self):
        """--net: https://example.com"""
        out = self.guest("curl -fsS https://example.com", "--net")
        assert "Example Domain" in out, out[-800:]


def signature():
    """the binary carries com.apple.security.hypervisor; without it the runner says so"""
    p = subprocess.run(["codesign", "-d", "--entitlements", "-", RUNNER], capture_output=True, text=True)
    assert "com.apple.security.hypervisor" in p.stdout + p.stderr, p.stdout + p.stderr
    with tempfile.TemporaryDirectory() as d:
        copy = f"{d}/cleverbox_hv"
        shutil.copy(RUNNER, copy)
        subprocess.run(["codesign", "-s", "-", "-f", copy], check=True, capture_output=True)
        p = subprocess.run([copy, "--cmd", "true", "--timeout", "10"], capture_output=True, text=True, timeout=60)
        assert p.returncode == 255 and "com.apple.security.hypervisor" in p.stderr, p.stderr[-800:]


def wasm_mode():
    """--exec-mode wasm runs unkernel.wasm on the cleverWASM JIT"""
    kernel = next((k for k in WASM_KERNELS if k and os.path.isfile(k)), None)
    if not kernel:
        return "skipped: no unkernel.wasm"
    p = subprocess.run([RUNNER, "--exec-mode", "wasm", kernel, "--timeout", "120", "--cmd", "uname -m"], stdin=subprocess.DEVNULL,
                       capture_output=True, text=True, timeout=300)
    assert p.returncode == 0 and "clever-unkernel stats" in p.stderr, (p.stdout + p.stderr)[-800:]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--cpus", type=int, nargs="*", default=[1, 8, 16])
    ap.add_argument("--online", action="store_true")
    ap.add_argument("--json")
    a = ap.parse_args()
    if sys.platform != "darwin" or platform.machine() != "arm64":
        print("SKIP: Hypervisor.framework needs macOS on Apple silicon")
        return 0
    missing = [p for p in NEEDED if not os.path.exists(p)]
    if missing:
        print(f"SKIP: missing {', '.join(missing)} (tools/build_hv.sh, tools/build_omarchy_rootfs.sh)")
        return 0
    cases = ["machine", "parallel", "status", "shares", "network"] + ["online"] * a.online
    failed = total = 0
    report = {}

    def check(label, test):
        nonlocal failed, total
        total += 1
        t = time.time()
        try:
            note = test()
            print(f"PASS {label}: {test.__doc__} ({time.time() - t:.1f}s){' ' + note if note else ''}", flush=True)
        except (AssertionError, subprocess.SubprocessError, ValueError, AttributeError) as e:
            failed += 1
            print(f"FAIL {label}: {test.__doc__}\n     {str(e)[-1500:]}", flush=True)

    check("signature", signature)
    for n in a.cpus:
        suite = Suite(n)
        for name in cases:
            check(f"{n} vCPU {name}", getattr(suite, name))
        if suite.boot_ms:
            b = sorted(suite.boot_ms)
            report[n] = {"boot_to_prompt_ms": {"min": b[0], "median": b[len(b) // 2], "max": b[-1], "runs": len(b)}}
            print(f"     {n} vCPU boot-to-prompt: min {b[0]:.1f} ms, median {b[len(b) // 2]:.1f} ms, max {b[-1]:.1f} ms ({len(b)} boots)")
    check("wasm mode", wasm_mode)
    print(f"== {total - failed}/{total} passed")
    if a.json:
        json.dump(report, open(a.json, "w"), indent=1)
    return failed != 0


if __name__ == "__main__":
    sys.exit(main())
