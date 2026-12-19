;; JIT-only miscompile / SIGSEGV (clever-wasm 48d35bc, ARM64 JIT). Interpreter, Wasmtime, V8 agree.
;; Any integer compare whose operand is the MVP sign-extension idiom (x << k) >>s k  (non-constant other operand).
;;   lt(256)      : expect 1            JIT: SIGSEGV (adapter process dies, rc 139)
;;   lt2(1,1)     : expect 0            JIT: SIGSEGV
;;   main() twice : expect 0, 0         JIT: 0, 1   (wrong value instead of a crash inside a larger function)
(module (memory (export "memory") 17)
  (func (export "lt") (param i32) (result i32)
    (i32.lt_u (i32.shr_s (i32.shl (local.get 0) (i32.const 24)) (i32.const 24)) (local.get 0)))
  (func (export "lt2") (param i32 i32) (result i32)
    (i32.lt_s (local.get 1) (i32.shr_s (i32.shl (local.get 0) (i32.const 16)) (i32.const 16))))
  (func (export "main") (result i32) (local i32)
    (i32.store8 offset=1051270 (i32.const 0)
      (i32.lt_u (i32.shr_s (i32.shl (local.tee 0 (i32.wrap_i64 (i64.load offset=1052144 (i32.const 0)))) (i32.const 24)) (i32.const 24)) (local.get 0)))
    (i64.store offset=1052144 (i32.const 0) (i64.const 1))
    (i32.store offset=1051456 (i32.const 0) (i32.wrap_i64 (i64.load8_u offset=1051270 (i32.const 0))))
    (i32.load offset=1051456 (i32.const 0))))
