;; clever-wasm's own checks of natively compiled exception handling (src/jit_eh.clvr): handlers
;; dispatched in compiled code, guarded calls, catch_ref / catch_all_ref, exnref locals, collection of
;; the exception store under native frames, and native / interpreted frames mixed with legacy handlers.
;; Every assertion also compares the interpreter with the JIT (run_wasm3_spec.py, suite clever-wasm).

(module
  (tag $e (param i32))
  (tag $f (param f64 i64))
  (tag $g)
  (type $ii (func (param i32) (result i32)))
  (table 2 funcref)
  (elem (i32.const 0) $thrower $id)
  (func $id (param i32) (result i32) (local.get 0))
  ;; throws $e x when x > 10 else returns x*2
  (func $thrower (export "thrower") (param i32) (result i32)
    (if (i32.gt_u (local.get 0) (i32.const 10)) (then (throw $e (local.get 0))))
    (i32.mul (local.get 0) (i32.const 2)))
  (func $throwf (param f64) (result f64)
    (throw $f (local.get 0) (i64.const 7)))
  ;; 1. local throw caught statically
  (func (export "local") (param i32) (result i32)
    (block $h (result i32)
      (try_table (catch $e $h)
        (throw $e (i32.add (local.get 0) (i32.const 100))))
      (i32.const -1)))
  ;; 2. guarded call caught
  (func (export "guard") (param i32) (result i32)
    (local $acc i32)
    (local.set $acc (i32.const 5))
    (block $h (result i32)
      (try_table (result i32) (catch $e $h)
        (call $thrower (local.get 0))
        (local.get $acc) (i32.add))
      (return))
    (i32.add (i32.const 1000)))
  ;; 3. catch_all of an f64 tag, value kept across
  (func (export "all") (param f64) (result f64)
    (local $k f64)
    (local.set $k (f64.const 1.5))
    (block $h
      (try_table (catch_all $h)
        (drop (call $throwf (local.get 0)))))
    (f64.add (local.get $k) (local.get 0)))
  ;; 4. f64/i64 payload
  (func (export "fpay") (param f64) (result f64)
    (block $h (result f64 i64)
      (try_table (catch $f $h)
        (drop (call $throwf (local.get 0))))
      (f64.const 0) (i64.const 0))
    (f64.convert_i64_s) (f64.add))
  ;; 5. uncaught
  (func (export "uncaught") (param i32) (result i32)
    (call $thrower (local.get 0)))
  ;; 6. nested: inner catches $g only, outer catches $e
  (func (export "nested") (param i32) (result i32)
    (block $outer (result i32)
      (try_table (result i32) (catch $e $outer)
        (block $inner
          (try_table (catch $g $inner)
            (drop (call $thrower (local.get 0))))
          (return (i32.const 1)))
        (i32.const 2)))
    (i32.add (i32.const 500)))
  ;; 7. propagate through a function with a non-matching handler
  (func $mid (param i32) (result i32)
    (block $inner
      (try_table (catch $g $inner)
        (return (call $thrower (local.get 0)))))
    (i32.const -7))
  (func (export "prop") (param i32) (result i32)
    (block $h (result i32)
      (try_table (result i32) (catch $e $h)
        (call $mid (local.get 0)))
      (return))
    (i32.add (i32.const 9000)))
  ;; 8. trap in guarded callee
  (func $boom (param i32) (result i32) (unreachable))
  (func (export "trap") (param i32) (result i32)
    (block $h
      (try_table (catch_all $h)
        (return (call $boom (local.get 0)))))
    (i32.const 3))
  ;; 9. call_indirect guarded
  (func (export "ind") (param i32 i32) (result i32)
    (block $h (result i32)
      (try_table (result i32) (catch $e $h)
        (call_indirect (type $ii) (local.get 0) (local.get 1)))
      (return))
    (i32.add (i32.const 77)))
  ;; 10. throw_ref null
  (func (export "tref") (result i32)
    (block $h
      (try_table (catch_all $h)
        (throw_ref (ref.null exn))))
    (i32.const 4))
  ;; 11. loop of guarded calls (benchmark shape)
  (func $hot (param i32) (result i32)
    (local $s i32)
    (loop $l
      (local.set $s (i32.add (local.get $s) (local.get 0)))
      (local.set 0 (i32.sub (local.get 0) (i32.const 1)))
      (br_if $l (local.get 0)))
    (local.get $s))
  (func (export "bench") (param i32) (result i32)
    (block $h
      (try_table (catch_all $h)
        (return (call $hot (local.get 0)))))
    (i32.const -1))
  (func (export "loopcall") (param i32) (result i32)
    (local $i i32) (local $s i32)
    (loop $l
      (local.set $s (i32.add (local.get $s)
        (block $h (result i32)
          (try_table (result i32) (catch $e $h) (call $thrower (local.get $i))))))
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br_if $l (i32.lt_u (local.get $i) (local.get 0))))
    (local.get $s))
)

