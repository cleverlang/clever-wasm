#!/usr/bin/env python3
"""Test of cleverbox-linux: boot, console, resize, /dev/fb0, input devices, snapshot and restore.

    CLEVERBOX_KERNEL=/path/to/unkernel.wasm python3 desktop/test_linux.py
"""
import mmap
import os
import pty
import re
import select
import socket
import statistics
import subprocess
import sys
import tempfile
import time
import tty

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.environ.get("CLEVERBOX_OUT", os.path.join(ROOT, "out", "cleverbox"))
KERNEL = os.environ.get("CLEVERBOX_KERNEL", os.path.join(OUT, "CleverBox.app/Contents/Resources/unkernel.wasm"))
FB_OFFSET, FB_BYTES = 16384, 16384 + (32 << 20)
checks = failures = 0


def check(what, ok, detail=""):
    global checks, failures
    checks += 1
    failures += not ok
    print(f"  {'ok  ' if ok else 'FAIL'} {what}{' ' + str(detail) if detail != '' else ''}")


class Linux:
    def __init__(self):
        master, slave = pty.openpty()
        tty.setraw(slave)
        ours, theirs = socket.socketpair()
        self.shm = tempfile.TemporaryFile()
        self.shm.truncate(FB_BYTES)
        self.fb = mmap.mmap(self.shm.fileno(), FB_BYTES)
        self.proc = subprocess.Popen(
            [os.path.join(OUT, "cleverbox-linux"), KERNEL, "--control", str(theirs.fileno()), "--shm", str(self.shm.fileno())],
            stdin=slave, stdout=slave, pass_fds=(theirs.fileno(), self.shm.fileno()))
        os.close(slave)
        theirs.close()
        self.tty, self.ctl, self.text, self.events, self.part = master, ours, "", [], b""

    def pump(self, timeout):
        for fd in select.select([self.tty, self.ctl], [], [], timeout)[0]:
            if fd is self.ctl:
                self.part += self.ctl.recv(4096)
                *lines, self.part = self.part.split(b"\n")
                self.events += [x.decode().split() for x in lines]
            else:
                self.text += os.read(self.tty, 65536).decode(errors="replace")

    def event(self, name, timeout=30):
        end = time.time() + timeout
        while time.time() < end:
            for i, e in enumerate(self.events):
                if e[0] in (name, "error"):
                    assert e[0] == name, " ".join(e)
                    return self.events.pop(i)[1:]
            self.pump(0.05)
        raise TimeoutError(f"no {name}; console: {self.text[-400:]!r}")

    def send(self, line):
        self.ctl.sendall(line.encode() + b"\n")

    def sh(self, cmd, timeout=20):
        """Run a command in the guest's shell; returns its output."""
        self.text = ""
        # The kernel may print a line of its own before the shell echoes the command.
        os.write(self.tty, f"echo S''TART; {cmd}; echo D''ONE\r".encode())
        end = time.time() + timeout
        while "DONE" not in self.text:
            assert time.time() < end, f"{cmd}: {self.text[-400:]!r}"
            self.pump(0.05)
        while select.select([self.tty], [], [], 0.03)[0]:
            self.pump(0)
        return self.text.split("DONE")[0].split("START", 1)[-1].replace("\r", "").strip()


