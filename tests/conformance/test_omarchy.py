#!/usr/bin/env python3
"""End-to-end suite for Omarchy ARM64: the real distribution and its desktop in the sandbox.

Two programs boot the image that tools/build_omarchy_rootfs.sh makes:
  * out/unkernel_host, the command line runner, for the headless cases;
  * out/cleverbox/cleverbox-linux, the helper process of CleverBox.app, for the desktop. The
    suite takes the app's place: same control channel, same shared framebuffer.
It checks that
  * the system is Arch Linux ARM with the real Omarchy packages, on as many CPUs as asked for;
  * fastfetch, btop, nvim and the shell tools run;
  * Hyprland and Omarchy's shell draw a desktop: a real picture, not a blank one;
  * the desktop answers: the pointer moves, Super+Return opens a terminal, and what is typed on
    the emulated keyboard runs in it;
  * a snapshot of the live desktop restores, in the same process and in a new one, and goes on;
  * nothing went wrong in the kernel and no service failed.

usage: test_omarchy.py [--cpus N] [--image FILE] [--kernel FILE] [--shots DIR] [--json FILE] [--require]

Without the image, the kernel or the programs the suite is skipped; --require makes that a failure.
"""
import argparse
import hashlib
import json
import mmap
import os
import pty
import re
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import tty
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
CACHE = os.path.join(os.environ.get("XDG_CACHE_HOME") or os.path.expanduser("~/.cache"), "clever-wasm")
KERNELS = [os.environ.get("UNKERNEL_WASM"), f"{ROOT}/unkernel.wasm", f"{CACHE}/unkernel/unkernel.wasm",
           "/private/tmp/unkernel-inspect/npm-pkg/latest/package/dist/unkernel.wasm"]
W, H = 1280, 800
PIXELS, SHARED = 16384, 16384 + (32 << 20)  # Screen in jit/unkernel_host.c
TROUBLE = r"BUG:|Oops|stall(?:ed|s)\b|panic|WARNING:|segfault|erofs.*error|I/O error"
KEY = {c: k for row, first in (("1234567890-=", 2), ("qwertyuiop[]", 16), ("asdfghjkl;'", 30), ("zxcvbnm,./", 44))
       for k, c in enumerate(row, first)} | {" ": 57, "\n": 28}
SHIFTED = dict(zip('!@#$%^&*()_+{}:"<>?', "1234567890-=[];',./"))
SHIFT, CTRL, SUPER, ENTER = 42, 29, 125, 28


