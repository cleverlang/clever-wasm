"""SIMD128 (non-relaxed) opcode table used by test_wasm3.py (sub-opcodes checked against wabt)."""
# SIMD128 (non-relaxed) opcode table: sub -> (name, kind)
# kinds: load(ml=bytes,align), store, loadlane(lanes,align), storelane, const, shuffle,
#        splat(src), extract(lanes,res), replace(lanes,src), un, bin, tern, test(i32 result), shift
T = {}
def add(sub, name, kind, **kw): T[sub] = dict(name=name, kind=kind, **kw)
loads = ["v128.load", "v128.load8x8_s", "v128.load8x8_u", "v128.load16x4_s", "v128.load16x4_u",
         "v128.load32x2_s", "v128.load32x2_u", "v128.load8_splat", "v128.load16_splat", "v128.load32_splat", "v128.load64_splat"]
aligns = [4, 3, 3, 3, 3, 3, 3, 0, 1, 2, 3]
for i, (n, a) in enumerate(zip(loads, aligns)): add(i, n, "load", align=a)
add(11, "v128.store", "store", align=4)
add(12, "v128.const", "const")
add(13, "i8x16.shuffle", "shuffle")
add(14, "i8x16.swizzle", "bin")
for i, (n, src) in enumerate([("i8x16.splat", "i32"), ("i16x8.splat", "i32"), ("i32x4.splat", "i32"),
                              ("i64x2.splat", "i64"), ("f32x4.splat", "f32"), ("f64x2.splat", "f64")]):
    add(15 + i, n, "splat", src=src)
lane_ops = [(21, "i8x16.extract_lane_s", "extract", 16, "i32"), (22, "i8x16.extract_lane_u", "extract", 16, "i32"),
            (23, "i8x16.replace_lane", "replace", 16, "i32"), (24, "i16x8.extract_lane_s", "extract", 8, "i32"),
            (25, "i16x8.extract_lane_u", "extract", 8, "i32"), (26, "i16x8.replace_lane", "replace", 8, "i32"),
            (27, "i32x4.extract_lane", "extract", 4, "i32"), (28, "i32x4.replace_lane", "replace", 4, "i32"),
            (29, "i64x2.extract_lane", "extract", 2, "i64"), (30, "i64x2.replace_lane", "replace", 2, "i64"),
            (31, "f32x4.extract_lane", "extract", 4, "f32"), (32, "f32x4.replace_lane", "replace", 4, "f32"),
            (33, "f64x2.extract_lane", "extract", 2, "f64"), (34, "f64x2.replace_lane", "replace", 2, "f64")]
for s, n, k, lanes, ty in lane_ops: add(s, n, k, lanes=lanes, ty=ty)
cmps = ["eq", "ne", "lt_s", "lt_u", "gt_s", "gt_u", "le_s", "le_u", "ge_s", "ge_u"]
for base, sh in ((35, "i8x16"), (45, "i16x8"), (55, "i32x4")):
    for i, c in enumerate(cmps): add(base + i, f"{sh}.{c}", "bin")
for base, sh in ((65, "f32x4"), (71, "f64x2")):
    for i, c in enumerate(["eq", "ne", "lt", "gt", "le", "ge"]): add(base + i, f"{sh}.{c}", "bin")
add(77, "v128.not", "un"); add(78, "v128.and", "bin"); add(79, "v128.andnot", "bin"); add(80, "v128.or", "bin")
add(81, "v128.xor", "bin"); add(82, "v128.bitselect", "tern"); add(83, "v128.any_true", "test")
for i, (n, a) in enumerate([("v128.load8_lane", 0), ("v128.load16_lane", 1), ("v128.load32_lane", 2), ("v128.load64_lane", 3)]):
    add(84 + i, n, "loadlane", align=a, lanes=16 >> a)
