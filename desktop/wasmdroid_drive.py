#!/usr/bin/env python3
"""Drive an Android 17 (wasmdroid) phone in cleverbox-linux, as CleverBox.app does.

  wasmdroid_drive.py demo  --cpus 4|8 --dir CACHE [OUT_DIR]   touch the phone; a PNG of each step
  wasmdroid_drive.py bench --cpus 4|8 --dir CACHE [RUNS]      measurements, as JSON

CACHE is what tools/fetch_wasmdroid.sh prints. Touches go in through the touchscreen device
and pictures come out of the shared memory that the app shows, so both paths are the app's.
"""
import argparse
import base64
import glob
import json
import math
import mmap
import os
import select
import socket
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HELPER = os.environ.get("CLEVERBOX_LINUX", os.path.join(ROOT, "out", "cleverbox", "cleverbox-linux"))
OFFSET, BYTES = 16384, 16384 + (32 << 20)
WIDTH, HEIGHT = 1080, 1920


class Phone:
    """One helper process with a resumed phone."""

    def __init__(self, cpus=4, cache=None, snapshot=None):
        cache = cache or os.path.expanduser(os.environ.get("WASMDROID_CACHE", "~/.cache/clever-wasm/wasmdroid"))
        self.cpus = cpus
        self.shm = tempfile.TemporaryFile()
        self.shm.truncate(BYTES)
        self.fb = mmap.mmap(self.shm.fileno(), BYTES)
        self.ctl, theirs = socket.socketpair()
        self.events, self.part, self.next_id = [], b"", 0
        self.started = time.perf_counter()
        self.log = tempfile.TemporaryFile()
        self.proc = subprocess.Popen(
            [HELPER, f"{cache}/page/_android/unkernel.wasm", "--control", str(theirs.fileno()), "--shm", str(self.shm.fileno()),
             "--cpus", str(cpus), "--mem", "2048", "--display", f"{WIDTH}x{HEIGHT}", "--prompt", "",
             "--virgl", glob.glob(f"{cache}/page/assets/virgl-*/virgl.wasm")[0],
             "--disk", f"{cache}/android.img", "--disk", f"{cache}/data-1080-{cpus}.img:cow",
             "--restore", snapshot or f"{cache}/phone-1080-{cpus}.snap"],
            stdin=subprocess.DEVNULL, stdout=self.log, stderr=self.log, pass_fds=(theirs.fileno(), self.shm.fileno()))
        theirs.close()
        self.event("ready")
        self.send("boot")

    def send(self, line):
        self.ctl.sendall(line.encode() + b"\n")

    def pump(self, timeout):
        if select.select([self.ctl], [], [], timeout)[0]:
            data = self.ctl.recv(65536)
            if not data:
                raise RuntimeError(f"the helper ended: {self.console()[-2000:]}")
            *lines, self.part = (self.part + data).split(b"\n")
            self.events += [line.decode(errors="replace").split(" ") for line in lines]

    def event(self, name, timeout=60, match=None):
        end = time.time() + timeout
        while time.time() < end:
            for i, e in enumerate(self.events):
                if e[0] == "error":
                    raise RuntimeError(" ".join(self.events.pop(i)))
                if e[0] == name and (match is None or e[1] == match):
                    return self.events.pop(i)[1:]
            self.pump(0.05)
        raise TimeoutError(f"no {name}: {self.console()[-2000:]}")

    def console(self):
        self.log.seek(0)
        return self.log.read().decode(errors="replace")

    def sh(self, cmd, timeout=120):
        """Run a shell command as root. Returns its output; raises unless it succeeds."""
        out, status = self.run(cmd, timeout)
        if status:
            raise RuntimeError(f"{cmd}: exit {status}: {out}")
        return out.strip()

    def run(self, cmd, timeout=120):
        self.next_id += 1
        me = str(self.next_id)
        self.send(f"exec {me} " + cmd.replace("\n", "; "))
        done = self.event("done", timeout, me)
        mine = [e for e in self.events if e[0] == "out" and e[1] == me]
        self.events = [e for e in self.events if not (e[0] == "out" and e[1] == me)]
        if done[2:] != [""]:
            raise RuntimeError(f"{cmd}: {' '.join(done[2:])}")
        return b"".join(base64.b64decode(e[2]) for e in mine).decode(errors="replace"), int(done[1])

    # ---- touch ----
    def finger(self, x, y, down=None):
        self.send(f"ev 2 3 0 {round(x * 32767 / (WIDTH - 1))}\nev 2 3 1 {round(y * 32767 / (HEIGHT - 1))}"
                  + ("" if down is None else f"\nev 2 1 272 {int(down)}") + "\nev 2 0 0 0")

    def tap(self, x, y):
        self.finger(x, y, True)
        time.sleep(0.05)
        self.finger(x, y, False)

    def swipe(self, x0, y0, x1, y1, seconds=0.25):
        steps = max(2, int(seconds * 120))
        self.finger(x0, y0, True)
        for i in range(1, steps + 1):
            time.sleep(seconds / steps)
            self.finger(x0 + (x1 - x0) * i / steps, y0 + (y1 - y0) * i / steps)
        self.finger(x1, y1, False)

    def back(self):
        self.tap(230, 1847)

    def home(self):
        self.tap(539, 1847)

    # ---- pictures ----
    def frame(self):
        return int.from_bytes(self.fb[16:24], "little")

    def size(self):
        return int.from_bytes(self.fb[4:8], "little"), int.from_bytes(self.fb[8:12], "little")

    def pixels(self):
        w, h = self.size()
        return bytes(self.fb[OFFSET:OFFSET + w * h * 4])

    def settle(self, quiet=1.3, timeout=15):
        """Wait until the picture has not changed for a while."""
        end, last, since = time.time() + timeout, self.frame(), time.time()
        while time.time() < end and time.time() - since < quiet:
            time.sleep(0.02)
            if self.frame() != last:
                last, since = self.frame(), time.time()

    def shot(self, path):
        self.send(f"shot {os.path.abspath(path)}")
        self.event("shot")

    def stats(self):
        self.send("stats")
        e = self.event("stats")
        return {e[i]: float(e[i + 1]) for i in range(0, len(e), 2)}

    def snap(self):
        self.send("snap")
        return [float(x) for x in self.event("snap")]

    def restore(self):
        """Go back to the last snapshot. Returns ms to a running kernel and to its first picture."""
        self.events = [e for e in self.events if e[0] not in ("picture", "restore", "touch")]
        self.send("restore")
        return float(self.event("restore")[0]) / 1e3, float(self.event("picture")[0])

    def close(self):
        if self.proc.poll() is None:
            try:
                self.send("quit")
                self.proc.wait(10)
            except (OSError, subprocess.TimeoutExpired):
                self.proc.kill()
        self.ctl.close()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()


