#!/usr/bin/env python3
"""Android 17 (wasmdroid) on 4 and 8 CPUs: resume, root shell, picture, touch, snapshots.

    python3 tests/conformance/test_wasmdroid.py [--keep DIR] [4] [8]

Needs macOS, tools/build_unkernel.sh, tools/build_cleverbox.sh lib and the files of
tools/fetch_wasmdroid.sh; without them it is skipped (exit 77). Screenshots go to a temporary
directory, or to DIR.
"""
import os
import struct
import subprocess
import sys
import tempfile
import time
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "desktop"))
from wasmdroid_drive import CALCULATOR, HELPER, KEYS, Phone, changed, colours  # noqa: E402

CACHE = os.path.expanduser(os.environ.get("WASMDROID_CACHE", "~/.cache/clever-wasm/wasmdroid"))
HOST = os.environ.get("UNKERNEL_HOST", os.path.join(ROOT, "out", "unkernel_host"))
checks = failures = 0


def check(what, ok, detail=""):
    global checks, failures
    checks += 1
    failures += not ok
    print(f"  {'ok  ' if ok else 'FAIL'} {what}{f': {detail}' if detail != '' else ''}", flush=True)


def png_pixels(path):
    """The RGB rows of an 8-bit PNG that uses no row filter but 0 (None) or 2 (Up)."""
    data = open(path, "rb").read()
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    at, idat = 8, b""
    while at < len(data):
        n, kind = struct.unpack(">I4s", data[at:at + 8])
        body = data[at + 8:at + 8 + n]
        assert zlib.crc32(kind + body) == struct.unpack(">I", data[at + 8 + n:at + 12 + n])[0], "PNG checksum"
        if kind == b"IHDR":
            w, h, bits, colour = struct.unpack(">IIBB", body[:10])
        idat += body if kind == b"IDAT" else b""
        at += 12 + n
    return w, h, bits, {2: 3, 6: 4}[colour], zlib.decompress(idat)


def headless(cpus, out):
    """tools/run_wasmdroid.sh: one command and one picture, without any window or control channel."""
    path = os.path.join(out, f"{cpus}cpu-headless.png")
    r = subprocess.run([os.path.join(ROOT, "tools", "run_wasmdroid.sh"), "--cpus", str(cpus), "exec", "sleep 1; nproc", path],
                       capture_output=True, text=True, timeout=120)
    check("run_wasmdroid.sh exec", r.returncode == 0 and r.stdout.split() == [str(cpus)], r.stdout.strip() or r.stderr[-300:])
    w, h, bits, channels, raw = png_pixels(path)
    lit = sum(b > 40 for b in raw[::101]) / len(raw[::101])
    check("headless PNG", (w, h, bits) == (1080, 1920, 8) and len(raw) == h * (1 + w * channels) and lit > 0.2, f"{w}x{h}, {os.path.getsize(path) >> 10} KiB")