for i, (n, a) in enumerate([("v128.store8_lane", 0), ("v128.store16_lane", 1), ("v128.store32_lane", 2), ("v128.store64_lane", 3)]):
    add(88 + i, n, "storelane", align=a, lanes=16 >> a)
add(92, "v128.load32_zero", "load", align=2); add(93, "v128.load64_zero", "load", align=3)
add(94, "f32x4.demote_f64x2_zero", "un"); add(95, "f64x2.promote_low_f32x4", "un")
for s, n, k in [(96, "i8x16.abs", "un"), (97, "i8x16.neg", "un"), (98, "i8x16.popcnt", "un"), (99, "i8x16.all_true", "test"),
                (100, "i8x16.bitmask", "test"), (101, "i8x16.narrow_i16x8_s", "bin"), (102, "i8x16.narrow_i16x8_u", "bin"),
                (103, "f32x4.ceil", "un"), (104, "f32x4.floor", "un"), (105, "f32x4.trunc", "un"), (106, "f32x4.nearest", "un"),
                (107, "i8x16.shl", "shift"), (108, "i8x16.shr_s", "shift"), (109, "i8x16.shr_u", "shift"),
                (110, "i8x16.add", "bin"), (111, "i8x16.add_sat_s", "bin"), (112, "i8x16.add_sat_u", "bin"),
                (113, "i8x16.sub", "bin"), (114, "i8x16.sub_sat_s", "bin"), (115, "i8x16.sub_sat_u", "bin"),
                (116, "f64x2.ceil", "un"), (117, "f64x2.floor", "un"),
                (118, "i8x16.min_s", "bin"), (119, "i8x16.min_u", "bin"), (120, "i8x16.max_s", "bin"), (121, "i8x16.max_u", "bin"),
                (122, "f64x2.trunc", "un"), (123, "i8x16.avgr_u", "bin"),
                (124, "i16x8.extadd_pairwise_i8x16_s", "un"), (125, "i16x8.extadd_pairwise_i8x16_u", "un"),
                (126, "i32x4.extadd_pairwise_i16x8_s", "un"), (127, "i32x4.extadd_pairwise_i16x8_u", "un"),
                (128, "i16x8.abs", "un"), (129, "i16x8.neg", "un"), (130, "i16x8.q15mulr_sat_s", "bin"),
                (131, "i16x8.all_true", "test"), (132, "i16x8.bitmask", "test"),
                (133, "i16x8.narrow_i32x4_s", "bin"), (134, "i16x8.narrow_i32x4_u", "bin"),
                (135, "i16x8.extend_low_i8x16_s", "un"), (136, "i16x8.extend_high_i8x16_s", "un"),
                (137, "i16x8.extend_low_i8x16_u", "un"), (138, "i16x8.extend_high_i8x16_u", "un"),
                (139, "i16x8.shl", "shift"), (140, "i16x8.shr_s", "shift"), (141, "i16x8.shr_u", "shift"),
                (142, "i16x8.add", "bin"), (143, "i16x8.add_sat_s", "bin"), (144, "i16x8.add_sat_u", "bin"),
                (145, "i16x8.sub", "bin"), (146, "i16x8.sub_sat_s", "bin"), (147, "i16x8.sub_sat_u", "bin"),
                (148, "f64x2.nearest", "un"), (149, "i16x8.mul", "bin"),
                (150, "i16x8.min_s", "bin"), (151, "i16x8.min_u", "bin"), (152, "i16x8.max_s", "bin"), (153, "i16x8.max_u", "bin"),
                (155, "i16x8.avgr_u", "bin"),
                (156, "i16x8.extmul_low_i8x16_s", "bin"), (157, "i16x8.extmul_high_i8x16_s", "bin"),
                (158, "i16x8.extmul_low_i8x16_u", "bin"), (159, "i16x8.extmul_high_i8x16_u", "bin"),
                (160, "i32x4.abs", "un"), (161, "i32x4.neg", "un"), (163, "i32x4.all_true", "test"), (164, "i32x4.bitmask", "test"),
                (167, "i32x4.extend_low_i16x8_s", "un"), (168, "i32x4.extend_high_i16x8_s", "un"),
                (169, "i32x4.extend_low_i16x8_u", "un"), (170, "i32x4.extend_high_i16x8_u", "un"),
                (171, "i32x4.shl", "shift"), (172, "i32x4.shr_s", "shift"), (173, "i32x4.shr_u", "shift"),
                (174, "i32x4.add", "bin"), (177, "i32x4.sub", "bin"), (181, "i32x4.mul", "bin"),
                (182, "i32x4.min_s", "bin"), (183, "i32x4.min_u", "bin"), (184, "i32x4.max_s", "bin"), (185, "i32x4.max_u", "bin"),
                (186, "i32x4.dot_i16x8_s", "bin"),
                (188, "i32x4.extmul_low_i16x8_s", "bin"), (189, "i32x4.extmul_high_i16x8_s", "bin"),
                (190, "i32x4.extmul_low_i16x8_u", "bin"), (191, "i32x4.extmul_high_i16x8_u", "bin"),
                (192, "i64x2.abs", "un"), (193, "i64x2.neg", "un"), (195, "i64x2.all_true", "test"), (196, "i64x2.bitmask", "test"),
                (199, "i64x2.extend_low_i32x4_s", "un"), (200, "i64x2.extend_high_i32x4_s", "un"),
                (201, "i64x2.extend_low_i32x4_u", "un"), (202, "i64x2.extend_high_i32x4_u", "un"),
                (203, "i64x2.shl", "shift"), (204, "i64x2.shr_s", "shift"), (205, "i64x2.shr_u", "shift"),
                (206, "i64x2.add", "bin"), (209, "i64x2.sub", "bin"), (213, "i64x2.mul", "bin"),
                (214, "i64x2.eq", "bin"), (215, "i64x2.ne", "bin"), (216, "i64x2.lt_s", "bin"), (217, "i64x2.gt_s", "bin"),
                (218, "i64x2.le_s", "bin"), (219, "i64x2.ge_s", "bin"),
                (220, "i64x2.extmul_low_i32x4_s", "bin"), (221, "i64x2.extmul_high_i32x4_s", "bin"),
                (222, "i64x2.extmul_low_i32x4_u", "bin"), (223, "i64x2.extmul_high_i32x4_u", "bin"),
                (224, "f32x4.abs", "un"), (225, "f32x4.neg", "un"), (227, "f32x4.sqrt", "un"),
                (228, "f32x4.add", "bin"), (229, "f32x4.sub", "bin"), (230, "f32x4.mul", "bin"), (231, "f32x4.div", "bin"),
                (232, "f32x4.min", "bin"), (233, "f32x4.max", "bin"), (234, "f32x4.pmin", "bin"), (235, "f32x4.pmax", "bin"),
                (236, "f64x2.abs", "un"), (237, "f64x2.neg", "un"), (239, "f64x2.sqrt", "un"),
                (240, "f64x2.add", "bin"), (241, "f64x2.sub", "bin"), (242, "f64x2.mul", "bin"), (243, "f64x2.div", "bin"),
                (244, "f64x2.min", "bin"), (245, "f64x2.max", "bin"), (246, "f64x2.pmin", "bin"), (247, "f64x2.pmax", "bin"),
                (248, "i32x4.trunc_sat_f32x4_s", "un"), (249, "i32x4.trunc_sat_f32x4_u", "un"),
                (250, "f32x4.convert_i32x4_s", "un"), (251, "f32x4.convert_i32x4_u", "un"),
                (252, "i32x4.trunc_sat_f64x2_s_zero", "un"), (253, "i32x4.trunc_sat_f64x2_u_zero", "un"),
                (254, "f64x2.convert_low_i32x4_s", "un"), (255, "f64x2.convert_low_i32x4_u", "un")]:
    add(s, n, k)