def changed(a, b, sample=7):
    """The share of pixels that differ between two pictures."""
    if len(a) != len(b):
        return 1.0
    x, y = memoryview(a).cast("I")[::sample], memoryview(b).cast("I")[::sample]
    return sum(p != q for p, q in zip(x, y)) / len(x)


def colours(a, sample=97):
    """How many different colours a picture has, in a sample of it. A black screen has one."""
    return len(set(memoryview(a).cast("I")[::sample]))


def demo(cpus, cache, out):
    os.makedirs(out, exist_ok=True)
    steps = []
    with Phone(cpus, cache) as p:
        p.event("picture")
        last = None

        def step(name, act=None):
            nonlocal last
            if act:
                act()
                time.sleep(0.2)
            p.settle()
            now, path = p.pixels(), os.path.join(out, f"{cpus}cpu-{len(steps)}-{name}.png")
            p.shot(path)
            steps.append((name, path, colours(now), changed(last, now) if last else None))
            last = now
            print(f"{name:12} {path}  {steps[-1][2]} colours" + (f", {steps[-1][3]:.1%} of the pixels changed" if act else ""), flush=True)

        step("home")
        step("drawer", lambda: p.swipe(540, 1500, 540, 500))
        step("calculator", lambda: p.tap(*CALCULATOR))
        step("864", lambda: [tap_key(p, x, y) for x, y in KEYS])
        step("back", lambda: [p.back(), time.sleep(1), p.back()])        # the first one clears the sum
        step("home-again", p.home)
    return steps


CALCULATOR = 412, 515                   # in the app drawer, with the icons where the snapshot has them
KEYS = [(134, 1472), (403, 1472), (943, 1060), (134, 1060), (403, 1472), (943, 1677)]      # 12 * 72 =


