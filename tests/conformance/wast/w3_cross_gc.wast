;; Where gc (Track W3-4) meets exceptions (W3-1), tail calls, function references and tables (W3-2) and
;; extended memories (W3-3). Objects and exnrefs live in native frames while either store fills up, so
;; both collectors must see both kinds of root. Both engines must agree.

(module
  (type $node (struct (field $v i64) (field $next (ref null $node))))
  (type $box (struct (field $v (mut i64))))
  (type $arr (array (mut i32)))
  (type $f (func (param (ref null $node) i64) (result i64)))
  (tag $obj (param (ref null $node)))
  (tag $num (param i64))
  (memory $a 1)
  (memory $b i64 1 4)
  (table $t 2 (ref null $f))
  (elem (table $t) (i32.const 0) (ref null $f) (ref.func $sum) (ref.func $thrower))
  (global $seen (mut i64) (i64.const 0))

  (func $churn (param $n i32)
    (loop $l
      (drop (struct.new $node (i64.const -1) (ref.null $node)))
      (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1))))))
  (func $list (param $n i32) (result (ref null $node)) (local $r (ref null $node))
    (loop $l
      (local.set $r (struct.new $node (i64.extend_i32_u (local.get $n)) (local.get $r)))
      (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
    (local.get $r))
  ;; A tail call carries the reference through every frame.
  (func $sum (type $f)
    (if (ref.is_null (local.get 0)) (then (return (local.get 1))))
    (return_call $sum (struct.get $node $next (local.get 0))
      (i64.add (local.get 1) (struct.get $node $v (local.get 0)))))
  (func $thrower (type $f)
    (call $churn (i32.const 400000))
    (throw $obj (local.get 0)))

  ;; The payload is the only reference to the list while the arena is collected.
  (func (export "payload-root") (result i64)
    (return_call $sum
      (block $h (result (ref null $node))
        (try_table (catch $obj $h) (throw $obj (call $list (i32.const 1000))))
        (unreachable))
      (i64.const 0)))

  ;; The list is reachable through the exnref alone, which a native frame holds.
  (func (export "exnref-root") (result i64) (local $x exnref)
    (local.set $x
      (block $h (result exnref)
        (try_table (catch_all_ref $h) (throw $obj (call $list (i32.const 2000))))
        (unreachable)))
    (call $churn (i32.const 900000))
    (call $sum
      (block $h (result (ref null $node))
        (try_table (catch $obj $h) (throw_ref (local.get $x)))
        (unreachable))
      (i64.const 0)))

  ;; The callee, reached through a table, collects and then throws its argument.
  (func (export "table-throw") (param $i i32) (result i64) (local $keep (ref null $node))
    (local.set $keep (call $list (i32.const 500)))
    (i64.add
      (block $out (result i64)
        (call $sum
          (block $h (result (ref null $node))
            (br $out (try_table (result i64) (catch $obj $h)
              (call_indirect $t (type $f) (call $list (i32.const 300)) (i64.const 5) (local.get $i)))))
          (i64.const 100000)))
      (call $sum (local.get $keep) (i64.const 0))))

  ;; More exnrefs than the store has slots, all but the last few dropped, with live objects around.
  (func (export "store-full") (param $n i32) (result i64) (local $x exnref) (local $l (ref null $node)) (local $s i64)
    (local.set $l (call $list (i32.const 100)))
    (loop $l
      (local.set $x
        (block $h (result i64 exnref)
          (try_table (catch_ref $num $h) (throw $num (i64.extend_i32_u (local.get $n))))
          (unreachable)))
      (local.set $s (i64.add (local.get $s)))
      (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
    (call $churn (i32.const 500000))
    (i64.add (call $sum (local.get $l) (local.get $s))
      (block $h (result i64)
        (try_table (catch $num $h) (throw_ref (local.get $x)))
        (unreachable))))

  ;; Accessor traps and casts inside a region are traps, not exceptions.
  (func (export "trap-in-region") (param $r i32) (result i64)
    (block $h
      (try_table (catch_all $h)
        (return (struct.get $node $v (if (result (ref null $node)) (local.get $r)
          (then (struct.new $node (i64.const 9) (ref.null $node))) (else (ref.null $node)))))))
    (i64.const -1))

  ;; The inliner folds accessors on reference locals; stores go to two memories and an array.
  (func $get (param $b (ref $box)) (result i64) (local $u (ref null $node))
    (if (result i64) (ref.is_null (local.get $u)) (then (struct.get $box $v (local.get $b))) (else (i64.const -5))))
  (func (export "mixed") (param $n i32) (result i64)
    (local $b (ref $box)) (local $a (ref $arr)) (local $i i32) (local $s i64)
    (local.set $b (struct.new $box (i64.const 0)))
    (local.set $a (array.new $arr (i32.const 1) (i32.const 16)))
    (loop $l
      (struct.set $box $v (local.get $b) (i64.add (call $get (local.get $b)) (i64.const 3)))
      (array.set $arr (local.get $a) (i32.and (local.get $i) (i32.const 15)) (local.get $i))
      (i64.store $b (i64.const 65528) (call $get (local.get $b)))
      (i32.store $a (i32.const 12) (array.get $arr (local.get $a) (i32.and (local.get $i) (i32.const 15))))
      (local.set $s (i64.add (local.get $s) (i64.add (i64.load $b (i64.const 65528)) (i64.load32_u $a (i32.const 12)))))
      (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (local.get $n))))
    (local.get $s))
)

(assert_return (invoke "payload-root") (i64.const 500500))
(assert_return (invoke "exnref-root") (i64.const 2001000))
(assert_return (invoke "table-throw" (i32.const 0)) (i64.const 170405))
(assert_return (invoke "table-throw" (i32.const 1)) (i64.const 270400))
(assert_return (invoke "store-full" (i32.const 1000)) (i64.const 505551))
(assert_return (invoke "trap-in-region" (i32.const 1)) (i64.const 9))
(assert_trap (invoke "trap-in-region" (i32.const 0)) "null structure reference")
(assert_return (invoke "mixed" (i32.const 1000)) (i64.const 2001000))
(assert_return (invoke "exnref-root") (i64.const 2001000))
