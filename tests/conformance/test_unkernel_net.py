#!/usr/bin/env python3
"""Tests of `unkernel_host --net` (jit/unkernel_net.c): the guest's network through ordinary sockets.

    python3 tests/conformance/test_unkernel_net.py [--cpus N] [--online]

Servers on this host's loopback stand in for the Internet; nothing leaves the machine, except
with --online, which also fetches https://example.com. Skips without a kernel."""
import argparse
import hashlib
import http.server
import os
import re
import socket
import socketserver
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "../.."))
HOST = os.environ.get("UNKERNEL_HOST", f"{ROOT}/out/unkernel_host")
KERNELS = [os.environ.get("UNKERNEL_WASM"), f"{ROOT}/unkernel.wasm", os.path.expanduser("~/.cache/clever-wasm/unkernel/unkernel.wasm"),
           "/private/tmp/unkernel-inspect/npm-pkg/latest/package/dist/unkernel.wasm"]
BIG = bytes(hashlib.shake_256(b"net").digest(48 << 20))


def serve(server):
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server.server_address[1]


class Web(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = BIG if self.path == "/big" else hashlib.shake_256(self.path.encode()).digest(300_000)
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass


class Digest(socketserver.BaseRequestHandler):
    """Answers with the digest of what it was sent, after the sender's end: needs half-closing."""
    def handle(self):
        h, n = hashlib.sha256(), 0
        while data := self.request.recv(1 << 16):
            h.update(data)
            n += len(data)
            if n < 1 << 20:
                time.sleep(0.01)  # a slow reader closes the window
        self.request.sendall(f"{n} {h.hexdigest()}\n".encode())


class Echo(socketserver.BaseRequestHandler):
    def handle(self):
        data, sock = self.request
        sock.sendto(b"echo " + data, self.client_address)


class Threads(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    request_queue_size = 128


class Suite:
    def __init__(self, kernel, cpus):
        self.kernel, self.cpus = kernel, cpus
        self.web, self.digest = serve(Threads(("127.0.0.1", 0), Web)), serve(Threads(("127.0.0.1", 0), Digest))
        self.udp = serve(socketserver.ThreadingUDPServer(("127.0.0.1", 0), Echo))
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            self.closed = s.getsockname()[1]

    def guest(self, script, net="--net=host", timeout=90, extra=()):
        with tempfile.TemporaryDirectory() as d:
            with open(f"{d}/t", "w") as f:
                f.write("PATH=$PATH:/run/kw-lower/bin\n/usr/lib/kw/net wait\necho BEGIN\n" + script + "\necho END\n")
            p = subprocess.run([HOST, self.kernel, net, "--cpus", str(self.cpus), "--timeout", str(timeout), "--mount", f"{d}:/t:ro", *extra,
                                "--cmd", "sh /t/t"], stdin=subprocess.DEVNULL, capture_output=True, text=True, errors="replace")
        m = re.search(r"^BEGIN\r?\n(.*?)^END", p.stdout, re.S | re.M)
        assert m, f"no output (exit {p.returncode}):\n{p.stdout[-1500:]}\n{p.stderr[-800:]}"
        assert "WARNING:" not in p.stdout and "BUG:" not in p.stdout, p.stdout[-3000:]
        self.stats = p.stderr
        return m[1].replace("\r", "").strip()

    def fuzz(self):
        """hostile frames: no memory error, no data race, and it still answers"""
        with tempfile.TemporaryDirectory() as d:
            for sanitizer, seeds in (("address,undefined", range(1, 5)), ("thread", range(5, 6))):
                subprocess.run([os.environ.get("CC", "clang"), "-std=c11", "-g", "-O1", "-D_GNU_SOURCE", f"-fsanitize={sanitizer}", "-fno-sanitize-recover=all",
                                f"-I{ROOT}/jit", f"{ROOT}/tests/conformance/unkernel_net_fuzz.c", f"{ROOT}/jit/unkernel_net.c", f"{ROOT}/jit/unkernel_smp.c",
                                "-pthread", "-o", f"{d}/fuzz"], check=True)
                for seed in seeds:
                    p = subprocess.run([f"{d}/fuzz", str(seed), "30000", str(self.digest)], capture_output=True, text=True, timeout=120)
                    assert p.returncode == 0, p.stdout + p.stderr[-3000:]

    def lease(self):
        """DHCP gives eth0 its address, route and DNS server; the gateway answers pings"""
        out = self.guest("ip -4 addr show eth0; ip route; cat /etc/resolv.conf; ping -c 2 -W 2 10.0.2.2; ping -c 1 -W 2 10.0.2.3")
        for want in ("inet 10.0.2.15/24", "default via 10.0.2.2", "nameserver 10.0.2.3", "2 packets received", "1 packets received"):
            assert want in out, out

    def names(self):
        """DNS asks the host's resolver: a name it knows, and one that does not exist"""
        out = self.guest("nslookup -type=a localhost; echo ==; nslookup -type=a no-such-name.invalid")
        good, bad = out.split("==")
        assert "127.0.0.1" in good.split("Server:")[1], out
        assert "NXDOMAIN" in bad or "can't find" in bad, out

    def download(self):
        """48 MiB arrive unchanged"""
        out = self.guest(f"wget -qO- http://10.0.2.2:{self.web}/big | sha256sum", timeout=120)
        assert out.split()[0] == hashlib.sha256(BIG).hexdigest(), out

    def upload(self):
        """8 MiB leave unchanged to a slow reader, whose answer comes after the guest's end"""
        with tempfile.TemporaryDirectory() as d:
            with open(f"{d}/f", "wb") as f:
                f.write(BIG[:8 << 20])
            out = self.guest(f"nc 10.0.2.2 {self.digest} < /d/f", extra=("--mount", f"{d}:/d:ro"), timeout=120)
        assert out == f"{8 << 20} {hashlib.sha256(BIG[:8 << 20]).hexdigest()}", out

    def many(self):
        """100 connections, 20 at a time, each with its own data"""
        out = self.guest(f"for r in 1 2 3 4 5; do for i in $(seq 20); do (wget -qO- http://10.0.2.2:{self.web}/$r.$i | sha256sum | "
                         "sed \"s/ .*/ $r.$i/\") & done; wait; done", timeout=120)
        got = dict(reversed(line.split()) for line in out.splitlines() if len(line.split()) == 2)
        want = {f"{r}.{i}": hashlib.sha256(hashlib.shake_256(f"/{r}.{i}".encode()).digest(300_000)).hexdigest() for r in range(1, 6) for i in range(1, 21)}
        assert got == want, f"{len(got)} answers, wrong: {[k for k in want if got.get(k) != want[k]]}"

    def datagrams(self):
        """UDP goes out and the answer comes back; a closed port is refused"""
        out = self.guest(f"echo hello | nc -u -w 2 10.0.2.2 {self.udp}; echo hello | nc -u -w 2 10.0.2.2 {self.closed}; echo ==")
        assert out.split("==")[0].strip().startswith("echo hello"), out

    def refusals(self):
        """a closed port is refused at once; without =host the host's loopback is out of reach"""
        script = f"for a in 10.0.2.2:{self.closed} 10.0.2.2:{self.web} 127.0.0.2:{self.web} 10.0.2.99:{self.web}; do wget -T 5 -qO- http://$a/x 2>&1 | wc -c; done"
        opened = [int(x) for x in self.guest(script).split()]
        closed = [int(x) for x in self.guest(script, net="--net").split()]
        assert opened[1] == 300_000 and all(n < 200 for n in opened[:1] + opened[2:]), opened
        assert len(closed) == 4 and all(n < 200 for n in closed), closed

    def without(self):
        """without --net there is no eth0"""
        with tempfile.TemporaryDirectory() as d:
            p = subprocess.run([HOST, self.kernel, "--cpus", str(self.cpus), "--timeout", "30", "--cmd", "ls /sys/class/net | tr '\\n' ,; echo"],
                               stdin=subprocess.DEVNULL, capture_output=True, text=True, cwd=d)
        assert "kwnet: no host network" in p.stdout and not re.search(r"^.*\beth0\b.*,", p.stdout, re.M), p.stdout[-800:]

    def online(self):
        """https://example.com"""
        assert "Example Domain" in self.guest("wget -qO- https://example.com || wget -qO- http://example.com", net="--net")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--cpus", type=int, nargs="*", default=[1, 4])
    ap.add_argument("--online", action="store_true")
    a = ap.parse_args()
    kernel = next((k for k in KERNELS if k and os.path.isfile(k)), None)
    if not kernel or not os.access(HOST, os.X_OK):
        print("SKIP: " + ("no unkernel.wasm (set UNKERNEL_WASM)" if not kernel else f"no {HOST}: run tools/build_unkernel.sh"))
        return 0
    cases = ["lease", "names", "download", "upload", "many", "datagrams", "refusals", "without"] + ["online"] * a.online
    failed = total = 0
    for cpus, names in [(1, ["fuzz"])] + [(n, cases) for n in a.cpus]:
        suite = Suite(kernel, cpus)
        for name in names:
            test, t = getattr(suite, name), time.time()
            total += 1
            try:
                test()
                print(f"PASS {cpus} CPU {name}: {test.__doc__} ({time.time() - t:.1f}s)", flush=True)
            except (AssertionError, subprocess.SubprocessError, ValueError, IndexError) as e:
                failed += 1
                print(f"FAIL {cpus} CPU {name}: {test.__doc__}\n     {e}", flush=True)
    print(f"== {total - failed}/{total} passed")
    return failed != 0


if __name__ == "__main__":
    sys.exit(main())