def tap_key(p, x, y):
    p.tap(x, y)
    time.sleep(0.2)


# ---- measurements ----
JOBS = 16
WORK = {"shell_arithmetic": """i=0; x=$1; while [ $i -lt 5000 ]; do x=$(( (x * 1103515245 + 12345) & 0x7fffffff )); i=$((i + 1)); done; echo $x""",
        "sha256": "sha256sum /data/local/tmp/blob"}


def table(rows, **more):
    one = rows[min(rows)]
    return {"best_seconds": {n: round(t, 3) for n, t in rows.items()}, "speedup": {n: round(one / t, 2) for n, t in rows.items()}, **more}


def scaling(p, threads, runs=5):
    """The same 16 jobs on 1, 4 and 8 CPUs, and whether all runs gave the same answers. The sizes take
    turns and the best time counts: other programs on the Mac slow single runs down by up to 2x."""
    p.sh("head -c 16000000 /system/framework/framework.jar > /data/local/tmp/blob")
    out = {}
    for name, job in WORK.items():
        p.sh(f"echo {base64.b64encode(job.encode()).decode()} | base64 -d > /data/local/tmp/job")
        answers, rows = set(), dict.fromkeys(threads, math.inf)
        for _ in range(runs):
            for n in threads:
                start = time.perf_counter()
                answers.add(p.sh(f"seq {JOBS} | taskset {(1 << n) - 1:x} xargs -P {n} -n 1 sh /data/local/tmp/job | sort | sha256sum"))
                rows[n] = min(rows[n], time.perf_counter() - start)
        out[name] = table(rows, same_answers=len(answers) == 1)
    return out


def dex2oat(p, threads, package="org.fossify.math", runs=2):
    """ART's ahead-of-time compiler, a real multithreaded program, on an app."""
    rows = dict.fromkeys(threads, math.inf)
    for _ in range(runs):
        for n in threads:
            p.sh(f"setprop dalvik.vm.dex2oat-threads {n}; setprop dalvik.vm.dex2oat-cpu-set {','.join(map(str, range(n)))}")
            start = time.perf_counter()
            said = p.sh(f"cmd package compile -m speed -f {package}", 900)
            if "Success" not in said:
                raise RuntimeError(said)
            rows[n] = min(rows[n], time.perf_counter() - start)
    return table(rows, package=package)


def motion(p, seconds=4):
    """Frames per second while a finger drags the drawer up and down."""
    p.finger(540, 1500, True)
    start, first, i = time.perf_counter(), p.frame(), 0
    while time.perf_counter() - start < seconds:
        i += 1
        p.finger(540, 1100 + 350 * math.cos(i / 30))
        time.sleep(1 / 120)
    fps = (p.frame() - first) / (time.perf_counter() - start)
    p.finger(540, 1500, False)
    return fps


def until_changed(p, at, act):
    """ms from act() until one of these bytes of the shared picture changes; None: not within 5 s."""
    def look():
        return [bytes(p.fb[a:a + 4]) for a in at]
    before, start = look(), time.perf_counter()
    act()
    while look() == before:
        if time.perf_counter() - start > 5:
            return None
        time.sleep(0.0002)
    return (time.perf_counter() - start) * 1e3


def latency(p, runs=20):
    """ms from a touch event to its effect in the shared memory that the app shows:
    of a finger that holds the half-open app drawer and moves it on, and of one that goes down
    on a calculator's key (Android waits before it shows that: it could be the start of a scroll)."""
    column = [OFFSET + (y * WIDTH + 1000) * 4 for y in range(300, 1700, 4)]
    p.home()
    p.settle()
    drag = []
    for i in range(runs + 3):
        p.finger(540, 1500, True)
        for y in range(1480, 1000, -20):
            p.finger(540, y)
            time.sleep(0.01)
        time.sleep(0.6 + i * 0.013)     # at rest, and at another point of the guest's 60 Hz each time
        drag.append(until_changed(p, column, lambda: p.finger(540, 900)))
        p.finger(540, 900, False)
        p.home()
        p.settle()
    p.swipe(540, 1500, 540, 500)
    p.settle()
    p.tap(*CALCULATOR)
    p.settle()
    if "math" not in p.sh("dumpsys window | grep mCurrentFocus"):
        raise RuntimeError("the calculator did not open")
    press, (x, y) = [], KEYS[0]
    for i in range(runs + 3):
        time.sleep(0.9 + i * 0.013)
        press.append(until_changed(p, [OFFSET + ((y + 30) * WIDTH + x + d) * 4 for d in (-40, 0, 40)], lambda: p.finger(x, y, True)))
        p.finger(x, y, False)
    return drag[3:], press[3:]          # the first ones compile code


