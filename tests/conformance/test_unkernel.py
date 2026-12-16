#!/usr/bin/env python3
"""End-to-end suite for the clever-unkernel runner (out/unkernel_host): real Linux in a sandbox.

Every case boots or restores the real kernel bundle and checks what the guest printed, what
changed on the host, and the exit status:
  * cold start (empty cache) and warm start (cached native code) give the same output;
  * a damaged, foreign or unsafe cache is rejected or rebuilt, never run;
  * snapshots restore, in separate processes and N at a time, without sharing any state;
  * mounts read and write, honour :ro, and never lead outside the shared folder;
  * the interactive shell passes Ctrl+C and window sizes, and gives the terminal back;
  * with --cpus N the SMP kernel really runs N CPUs.

usage: test_unkernel.py [--bin out/unkernel_host] [--kernel unkernel.wasm] [-k NAME] [--json FILE] [--require]

The kernel is looked for in $UNKERNEL_WASM and where tools/clever_unkernel.sh looks. Without it
(or the runner) the suite is skipped; --require turns that into a failure.
"""
import argparse
import fcntl
import hashlib
import json
import os
import re
import select
import shutil
import signal
import stat
import struct
import subprocess
import sys
import tempfile
import termios
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
STATE = os.path.join(os.environ.get("XDG_CACHE_HOME") or os.path.expanduser("~/.cache"), "clever-wasm", "unkernel")
KERNELS = [os.environ.get("UNKERNEL_WASM"), f"{ROOT}/unkernel.wasm", f"{ROOT}/out/unkernel.wasm",
           f"{STATE}/unkernel.wasm", f"{ROOT}/node_modules/unkernel/dist/unkernel.wasm",
           "/private/tmp/unkernel-inspect/npm-pkg/latest/package/dist/unkernel.wasm"]
UUID = r"[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}"
PROMPT = "~ # "
MARK = "echo mark-$((6*7)); "  # the echoed command line wraps, so output is found by this
TROUBLE = r"BUG:|Oops|stall(ed|s)\b|panic|WARNING:"


class Run:
    def __init__(self, rc, out, err, seconds):
        self.rc, self.out, self.err, self.seconds = rc, out, err, seconds

    def ok(self):
        assert self.rc == 0, f"exit {self.rc}\n{self.out[-1500:]}\n{self.err[-1500:]}"
        return self

    def guest(self):
        """What the command printed (see MARK): the text up to the next prompt."""
        text = self.out.replace("\r", "")
        at = text.find("\nmark-42\n")
        assert at >= 0, f"the command did not run\n{text[-1500:]}"
        return re.split(r"\n?[^\n]*" + re.escape(PROMPT), text[at + 9:])[0].strip()

    def stat(self, pattern):
        m = re.search(pattern, self.err)
        assert m, f"no /{pattern}/ in\n{self.err[-1500:]}"
        return float(m.group(1))