class Machine:
    """The app's side of cleverbox-linux."""

    def __init__(self, suite, *args):
        console, slave = pty.openpty()
        tty.setraw(slave)
        self.control, theirs = socket.socketpair()
        self.file = tempfile.TemporaryFile()
        self.file.truncate(SHARED)
        self.shared = mmap.mmap(self.file.fileno(), SHARED)
        self.proc = subprocess.Popen(
            [suite.helper, suite.kernel, "--control", str(theirs.fileno()), "--shm", str(self.file.fileno()), "--cpus", str(suite.cpus),
             "--mem", "3072", "--disk", suite.image, "--display", f"{W}x{H}", *args],
            stdin=slave, stdout=slave, pass_fds=(theirs.fileno(), self.file.fileno()))
        os.close(slave)
        theirs.close()
        self.console, self.text, self.events, self.part, self.abs = console, "", [], b"", (0, 0)
        self.ready = self.event("ready", 120)
        self.started = time.time()
        self.send("boot")

    def close(self):
        if self.proc.poll() is None:
            self.proc.kill()
        self.proc.wait()
        os.close(self.console)
        self.control.close()

    def send(self, line):
        self.control.sendall(line.encode() + b"\n")

    def pump(self, seconds):
        for fd in select.select([self.console, self.control], [], [], max(0, seconds))[0]:
            try:
                data = self.control.recv(65536) if fd is self.control else os.read(self.console, 65536)
            except OSError:
                data = b""
            assert data, f"the machine ended (exit status {self.proc.poll()})\n{self.events}\n{self.text[-1500:]}"
            if fd is self.control:
                *lines, self.part = (self.part + data).split(b"\n")
                self.events += [x.decode().split(" ") for x in lines]
            else:
                self.text += data.decode(errors="replace")

    def rest(self, seconds):
        end = time.time() + seconds
        while time.time() < end:
            self.pump(end - time.time())

    def wait(self, what, test, seconds):
        end = time.time() + seconds
        while not (value := test()):
            assert time.time() < end, f"{what}: not within {seconds} s\n{self.text[-1500:]}"
            self.pump(0.05)
        return value

    def event(self, name, seconds):
        def find():
            for i, e in enumerate(self.events):
                assert e[0] != "error" or name == "error", " ".join(e)
                if e[0] == name:
                    return self.events.pop(i)
        return self.wait(name, find, seconds)[1:]

    def sh(self, command, seconds=60):
        """Run a command in the root shell on the console."""
        self.text = ""
        os.write(self.console, f"echo S''TART; {command}; echo D''ONE\n".encode())
        self.wait(command, lambda: "DONE" in self.text.split("START", 1)[-1] and "START" in self.text, seconds)
        return self.text.split("START", 1)[1].split("DONE")[0].replace("\r", "").strip()

    # the screen
    def frame(self):
        return struct.unpack_from("<Q", self.shared, 16)[0]

    def picture(self):
        magic, w, h, stride = struct.unpack_from("<4I", self.shared)
        assert (magic, w, h, stride) == (0x43574642, W, H, W * 4), (hex(magic), w, h, stride)
        return bytes(self.shared[PIXELS:PIXELS + W * H * 4])

    def settle(self, quiet=3.0, seconds=120):
        """Wait until nothing is drawn for a while."""
        end, seen, since = time.time() + seconds, self.frame(), time.time()
        while time.time() - since < quiet and time.time() < end:
            self.pump(0.1)
            if self.frame() != seen:
                seen, since = self.frame(), time.time()

    # the devices
    def key(self, *codes):
        for down, order in ((1, codes), (0, codes[::-1])):
            for code in order:
                self.send(f"ev 0 1 {code} {down}")
                self.send("ev 0 0 0 0")
                self.rest(0.02)

    def type(self, text):
        for c in text:
            self.key(*([SHIFT, KEY[SHIFTED[c]]] if c in SHIFTED else [KEY[c]]))

    def point(self, x, y):
        self.send(f"ev 2 3 0 {int((x + 0.5) * 32767 / W)}")
        self.send(f"ev 2 3 1 {int((y + 0.5) * 32767 / H)}")
        self.send("ev 2 0 0 0")


def region(picture, x, y, w, h):
    return b"".join(picture[(r * W + x) * 4:(r * W + x + w) * 4] for r in range(y, y + h))


def differs(a, b):
    """The share of the pixels that are not the same."""
    return sum(x != y for x, y in zip(memoryview(a).cast("I"), memoryview(b).cast("I"))) / (W * H)


def png(picture, path):
    rows = bytearray()
    for y in range(H):
        row = picture[y * W * 4:(y + 1) * W * 4]
        rgb = bytearray(W * 3)
        rgb[0::3], rgb[1::3], rgb[2::3] = row[2::4], row[1::4], row[0::4]
        rows += b"\0" + rgb

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">2I5B", W, H, 8, 2, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(bytes(rows), 6)) + chunk(b"IEND", b""))