def phone(cpus, out):
    print(f"{cpus} CPUs")
    headless(cpus, out)

    with Phone(cpus, CACHE) as p:
        def shot(name):
            p.settle()
            p.shot(os.path.join(out, f"{cpus}cpu-{name}.png"))
            return p.pixels()

        def moves(what, act, least, name):
            nonlocal last
            act()
            time.sleep(0.3)
            now = shot(name)
            d = changed(last, now)
            check(what, d >= least, f"{d:.1%} of the pixels changed")
            last = now

        ms = float(p.event("picture")[0])
        check("a first picture", ms < 10000 and colours(p.pixels()) > 100, f"{ms:.0f} ms after the restore, {colours(p.pixels())} colours")
        check("uname -a", "aarch64" in p.sh("uname -a") and "SMP" in p.sh("uname -a"), p.sh("uname -a"))
        check("nproc", p.sh("nproc") == str(cpus), p.sh("nproc"))
        check("every CPU is online and runs programs",
              [p.sh(f"taskset {1 << i:x} cut -d' ' -f39 /proc/self/stat") for i in range(cpus)] == [str(i) for i in range(cpus)], p.sh("cat /sys/devices/system/cpu/online"))
        for name, want in (("ro.build.version.release", "17"), ("ro.product.cpu.abi", "arm64-v8a"), ("sys.boot_completed", "1")):
            check(name, p.sh(f"getprop {name}") == want, p.sh(f"getprop {name}"))
        check("id", p.sh("id -u") == "0")
        services = p.sh("service list | head -1")
        check("binder services", int(services.split()[1]) > 200, services)
        check("SurfaceFlinger", "1080x1920" in p.sh("dumpsys SurfaceFlinger | grep -m1 activeMode"))
        out4, status = p.run("echo to-stdout; echo to-stderr >&2; exit 42")
        check("output and exit status", (sorted(out4.split()), status) == (["to-stderr", "to-stdout"], 42), status)

        last = home = shot("home")
        check("the home screen is lit and colourful", colours(home) > 500, f"{colours(home)} colours")
        moves("a swipe up opens the app drawer", lambda: p.swipe(540, 1500, 540, 500), 0.2, "drawer")
        drawer = last
        p.sh("echo before > /data/local/tmp/state; sync")
        pause = p.snap()[0] / 1e3
        check("snapshot of the running phone", pause < 1000, f"{pause:.1f} ms pause")
        p.sh("echo after > /data/local/tmp/state; sync")
        moves("a tap opens the calculator", lambda: p.tap(*CALCULATOR), 0.2, "calculator")

        def sum_():
            for x, y in KEYS:
                p.tap(x, y)
                time.sleep(0.2)
        moves("taps on its keys", sum_, 0.001, "sum")
        history = p.run("cat /data/data/org.fossify.math/databases/*.db*")[0]
        check("12 * 72", "864" in history and "12×72" in history, "= 864 in the calculator's history")
        moves("Home", p.home, 0.2, "home-again")
        check("the same home screen", changed(home, last) < 0.05, f"{changed(home, last):.1%} differ")

        kernel, picture = p.restore()
        now = shot("restored")
        check("restore brings back the picture", changed(drawer, now) < 0.02, f"kernel {kernel:.2f} ms, picture {picture:.0f} ms, {changed(drawer, now):.2%} differ")
        check("... the data disk", p.sh("cat /data/local/tmp/state") == "before")
        check("... and all CPUs", p.sh("nproc") == str(cpus))
        last = now
        moves("touch works after it", p.home, 0.2, "restored-home")

        check("the app is told that the keyboard is open", p.event("input")[0] == "7")
        p.sh("am start -a android.settings.SETTINGS")
        shot("settings")
        focus = "dumpsys window | grep mCurrentFocus | tail -1"
        check("Settings starts", "settings" in p.sh(focus).lower())
        p.send("ev 0 1 158 1\nev 0 0 0 0\nev 0 1 158 0\nev 0 0 0 0")
        p.settle()
        check("the Back key of the keyboard leaves it", "launcher" in p.sh(focus).lower())


def main():
    args, keep = sys.argv[1:], None
    if "--keep" in args:
        i = args.index("--keep")
        keep = os.path.abspath(args[i + 1])
        del args[i:i + 2]
    sizes = [int(x) for x in args] or [4, 8]
    need = [HELPER, HOST] + [f"{CACHE}/phone-1080-{n}.snap" for n in sizes]
    missing = [x for x in need if not os.path.exists(x)]
    if sys.platform != "darwin" or missing:
        print("SKIP test_wasmdroid:", "needs macOS" if sys.platform != "darwin" else "missing " + ", ".join(missing))
        return 77
    with tempfile.TemporaryDirectory(prefix="wasmdroid-") as tmp:
        out = keep or tmp
        os.makedirs(out, exist_ok=True)
        for n in sizes:
            phone(n, out)
    print(f"test_wasmdroid: {checks - failures}/{checks} checks passed" + (f"; screenshots in {keep}" if keep else ""))
    return failures != 0


sys.exit(main())
