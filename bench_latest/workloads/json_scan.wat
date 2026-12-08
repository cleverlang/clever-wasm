(module
  (memory 1)
  ;; The Python driver embeds a deterministic UTF-8 NDJSON document here.
  (data (i32.const 0) "@JSON_BYTES@")
  (func (export "json_scan") (param $len i32) (result i32)
    (local $i i32) (local $ch i32) (local $string i32) (local $escape i32) (local $hash i32)
    (loop $scan
      (local.set $ch (i32.load8_u (local.get $i)))
      (if (local.get $string)
        (then
          (if (local.get $escape)
            (then (local.set $escape (i32.const 0)))
            (else
              (local.set $escape (i32.eq (local.get $ch) (i32.const 92)))
              (local.set $string (i32.ne (local.get $ch) (i32.const 34))))))
        (else
          (local.set $string (i32.eq (local.get $ch) (i32.const 34)))
          ;; Fold positions of braces, brackets, commas and colons outside strings.
          (if (i32.or
                (i32.or (i32.eq (local.get $ch) (i32.const 44)) (i32.eq (local.get $ch) (i32.const 58)))
                (i32.or (i32.eq (i32.or (local.get $ch) (i32.const 32)) (i32.const 123))
                        (i32.eq (i32.or (local.get $ch) (i32.const 32)) (i32.const 125))))
            (then (local.set $hash (i32.add (i32.mul (local.get $hash) (i32.const 31)) (local.get $i)))))))
      (br_if $scan (i32.lt_u (local.tee $i (i32.add (local.get $i) (i32.const 1))) (local.get $len))))
    (local.get $hash)))
