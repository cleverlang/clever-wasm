;; The official gc suite never fills the heap. These scripts allocate many times the fixed arena
;; (below 2^20 words), so every live object is moved and every kind of root is exercised.

(module
  (type $node (struct (field $v i64) (field $next (ref null $node))))
  (type $pair (struct (field $a (mut (ref null $pair))) (field $b (mut i32))))
  (type $bytes (array (mut i8)))
  (type $shorts (array (mut i16)))
  (type $refs (array (mut anyref)))
  (type $wide (struct (field i32) (field (mut v128)) (field anyref)))
  (type $vecs (array (mut v128)))
  (type $fn (func (param i32) (result i32)))
  (type $closure (struct (field (ref $fn)) (field i32)))
  (global $g (mut (ref null $node)) (ref.null $node))
  (table $t 4 anyref)
  (tag $e (param (ref null $node)))

  ;; Garbage: n structs nobody keeps.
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

  ;; A list held by a local across a million dead allocations.
  (func (export "local-root") (result i64) (local $r (ref null $node))
    (local.set $r (call $list (i32.const 1000)))
    (call $churn (i32.const 1000000))
    (call $sum (local.get $r)))

  ;; Held only by the operand stack of a caller.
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

  ;; A reference held only by the payload of a caught exception.
  (func $park (result exnref) (local $x exnref)
    (block $h (result (ref null $node) exnref)
      (try_table (catch_ref $e $h) (throw $e (call $list (i32.const 20)))) (unreachable))
    (local.set $x) (drop) (local.get $x))
  (func (export "exception-root") (result i64) (local $x exnref)
    (local.set $x (call $park))
    (call $churn (i32.const 600000))
    (call $sum (block $h (result (ref null $node))
      (try_table (catch $e $h) (throw_ref (local.get $x))) (unreachable))))

  ;; Unreachable cycles are collected; the one that is kept stays intact.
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
    ;; 13 * -2 = -26, + 65535, + 5, + 10, + 4, + 20, + 9, + 254
    (local.set $acc (i64.add (local.get $acc) (i64.extend_i32_u (array.get_u $shorts (local.get $s) (i32.const 6)))))
    (local.set $acc (i64.add (local.get $acc) (i64.extend_i32_u (i31.get_u (ref.cast (ref i31) (array.get $refs (local.get $r) (i32.const 2)))))))
    (local.set $acc (i64.add (local.get $acc) (call $sum (ref.cast (ref $node) (array.get $refs (local.get $r) (i32.const 1))))))
    (local.set $acc (i64.add (local.get $acc) (i64x2.extract_lane 1 (array.get $vecs (local.get $v) (i32.const 4)))))
    (local.set $acc (i64.add (local.get $acc) (i64x2.extract_lane 1 (struct.get $wide 1 (local.get $w)))))
    (local.set $acc (i64.add (local.get $acc) (i64.extend_i32_u (struct.get $wide 0 (local.get $w)))))
    (i64.add (local.get $acc)
      (i64.extend_i32_u (array.get_u $bytes (ref.cast (ref $bytes) (struct.get $wide 2 (local.get $w))) (i32.const 12)))))

  ;; Closures: call_ref through a moved object.
  (func $add3 (type $fn) (i32.add (local.get 0) (i32.const 3)))
  (elem declare func $add3)
  (func (export "closure") (param i32) (result i32) (local $c (ref $closure))
    (local.set $c (struct.new $closure (ref.func $add3) (i32.const 100)))
    (call $churn (i32.const 600000))
    (i32.add (struct.get $closure 1 (local.get $c))
      (call_ref $fn (local.get 0) (struct.get $closure 0 (local.get $c)))))

  ;; Arrays of varying size, overlapping array.copy in both directions.
  (func (export "copy") (param $d i32) (param $s i32) (param $n i32) (result i64) (local $b (ref $bytes)) (local $i i32) (local $h i64)
    (local.set $b (array.new_default $bytes (i32.const 32)))
    (loop $l
      (array.set $bytes (local.get $b) (local.get $i) (local.get $i))
      (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (i32.const 32))))
    (array.copy $bytes $bytes (local.get $b) (local.get $d) (local.get $b) (local.get $s) (local.get $n))
    (local.set $i (i32.const 0))
    (loop $l
      (local.set $h (i64.add (i64.mul (local.get $h) (i64.const 31)) (i64.extend_i32_u (array.get_u $bytes (local.get $b) (local.get $i)))))
      (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (i32.const 32))))
    (local.get $h))

  ;; More live data than the arena holds traps, and leaves the instance usable.
  (func (export "exhaust") (local $r (ref null $node))
    (loop $l
      (local.set $r (struct.new $node (i64.const 0) (local.get $r)))
      (br $l)))
  (func (export "big") (param i32) (result i32) (array.len (array.new_default $bytes (local.get 0))))
)

(assert_return (invoke "local-root") (i64.const 500500))
(assert_return (invoke "operand-root") (i64.const 5050))
(assert_return (invoke "global-root") (i64.const 2001000))
(assert_return (invoke "table-root") (i64.const 55))
(assert_return (invoke "exception-root") (i64.const 210))
(assert_return (invoke "cycles") (i32.const 81))
(assert_return (invoke "payloads") (i64.const 65811))
(assert_return (invoke "closure" (i32.const 7)) (i32.const 110))
(assert_return (invoke "big" (i32.const 1000000)) (i32.const 1000000))
(assert_trap (invoke "big" (i32.const -1)) "GC heap exhausted")
(assert_trap (invoke "exhaust") "GC heap exhausted")
(assert_return (invoke "local-root") (i64.const 500500))
(assert_return (invoke "copy" (i32.const 0) (i32.const 0) (i32.const 32)) (i64.const -3521298348460875760))
(assert_return (invoke "copy" (i32.const 4) (i32.const 1) (i32.const 20)) (i64.const 334136985799775312))
(assert_return (invoke "copy" (i32.const 1) (i32.const 4) (i32.const 20)) (i64.const 7080005681860951120))
(assert_trap (invoke "copy" (i32.const 1) (i32.const 0) (i32.const 32)) "out of bounds array access")
(assert_trap (invoke "copy" (i32.const 0) (i32.const -1) (i32.const 2)) "out of bounds array access")
