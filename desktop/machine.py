"""A CleverBox machine driven as the app drives it: a pty, shared pixels and the control socket.

Used by test_modes.py. The protocol is described at the top of cleverbox_linux.c.
"""
import base64
import mmap
import os
import pty
import select
import socket
import struct
import subprocess
import tempfile
import time
import tty
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.environ.get("CLEVERBOX_OUT", os.path.join(ROOT, "out", "cleverbox"))
KERNEL = os.environ.get("CLEVERBOX_KERNEL", os.path.join(ROOT, "out/CleverBox.app/Contents/Resources/unkernel.wasm"))
CACHE = os.path.expanduser("~/.cache/clever-wasm")
OMARCHY = os.environ.get("OMARCHY_IMAGE", os.path.join(CACHE, "omarchy/omarchy-arm64.erofs"))
HV = os.path.join(CACHE, "hv/desktop")
PIXELS = 16384
SLOT = 32 << 20
FB_BYTES = PIXELS + 3 * SLOT          # three whole pictures: cleverbox_frames.h
HELPER = {"wasm": "cleverbox-linux", "sfi": "cleverbox-linux", "hv": "cleverbox-hv", "aot": "cleverbox-aot"}


class Died(Exception):
    pass


class Machine:
    def __init__(self, mode, cpus=1, mem=256, disk=None, append="", display="1280x800", restore=None, net=False, extra=()):
        self.mode, self.cpus = mode, cpus
        master, slave = pty.openpty()
        tty.setraw(slave)
        ours, theirs = socket.socketpair()
        self.shm = tempfile.TemporaryFile()
        self.shm.truncate(FB_BYTES)
        self.fb = mmap.mmap(self.shm.fileno(), FB_BYTES)
        args = [os.path.join(OUT, HELPER[mode]), os.path.join(HV, "Image") if mode == "hv" else KERNEL,
                "--control", str(theirs.fileno()), "--shm", str(self.shm.fileno()), "--mode", mode, "--cpus", str(cpus),
                "--mem", str(mem), "--display", display, "--net", str(int(net))]
        if mode == "hv":
            args += ["--initrd", os.path.join(HV, "initrd.cpio.gz")]
        if disk:
            args += ["--disk", disk]
        if append:
            args += ["--append", append]
        if restore:
            args += ["--restore", restore]
        self.proc = subprocess.Popen(args + list(extra), stdin=slave, stdout=slave, pass_fds=(theirs.fileno(), self.shm.fileno()))
        os.close(slave)
        theirs.close()
        self.tty, self.ctl, self.text, self.events, self.part = master, ours, "", [], b""
        self.ids = 0

    def pump(self, timeout=0.05):
        for fd in select.select([self.tty, self.ctl], [], [], timeout)[0]:
            if fd is self.ctl:
                data = self.ctl.recv(65536)
                if not data:
                    raise Died(f"{self.mode}: the helper ended; console: {self.text[-600:]!r}")
                self.part += data
                *lines, self.part = self.part.split(b"\n")
                self.events += [x.decode(errors="replace").split() for x in lines]
            else:
                try:
                    self.text += os.read(self.tty, 65536).decode(errors="replace")
                except OSError:
                    raise Died(f"{self.mode}: the console closed; {self.text[-600:]!r}") from None

    def event(self, name, timeout=30):
        """The next line of this name, without the lines before it being lost."""
        end = time.time() + timeout
        while time.time() < end:
            for i, e in enumerate(self.events):
                if e[0] == "error" and name != "error":
                    raise Died(f"{self.mode}: " + " ".join(self.events.pop(i)))
                if e[0] == name:
                    return self.events.pop(i)[1:]
            self.pump()
        raise TimeoutError(f"{self.mode}: no '{name}' in {timeout} s; console: {self.text[-600:]!r}")

    def send(self, line):
        self.ctl.sendall(line.encode() + b"\n")

    def wait_text(self, what, timeout):
        end = time.time() + timeout
        while what not in self.text:
            if time.time() > end:
                raise TimeoutError(f"{self.mode}: no {what!r} in {timeout} s; console: {self.text[-600:]!r}")
            self.pump()

    def sh(self, cmd, timeout=60):
        """A command typed into the console's shell; its output."""
        self.ids += 1
        a, b = f"<{self.ids}", f">{self.ids}"
        self.text = ""
        os.write(self.tty, f"echo '{a[0]}''{a[1:]}'; {cmd}; echo '{b[0]}''{b[1:]}'\r".encode())
        self.wait_text(b, timeout)
        return self.text.split(a + "\r\n", 1)[-1].rsplit(b, 1)[0].replace("\r\n", "\n").strip()

    def run(self, cmd, timeout=60):
        """A command through the control channel: (status, output)."""
        self.ids += 1
        self.send(f"exec {self.ids} {cmd}")
        out, end = b"", time.time() + timeout
        while time.time() < end:
            for i, e in enumerate(self.events):
                if e[0] == "out" and int(e[1]) == self.ids:
                    out += base64.b64decode(self.events.pop(i)[2])
                    break
                if e[0] == "done" and int(e[1]) == self.ids:
                    self.events.pop(i)
                    return int(e[2]), out.decode(errors="replace")
            else:
                self.pump()
        raise TimeoutError(f"{self.mode}: {cmd!r} did not end in {timeout} s")

    def stats(self):
        self.events = [e for e in self.events if e[0] != "stats"]
        self.send("stats")
        e = self.event("stats", 20)
        return dict(zip(e[::2], map(float, e[1::2])))

    def screen(self):
        """(width, height, frames shown, pixels as BGRX bytes), as the app takes a picture."""
        frame, = struct.unpack_from("<Q", self.fb, 16)
        if not struct.unpack_from("<I", self.fb, 4)[0]:
            return 0, 0, frame, b""
        while True:
            front, = struct.unpack_from("<I", self.fb, 68)
            struct.pack_into("<I", self.fb, 72, front)
            if struct.unpack_from("<I", self.fb, 68)[0] == front:
                break
        w, h, stride = struct.unpack_from("<3I", self.fb, 80 + 16 * front)
        at = PIXELS + front * SLOT
        return w, h, frame, bytes(self.fb[at:at + stride * h])

    def lit(self):
        """How much of the picture is not black, and how many colours a sample of it has."""
        w, h, _, px = self.screen()
        if not w:
            return 0.0, 0
        s = [px[i:i + 3] for i in range(0, len(px) - 4, 4 * 97)]
        return sum(sum(p) > 24 for p in s) / len(s), len(set(s))

    def save_png(self, path):
        w, h, _, px = self.screen()
        rows = bytearray()
        for y in range(h):
            row = px[y * w * 4:(y + 1) * w * 4]
            rgb = bytearray(w * 3)
            rgb[0::3], rgb[1::3], rgb[2::3] = row[2::4], row[1::4], row[0::4]
            rows += b"\0" + rgb

        def chunk(kind, data):
            return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
        with open(path, "wb") as f:
            f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">2I5B", w, h, 8, 2, 0, 0, 0)) +
                    chunk(b"IDAT", zlib.compress(bytes(rows), 6)) + chunk(b"IEND", b""))

    def key(self, *codes):
        """Press these keys together, then let go of them."""
        for down, order in ((1, codes), (0, codes[::-1])):
            for c in order:
                self.send(f"ev 0 1 {c} {down}")
                self.send("ev 0 0 0 0")
                time.sleep(0.02)

    def point(self, x, y):
        self.send(f"ev 2 3 0 {int(x * 32767)}")
        self.send(f"ev 2 3 1 {int(y * 32767)}")
        self.send("ev 2 0 0 0")

    def quit(self):
        try:
            self.send("quit")
            return self.proc.wait(10)
        except (OSError, subprocess.TimeoutExpired):
            self.proc.kill()
            return self.proc.wait()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        if self.proc.poll() is None:
            self.quit()
        os.close(self.tty)
        self.ctl.close()
