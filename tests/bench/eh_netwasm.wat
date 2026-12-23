;; NetWasm-shaped exception-handling benchmark (docs/WASM3_JIT_EH.md).
;; A request handler wraps its hot path in try_table and calls into it; the hot path hashes a
;; packet buffer (FNV-1a over bytes, then a mixing pass over words) and throws on a malformed
;; packet. Before native EH every function of such a module ran in the interpreter.
(module
  (memory 1)
  (tag $bad (param i32))
  (func $init (param $n i32)
    (local $i i32)
    (loop $l
      (i32.store8 (local.get $i) (i32.mul (local.get $i) (i32.const 167)))
      (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (local.get $n)))))
  ;; hot path: hash n bytes, `rounds` times
  (func $hot_loop (param $n i32) (param $rounds i32) (result i32)
    (local $h i32) (local $i i32) (local $w i64)
    (local.set $h (i32.const 0x811c9dc5))
    (loop $r
      (local.set $i (i32.const 0))
      (loop $l
        (local.set $h (i32.mul (i32.xor (local.get $h) (i32.load8_u (local.get $i))) (i32.const 0x01000193)))
        (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (local.get $n))))
      (local.set $i (i32.const 0))
      (loop $m
        (local.set $w (i64.add (i64.rotl (i64.xor (local.get $w) (i64.load (local.get $i))) (i64.const 13))
                               (i64.extend_i32_u (local.get $h))))
        (br_if $m (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 8))) (local.get $n))))
      (br_if $r (local.tee $rounds (i32.sub (local.get $rounds) (i32.const 1)))))
    (if (i32.eqz (local.get $n)) (then (throw $bad (i32.const 0))))
    (i32.xor (local.get $h) (i32.wrap_i64 (local.get $w))))
  ;; 1. try_table { call hot_loop }: the NetWasm shape
  (func (export "handle") (param $n i32) (param $rounds i32) (result i32)
    (call $init (i32.const 4096))
    (block $h (result i32)
      (try_table (result i32) (catch $bad $h)
        (call $hot_loop (local.get $n) (local.get $rounds)))
      (return))
    (i32.sub (i32.const -1)))
  ;; 2. per-call guard cost: k guarded calls of a small hot path
  (func (export "guarded_calls") (param $k i32) (result i32)
    (local $s i32)
    (call $init (i32.const 64))
    (loop $l
      (local.set $s (i32.add (local.get $s)
        (block $h (result i32)
          (try_table (result i32) (catch $bad $h)
            (call $hot_loop (i32.const 64) (i32.const 1))))))
      (br_if $l (local.tee $k (i32.sub (local.get $k) (i32.const 1)))))
    (local.get $s))
  ;; 3. throw path: k calls that each throw and are caught one frame up
  (func (export "throws") (param $k i32) (result i32)
    (local $s i32)
    (loop $l
      (local.set $s (i32.add (local.get $s)
        (block $h (result i32)
          (try_table (result i32) (catch $bad $h)
            (call $hot_loop (i32.const 0) (i32.const 1))))))
      (br_if $l (local.tee $k (i32.sub (local.get $k) (i32.const 1)))))
    (local.get $s))
  ;; 4. try_table { call sum_loop }: an arithmetic-only hot path
  (func $sum_loop (param $n i32) (result i64)
    (local $s i64)
    (loop $l
      (local.set $s (i64.add (local.get $s) (i64.mul (i64.extend_i32_u (local.get $n)) (i64.const 3))))
      (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
    (local.get $s))
  (func (export "handle_sum") (param $n i32) (result i64)
    (block $h (result i32)
      (try_table (result i64) (catch $bad $h)
        (call $sum_loop (local.get $n)))
      (return))
    (drop) (i64.const -1))
)
