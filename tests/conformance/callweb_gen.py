#!/usr/bin/env python3
"""Generate a module (WAT on stdout) whose native code is easy to make depend on compilation order.

    callweb_gen.py [seed] [functions]

It is a web of calls between functions of three kinds, at random distances from each other:
  tiny    inlined everywhere, so that a caller can lose all its calls
  shared  several callers: compiled on their own, and their callers care which registers they use
  once    one caller, which may absorb the body, or not if its budget runs out
Some calls go through a table, so that functions also refer to shared addresses. No recursion: a
function only calls higher-numbered ones. tools/build_jit.sh compiles the result again and again with
several thread counts (jit_determinism.c)."""
import random
import sys


def module(rng, n):
    kinds = [rng.choices(["tiny", "shared", "once"], [3, 5, 3])[0] for _ in range(n)]
    once = [i for i in range(n) if kinds[i] == "once"]
    calls = [[] for _ in range(n)]
    for i in once:
        if i:
            calls[rng.randrange(max(0, i - 60), i)].append(i)
    out = ["(module (memory 1) (type $t (func (param i32 i32) (result i32)))",
           f"(table {n} funcref) (elem (i32.const 0) func {' '.join(f'$f{i}' for i in range(n) if kinds[i] == 'shared')})"]
    shared = sum(k == "shared" for k in kinds)
    for i, kind in enumerate(kinds):
        body = []
        if kind == "tiny":
            body.append("(local.set 0 (i32.%s (local.get 0) (i32.add (local.get 1) (i32.const %d))))"
                        % (rng.choice(["add", "xor", "sub"]), rng.randrange(99)))
            n_locals = 0
        else:
            n_locals = rng.choice([2, 4, 8, 14, 22])
            later = [j for j in range(i + 1, min(n, i + 120)) if kinds[j] != "once"]
            tiny = [j for j in later if kinds[j] == "tiny"]
            pool = tiny if rng.random() < 0.5 else later
            calls[i] += rng.sample(pool, min(len(pool), rng.choice([0, 1, 2, 3])))
            rng.shuffle(calls[i])
            local = lambda: rng.randrange(n_locals + 2)
            for _ in range(rng.choice([3, 8, 20, 50])):
                body.append("(local.set %d (i32.%s (local.get %d) (i32.%s (local.get %d) (i32.const %d))))" % (
                    local(), rng.choice(["add", "sub", "mul", "xor", "and"]), local(),
                    rng.choice(["add", "rotl", "or"]), local(), rng.randrange(1 << 20)))
            for j in calls[i]:
                at = rng.randrange(len(body) + 1)
                body.insert(at, f"(local.set {local()} (call $f{j} (local.get {local()}) (local.get {local()})))")
            if rng.random() < 0.15:
                body.append(f"(if (i32.eq (local.get 0) (i32.const 77)) (then (local.set 1 (call_indirect (type $t) "
                            f"(local.get 0) (local.get 1) (i32.const {rng.randrange(shared)})))))")
            body.append("(i32.store (i32.const %d) (local.get %d))" % (4 * rng.randrange(1000), local()))
        out.append(f"(func $f{i} (type $t) {'(local ' + 'i32 ' * n_locals + ')' if n_locals else ''}")
        out += ["  " + s for s in body] + ["  (local.get 0))"]
    out.append("(export \"run\" (func $f0)))")
    return "\n".join(out)


if __name__ == "__main__":
    seed, n = (int(sys.argv[k]) if len(sys.argv) > k else d for k, d in ((1, 1), (2, 1200)))
    print(module(random.Random(seed), n))
