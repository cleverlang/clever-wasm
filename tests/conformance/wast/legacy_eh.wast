;; clever-wasm's own checks of legacy exception handling: interplay the official scripts leave out.

(module
  (type $s (struct (field i32)))
  (tag $a)
  (tag $i (param i32))
  (tag $m (param i64 v128 i32))
  (tag $o (param (ref null $s)))
  (memory 1)

  ;; rethrow reaches over an inner handler to the exception of the outer one
  (func (export "rethrow-outer") (result i32)
    try (result i32)
      try (result i32)
        i32.const 7
        throw $i
      catch $i
        drop
        try (result i32)
          throw $a
        catch $a
          rethrow 1
        end
      end
    catch $i
      i32.const 100
      i32.add
    catch $a
      i32.const -1
    end)

  ;; operands below the try survive a handler, results move over the hidden exception slot
  (func (export "stack-shape") (param i32) (result i32)
    i32.const 1000
    i32.const 200
    try (param i32) (result i32 i32)
      local.get 0
      i32.add
      throw $i
    catch $i
      i32.const 5
      i32.mul
      i32.const 3
    end
    i32.add
    i32.add)

  ;; a mixed payload with a v128, and a branch with a value out of a handler
  (func (export "payload") (result i64)
    (local $v v128)
    block $out (result i64)
      try
        i64.const 5
        v128.const i64x2 70 800
        i32.const 9000
        throw $m
      catch $m
        i64.extend_i32_u
        i64x2.splat
        i64x2.add
        local.set $v
        local.get $v
        i64x2.extract_lane 0
        local.get $v
        i64x2.extract_lane 1
        i64.add
        i64.add
        br $out
      end
      i64.const -1
    end)

  ;; delegate to a try that is already in its handler: goes on to the next try outside
  (func (export "delegate-to-handler") (result i32)
    try (result i32)
      try $l (result i32)
        throw $a
      catch_all
        try (result i32)
          i32.const 3
          throw $i
        delegate $l
      end
    catch $i
      i32.const 40
      i32.add
    end)

  ;; delegate to a block label uses the handlers around the block
  (func (export "delegate-to-block") (result i32)
    try (result i32)
      block $b (result i32)
        try (result i32)
          try (result i32)
            i32.const 8
            throw $i
          delegate $b
        catch_all
          i32.const -1
        end
      end
    catch $i
      i32.const 50
      i32.add
    end)

  ;; delegate to the function label leaves the function
  (func $leave (result i32)
    try (result i32)
      try (result i32)
        i32.const 11
        throw $i
      delegate 1
    catch_all
      i32.const -1
    end)
  (func (export "delegate-to-caller") (result i32)
    try (result i32)
      call $leave
    catch $i
    end)

  ;; far more throws than the store has slots
  (func (export "many") (param $n i32) (result i32)
    (local $sum i32)
    loop $l
      try
        local.get $n
        throw $i
      catch $i
        local.get $sum
        i32.add
        local.set $sum
      end
      local.get $n
      i32.const 1
      i32.sub
      local.tee $n
      br_if $l
    end
    local.get $sum)

  ;; the exception in the hidden slot, and the object it carries, survive collections
  (func $churn (param $n i32)
    loop $l
      (drop (struct.new $s (i32.const 1)))
      (drop (array.new_default $big (i32.const 4096)))
      (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1))))
    end)
  (type $big (array (mut i64)))
  (func (export "gc-payload") (param $n i32) (result i32)
    try (result i32)
      try (result i32)
        (struct.new $s (i32.const 77))
        throw $o
      catch $o
        drop
        local.get $n
        call $churn
        rethrow 0
      end
    catch $o
      struct.get $s 0
    end)

  ;; traps are not exceptions
  (func (export "trap-not-caught") (result i32)
    try (result i32)
      i32.const 1
      i32.const 0
      i32.div_s
    catch_all
      i32.const 9
    end)

  (func $tail (param i32) (throw $i (local.get 0)))
  (func $tail-in-try (param i32)
    try
      local.get 0
      return_call $tail
    catch_all
      unreachable
    end)
  (func (export "tail-call-leaves-try") (result i32)
    try (result i32)
      i32.const 21
      call $tail-in-try
      i32.const -1
    catch $i
    end)

  (func (export "uncaught") (throw $i (i32.const 1)))
)

(assert_return (invoke "rethrow-outer") (i32.const 107))
(assert_return (invoke "stack-shape" (i32.const 1)) (i32.const 2008))
(assert_return (invoke "payload") (i64.const 18875))
(assert_return (invoke "delegate-to-handler") (i32.const 43))
(assert_return (invoke "delegate-to-block") (i32.const 58))
(assert_return (invoke "delegate-to-caller") (i32.const 11))
(assert_return (invoke "many" (i32.const 2000)) (i32.const 2001000))
(assert_return (invoke "gc-payload" (i32.const 20000)) (i32.const 77))
(assert_trap (invoke "trap-not-caught") "integer divide by zero")
(assert_return (invoke "tail-call-leaves-try") (i32.const 21))
(assert_exception (invoke "uncaught"))

;; Exceptions crossing instances: foreign tags are caught by catch_all only and keep their identity.
(module
  (tag $t (export "t") (param i32))
  (tag $hidden (param i32))
  (func (export "throw-t") (param i32) (throw $t (local.get 0)))
  (func (export "throw-hidden") (param i32) (throw $hidden (local.get 0)))
)
(register "A")
(module
  (import "A" "throw-hidden" (func $h (param i32)))
  (import "A" "throw-t" (func $t (param i32)))
  (func (export "pass-t") (param i32) (call $t (local.get 0)))
  (func (export "rethrow-t") (param i32)
    try
      local.get 0
      call $t
    catch_all
      rethrow 0
    end)
  (func (export "catch-hidden") (result i32)
    try (result i32)
      i32.const 1
      call $h
      i32.const 0
    catch_all
      i32.const 6
    end)
)
(register "B")
(assert_return (invoke "catch-hidden") (i32.const 6))
(assert_exception (invoke "pass-t" (i32.const 3)))
(module
  (import "A" "t" (tag $t (param i32)))
  (import "B" "pass-t" (func $p (param i32)))
  (import "B" "rethrow-t" (func $r (param i32)))
  (func (export "through") (param i32) (result i32)
    try (result i32)
      local.get 0
      call $p
      i32.const -1
    catch $t
    end)
  (func (export "through-rethrow") (param i32) (result i32)
    try (result i32)
      local.get 0
      call $r
      i32.const -1
    catch $t
    end)
)
(assert_return (invoke "through" (i32.const 12)) (i32.const 12))
(assert_return (invoke "through-rethrow" (i32.const 13)) (i32.const 13))

(assert_invalid (module (tag $e) (func try catch_all catch $e end)) "")
(assert_invalid (module (func try catch_all catch_all end)) "")
(assert_invalid (module (func try rethrow 0 end)) "invalid rethrow label")
(assert_invalid (module (func try catch_all delegate 0)) "")
