;; clever-wasm 48d35bc ARM64 JIT: a compare whose operand is (x << c1) >>s c2 reads a value that has no home.
;; irFuseBinary fuses the shl into the shr_s (SBFX); irFuseCompareShifts then fuses the shr_s into the compare as a
;; shifted register operand and irCompare reads irA(shr_s) = the fused shl -> IRC_SLOT+4095 -> garbage.
(module
  (memory 1)
  (func (export "gt") (param $a i32) (param $x i32) (result i32)
    local.get $a
    local.get $x i32.const 16 i32.shl i32.const 16 i32.shr_s
    i32.gt_s)
  (func (export "sel") (param $a i32) (param $x i32) (result i32)
    i32.const 111 i32.const 222
    local.get $a
    local.get $x i32.const 16 i32.shl i32.const 16 i32.shr_s
    i32.gt_s
    select)
  (func (export "br") (param $a i32) (param $x i32) (result i32)
    local.get $a
    local.get $x i32.const 24 i32.shl i32.const 24 i32.shr_s
    i32.lt_s
    if (result i32) i32.const 1 else i32.const 2 end)
  (func (export "run") (result i32)
    ;; expected: gt(5, 0x10003)=1 (3<5), sel(5, 0xfff0)=111 (-16<5), br(-3, 0x1fe)=1 (-3 < -2)  => 1*10000+111*10+1 = 11111
    i32.const 5 i32.const 0x10003 call 0 i32.const 10000 i32.mul
    i32.const 5 i32.const 0xfff0 call 1 i32.const 10 i32.mul i32.add
    i32.const -3 i32.const 0x1fe call 2 i32.add))