(assert_return (invoke "local" (i32.const 5)) (i32.const 105))
(assert_return (invoke "guard" (i32.const 3)) (i32.const 11))
(assert_return (invoke "guard" (i32.const 30)) (i32.const 1030))
(assert_return (invoke "all" (f64.const 2)) (f64.const 3.5))
(assert_return (invoke "fpay" (f64.const 2)) (f64.const 9))
(assert_return (invoke "uncaught" (i32.const 3)) (i32.const 6))
(assert_exception (invoke "uncaught" (i32.const 30)))
(assert_return (invoke "nested" (i32.const 1)) (i32.const 1))
(assert_return (invoke "nested" (i32.const 30)) (i32.const 530))
(assert_return (invoke "prop" (i32.const 3)) (i32.const 6))
(assert_return (invoke "prop" (i32.const 30)) (i32.const 9030))
(assert_trap (invoke "trap" (i32.const 1)) "unreachable")
(assert_return (invoke "ind" (i32.const 4) (i32.const 0)) (i32.const 8))
(assert_return (invoke "ind" (i32.const 4) (i32.const 1)) (i32.const 4))
(assert_return (invoke "ind" (i32.const 40) (i32.const 0)) (i32.const 117))
(assert_trap (invoke "ind" (i32.const 4) (i32.const 2)) "undefined element")
(assert_trap (invoke "tref") "null exception reference")
(assert_return (invoke "bench" (i32.const 100)) (i32.const 5050))
(assert_return (invoke "loopcall" (i32.const 10)) (i32.const 90))
(assert_return (invoke "loopcall" (i32.const 40)) (i32.const 835))

(module
  (tag $e (param i32))
  (tag $g)
  (func $thrower (param i32) (result i32)
    (if (i32.gt_u (local.get 0) (i32.const 10)) (then (throw $e (local.get 0))))
    (i32.mul (local.get 0) (i32.const 2)))
  ;; catch_ref then rethrow via throw_ref, caught by outer catch
  (func (export "rethrow") (param i32) (result i32)
    (block $outer (result i32)
      (try_table (result i32) (catch $e $outer)
        (block $h (result i32 exnref)
          (try_table (result i32) (catch_ref $e $h)
            (call $thrower (local.get 0)))
          (return))
        (throw_ref)))
    (i32.add (i32.const 7000)))
  ;; catch_all_ref then rethrow to caller
  (func $mid (param i32) (result i32)
    (block $h (result exnref)
      (try_table (result i32) (catch_all_ref $h)
        (call $thrower (local.get 0)))
      (return))
    (throw_ref))
  (func (export "midcatch") (param i32) (result i32)
    (block $h (result i32)
      (try_table (result i32) (catch $e $h) (call $mid (local.get 0)))
      (return))
    (i32.add (i32.const 100)))
  ;; local throw caught by catch_ref in the same function
  (func (export "localref") (param i32) (result i32)
    (block $h (result i32 exnref)
      (try_table (catch_ref $e $h)
        (throw $e (local.get 0)))
      (unreachable))
    (drop))
  ;; many exnrefs dropped: needs collection
  (func (export "many") (param i32) (result i32)
    (local $i i32) (local $s i32)
    (loop $l
      (block $h (result i32 exnref)
        (try_table (catch_ref $e $h)
          (drop (call $thrower (i32.add (local.get $i) (i32.const 11)))))
        (i32.const 0) (ref.null exn))
      (drop)
      (local.set $s (i32.add (local.get $s)))
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br_if $l (i32.lt_u (local.get $i) (local.get 0))))
    (local.get $s))
  ;; keep exnrefs alive in a local across throws, rethrow the first at the end
  (func (export "keep") (param i32) (result i32)
    (local $i i32) (local $first exnref) (local $x exnref)
    (loop $l
      (block $h (result i32 exnref)
        (try_table (catch_ref $e $h)
          (drop (call $thrower (i32.add (local.get $i) (i32.const 11)))))
        (i32.const 0) (ref.null exn))
      (local.set $x)
      (drop)
      (if (ref.is_null (local.get $first)) (then (local.set $first (local.get $x))))
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br_if $l (i32.lt_u (local.get $i) (local.get 0))))
    (block $h (result i32)
      (try_table (catch $e $h) (throw_ref (local.get $first)))
      (i32.const -1)))
)

