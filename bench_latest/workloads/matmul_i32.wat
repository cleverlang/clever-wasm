(module
  (memory 1)
  ;; Two dense row-major matrices. The benchmark supplies n = 24.
  (func (export "matmul_i32") (param $n i32) (result i32)
    (local $i i32) (local $row i32) (local $col i32) (local $k i32)
    (local $dot i32) (local $hash i32)
    (loop $init
      (i32.store (i32.shl (local.get $i) (i32.const 2))
        (i32.and (i32.mul (local.get $i) (i32.const 17)) (i32.const 255)))
      (i32.store offset=4096 (i32.shl (local.get $i) (i32.const 2))
        (i32.and (i32.add (local.get $i) (i32.const 23)) (i32.const 127)))
      (br_if $init (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (i32.mul (local.get $n) (local.get $n)))))
    (loop $rows
      (local.set $col (i32.const 0))
      (loop $cols
        (local.set $dot (i32.const 0))
        (local.set $k (i32.const 0))
        (loop $inner
          (local.set $dot (i32.add (local.get $dot)
            (i32.mul
              (i32.load (i32.shl (i32.add (i32.mul (local.get $row) (local.get $n)) (local.get $k)) (i32.const 2)))
              (i32.load offset=4096 (i32.shl (i32.add (i32.mul (local.get $k) (local.get $n)) (local.get $col)) (i32.const 2))))))
          (br_if $inner (i32.lt_u (local.tee $k (i32.add (local.get $k) (i32.const 1))) (local.get $n))))
        (local.set $hash (i32.add (i32.mul (local.get $hash) (i32.const 31)) (local.get $dot)))
        (br_if $cols (i32.lt_u (local.tee $col (i32.add (local.get $col) (i32.const 1))) (local.get $n))))
      (br_if $rows (i32.lt_u (local.tee $row (i32.add (local.get $row) (i32.const 1))) (local.get $n))))
    (local.get $hash)))