def mid(xs, digits=1):
    missed = sum(x is None for x in xs)
    xs = [x for x in xs if x is not None]
    return {**({"unanswered": missed} if missed else {}), "median": round(statistics.median(xs), digits), "min": round(min(xs), digits), "max": round(max(xs), digits), "n": len(xs)}


def bench(cpus, cache, runs):
    out = {"cpus": cpus, "host": subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"], capture_output=True, text=True).stdout.strip(),
           "load_before": [round(x, 1) for x in os.getloadavg()]}
    kernel, first, answered, shell, early = [], [], [], [], []
    for _ in range(runs):
        with Phone(cpus, cache) as p:
            p.event("picture")
            first.append((time.perf_counter() - p.started) * 1e3)
            lit = colours(p.pixels())
            if lit < 100:
                raise RuntimeError("the first picture is dark")
            # drag the app drawer up at once: the first picture is of a phone that answers
            if until_changed(p, [OFFSET + (y * WIDTH + 1000) * 4 for y in range(1200, 1700, 4)], lambda: p.swipe(540, 1500, 540, 900, 0.1)) is None:
                raise RuntimeError("the first picture does not answer")
            answered.append((time.perf_counter() - p.started) * 1e3)
            kernel.append(float(p.event("restore")[0]) / 1e3)
            early.append(p.stats()["rss"])
        with Phone(cpus, cache) as p:
            p.sh("true")
            shell.append((time.perf_counter() - p.started) * 1e3)
    out["resume_ms"] = {"kernel_running": mid(kernel, 2), "first_lit_picture_since_exec": mid(first), "swipe_seen_since_exec": mid(answered),
                        "root_shell_answered_since_exec": mid(shell)}
    with Phone(cpus, cache) as p:
        p.event("picture")
        time.sleep(2)
        p.swipe(540, 1500, 540, 500)
        p.settle()
        before = p.pixels()
        snaps = [p.snap()[0] / 1e3 for _ in range(runs) if not time.sleep(0.5)]
        back, pictures = [], []
        for _ in range(runs):
            p.home()
            p.settle(0.5)
            a, b = p.restore()
            back.append(a)
            pictures.append(b)
            p.settle()
            if changed(before, p.pixels()) > 0.02:
                raise RuntimeError("the restored picture differs")
        out["snapshot_pause_ms"] = mid(snaps, 2)
        out["restore_ms"] = {"kernel_running": mid(back, 2), "first_picture": mid(pictures)}
        p.home()
        p.settle()
        speeds = []
        for _ in range(6):              # the first ones compile code
            speeds.append(motion(p))
            p.settle()
            p.home()
            p.settle()
        out["drag_fps"] = mid(speeds[1:])
        drag, press = latency(p)
        out["touch_to_pixels_ms"] = {"drawer_follows_finger": mid(drag), "key_lights_up": mid(press)}
        p.home()
        threads = [n for n in (1, 4, 8) if n <= cpus]
        out["scaling"] = scaling(p, threads)
        out["scaling"]["dex2oat"] = dex2oat(p, threads)
        out["rss_mib"] = {"after_resume": mid(early), "peak_of_this_whole_run": round(p.stats()["rss"])}
    out["load_after"] = [round(x, 1) for x in os.getloadavg()]
    return out


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument("what", choices=["demo", "bench"])
    a.add_argument("--cpus", type=int, choices=[4, 8], default=4)
    a.add_argument("--dir", default=None)
    a.add_argument("rest", nargs="?")
    a = a.parse_args()
    if a.what == "demo":
        demo(a.cpus, a.dir, a.rest or tempfile.mkdtemp(prefix="wasmdroid-"))
    else:
        json.dump(bench(a.cpus, a.dir, int(a.rest or 5)), sys.stdout, indent=1)


if __name__ == "__main__":
    main()