def decode_png(path):
    """Width, height and RGB rows of a PNG written by the runner."""
    data = open(path, "rb").read()
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    at, idat, size = 8, b"", None
    while at < len(data):
        n, kind = struct.unpack_from(">I4s", data, at)
        body = data[at + 8:at + 8 + n]
        assert zlib.crc32(kind + body) == struct.unpack_from(">I", data, at + 8 + n)[0], "checksum"
        if kind == b"IHDR":
            size = struct.unpack(">2I", body[:8])
        idat += body if kind == b"IDAT" else b""
        at += 12 + n
    raw = zlib.decompress(idat)
    return *size, b"".join(raw[y * (size[0] * 3 + 1) + 1:(y + 1) * (size[0] * 3 + 1)] for y in range(size[1]))


class Suite:
    def __init__(self, args, tmp):
        self.runner, self.helper = f"{ROOT}/out/unkernel_host", f"{ROOT}/out/cleverbox/cleverbox-linux"
        self.image, self.kernel, self.cpus, self.tmp, self.shots = args.image, args.kernel, args.cpus, tmp, args.shots
        self.snapshot = os.path.join(tmp, "desktop.snapshot")
        self.machine, self.numbers = None, {"cpus": args.cpus}

    def shot(self, name):
        if self.shots:
            png(self.machine.picture(), os.path.join(self.shots, f"{name}.png"))

    def run(self, command, *args, seconds=120):
        p = subprocess.run([self.runner, self.kernel, "--cpus", str(self.cpus), "--mem", "2048", "--disk", self.image, "--timeout",
                            str(seconds), "--cmd", f"echo S''TART; {command}; echo D''ONE", *args],
                           stdin=subprocess.DEVNULL, capture_output=True, timeout=seconds + 60)
        out = p.stdout.decode(errors="replace").replace("\r", "")
        assert p.returncode == 0 and "DONE" in out, f"exit {p.returncode}\n{out[-1500:]}\n{p.stderr.decode(errors='replace')[-1500:]}"
        return out.split("START", 1)[1].split("DONE")[0].strip(), p.stderr.decode(errors="replace")

    # ---- cases, in order ----
    def system(self):
        """the runner boots it headless: real Arch Linux ARM and Omarchy packages, SMP, fastfetch"""
        out, err = self.run("uname -sm; nproc; . /etc/os-release; echo $ID $ID_LIKE; pacman -Q --color never omarchy pacman-mirrorlist archlinuxarm-keyring "
                            "hyprland quickshell mesa neovim btop fastfetch 2>/dev/null | cat; pacman -Qk omarchy 2>/dev/null | cat; "
                            "fastfetch --config none --pipe --logo none", "--append", "omarchy.boot=text")
        lines = out.split("\n")
        assert lines[0] == "Linux aarch64" and lines[1] == str(self.cpus) and "arch" in lines[2].split(), out
        versions = dict(re.findall(r"^(\S+) (\S+-\S+)$", out, re.M))
        assert {"omarchy", "archlinuxarm-keyring", "hyprland", "mesa", "neovim", "btop", "fastfetch"} <= versions.keys(), out
        assert re.search(r"^omarchy: \d+ total files, 0 missing files", out, re.M), out
        assert re.search(r"^Kernel: .*7\.3\.8", out, re.M) and re.search(r"^CPU: ", out, re.M) and re.search(r"^Packages: \d{3}", out, re.M), out
        self.numbers["omarchy"] = versions["omarchy"]
        self.numbers["text_boot_ms"] = float(re.search(r"boot-to-prompt: ([\d.]+) ms", err).group(1))

    def programs(self):
        """nvim edits a file, btop draws, foot and alacritty start, and writes stay in the machine"""
        before = os.stat(self.image).st_mtime_ns
        out, _ = self.run("cd /tmp; nvim --headless -u NONE -c 'call setline(1, \"edited\")' -c 'silent wq /tmp/n' 2>/dev/null; cat /tmp/n; "
                          "timeout 12 script -qc 'stty rows 40 cols 120; btop --force-utf' /tmp/b >/dev/null 2>&1 </dev/null; echo btop $(grep -aoi 'cpu\\|mem' /tmp/b | wc -l); foot --version; alacritty --version; "
                          "echo x > /usr/bin/new-file && ls /usr/bin/new-file; seq 1 100000 | sha256sum", "--append", "omarchy.boot=text")
        assert out.startswith("edited") and re.search(r"^foot version", out, re.M) and re.search(r"^alacritty \d", out, re.M), out
        assert "/usr/bin/new-file" in out, out
        assert hashlib.sha256("".join(f"{i}\n" for i in range(1, 100001)).encode()).hexdigest() in out, out
        assert int(re.search(r"^btop (\d+)$", out, re.M).group(1)) > 0, out
        assert os.stat(self.image).st_mtime_ns == before, "the image changed"

    def framebuffer(self):
        """/dev/fb0: what the guest draws is in the runner's --screenshot"""
        path = os.path.join(self.tmp, "fb.png")
        self.run(f"exec 3<>/dev/fb0; {{ printf '\\001\\002\\003\\000'; head -c {W * H * 4 - 8} /dev/zero | tr '\\0' U; printf '\\004\\005\\006\\000'; }} >&3; "
                 "sleep 0.5; exec 3>&-", "--append", "omarchy.boot=text", "--display", f"{W}x{H}", "--screenshot", path)
        w, h, rgb = decode_png(path)
        assert (w, h) == (W, H) and rgb == bytes([3, 2, 1]) + b"U" * (W * H * 3 - 6) + bytes([6, 5, 4]), (w, h, rgb[:12], rgb[-12:])

    def desktop(self):
        """Hyprland and the Omarchy shell come up on /dev/dri/card0 and draw a real picture"""
        m = self.machine = Machine(self)
        m.wait("desktop", lambda: "omarchy: desktop ready" in m.text or "desktop not ready" in m.text, 400)
        self.numbers["desktop_s"] = round(time.time() - m.started, 1)
        assert "omarchy: desktop ready" in m.text, m.text[-600:]
        self.numbers["console_ms"] = float(m.event("prompt", 1)[0])
        # The shell loads its plugins for a while after it shows its bar.
        m.wait("an idle shell", lambda: m.rest(3) or self.busy() < 0.1, 240)
        self.numbers["settled_s"] = round(time.time() - m.started, 1)
        monitors = self.hypr("monitors")
        assert len(monitors) == 1 and (monitors[0]["width"], monitors[0]["height"]) == (W, H), monitors
        layers = json.dumps(self.hypr("layers"))
        assert '"omarchy-bar"' in layers, layers[-800:]
        assert m.sh("cat /sys/class/drm/card0-*/enabled") == "enabled"
        picture = m.picture()
        pixels = memoryview(picture).cast("I")
        colours, lit = len(set(pixels)), sum(1 for p in pixels if p & 0xffffff) / len(pixels)
        assert lit > 0.9 and colours > 2000, f"{lit:.0%} of the pixels are not black, {colours} colours"
        bar, below = region(picture, 0, 0, W, 26), region(picture, 0, 60, W, 26)
        assert bar != below and len(set(memoryview(bar).cast("I"))) > 50, "no bar"
        self.numbers.update(colours=colours, lit=round(lit, 3))
        self.shot("desktop")

    def hypr(self, query):
        """Ask Hyprland. hyprctl gives up early while the compositor is busy, for example with a new shader."""
        def ask():
            out = self.machine.sh(f"desk hyprctl -j {query}")
            try:
                return [json.loads(out)]
            except ValueError:
                self.machine.rest(1)
        return self.machine.wait(f"hyprctl {query}", ask, 60)[0]

    def busy(self):
        """The share of the CPUs' time that programs use, over 2 s."""
        read = "awk '/^cpu /{print $2+$3+$4+$7+$8+$9, $5+$6}' /proc/stat"
        a, b, c, d = map(float, self.machine.sh(f"{read}; sleep 2; {read}").split())
        return (c - a) / max(1, c - a + d - b)

    def pointer(self):
        """the pointer follows the tablet"""
        m = self.machine
        here, there = (300, 300, 12, 16), (700, 450, 12, 16)
        clean = m.picture()
        m.point(*here[:2])
        m.wait("the pointer", lambda: region(m.picture(), *here) != region(clean, *here), 60)
        m.settle(1)
        m.point(*there[:2])
        m.wait("the pointer at its new place", lambda: region(m.picture(), *there) != region(clean, *there) and
               region(m.picture(), *here) == region(clean, *here), 60)
        assert self.hypr("cursorpos") == {"x": there[0], "y": there[1]}
        start, frames = time.time(), m.frame()
        i = 0
        while time.time() - start < 5:
            m.point(200 + i * 13 % 900, 200 + i * 7 % 400)
            i += 1
            m.rest(1 / 120)
        self.numbers["pointer_fps"] = round((m.frame() - frames) / (time.time() - start), 1)
        assert self.numbers["pointer_fps"] > 3, self.numbers["pointer_fps"]

    def keyboard(self):
        """Super+Return opens a terminal, and a typed command runs in it"""
        m = self.machine
        before = m.picture()
        assert self.hypr("clients") == []
        m.key(SUPER, ENTER)
        window = None
        for _ in range(60):
            m.rest(1)
            if window := self.hypr("clients"):
                break
        assert window, "no window"
        m.settle(2)
        self.type_command("uname -sm > typed; fastfetch", "typed", "Linux aarch64")
        m.settle(3)
        after = m.picture()
        changed = differs(before, after)
        assert changed > 0.3, f"only {changed:.0%} of the picture changed"
        self.numbers["terminal"] = window[0]["class"]
        self.shot("terminal")

    def snapshot_restore(self):
        """a snapshot of the live desktop restores in the same process, with its windows, and goes on"""
        m = self.machine
        m.sh("echo before > /root/state")
        m.settle(2)
        picture = m.picture()
        m.send(f"save {self.snapshot}")
        pause, _, total = m.event("snap", 60)
        wrote, size = m.event("saved", 120)
        m.sh("echo after > /root/state; pkill -u omarchy -x 'foot|alacritty|ghostty'")
        m.wait("the terminal closes", lambda: m.rest(0.5) or differs(picture, m.picture()) > 0.3, 60)
        m.send("restore")
        took = m.event("restore", 30)[0]
        changed = differs(picture, m.picture())
        assert changed < 0.01, f"{changed:.1%} of the picture is another one"
        assert m.sh("cat /root/state") == "before"
        self.numbers.update(snapshot_pause_ms=round(float(pause) / 1e3, 2), snapshot_total_ms=round(float(total) / 1e3, 2),
                            snapshot_write_ms=round(float(wrote)), snapshot_mib=round(int(size) / 2**20), restore_ms=round(float(took) / 1e3, 2))
        self.answers("same process")

    def restore_new_process(self):
        """the same snapshot restores in a new process: the desktop is there at once"""
        self.machine.close()
        m = self.machine = Machine(self, "--restore", self.snapshot)
        took = m.event("restore", 30)[0]
        m.wait("the picture", lambda: m.frame() > 0, 10)
        self.numbers.update(resume_ms=round(float(took) / 1e3, 2), resume_to_picture_ms=round((time.time() - m.started) * 1e3, 1))
        assert self.hypr("clients"), "its window is gone"
        self.answers("new process")
        self.shot("restored")
        out = subprocess.run(["/bin/ps", "-o", "rss=", "-p", str(m.proc.pid)], capture_output=True, text=True).stdout
        self.numbers["resumed_rss_mib"] = round(int(out) / 1024)

    def answers(self, name):
        """The terminal of a restored machine still takes the keyboard."""
        word = "r" + name[:4].strip()
        self.type_command(f"echo {word} > typed2", "typed2", word)

    def type_command(self, command, file, text):
        """Type a command until its output is right. A desktop that is busy (it has no compiled code
        right after a restore) hears of a key's release late, and repeats the key until then."""
        m = self.machine
        for attempt in range(1, 6):
            m.key(CTRL, KEY["u"])
            m.type(command + "\n")
            for _ in range(8):
                m.rest(1)
                if m.sh(f"cat /home/omarchy/{file} 2>/dev/null") == text:
                    self.numbers["typing_attempts"] = max(attempt, self.numbers.get("typing_attempts", 1))
                    return
        raise AssertionError(f"typed {command!r} five times: {m.sh(f'cat /home/omarchy/{file}; ls -la /home/omarchy')}")

    def health(self):
        """no kernel trouble, no crash, no failed unit; a clean power-off"""
        m = self.machine
        trouble = [x for x in m.sh("dmesg").split("\n") if re.search(TROUBLE, x, re.I)]
        assert not trouble, "\n".join(trouble[:10])
        failed = m.sh("systemctl --failed --plain --no-legend; desk systemctl --user --failed --plain --no-legend")
        assert not failed, failed
        assert m.sh("pgrep -xc Hyprland") == "1"
        self.numbers["idle_desktop_busy"] = round(m.wait("an idle desktop", lambda: m.rest(1) or (lambda b: b if b < 0.1 else None)(self.busy() + 1e-9), 90), 3)
        os.write(m.console, b"poweroff -f\n")
        assert m.event("exit", 60) == ["0"]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--image", default=os.environ.get("OMARCHY_IMAGE", f"{CACHE}/omarchy/omarchy-arm64.erofs"))
    ap.add_argument("--kernel", default=next((k for k in KERNELS if k and os.path.isfile(k)), None))
    ap.add_argument("--cpus", type=int, default=4)
    ap.add_argument("--shots", help="write screenshots here")
    ap.add_argument("--json", help="write the measurements here")
    ap.add_argument("--require", action="store_true")
    args = ap.parse_args()
    with tempfile.TemporaryDirectory(prefix="omarchy-test-") as tmp:
        s = Suite(args, tmp)
        missing = [x for x in (s.runner, s.helper, args.image, args.kernel or "unkernel.wasm (UNKERNEL_WASM)") if not os.path.isfile(x)]
        if missing:
            print(f"SKIP: missing {', '.join(missing)}. Run tools/build_omarchy_rootfs.sh and tools/build_cleverbox.sh lib.")
            return 1 if args.require else 0
        if shutil.disk_usage(tmp).free < 8 << 30:
            print("note: less than 8 GiB free for the snapshot")
        if args.shots:
            os.makedirs(args.shots, exist_ok=True)
        cases = [s.system, s.programs, s.framebuffer, s.desktop, s.pointer, s.keyboard, s.snapshot_restore, s.restore_new_process, s.health]
        passed, start = 0, time.time()
        for case in cases:
            t = time.time()
            try:
                case()
                passed += 1
                print(f"PASS {case.__name__}: {case.__doc__} ({time.time() - t:.1f}s)", flush=True)
            except (AssertionError, OSError, ValueError, subprocess.TimeoutExpired) as e:
                print(f"FAIL {case.__name__}: {case.__doc__} ({time.time() - t:.1f}s)\n     " + str(e).replace("\n", "\n     "), flush=True)
                if s.machine and s.shots:
                    try:
                        s.shot(f"failed-{case.__name__}")
                    except AssertionError:
                        pass
                if case == s.desktop:
                    break  # the rest needs it
        if s.machine:
            s.machine.close()
        print(f"== {passed}/{len(cases)} passed, {time.time() - start:.1f}s  " + " ".join(f"{k}={v}" for k, v in s.numbers.items()))
        if args.json:
            with open(args.json, "w") as f:
                json.dump(s.numbers, f, indent=1)
        return passed != len(cases)


if __name__ == "__main__":
    sys.exit(main())
