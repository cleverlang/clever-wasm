;; Native gc and stack switching (Track W3-4, docs/WASM3_JIT_GC_CONT.md). Every function here is
;; compiled by the JIT, so the collector runs under native frames: their references must be found
;; in registers, spill slots and the operand words of a runtime call, and a native `resume` runs
;; the continuation in the interpreter with the native roots below its prompt. The arena holds
;; below 2^20 words, so each test allocates several times that.

(module
  (type $node (struct (field $v i64) (field $next (ref null $node))))
  (type $quad (struct (field (ref null $node)) (field (ref null $node)) (field (ref null $node)) (field (ref null $node))))
  (type $pair (struct (field $a (mut (ref null $pair))) (field $b (mut i32))))
  (type $bytes (array (mut i8)))
  (type $shorts (array (mut i16)))
  (type $refs (array (mut anyref)))
  (type $wide (struct (field i32) (field (mut v128)) (field anyref)))
  (type $vecs (array (mut v128)))
  (type $f64s (array (mut f64)))
  (type $f32s (struct (field (mut f32)) (field (mut f64))))
  (type $proc (func))
  (type $cont (cont $proc))
  (tag $tick (param i64))
  (global $g (mut (ref null $node)) (ref.null $node))
  (table $t 4 anyref)
  (data $d "\01\02\03\fe\ff")

  (func $churn (export "churn") (param $n i32)
    (loop $l
      (drop (struct.new $node (i64.const -1) (ref.null $node)))
      (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1))))))

  (func $list (param $n i32) (result (ref null $node)) (local $r (ref null $node))
    (loop $l
      (local.set $r (struct.new $node (i64.extend_i32_u (local.get $n)) (local.get $r)))
      (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
    (local.get $r))

  (func $sum (param $r (ref null $node)) (result i64) (local $s i64)
    (block $done
      (loop $l
        (br_if $done (ref.is_null (local.get $r)))
        (local.set $s (i64.add (local.get $s) (struct.get $node $v (local.get $r))))
        (local.set $r (struct.get $node $next (local.get $r)))
        (br $l)))
    (local.get $s))

  ;; Roots in a local, on the operand stack of a caller, in a global and in a table.
  (func (export "local-root") (result i64) (local $r (ref null $node))
    (local.set $r (call $list (i32.const 1000)))
    (call $churn (i32.const 1000000))
    (call $sum (local.get $r)))

  (func (export "operand-root") (result i64)
    (call $list (i32.const 100))
    (call $churn (i32.const 600000))
    (call $sum))

  (func (export "global-root") (result i64)
    (global.set $g (call $list (i32.const 2000)))
    (call $churn (i32.const 600000))
    (call $sum (global.get $g)))

  (func (export "table-root") (result i64)
    (table.set $t (i32.const 3) (call $list (i32.const 10)))
    (call $churn (i32.const 600000))
    (call $sum (ref.cast (ref null $node) (table.get $t (i32.const 3)))))

  ;; Three lists live as operands of one struct.new while the fourth is built.
  (func (export "operand-deep") (result i64) (local $q (ref $quad))
    (local.set $q
      (struct.new $quad
        (call $list (i32.const 300))
        (call $list (i32.const 400))
        (call $list (i32.const 500))
        (block (result (ref null $node)) (call $churn (i32.const 700000)) (call $list (i32.const 600)))))
    (call $churn (i32.const 700000))
    (i64.add
      (i64.add (call $sum (struct.get $quad 0 (local.get $q))) (call $sum (struct.get $quad 1 (local.get $q))))
      (i64.add (call $sum (struct.get $quad 2 (local.get $q))) (call $sum (struct.get $quad 3 (local.get $q))))))

  ;; Allocation in the loop itself: the list is a loop-carried register.
  (func (export "inline-churn") (result i64) (local $r (ref null $node)) (local $n i32)
    (local.set $r (call $list (i32.const 50)))
    (local.set $n (i32.const 900000))
    (loop $l
      (drop (struct.new $pair (ref.null $pair) (local.get $n)))
      (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
    (call $sum (local.get $r)))

  (func $cycle (param $k i32) (result (ref $pair)) (local $p (ref $pair))
    (local.set $p (struct.new $pair (ref.null $pair) (local.get $k)))
    (struct.set $pair $a (local.get $p) (struct.new $pair (local.get $p) (i32.add (local.get $k) (i32.const 1))))
    (local.get $p))
  (func (export "cycles") (result i32) (local $keep (ref null $pair)) (local $n i32)
    (local.set $keep (call $cycle (i32.const 40)))
    (local.set $n (i32.const 300000))
    (loop $l
      (drop (call $cycle (local.get $n)))
      (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
    (if (result i32) (ref.eq (local.get $keep) (struct.get $pair $a (struct.get $pair $a (local.get $keep))))
      (then (i32.add (struct.get $pair $b (local.get $keep)) (struct.get $pair $b (struct.get $pair $a (local.get $keep)))))
      (else (i32.const -1))))

  ;; Packed, reference and v128 payloads survive being moved.
  (func (export "payloads") (result i64) (local $b (ref $bytes)) (local $s (ref $shorts)) (local $r (ref $refs))
      (local $w (ref $wide)) (local $v (ref $vecs)) (local $i i32) (local $acc i64)
    (call $churn (i32.const 10))
    (local.set $b (array.new $bytes (i32.const 0x1fe) (i32.const 13)))
    (local.set $s (array.new $shorts (i32.const 0x1ffff) (i32.const 7)))
    (local.set $r (array.new $refs (ref.i31 (i32.const 5)) (i32.const 3)))
    (local.set $v (array.new $vecs (v128.const i64x2 3 4) (i32.const 5)))
    (local.set $w (struct.new $wide (i32.const 9) (v128.const i64x2 10 20) (local.get $b)))
    (array.set $refs (local.get $r) (i32.const 1) (call $list (i32.const 4)))
    (call $churn (i32.const 700000))
    (loop $l
      (local.set $acc (i64.add (local.get $acc) (i64.extend_i32_s (array.get_s $bytes (local.get $b) (local.get $i)))))
      (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (array.len (local.get $b)))))
    (local.set $acc (i64.add (local.get $acc) (i64.extend_i32_u (array.get_u $shorts (local.get $s) (i32.const 6)))))
    (local.set $acc (i64.add (local.get $acc) (i64.extend_i32_u (i31.get_u (ref.cast (ref i31) (array.get $refs (local.get $r) (i32.const 2)))))))
    (local.set $acc (i64.add (local.get $acc) (call $sum (ref.cast (ref $node) (array.get $refs (local.get $r) (i32.const 1))))))
    (local.set $acc (i64.add (local.get $acc) (i64x2.extract_lane 1 (array.get $vecs (local.get $v) (i32.const 4)))))
    (local.set $acc (i64.add (local.get $acc) (i64x2.extract_lane 1 (struct.get $wide 1 (local.get $w)))))
    (local.set $acc (i64.add (local.get $acc) (i64.extend_i32_u (struct.get $wide 0 (local.get $w)))))
    (i64.add (local.get $acc)
      (i64.extend_i32_u (array.get_u $bytes (ref.cast (ref $bytes) (struct.get $wide 2 (local.get $w))) (i32.const 12)))))

  ;; Packed lanes: every byte and halfword position of a word, both extensions, neighbours intact.
  (func (export "lanes") (result i64) (local $b (ref $bytes)) (local $s (ref $shorts)) (local $i i32) (local $h i64)
    (local.set $b (array.new_default $bytes (i32.const 19)))
    (local.set $s (array.new_default $shorts (i32.const 11)))
    (loop $l
      (array.set $bytes (local.get $b) (local.get $i) (i32.sub (i32.mul (local.get $i) (i32.const 37)) (i32.const 300)))
      (array.set $shorts (local.get $s) (i32.rem_u (local.get $i) (i32.const 11)) (i32.mul (local.get $i) (i32.const -4099)))
      (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (i32.const 19))))
    (local.set $i (i32.const 0))
    (loop $l
      (local.set $h (i64.add (i64.mul (local.get $h) (i64.const 1000003))
        (i64.add (i64.extend_i32_s (array.get_s $bytes (local.get $b) (local.get $i)))
                 (i64.extend_i32_u (array.get_u $bytes (local.get $b) (local.get $i))))))
      (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (i32.const 19))))
    (local.set $i (i32.const 0))
    (loop $l
      (local.set $h (i64.add (i64.mul (local.get $h) (i64.const 1000003))
        (i64.add (i64.extend_i32_s (array.get_s $shorts (local.get $s) (local.get $i)))
                 (i64.extend_i32_u (array.get_u $shorts (local.get $s) (local.get $i))))))
      (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (i32.const 11))))
    (local.get $h))

  ;; Floating-point fields and elements keep their exact bits (NaN payloads included).
  (func (export "floats") (result i64) (local $a (ref $f64s)) (local $s (ref $f32s))
    (local.set $a (array.new $f64s (f64.const -0x1.8p-3) (i32.const 3)))
    (array.set $f64s (local.get $a) (i32.const 1) (f64.const nan:0x4000000000001))
    (local.set $s (struct.new $f32s (f32.const nan:0x200001) (f64.const 2.5)))
    (struct.set $f32s 0 (local.get $s) (f32.neg (struct.get $f32s 0 (local.get $s))))
    (i64.xor
      (i64.xor (i64.reinterpret_f64 (array.get $f64s (local.get $a) (i32.const 1)))
               (i64.reinterpret_f64 (array.get $f64s (local.get $a) (i32.const 2))))
      (i64.add (i64.extend_i32_u (i32.reinterpret_f32 (struct.get $f32s 0 (local.get $s))))
               (i64.reinterpret_f64 (struct.get $f32s 1 (local.get $s))))))

  ;; Segments and bulk operations.
  (elem $e anyref (ref.i31 (i32.const 7)) (ref.i31 (i32.const 8)) (ref.null any))
  (func (export "segments") (result i32) (local $b (ref $bytes)) (local $r (ref $refs))
    (local.set $b (array.new_data $bytes $d (i32.const 1) (i32.const 4)))
    (array.fill $bytes (local.get $b) (i32.const 0) (i32.const 0x55) (i32.const 1))
    (array.init_data $bytes $d (local.get $b) (i32.const 3) (i32.const 0) (i32.const 1))
    (local.set $r (array.new_elem $refs $e (i32.const 0) (i32.const 3)))
    (array.copy $refs $refs (local.get $r) (i32.const 2) (local.get $r) (i32.const 0) (i32.const 1))
    (i32.add
      (i32.add (array.get_u $bytes (local.get $b) (i32.const 0)) (array.get_s $bytes (local.get $b) (i32.const 2)))
      (i32.add (array.get_u $bytes (local.get $b) (i32.const 3))
               (i31.get_s (ref.cast (ref i31) (array.get $refs (local.get $r) (i32.const 2)))))))

  ;; Casts and branches on casts.
  (func $classify (param $x anyref) (result i32)
    (block $null
      (block $is_i31 (result (ref i31))
        (block $is_node (result (ref $node))
          (block $other (result anyref)
            (br_on_null $null (local.get $x))
            (br_on_cast $is_i31 anyref (ref i31))
            (br_on_cast $is_node anyref (ref $node))
            (br_on_cast_fail $other anyref (ref $bytes))
            (return (i32.add (array.len) (i32.const 3000))))
          (drop)
          (return (i32.const 4)))
        (return (i32.wrap_i64 (struct.get $node $v))))
      (return (i32.add (i31.get_s) (i32.const 2000))))
    (i32.const 1))
  (func (export "casts") (result i32)
    (i32.add
      (i32.add (call $classify (ref.null any)) (call $classify (ref.i31 (i32.const -5))))
      (i32.add
        (i32.add (call $classify (struct.new $node (i64.const 40) (ref.null $node)))
                 (call $classify (array.new_default $bytes (i32.const 6))))
        (i32.add (call $classify (array.new_default $shorts (i32.const 6)))
                 (i32.add (ref.test (ref null $node) (ref.null none)) (ref.test (ref $node) (ref.null none)))))))

  ;; Native traps, in the interpreter's order (null before bounds).
  (func (export "null-struct") (result i64) (struct.get $node $v (ref.null $node)))
  (func (export "null-array") (param i32) (result i32) (array.get_u $bytes (ref.null $bytes) (local.get 0)))
  (func (export "oob-get") (param i32) (result i32) (array.get_s $bytes (array.new_default $bytes (i32.const 5)) (local.get 0)))
  (func (export "oob-set") (param i32) (array.set $shorts (array.new_default $shorts (i32.const 5)) (local.get 0) (i32.const 1)))
  (func (export "null-i31") (result i32) (i31.get_u (ref.null i31)))
  (func (export "bad-cast") (result i32) (array.len (ref.cast (ref $bytes) (array.new_default $shorts (i32.const 1)))))

  ;; A generator: each step allocates far more than the arena while the native caller keeps a
  ;; list in a local and its running total in another, across every resume.
  (func $gen
    (local $i i64)
    (loop $l
      (call $churn (i32.const 20000))
      (suspend $tick (local.get $i))
      (br_if $l (i64.lt_u (local.tee $i (i64.add (local.get $i) (i64.const 1))) (i64.const 60)))))
  (elem declare func $gen)
  (func (export "resume-roots") (result i64) (local $k (ref null $cont)) (local $keep (ref null $node)) (local $acc i64)
    (local.set $keep (call $list (i32.const 70)))
    (local.set $k (cont.new $cont (ref.func $gen)))
    (block $done
      (loop $l
        (block $on_tick (result i64 (ref $cont))
          (resume $cont (on $tick $on_tick) (local.get $k))
          (br $done))
        (local.set $k)
        (local.set $acc (i64.add (local.get $acc) (call $sum (local.get $keep))))
        (local.set $acc (i64.add (local.get $acc)))
        (br $l)))
    (local.get $acc))
)

(assert_return (invoke "local-root") (i64.const 500500))
(assert_return (invoke "operand-root") (i64.const 5050))
(assert_return (invoke "global-root") (i64.const 2001000))
(assert_return (invoke "table-root") (i64.const 55))
(assert_return (invoke "operand-deep") (i64.const 430900))
(assert_return (invoke "inline-churn") (i64.const 1275))
(assert_return (invoke "cycles") (i32.const 81))
(assert_return (invoke "payloads") (i64.const 65811))
(assert_return (invoke "lanes") (i64.const 6738156646299857048))
(assert_return (invoke "floats") (i64.const -9207609433870303232))
(assert_return (invoke "segments") (i32.const 91))
(assert_return (invoke "casts") (i32.const 5047))
(assert_trap (invoke "null-struct") "null structure reference")
(assert_trap (invoke "null-array" (i32.const 9)) "null array reference")
(assert_trap (invoke "oob-get" (i32.const 5)) "out of bounds array access")
(assert_trap (invoke "oob-get" (i32.const -1)) "out of bounds array access")
(assert_trap (invoke "oob-set" (i32.const 5)) "out of bounds array access")
(assert_trap (invoke "null-i31") "null i31 reference")
(assert_trap (invoke "bad-cast") "cast failure")
(assert_return (invoke "resume-roots") (i64.const 150870))
(assert_return (invoke "local-root") (i64.const 500500))
