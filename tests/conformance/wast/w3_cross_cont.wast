;; Where stack switching and the collector (Track W3-4) meet exceptions (W3-1), tail calls (W3-2),
;; extended memories (W3-3) and the interpreter's re-entry bridge. A function with a legacy `try` stays
;; interpreted, so it puts interpreter frames between native ones. Both engines must agree.

;; Exceptions out of a continuation, caught by the native function that resumed it.
(module
  (type $p (func (param i32) (result i32)))
  (type $v (func))
  (type $c (cont $p))
  (type $cv (cont $v))
  (type $back (func (param i32) (result i32)))
  (type $cb (cont $back))
  (tag $e (param i32))
  (tag $f (param i32))
  (tag $y (param i32) (result i32))
  (memory $a 1)
  (memory $m i64 1 4)
  (global $g (mut i32) (i32.const 0))
  (elem declare func $throws $step $later $tail $bump $inner $grower)

  (func $throws (type $p) (throw $e (i32.add (local.get 0) (i32.const 1))))
  (func (export "catch-resume") (param $x i32) (result i32) (local $k i32)
    (local.set $k (i32.mul (local.get $x) (i32.const 3)))
    (i32.add (local.get $k)
      (block $h (result i32)
        (try_table (result i32) (catch $e $h)
          (resume $c (local.get $x) (cont.new $c (ref.func $throws)))))))

  ;; The inner region does not match, the outer one does; the results path is taken for x = 0.
  (func $step (type $p)
    (if (i32.eqz (local.get 0)) (then (return (i32.const 70))))
    (throw $f (local.get 0)))
  (func (export "nested") (param $x i32) (result i32)
    (block $o (result i32)
      (try_table (result i32) (catch $f $o)
        (block $i (result i32)
          (try_table (result i32) (catch $e $i)
            (i32.add (i32.const 1) (resume $c (local.get $x) (cont.new $c (ref.func $step)))))))))

  ;; Suspends, is resumed inside the region, then throws: the label edge and the exception edge.
  (func $later (type $p)
    (throw $e (i32.add (local.get 0) (suspend $y (i32.const 10)))))
  (func (export "suspend-throw") (param $x i32) (result i32) (local $s i32) (local $k (ref null $cb))
    (block $h (result i32)
      (try_table (catch $e $h)
        (block $on (result i32 (ref $cb))
          (return (resume $c (on $y $on) (local.get $x) (cont.new $c (ref.func $later)))))
        (local.set $k) (local.set $s)
        (return (resume $cb (i32.add (local.get $s) (i32.const 5)) (local.get $k))))
      (unreachable))
    (i32.add (local.get $s)))

  ;; No handler here: the exception passes the resuming frame to its caller's handler.
  (func $inner (param $x i32) (result i32)
    (i32.mul (i32.const 2) (resume $c (local.get $x) (cont.new $c (ref.func $tail)))))
  (func $tail (type $p) (return_call $throws (i32.mul (local.get 0) (i32.const 7))))
  (func (export "caller-catches") (param $x i32) (result i32)
    (block $h (result i32) (try_table (result i32) (catch $e $h) (call $inner (local.get $x)))))
  (func (export "escapes") (param $x i32) (result i32) (call $inner (local.get $x)))

  ;; resume_throw into a suspended and into a fresh continuation, from a region.
  (func (export "resume-throw") (param $fresh i32) (result i32) (local $k (ref null $cb))
    (block $h (result i32)
      (try_table (result i32) (catch $f $h)
        (if (local.get $fresh)
          (then (return (resume_throw $c $f (i32.const 5) (cont.new $c (ref.func $later))))))
        (block $on (result i32 (ref $cb))
          (return (resume $c (on $y $on) (i32.const 1) (cont.new $c (ref.func $later)))))
        (local.set $k)
        (resume_throw $cb $f (i32.add (i32.const 80)) (local.get $k)))))

  ;; The continuation writes a global the loop reads, and grows a memory the loop uses.
  (func $bump (type $v) (global.set $g (i32.add (global.get $g) (i32.const 3))))
  (func (export "global") (param $n i32) (result i32) (local $s i32)
    (global.set $g (i32.const 0))
    (loop $l
      (local.set $s (i32.add (local.get $s) (global.get $g)))
      (resume $cv (cont.new $cv (ref.func $bump)))
      (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
    (i32.add (local.get $s) (global.get $g)))
  (func $grower (type $p)
    (drop (memory.grow $m (i64.const 1)))
    (i32.store $m (i64.const 70000) (local.get 0))
    (local.get 0))
  (func (export "grow") (param $x i32) (result i32)
    (i32.store $m (i64.const 8) (i32.const 11))
    (drop (resume $c (local.get $x) (cont.new $c (ref.func $grower))))
    (i32.add (i32.wrap_i64 (memory.size $m)) (i32.add (i32.load $m (i64.const 70000)) (i32.load $m (i64.const 8)))))
)
(assert_return (invoke "catch-resume" (i32.const 4)) (i32.const 17))
(assert_return (invoke "nested" (i32.const 0)) (i32.const 71))
(assert_return (invoke "nested" (i32.const 9)) (i32.const 9))
(assert_return (invoke "suspend-throw" (i32.const 100)) (i32.const 125))
(assert_return (invoke "caller-catches" (i32.const 6)) (i32.const 43))
(assert_exception (invoke "escapes" (i32.const 6)))
(assert_return (invoke "caller-catches" (i32.const 1)) (i32.const 8))
(assert_return (invoke "resume-throw" (i32.const 1)) (i32.const 5))
(assert_return (invoke "resume-throw" (i32.const 0)) (i32.const 90))
(assert_return (invoke "global" (i32.const 100)) (i32.const 15150))
(assert_return (invoke "grow" (i32.const 1000)) (i32.const 1013))

;; An interpreted frame inside the continuation calls a native-eligible function that suspends.
(module
  (type $v (func (param i32) (result i32)))
  (type $c (cont $v))
  (tag $y (param i32) (result i32))
  (tag $e)
  (elem declare func $body)
  (func $leaf (param $n i32) (result i32) (local $s i32)
    (loop $l
      (local.set $s (i32.add (local.get $s) (suspend $y (local.get $n))))
      (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
    (local.get $s))
  (func $body (type $v)
    try (result i32)
      local.get 0
      call $leaf
    catch $e
      i32.const -1
    end)
  (func (export "generator") (param $n i32) (result i32) (local $k (ref null $c)) (local $x i32)
    (local.set $k (cont.new $c (ref.func $body)))
    (local.set $x (local.get $n))
    (loop $l (result i32)
      (block $on (result i32 (ref $c))
        (return (resume $c (on $y $on) (local.get $x) (local.get $k))))
      (local.set $k)
      (local.set $x (i32.mul (i32.const 2)))
      (br $l)))
  ;; The same from an interpreted root.
  (func (export "root") (param $n i32) (result i32) (local $k (ref null $c)) (local $x i32)
    try (result i32)
      (local.set $k (cont.new $c (ref.func $body)))
      (local.set $x (local.get $n))
      (loop $l (result i32)
        (block $on (result i32 (ref $c))
          (return (resume $c (on $y $on) (local.get $x) (local.get $k))))
        (local.set $k)
        (local.set $x (i32.mul (i32.const 2)))
        (br $l))
    catch $e
      i32.const -2
    end)
)
(assert_return (invoke "generator" (i32.const 50)) (i32.const 2550))
(assert_return (invoke "root" (i32.const 50)) (i32.const 2550))

;; Collections with interpreted and native frames interleaved: each kind holds the only reference to a
;; list while the other fills the arena.
(module
  (type $node (struct (field $v i64) (field $next (ref null $node))))
  (type $many (array (mut (ref null $node))))
  (tag $e)
  (tag $o (param (ref null $node)))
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
  (func $churn (param $n i32)
    (loop $l
      (drop (struct.new $node (i64.const -1) (ref.null $node)))
      (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1))))))
  (func $churn_i (param $n i32)
    try
      (loop $l
        (drop (struct.new $node (i64.const -1) (ref.null $node)))
        (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
    catch $e
    end)

  (func $native_holds (export "native-holds") (result i64) (local $r (ref null $node))
    (local.set $r (call $list (i32.const 1000)))
    (call $churn_i (i32.const 1000000))
    (call $sum (local.get $r)))
  (func (export "interp-holds") (result i64) (local $r (ref null $node))
    try (result i64)
      (local.set $r (call $list (i32.const 1000)))
      (call $churn (i32.const 1000000))
      (call $sum (local.get $r))
    catch $e
      i64.const -1
    end)
  (func (export "both-hold") (result i64) (local $r (ref null $node))
    try (result i64)
      (local.set $r (call $list (i32.const 2000)))
      (call $native_holds)
      (call $sum (local.get $r))
      i64.add
    catch $e
      i64.const -1
    end)
  ;; An exception store that fills up in interpreted code below native frames, payloads on the arena.
  (func $refs (param $n i32) (result i64) (local $s i64)
    (loop $l
      try
        (throw $o (call $list (i32.const 10)))
      catch $o
        (local.set $s (i64.add (call $sum) (local.get $s)))
      end
      (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
    (local.get $s))
  (func (export "exn-objects") (result i64) (local $r (ref null $node))
    (local.set $r (call $list (i32.const 1000)))
    (i64.add (call $refs (i32.const 30000)) (call $sum (local.get $r))))

  ;; Live data that does not fit is the heap trap in every tier, and the instance stays usable.
  (func $fill_i (param $a (ref $many))
    (local $i i32)
    try
      (loop $l
        (array.set $many (local.get $a) (local.get $i) (call $list (i32.const 100)))
        (drop (struct.new $node (i64.const 0) (ref.null $node)))
        (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (i32.const 20000))))
    catch $e
    end)
  (func $fill (param $a (ref $many)) (local $i i32) (local $r (ref null $node))
    (loop $l
      (local.set $r (struct.new $node (i64.const 1) (local.get $r)))
      (array.set $many (local.get $a) (i32.rem_u (local.get $i) (i32.const 20000)) (local.get $r))
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br $l)))
  (func (export "full-native") (call $fill (array.new_default $many (i32.const 20000))))
  (func (export "full-interp") (call $fill_i (array.new_default $many (i32.const 20000))))
)
(assert_return (invoke "native-holds") (i64.const 500500))
(assert_return (invoke "interp-holds") (i64.const 500500))
(assert_return (invoke "both-hold") (i64.const 2501500))
(assert_return (invoke "exn-objects") (i64.const 2150500))
(assert_trap (invoke "full-native") "GC heap exhausted")
(assert_return (invoke "native-holds") (i64.const 500500))
(assert_trap (invoke "full-interp") "GC heap exhausted")
(assert_return (invoke "both-hold") (i64.const 2501500))
