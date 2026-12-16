#!/usr/bin/env python3
"""Read a profile of kwemu's compiled code.

Build a runner with CPU_FLAGS="-mcpu=native -DCW_KWEMU_PROFILE" JIT_OUT=DIR tools/build_unkernel.sh, run
it with CW_KWEMU_PROFILE=FOLDER, then:

    tools/kwemu_profile.py FOLDER                      where the time went, and the hottest modules
    tools/kwemu_profile.py FOLDER --phases LOG         the same split by the "Running X" lines of LOG
    tools/kwemu_profile.py FOLDER --show CPU:SEQ       annotated code of one module
    tools/kwemu_profile.py FOLDER --extract CPU:SEQ F  its Wasm
    tools/kwemu_profile.py FOLDER --corpus DIR N       the N hottest modules, as files
"""
import argparse
import collections
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

OBJDUMP = shutil.which("llvm-objdump") or "/opt/homebrew/opt/llvm/bin/llvm-objdump"
HOST, KERNEL, STALE = 0xffffffff, 0, 0xfffffffe


def packs(folder):
    """{(cpu, seq): (file, wasm offset, wasm bytes, code words, ms)}"""
    out = {}
    for name in os.listdir(folder):
        if not (m := re.fullmatch(r"cpu(\d+)\.pack", name)):
            continue
        path, at = os.path.join(folder, name), 0
        size = os.path.getsize(path)
        with open(path, "rb") as f:
            while at + 16 <= size:
                f.seek(at)
                seq, wasm, words, ms = struct.unpack("<4I", f.read(16))
                if at + 16 + wasm + 4 * words > size:
                    break
                out[int(m[1]), seq] = (path, at + 16, wasm, words, ms)
                at += 16 + wasm + 4 * words
    return out


def samples(folder):
    data = open(os.path.join(folder, "samples.bin"), "rb").read()
    return struct.iter_unpack("<4I", data[:len(data) & ~15])


def read(entry, code):
    path, at, wasm, words, _ = entry
    with open(path, "rb") as f:
        f.seek(at + (wasm if code else 0))
        return f.read(4 * words if code else wasm)


def disassemble(code):
    with tempfile.TemporaryDirectory() as d:
        src, obj = os.path.join(d, "a.s"), os.path.join(d, "a.o")
        with open(src, "w") as f:
            f.write("\n".join(f".inst {w}" for (w,) in struct.iter_unpack("<I", code)))
        subprocess.run(["clang", "-target", "arm64-linux-gnu", "-c", src, "-o", obj], check=True)
        text = subprocess.run([OBJDUMP, "-d", "--no-show-raw-insn", "--mattr=+all", obj], check=True, capture_output=True, text=True).stdout
    return [m[1].replace("\t", " ") for line in text.splitlines() if (m := re.match(r"\s*[0-9a-f]+:\s+(.*)", line))]


def split(counter, mods, top):
    total = sum(counter.values())
    kinds = collections.Counter()
    for (cpu, seq), n in counter.items():
        kinds["kernel" if seq == KERNEL else "host" if seq == HOST else "freed" if seq == STALE else "guest"] += n
    print(f"  {total} samples: " + ", ".join(f"{k} {100 * n / max(total, 1):.1f}%" for k, n in kinds.most_common()))
    for (cpu, seq), n in [x for x in counter.most_common() if x[0][1] not in (KERNEL, HOST, STALE)][:top]:
        e = mods.get((cpu, seq))
        if e:
            print(f"    {cpu}:{seq:<6} {100 * n / total:6.2f}%  {e[2]:6} B wasm  {e[3]:6} words")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("folder")
    p.add_argument("--phases")
    p.add_argument("--show")
    p.add_argument("--min", type=float, default=0.0, help="--show: hide code with fewer percent of the module's samples")
    p.add_argument("--extract", nargs=2)
    p.add_argument("--corpus", nargs=2)
    p.add_argument("--top", type=int, default=12)
    a = p.parse_args()
    mods = packs(a.folder)
    if a.extract:
        key = tuple(map(int, a.extract[0].split(":")))
        open(a.extract[1], "wb").write(read(mods[key], False))
        return
    if a.show:
        key = tuple(map(int, a.show.split(":")))
        hits = collections.Counter(off for _, cpu, seq, off in samples(a.folder) if (cpu, seq) == key)
        total = sum(hits.values()) or 1
        for i, line in enumerate(disassemble(read(mods[key], True))):
            share = 100 * hits[i] / total
            if share >= a.min:
                print(f"{i:6} {share:6.2f} {'#' * int(share * 2):10.10} {line}")
        return
    if a.corpus:
        hits = collections.Counter((cpu, seq) for _, cpu, seq, _ in samples(a.folder) if seq not in (KERNEL, HOST, STALE))
        os.makedirs(a.corpus[0], exist_ok=True)
        for k, n in hits.most_common(int(a.corpus[1])):
            if k in mods:
                open(os.path.join(a.corpus[0], f"{n:08}-{k[0]}-{k[1]}.wasm"), "wb").write(read(mods[k], False))
        return
    if a.phases:
        marks = [(0.0, "boot")]
        section = "SC"
        for line in open(a.phases):
            if m := re.match(r"\s*([\d.]+) +Running (.+?)\s*$", line):
                marks.append((float(m[1]), f"{section} {m[2]}"))
            elif re.search(r"Multi-Core\s*$", line):
                section = "MC"
        first = min(ms for *_, ms in mods.values()) if mods else 0
        base = None
        per = [collections.Counter() for _ in marks]
        for ms, cpu, seq, _ in samples(a.folder):
            base = ms if base is None else base
            t = (ms - base) / 1000
            i = len(marks) - 1
            while i and marks[i][0] > t + 3:  # the log starts with the process, the samples with the machine
                i -= 1
            per[i][cpu, seq] += 1
        for (t, name), c in zip(marks, per):
            print(f"{name} (from {t:.0f} s)")
            split(c, mods, a.top)
        return
    split(collections.Counter((cpu, seq) for _, cpu, seq, _ in samples(a.folder)), mods, a.top)


if __name__ == "__main__":
    sys.exit(main())
