;; Control for eh_netwasm.wat: the same hot path in a module without exceptions.
(module
  (memory 1)
  (func $init (param $n i32)
    (local $i i32)
    (loop $l
      (i32.store8 (local.get $i) (i32.mul (local.get $i) (i32.const 167)))
      (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (local.get $n)))))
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
    (if (i32.eqz (local.get $n)) (then (unreachable)))
    (i32.xor (local.get $h) (i32.wrap_i64 (local.get $w))))
  (func (export "handle") (param $n i32) (param $rounds i32) (result i32)
    (call $init (i32.const 4096))
    (call $hot_loop (local.get $n) (local.get $rounds)))
  (func (export "guarded_calls") (param $k i32) (result i32)
    (local $s i32)
    (call $init (i32.const 64))
    (loop $l
      (local.set $s (i32.add (local.get $s) (call $hot_loop (i32.const 64) (i32.const 1))))
      (br_if $l (local.tee $k (i32.sub (local.get $k) (i32.const 1)))))
    (local.get $s))
  (func $sum_loop (param $n i32) (result i64)
    (local $s i64)
    (loop $l
      (local.set $s (i64.add (local.get $s) (i64.mul (i64.extend_i32_u (local.get $n)) (i64.const 3))))
      (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
    (local.get $s))
  (func (export "handle_sum") (param $n i32) (result i64) (call $sum_loop (local.get $n)))
)