class Suite:
    def __init__(self, binary, kernel, tmp):
        self.bin, self.kernel, self.tmp = binary, kernel, tmp
        self.cache = os.path.join(tmp, "cache")
        self.snap = os.path.join(tmp, "prompt.snap")
        self.numbers = {}

    def argv(self, *args, cache=None):
        return [self.bin, self.kernel, "--cache-dir", cache or self.cache, "--timeout", "60", *args]

    def run(self, *args, cache=None, stdin=None, env=None, timeout=120):
        t = time.monotonic()
        p = subprocess.run(self.argv(*args, cache=cache), input=stdin, capture_output=True, timeout=timeout,
                           env={**os.environ, **(env or {})})
        return Run(p.returncode, p.stdout.decode(errors="replace"), p.stderr.decode(errors="replace"), time.monotonic() - t)

    def snapshot(self):
        if not os.path.exists(self.snap):
            self.run("--snapshot", self.snap).ok()
        return self.snap

    def folder(self, name):
        d = os.path.join(self.tmp, name)
        shutil.rmtree(d, ignore_errors=True)
        os.makedirs(d)
        return d

    # ---------------------------------------------------------------- boot and cache

    def test_cold_then_warm(self):
        """cold start, then warm starts with the same output"""
        cache = os.path.join(self.tmp, "fresh")
        cmd = MARK + "uname -a; nproc; ls /; busybox | head -1; echo $((6*7)) | sha256sum"
        cold = self.run("--cmd", cmd, cache=cache).ok()
        assert "cold" in cold.err and re.search(r"^Linux \S+ 7\.\d+.*(aarch64|Linux)", cold.out, re.M), cold.out[-800:]
        assert "reboot: Power down" in cold.out
        assert stat.S_IMODE(os.stat(cache).st_mode) & 0o022 == 0
        warm = [self.run("--cmd", cmd, cache=cache).ok() for _ in range(3)]
        for w in warm:
            assert "warm" in w.err, w.err
            assert w.guest() == cold.guest(), "warm output differs from cold output"
        self.numbers["cold_engine_ready_ms"] = cold.stat(r"engine ready:\s+([\d.]+)")
        self.numbers["warm_engine_ready_ms"] = min(w.stat(r"engine ready:\s+([\d.]+)") for w in warm)
        self.numbers["warm_boot_to_prompt_ms"] = min(w.stat(r"boot-to-prompt:\s+([\d.]+)") for w in warm)
        assert self.numbers["warm_engine_ready_ms"] * 20 < self.numbers["cold_engine_ready_ms"]

    def test_no_cache_and_copied_code(self):
        """--no-cache, and the fallback that copies the cached code"""
        empty = os.path.join(self.tmp, "untouched")
        r = self.run("--no-cache", "--cmd", "echo nc-$((40+2))", cache=empty).ok()
        assert "nc-42" in r.out and not os.path.exists(empty)
        self.run("--cmd", "true").ok()
        r = self.run("--cmd", "echo cp-$((40+2))", env={"CW_UNK_COPY_CODE": "1"}).ok()
        assert "cp-42" in r.out and "warm" in r.err

    def test_damaged_cache(self):
        """truncated, edited and mismatched cache files are rebuilt, not run"""
        cache = os.path.join(self.tmp, "damaged")
        self.run("--cmd", "true", cache=cache).ok()

        def files(ext):
            return [os.path.join(cache, f) for f in os.listdir(cache) if f.endswith(ext)]

        def flip(path, at):
            with open(path, "r+b") as f:
                f.seek(at)
                b = f.read(1)
                f.seek(at)
                f.write(bytes([b[0] ^ 0xFF]))
        damage = {
            "header edited": lambda: flip(files(".image")[0], 100),
            "image truncated": lambda: os.truncate(files(".image")[0], 4096),
            "image empty": lambda: os.truncate(files(".image")[0], 0),
            "code truncated": lambda: os.truncate(files(".code")[0], 1 << 20),
            "code missing": lambda: os.unlink(files(".code")[0]),
            "digest index garbage": lambda: open(files(".digest")[0], "wb").write(b"x" * 64),
        }
        for what, do in damage.items():
            do()
            r = self.run("--cmd", "echo ok-$((1+1))", cache=cache)
            assert r.rc == 0 and "ok-2" in r.out, f"{what}: exit {r.rc} {r.err[-600:]}"
        r = self.run("--cmd", "echo ok-$((1+1))", cache=cache).ok()
        assert "warm" in r.err, "the rebuilt cache is not used"

    def test_concurrent_cold_start(self):
        """processes that start together with an empty cache compile once and all run"""
        cache = os.path.join(self.tmp, "race")
        ps = [subprocess.Popen(self.argv("--cmd", f"echo racer-$(({i}+100))", cache=cache), stdin=subprocess.DEVNULL,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE) for i in range(6)]
        done = [(p, *p.communicate(timeout=120)) for p in ps]
        for i, (p, out, err) in enumerate(done):
            assert p.returncode == 0 and f"racer-{i + 100}".encode() in out, f"{i}: exit {p.returncode} {err[-500:]!r}"
        cold = sum(b"code cache:     cold" in err for _, _, err in done)
        assert cold == 1, f"{cold} processes compiled"
        assert sorted(f.rsplit(".", 1)[-1] for f in os.listdir(cache)) == ["code", "digest", "image", "lock"], os.listdir(cache)

    def test_unsafe_cache_dir(self):
        """a cache folder other users can write to is not trusted"""
        cache = os.path.join(self.tmp, "open")
        self.run("--cmd", "true", cache=cache).ok()
        os.chmod(cache, 0o777)
        r = self.run("--cmd", "echo ok-$((1+1))", cache=cache)
        assert "warm" not in r.err, "loaded native code from a world-writable folder"

    def test_exit_statuses(self):
        """timeout is 124, bad usage and bad kernels fail cleanly"""
        p = subprocess.run([self.bin, self.kernel, "--cache-dir", self.cache, "--timeout", "1", "--cmd", "sleep 30"],
                           capture_output=True, timeout=30)
        assert p.returncode == 124, p.returncode
        p = subprocess.run([self.bin, self.kernel, "--cache-dir", self.cache, "--timeout", "1", "--cmd", "while :; do :; done"],
                           capture_output=True, timeout=30)
        assert p.returncode == 124, f"busy guest: {p.returncode}"
        bad = os.path.join(self.tmp, "bad.wasm")
        with open(self.kernel, "rb") as f, open(bad, "wb") as g:
            g.write(f.read(100000))
        for argv in ([self.bin, bad, "--cmd", "true"], [self.bin, "/nonexistent"], [self.bin, self.kernel, "--bogus"],
                     [self.bin, self.kernel, "--restore", bad, "--cmd", "true"]):
            p = subprocess.run(argv + ["--cache-dir", self.cache] * (argv[-1] != "--bogus"), capture_output=True, timeout=60)
            assert 0 < p.returncode <= 255 and p.stderr, f"{argv[1:]}: exit {p.returncode}"

    def test_piped_input(self):
        """commands on standard input, then end of file"""
        r = self.run(stdin=b"echo piped-$((6*7))\necho second-$((2+2))\n").ok()
        assert "piped-42" in r.out and "second-4" in r.out and "Power down" in r.out

    # ---------------------------------------------------------------- snapshots

    def test_snapshot_restore(self):
        """snapshot to a file, restore it several times"""
        cmd = MARK + "cat /proc/sys/kernel/random/uuid; date +%s; uname -r; echo n > /tmp/mark; echo /tmp/*"
        snap = self.snapshot()
        before = open(snap, "rb").read()
        assert stat.S_IMODE(os.stat(snap).st_mode) & 0o077 == 0, "a snapshot holds guest memory: keep it private"
        seen = set()
        for _ in range(4):
            r = self.run("--restore", snap, "--cmd", cmd).ok()
            uuid, date, release, *files = r.guest().split("\n")
            assert re.fullmatch(UUID, uuid), uuid
            assert abs(int(date) - time.time()) < 5, f"guest clock {date}"
            assert files == ["/tmp/mark"], files
            seen.add(uuid)
        assert len(seen) == 4, "restored machines share random numbers"
        assert open(snap, "rb").read() == before, "restoring changed the snapshot"
        self.numbers["restore_ms"] = r.stat(r"restore:\s+([\d.]+)")

    def test_snapshot_damaged(self):
        """truncated, edited or foreign snapshots are refused"""
        data = open(self.snapshot(), "rb").read()
        bad = os.path.join(self.tmp, "bad.snap")
        for what, d in {"empty": b"", "truncated": data[:len(data) // 2], "header": data[:9] + b"\xff" * 16 + data[25:]}.items():
            with open(bad, "wb") as f:
                f.write(d)
            r = self.run("--restore", bad, "--cmd", "true")
            assert r.rc not in (0, 124) and r.rc > 0 and r.err, f"{what}: exit {r.rc}"

    def parallel(self, n, *args):
        cmd = "echo {} > /tmp/me; cat /proc/sys/kernel/random/uuid; i=0; while [ $i -lt 3000 ]; do i=$((i+1)); done; echo me=$(cat /tmp/me) i=$i n=$(ls /tmp | wc -l)"
        r = self.run("--fork", str(n), "--cmd", cmd, *args).ok()
        out = r.out.replace("\r", "")
        uuids = re.findall(rf"^\[(\d+)\] ({UUID})$", out, re.M)
        assert sorted(int(i) for i, _ in uuids) == list(range(n)), out[-1500:]
        assert len({u for _, u in uuids}) == n, "sandboxes share random numbers"
        for i in range(n):
            assert re.search(rf"^\[{i}\] me={i} i=3000 n=1$", out, re.M), f"sandbox {i} saw another's files\n{out[-1500:]}"
        return r

    def test_parallel(self):
        """4 sandboxes at once, isolated from each other"""
        for _ in range(3):
            self.parallel(4)

    def test_parallel_many(self):
        """32 sandboxes at once from a snapshot file"""
        self.parallel(32, "--restore", self.snapshot())

    # ---------------------------------------------------------------- mounts

    def test_mount_read_write(self):
        """files, folders, renames and big files through a mount"""
        d = self.folder("rw")
        blob = os.urandom(3_000_001)
        open(f"{d}/blob", "wb").write(blob)
        open(f"{d}/hello txt", "w").write("from the host\n")
        cmd = ("cd /mnt/h && cat 'hello txt' && sha256sum < blob && cp blob copy && mkdir -p a/b && echo guest > a/b/new && "
               "mv a/b/new a/moved && echo more >> a/moved && ln -s moved a/link && rm 'hello txt' && rmdir a/b && chmod 600 copy && sync; echo rc=$?")
        for extra in ([], ["--restore", self.snapshot()]):
            if extra:
                shutil.rmtree(f"{d}/a")
                os.unlink(f"{d}/copy")
                open(f"{d}/hello txt", "w").write("from the host\n")
            r = self.run("--mount", f"{d}:/mnt/h", "--cmd", cmd, *extra).ok()
            assert "from the host" in r.out and hashlib.sha256(blob).hexdigest() in r.out and "rc=0" in r.out, r.out[-1500:]
            assert open(f"{d}/copy", "rb").read() == blob
            assert stat.S_IMODE(os.stat(f"{d}/copy").st_mode) == 0o600
            assert open(f"{d}/a/moved").read() == "guest\nmore\n"
            assert os.readlink(f"{d}/a/link") == "moved"
            assert sorted(os.listdir(d)) == ["a", "blob", "copy"] and sorted(os.listdir(f"{d}/a")) == ["link", "moved"]

    def test_mount_read_only(self):
        """:ro refuses every change, also after the guest remounts"""
        d = self.folder("ro")
        open(f"{d}/f", "w").write("keep\n")
        os.makedirs(f"{d}/sub")
        before = os.stat(f"{d}/f")
        tries = ["echo x > f", "echo x >> f", "echo x > new", "rm f", "mv f g", "mkdir n", "rmdir sub", "ln -s f l",
                 "ln f hard", "chmod 777 f", "truncate -s 0 f", "touch -d 2001-01-01 f"]
        cmd = MARK + "cd /mnt/h; cat f; mount -o remount,rw /mnt/h; " + "; ".join(f"({t}) 2>/dev/null && echo BAD-{i}" for i, t in enumerate(tries)) + "; echo end"
        r = self.run("--mount", f"{d}:/mnt/h:ro", "--cmd", cmd).ok()
        body = r.guest()
        assert "keep" in body and "end" in body and not re.search(r"^BAD-", body, re.M), body
        after = os.stat(f"{d}/f")
        assert open(f"{d}/f").read() == "keep\n" and sorted(os.listdir(d)) == ["f", "sub"]
        assert (after.st_mode, after.st_mtime, after.st_nlink) == (before.st_mode, before.st_mtime, before.st_nlink)

    def test_mount_escapes(self):
        """no path, link or device leads outside the shared folder"""
        base = self.folder("jail")
        d = f"{base}/share"
        os.makedirs(f"{d}/dir")
        secret = f"{base}/secret"
        open(secret, "w").write("TOPSECRET\n")
        os.makedirs(f"{base}/outside")
        os.symlink(secret, f"{d}/abs")
        os.symlink("../secret", f"{d}/rel")
        os.symlink("../outside", f"{d}/dirlink")
        os.symlink("/etc", f"{d}/etc")
        os.mkfifo(f"{d}/fifo")
        cmd = ("cd /mnt/h; cat abs; cat rel; cat ../secret; cat dir/../../secret; cat etc/master.passwd; echo w > dirlink/w; echo w > rel; "
               "ln -s ../../secret dir/l; cat dir/l; echo w > dir/l; ln -s ../outside made; echo w > made/w; mkdir made/x; "
               "mknod dev c 1 3; timeout 2 cat fifo; mv dir ../moved; ls -la / | grep -c secret; echo end")
        r = self.run("--mount", f"{d}:/mnt/h", "--cmd", cmd).ok()
        assert "TOPSECRET" not in r.out and re.search(r"^end", r.out, re.M), r.out[-1500:]
        assert open(secret).read() == "TOPSECRET\n"
        assert sorted(os.listdir(base)) == ["outside", "secret", "share"] and os.listdir(f"{base}/outside") == []
        assert not os.path.exists(f"{d}/dev") or stat.S_ISREG(os.lstat(f"{d}/dev").st_mode)

    def test_mount_errors(self):
        """bad mount arguments are reported before the guest starts"""
        f = os.path.join(self.tmp, "plain")
        open(f, "w").close()
        for spec in (f"{self.tmp}/missing:/mnt/h", f"{f}:/mnt/h", f"{self.tmp}", f"{self.tmp}:relative", f"{self.tmp}:/mnt/h:rx",
                     f"{self.tmp}:/mnt/a'b", f"{self.tmp}:/mnt/../etc"):
            r = self.run("--mount", spec, "--cmd", "true")
            assert r.rc not in (0, 124) and r.err and "Power down" not in r.out, f"{spec}: exit {r.rc}"
        r = self.run("--mount", f"{self.tmp}:/mnt/$(reboot) x;y", "--cmd", MARK + "ls /mnt").ok()
        assert "$(reboot) x;y" in r.guest(), "the guest path is not taken literally"

    # ---------------------------------------------------------------- terminal

    def shell(self, end, *args):
        """Drive --shell on a pseudo terminal. A helper holds the terminal's session, so that its
        settings can still be read after the runner is gone."""
        master, tty = os.openpty()
        fcntl.ioctl(tty, termios.TIOCSWINSZ, struct.pack("HHHH", 33, 101, 0, 0))

        def settings():
            t = termios.tcgetattr(tty)
            t[3] &= ~getattr(termios, "PENDIN", 0)  # macOS sets it itself whenever a terminal leaves raw mode
            return t
        before = settings()
        rfd, wfd = os.pipe()
        helper = os.fork()
        if helper == 0:
            os.setsid()
            fcntl.ioctl(tty, termios.TIOCSCTTY, 0)
            p = subprocess.Popen(self.argv("--shell", *args), stdin=tty, stdout=tty, stderr=tty)
            os.write(wfd, struct.pack("i", p.pid))
            rc = p.wait()
            os.write(wfd, struct.pack("i?", rc, settings() == before))
            time.sleep(60)
            os._exit(0)
        seen = b""

        def expect(pattern, seconds=20):
            nonlocal seen
            stop = time.monotonic() + seconds
            while time.monotonic() < stop:
                m = re.search(pattern, seen)
                if m:
                    seen = seen[m.end():]
                    return m
                if select.select([master], [], [], 0.05)[0]:
                    seen += os.read(master, 65536)
            raise AssertionError(f"no /{pattern}/ from the shell, got {seen[-500:]!r}")
        try:
            pid = struct.unpack("i", os.read(rfd, 4))[0]
            expect(rb"~ # ")
            assert not termios.tcgetattr(tty)[3] & (termios.ICANON | termios.ECHO | termios.ISIG), "not in raw mode"
            os.write(master, b"stty size\r")
            assert expect(rb"\n(\d+ \d+)\r").group(1) == b"33 101"
            fcntl.ioctl(tty, termios.TIOCSWINSZ, struct.pack("HHHH", 50, 140, 0, 0))
            os.kill(pid, signal.SIGWINCH)
            time.sleep(0.3)
            os.write(master, b"stty size\r")
            assert expect(rb"\n(\d+ \d+)\r").group(1) == b"50 140", "window size not passed on"
            os.write(master, b"sleep 100\r")
            time.sleep(0.3)
            os.write(master, b"\x03")
            expect(rb"\^C[\s\S]*~ # ", 5)
            end(lambda b: os.write(master, b), pid)
            stop = time.monotonic() + 15
            while not select.select([rfd], [], [], 0)[0]:
                assert time.monotonic() < stop, "the runner did not end"
                if select.select([master], [], [], 0.05)[0]:
                    os.read(master, 65536)
            rc, restored = struct.unpack("i?", os.read(rfd, 5))
            assert restored, "terminal settings not restored"
            return rc
        finally:
            os.kill(helper, signal.SIGKILL)
            os.waitpid(helper, 0)
            for fd in (master, tty, rfd, wfd):
                os.close(fd)

    def test_shell(self):
        """interactive shell: raw mode, Ctrl+C, resize, terminal restored"""
        assert self.shell(lambda w, pid: w(b"poweroff -f\r")) == 0
        self.shell(lambda w, pid: w(b"\x1d"))
        assert self.shell(lambda w, pid: w(b"poweroff -f\r"), "--restore", self.snapshot()) == 0

    def test_shell_killed(self):
        """the terminal is restored when the runner gets SIGTERM, also from a busy guest"""
        assert self.shell(lambda w, pid: os.kill(pid, signal.SIGTERM)) != 0

        def busy(w, pid):
            w(b"while :; do :; done\r")
            time.sleep(0.3)
            os.kill(pid, signal.SIGTERM)
        assert self.shell(busy) != 0

    # ---------------------------------------------------------------- SMP

    def test_smp(self):
        """4 CPUs: all online, correct under load, faster than one"""
        cmd = ("nproc; for k in 1 2 3 4; do (n=0; while [ $n -lt 25 ]; do head -c 100000 /dev/urandom > /tmp/f$k; a=$(sha256sum < /tmp/f$k); "
               "b=$(cat /tmp/f$k | cat | sha256sum); [ \"$a\" = \"$b\" ] || echo CORRUPT; n=$((n+1)); done; echo fin-$k) & done; wait; echo all")
        took = {}
        for cpus in (1, 4):
            r = self.run("--cpus", str(cpus), "--cmd", cmd).ok()
            lines = r.out.replace("\r", "").split("\n")
            assert str(cpus) in lines and "all" in lines and "CORRUPT" not in lines, r.out[-1500:]
            assert sorted(x for x in lines if re.fullmatch(r"fin-\d", x)) == [f"fin-{k}" for k in range(1, 5)]
            assert not re.search(TROUBLE, r.out), r.out[-3000:]
            took[cpus] = r.stat(r"cmd\+poweroff:\s+([\d.]+)")
        self.numbers["smp_speedup_4_cpus"] = round(took[1] / took[4], 2)
        if (os.cpu_count() or 1) >= 8:
            assert took[4] < took[1] * 0.75, f"no speedup: {took}"

    def test_smp_snapshot(self):
        """a 4-CPU machine restores with its CPUs, and not with another number"""
        snap = os.path.join(self.tmp, "smp.snap")
        self.run("--cpus", "4", "--snapshot", snap).ok()
        cmd = "nproc; for k in 1 2 3 4; do (i=0; while [ $i -lt 5000 ]; do i=$((i+1)); done; echo fin-$k-$i) & done; wait"
        for _ in range(3):
            r = self.run("--restore", snap, "--cmd", cmd).ok()
            assert re.search(r"^4\r?$", r.out, re.M) and len(re.findall(r"^fin-\d-5000", r.out, re.M)) == 4, r.out[-1500:]
        r = self.run("--cpus", "2", "--restore", snap, "--cmd", "true")
        assert r.rc not in (0, 124) and r.err, "restored 4 CPUs as 2"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", default=os.path.join(ROOT, "out", "unkernel_host"))
    ap.add_argument("--kernel", default=next((k for k in KERNELS if k and os.path.isfile(k)), None))
    ap.add_argument("-k", default="", help="only cases whose name contains this")
    ap.add_argument("--json")
    ap.add_argument("--require", action="store_true", help="fail instead of skipping when something is missing")
    a = ap.parse_args()
    missing = None if a.kernel else "unkernel.wasm not found (set UNKERNEL_WASM)"
    if not os.access(a.bin, os.X_OK):
        missing = f"{a.bin} not built (tools/build_unkernel.sh)"
    if missing:
        print(f"SKIP: {missing}")
        sys.exit(1 if a.require else 0)
    results, t0 = [], time.time()
    with tempfile.TemporaryDirectory(prefix="cw-unkernel-") as tmp:
        suite = Suite(os.path.abspath(a.bin), os.path.abspath(a.kernel), os.path.realpath(tmp))
        for name in [n for n in vars(Suite) if n.startswith("test_") and a.k in n]:
            case, t = getattr(suite, name), time.time()
            try:
                case()
                error = None
            except (AssertionError, subprocess.TimeoutExpired, OSError, ValueError) as e:
                error = f"{type(e).__name__}: {e}"
            results.append({"name": name[5:], "ok": error is None, "seconds": round(time.time() - t, 2), "error": error})
            print(f"{'PASS' if error is None else 'FAIL'} {name[5:]}: {case.__doc__} ({time.time() - t:.1f}s)", flush=True)
            if error:
                print("     " + error.replace("\n", "\n     "))
        numbers = suite.numbers
    passed = sum(r["ok"] for r in results)
    print(f"== {passed}/{len(results)} passed, {time.time() - t0:.1f}s  " + " ".join(f"{k}={v}" for k, v in numbers.items()))
    if a.json:
        with open(a.json, "w") as f:
            json.dump({"passed": passed, "total": len(results), "numbers": numbers, "cases": results}, f, indent=1)
    sys.exit(0 if results and passed == len(results) else 1)


if __name__ == "__main__":
    main()
