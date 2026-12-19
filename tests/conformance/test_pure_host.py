"""Preview 1 guest crosses the ARM64 host boundary and resumes after growth and a timer."""
import os
from pathlib import Path
import subprocess
import tempfile

from test_wasi_p1 import EFAULT_EXPECT, EFAULT_WAT, PROGRAM_WAT


BINARY = Path(__file__).resolve().parents[2] / 'out/clever-wasm-pure'

# Use a 9-argument import (overflow ABI), a signed seek, and an iovec in the
# newly committed page. A masked proc_exit(256) must not resume at unreachable.
FILE_WAT = r'''(module
  (import "wasi_snapshot_preview1" "path_open" (func $open (param i32 i32 i32 i32 i32 i64 i64 i32 i32) (result i32)))
  (import "wasi_snapshot_preview1" "fd_seek" (func $seek (param i32 i64 i32 i32) (result i32)))
  (import "wasi_snapshot_preview1" "fd_close" (func $close (param i32) (result i32)))
  (import "wasi_snapshot_preview1" "fd_read" (func $read (param i32 i32 i32 i32) (result i32)))
  (import "wasi_snapshot_preview1" "fd_write" (func $write (param i32 i32 i32 i32) (result i32)))
  (import "wasi_snapshot_preview1" "poll_oneoff" (func $poll (param i32 i32 i32 i32) (result i32)))
  (import "wasi_snapshot_preview1" "proc_exit" (func $exit (param i32)))
  (memory (export "memory") 1 2)
  (data (i32.const 0) "input")
  (func $check (param i32) (if (local.get 0) (then unreachable)))
  (func (export "_start") (local $fd i32)
    (call $check (call $open (i32.const 3) (i32.const 0) (i32.const 0) (i32.const 5)
      (i32.const 0) (i64.const 6) (i64.const 0) (i32.const 0) (i32.const 8)))
    (local.set $fd (i32.load (i32.const 8)))
    (call $check (call $seek (local.get $fd) (i64.const -3) (i32.const 2) (i32.const 16)))
    (call $check (i32.ne (memory.grow (i32.const 1)) (i32.const 1)))
    (i32.store (i32.const 65536) (i32.const 131069))
    (i32.store (i32.const 65540) (i32.const 3))
    (call $check (call $read (local.get $fd) (i32.const 65536) (i32.const 1) (i32.const 24)))
    (call $check (call $close (local.get $fd)))
    (i64.store (i32.const 64) (i64.const 123))
    (i64.store (i32.const 88) (i64.const 2000000))
    (call $check (call $poll (i32.const 64) (i32.const 128) (i32.const 1) (i32.const 160)))
    (call $check (i64.ne (i64.load (i32.const 128)) (i64.const 123)))
    (call $check (call $write (i32.const 1) (i32.const 65536) (i32.const 1) (i32.const 24)))
    (call $exit (i32.const 256)) unreachable))'''


def test_pure_host():
    with tempfile.TemporaryDirectory() as root:
        Path(root, 'input').write_bytes(b'prefixOK\n')
        for name, wat in [('bounds', EFAULT_WAT), ('deep', PROGRAM_WAT), ('file', FILE_WAT)]:
            subprocess.run(['wat2wasm', '-', '-o', name + '.wasm'], input=wat.encode(), cwd=root, check=True)
        for mode in ('--interp', '--jit'):
            def guest(module, *opts):
                return subprocess.run([BINARY, 'run', mode, '--dir', '.', *opts, module + '.wasm'],
                                      env={**os.environ, 'CLEVER_ROOT': root}, capture_output=True, timeout=5)
            for fn, expected in EFAULT_EXPECT.items():
                r = guest('bounds', '--invoke', fn)
                assert (r.returncode, r.stdout) == (0, (expected + '\n').encode()), (mode, fn, r)
            r = guest('deep')
            assert (r.returncode, r.stdout) == (42, b''), r
            r = guest('file')
            assert (r.returncode, r.stdout) == (0, b'OK\n'), r
            r = guest('deep', '--invoke', 'trap_oob')
            assert r.returncode == 134 and b'status 4\n' in r.stderr, r


if __name__ == '__main__':
    test_pure_host()