def main():
    m = Linux()
    load, jit, native, total, code, warm = m.event("ready")
    check("kernel compiled", native == total, f"{'cached' if warm == '1' else 'compiled'}, load {load} ms, JIT {jit} ms, {native}/{total} functions native, {int(code) / 2**20:.2f} MiB")
    m.send("size 30 100")
    m.send("boot")
    boot = float(m.event("prompt")[0])
    check("boot to prompt", boot < 1000, f"{boot:.2f} ms")
    time.sleep(0.2)
    check("uname", "Linux" in m.sh("uname -a"), m.sh("uname -sr"))
    check("console size", m.sh("stty size") == "30 100", m.sh("stty size"))
    m.send("size 41 132")
    time.sleep(0.1)
    check("console resize", m.sh("stty size") == "41 132", m.sh("stty size"))

    # /dev/fb0: exists while a program holds it open
    check("fb0 and input devices", m.sh("ls /dev/fb0 /dev/input/event0 /dev/input/event1").count("/dev/") == 3)
    m.sh("exec 3<>/dev/fb0")
    w, h, stride = map(int, m.event("fb"))
    check("fb attached", (w, h) == (640, 480) and stride == 2560, f"{w}x{h} stride {stride}")
    m.sh("printf '\\001\\002\\003\\000\\004\\005\\006\\000' >&3")
    time.sleep(0.1)
    check("pixels reach shared memory", m.fb[FB_OFFSET:FB_OFFSET + 8] == bytes([1, 2, 3, 0, 4, 5, 6, 0]), m.fb[FB_OFFSET:FB_OFFSET + 8].hex())
    m.sh("exec 3>&-")
    check("fb detached", m.event("fb")[0] == "0")

    # a key event injected by the app arrives at an evdev reader
    m.sh("{ dd if=/dev/input/event0 bs=24 count=1 2>/dev/null | od -An -tu2 > /tmp/key & }")
    while int(m.event("input")[0]) & 1 == 0:
        pass
    m.send("ev 0 1 30 1")
    m.send("ev 0 0 0 0")
    time.sleep(0.2)
    key = m.sh("cat /tmp/key").split()
    check("key event", key[-4:-2] == ["1", "30"] or key[8:11] == ["1", "30", "1"], " ".join(key))

    # snapshot and restore of the running machine
    check("restore without snapshot is refused", refused(m))
    m.sh("echo before > /tmp/state; X=1")
    m.send("snap")
    us, size, asked = m.event("snap")
    first = float(us)
    m.sh("echo after > /tmp/state; X=2; { sleep 60 & }; for i in 1 2 3 4 5 6 7 8; do (echo $i | cat) ; done; dd if=/dev/zero of=/tmp/big bs=1M count=40 2>/dev/null")
    check("state changed", m.sh("cat /tmp/state; echo $X; ls -1 --color=never /tmp") == "after\n2\nbig\nkey\nstate", m.sh("ls -1 --color=never /tmp").replace("\n", " "))
    m.send("restore")
    rest = float(m.event("restore")[0])
    check("state restored", m.sh("cat /tmp/state; echo $X; ls -1 --color=never /tmp") == "before\n1\nkey\nstate", f"snapshot {first:.0f} us ({float(asked):.0f} us after the request), {size} bytes of device state, restore {rest:.0f} us")
    snaps, rests, wrong = [], [], []
    for i in range(40):
        m.sh(f"echo {i} > /tmp/n; Y={i}; echo $Y | cat | cat")
        m.send("snap")
        snaps.append(float(m.event("snap")[0]))
        m.sh("echo junk > /tmp/n; seq 1 200 | sort -n | tail -1 > /tmp/m")
        m.send("restore")
        rests.append(float(m.event("restore")[0]))
        if m.sh("cat /tmp/n; echo $Y; ls /tmp/m 2>&1 | grep -c No") != f"{i}\n{i}\n1":
            wrong.append(i)
    check("40 snapshot/restore rounds", not wrong, f"{f'wrong: {wrong}, ' if wrong else ''}snapshot median {statistics.median(snaps):.0f} us max {max(snaps):.0f} us; restore median {statistics.median(rests):.0f} us max {max(rests):.0f} us")
    up = float(m.sh("cut -d' ' -f1 /proc/uptime"))
    time.sleep(0.5)
    m.send("restore")
    m.event("restore")
    check("guest clock is continuous", float(m.sh("cut -d' ' -f1 /proc/uptime")) < up + 0.5)
    rss = int(subprocess.check_output(["ps", "-o", "rss=", "-p", str(m.proc.pid)])) / 1024
    check("still healthy", m.sh("dmesg | grep -iE 'oops|panic|BUG:|detected stall' | head -5") == "", f"RSS {rss:.0f} MiB {m.text[-300:]!r}")
    os.write(m.tty, b"poweroff -f\r")
    check("poweroff", m.event("exit") == ["0"] and m.proc.wait(10) == 0)
    print(f"{checks - failures}/{checks} checks passed")
    return failures != 0


def refused(m):
    m.send("restore")
    try:
        m.event("restore")
    except AssertionError as e:
        m.events = [x for x in m.events if x[0] != "error"]
        return "no snapshot" in str(e)
    return False


if __name__ == "__main__":
    sys.exit(main())
