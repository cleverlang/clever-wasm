;; ARM64 JIT miscompile, found by `tests/conformance/run_jit_diff.py --fuzz 1000 --seed 21` (program 864).
;;
;;   wasm-tools parse tests/conformance/fuzz_repros/arm64_select_phi_flags.wat -o /tmp/r.wasm
;;   echo "main 116" | out/jit_test --batch --require-native /tmp/r.wasm     # must print match=1
;;
;; Every iteration must store at 4000 + local 0 (first) or 4000 (second and third). Wrong code stores all
;; three at 4000 + local 0, so the results agree and the memories do not.
;;
;; Cause: irSelect in src/ir_arm64.clvr reuses the flags of the compare when the last instruction emitted
;; is the CSET of the select's condition. If the condition is a phi, that CSET belongs to the block that
;; falls through into the join; the other predecessor sets the register with MOV and arrives with
;; different flags. Fix: also require irOp(w, c) != IR_PHI.
(module
  (memory 1)
  (func (export "main") (param i32) (result i32) (local $i i32)
    (loop $l
      (i32.store8 offset=4000
        (if (result i32)
          (if (result i32) (i32.eqz (local.get $i))
            (then (i32.le_u (i32.div_u (i32.const 0) (i32.const 1)) (i32.const 0)))
            (else (i32.const 0)))
          (then (local.get 0))
          (else (i32.const 0)))
        (i32.const 1))
      (br_if $l (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (i32.const 3))))
    (local.get $i)))
