#!/usr/bin/env python3
"""Omarchy with its 3D GPU in every execution mode, without a window: each helper as the app runs it.

  python3 desktop/test_modes.py [hv sfi wasm aot]

Checks the kernel's GPU driver, the guest's OpenGL, the Mac's renderer, the CPUs, the picture, the
frame rate, the executable memory of AOT, a saved machine, and a clean shutdown. AOT interprets the
guest's programs, so it starts from the desktop that SFI or Wasm saved, as in the app. Needs
out/cleverbox, the Omarchy image and virglrenderer; without them it skips."""
import glob
import os
import sys
import tempfile
import time

from machine import OMARCHY, Died, Machine

DESK = "/usr/lib/omarchy-vm/desk "
VIRGL = os.environ.get("VIRGL_WASM") or next(iter(glob.glob(os.path.expanduser("~/.cache/clever-wasm/wasmdroid/page/assets/virgl-*/virgl.wasm"))), "")


def run(m, cmd, timeout=120):
    for _ in range(50):     # the guest's command service may start after its console
        code, out = m.run(cmd, timeout)
        if code != 255:
            break
        m.pump(0.1)
    return out.strip()


def check(mode, m):
    assert run(m, "dmesg | grep -c '+virgl'") == "1", "the kernel has no 3D GPU"
    gl = run(m, DESK + "eglinfo -B | grep -m1 'profile renderer'")
    assert "virgl" in gl and "llvmpipe" not in gl, gl
    assert run(m, "nproc") == "8"
    run(m, DESK + "sh -c 'setsid eglgears_wayland >/dev/null 2>&1 </dev/null &'")
    m.pump(8 if mode == "aot" else 3)
    at, before = time.time(), m.stats()
    m.pump(3)
    after = m.stats()
    fps = (after["pictures"] - before["pictures"]) / (time.time() - at)
    renderer = " ".join(next(e for e in reversed(m.events) if e[0] == "renderer")[2:])
    assert "ANGLE Metal Renderer" in renderer, renderer
    assert fps > 20, f"{fps:.1f} pictures/s"
    width, height, _, pixels = m.screen()
    colours = len(set(memoryview(pixels).cast("I")[::97]))
    assert width and colours > 100, f"{width}x{height}, {colours} colours"
    if mode == "aot":
        assert after["exec_maps"] == 0 and after["exec_pages"] == 0, after
    run(m, "pkill eglgears")
    print(f"{mode}: ok. {run(m, 'uname -sr')}, {gl.split(': ')[-1]}, {fps:.0f} pictures/s, {int(after['exec_maps'])} executable maps", flush=True)


def main():
    if not os.path.exists(OMARCHY) or not os.path.exists(VIRGL):
        print("test_modes: skipped, no Omarchy image or no virgl.wasm")
        return
    modes, failed = sys.argv[1:] or ["hv", "sfi", "wasm", "aot"], []
    with tempfile.TemporaryDirectory() as tmp:
        for mode in modes:
            if not os.path.exists(f"out/cleverbox/cleverbox-{mode if mode in ('hv', 'aot') else 'linux'}"):
                print(f"{mode}: skipped, not built")
                continue
            saved = os.path.join(tmp, ("native" if mode == "hv" else "unkernel") + ".snapshot")
            start = {"restore": saved} if os.path.exists(saved) else {}
            if mode == "aot" and not start:
                print("aot: skipped, needs a desktop that sfi or wasm saved")
                continue
            try:
                with Machine(mode, cpus=8, mem=3072, disk=OMARCHY, extra=["--virgl", VIRGL], **start) as m:
                    m.event("ready", 60)
                    m.send("boot")
                    if start:
                        m.event("restore", 60)
                    else:
                        m.event("prompt", 60)
                        m.wait_text("omarchy: desktop ready", 240)
                    m.pump(2)
                    check(mode, m)
                    if not start:
                        m.send("save " + saved)
                        m.event("saved", 60)
                    m.send("exec 1 poweroff -f")
                    m.event("exit", 60)
            except (AssertionError, Died, RuntimeError, TimeoutError, StopIteration, OSError) as e:
                failed.append(mode)
                print(f"{mode}: FAILED: {type(e).__name__}: {e}", flush=True)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