(assert_return (invoke "rethrow" (i32.const 3)) (i32.const 6))
(assert_return (invoke "rethrow" (i32.const 30)) (i32.const 7030))
(assert_return (invoke "midcatch" (i32.const 4)) (i32.const 8))
(assert_return (invoke "midcatch" (i32.const 40)) (i32.const 140))
(assert_return (invoke "localref" (i32.const 9)) (i32.const 9))
;; More exceptions than the store holds (256), dropped at once or kept in a local.
(assert_return (invoke "many" (i32.const 1000)) (i32.const 510500))
(assert_return (invoke "keep" (i32.const 5)) (i32.const 11))
(assert_return (invoke "keep" (i32.const 600)) (i32.const 11))

;; A native frame keeps an exnref while an interpreted callee (return_call keeps it interpreted)
;; fills the store: the collector runs from the interpreter with the native frames as roots.
(module
  (tag $e (param i32))
  (func $thrower (param i32) (result i32)
    (if (i32.gt_u (local.get 0) (i32.const 10)) (then (throw $e (local.get 0))))
    (i32.mul (local.get 0) (i32.const 2)))
  (func $id (param i32) (result i32) (local.get 0))
  ;; interpreted (return_call): churn the store with catch_ref
  (func $churn (param i32) (result i32)
    (local $i i32) (local $s i32)
    (loop $l
      (block $h (result i32 exnref)
        (try_table (catch_ref $e $h)
          (drop (call $thrower (i32.add (local.get $i) (i32.const 11)))))
        (i32.const 0) (ref.null exn))
      (drop)
      (local.set $s (i32.add (local.get $s)))
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br_if $l (i32.lt_u (local.get $i) (local.get 0))))
    (return_call $id (local.get $s)))
  (func (export "hold") (param i32) (result i32)
    (local $x exnref) (local $r i32)
    (block $h (result i32 exnref)
      (try_table (catch_ref $e $h) (drop (call $thrower (i32.const 77))))
      (unreachable))
    (local.set $x) (drop)
    (local.set $r (call $churn (local.get 0)))
    (block $h2 (result i32)
      (try_table (catch $e $h2) (throw_ref (local.get $x)))
      (i32.const -1))
    (i32.add (local.get $r)))
)

(assert_return (invoke "hold" (i32.const 5)) (i32.const 142))
(assert_return (invoke "hold" (i32.const 300)) (i32.const 48227))
(assert_return (invoke "hold" (i32.const 1000)) (i32.const 510577))

;; Legacy handlers stay interpreted; their callees are native, and their exceptions are collected.
(module
  (tag $e (param i32))
  (func $thrower (param i32) (result i32)
    (if (i32.gt_u (local.get 0) (i32.const 10)) (then (throw $e (local.get 0))))
    (i32.mul (local.get 0) (i32.const 2)))
  (func (export "legacy") (param i32) (result i32)
    (local $i i32) (local $s i32)
    loop $l
      try
        (local.set $s (i32.add (local.get $s) (call $thrower (i32.add (local.get $i) (i32.const 11)))))
      catch $e
        (local.set $s (i32.add (local.get $s)))
      end
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br_if $l (i32.lt_u (local.get $i) (local.get 0)))
    end
    (local.get $s))
  (func $rethrower (param i32) (result i32)
    try (result i32)
      (call $thrower (local.get 0))
    catch_all
      rethrow 0
    end)
  (func (export "rethrow") (param i32) (result i32)
    (local $i i32) (local $s i32)
    loop $l
      try
        (local.set $s (i32.add (local.get $s) (call $rethrower (i32.add (local.get $i) (i32.const 11)))))
      catch $e
        (local.set $s (i32.add (local.get $s)))
      end
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br_if $l (i32.lt_u (local.get $i) (local.get 0)))
    end
    (local.get $s))
  (func (export "deleg") (param i32) (result i32)
    try (result i32)
      try (result i32)
        (call $thrower (local.get 0))
      delegate 0
    catch $e
      (i32.add (i32.const 1000))
    end)
  (func (export "plain") (param i32) (result i32) (call $thrower (local.get 0)))
)

(assert_return (invoke "legacy" (i32.const 5)) (i32.const 65))
(assert_return (invoke "legacy" (i32.const 1000)) (i32.const 510500))
(assert_return (invoke "rethrow" (i32.const 1000)) (i32.const 510500))
(assert_return (invoke "deleg" (i32.const 3)) (i32.const 6))
(assert_return (invoke "deleg" (i32.const 30)) (i32.const 1030))
(assert_return (invoke "plain" (i32.const 3)) (i32.const 6))
(assert_exception (invoke "plain" (i32.const 30)))
