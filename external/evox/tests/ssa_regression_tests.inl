// Red regression tests for SSA IR / bytecode emitter / lowering review findings.

// 1. Critical: scratchSlot placed after large aggregate allocas overflows 8-bit regOfOff (off > 1020).
TEST(ssa_reg_scratch_slot_overflow_large_frame) {
	const char* source = R"(
		var gi : i32 = 299;
		fn pick(i : i32) : i32 {
			var big : [300]i32 = undefined;
			big[0] = 11;
			big[299] = 77;
			return big[i];
		}
		fn main() : i32 {
			return pick(gi);
		}
	)";
	for (bool optimize : {false, true}) {
		EXPECT_EQ(77, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 2. Critical: premature skip_inst on multi-use comparison in IF compare-and-branch fusion.
TEST(ssa_reg_multi_use_cmp_if_fusion) {
	const char* source = R"(
		var gx : i32 = 1;
		var gy : i32 = 2;
		fn bool_to_i32(b : bool) : i32 {
			if b { return 5; }
			return 0;
		}
		fn main() : i32 {
			const c = gx < gy;
			var r : i32 = 0;
			if c {
				r += 10;
			}
			r += bool_to_i32(c);
			return r;
		}
	)";
	for (bool optimize : {false, true}) {
		EXPECT_EQ(15, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 3. Critical: FMA markMulChain skips inner NEG even when outer MUL has another non-FMA use.
TEST(ssa_reg_fma_shared_mul_with_neg) {
	const char* source = R"(
		var ga : f64 = 3.0;
		var gb : f64 = 4.0;
		var gc : f64 = 30.0;
		fn main() : i32 {
			// m = (-3) * 4 = -12, fma = -12 + 30 = 18, (m / 2.0) + fma = -6 + 18 = 12
			const m = (-ga) * gb;
			const fma = m + gc;
			const half = m / 2.0;
			return (half + fma) as i32;
		}
	)";
	for (bool optimize : {false, true}) {
		EXPECT_EQ(12, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 4. Critical: continue inside match inside a while loop miscompiles as break out of match.
TEST(ssa_reg_continue_inside_match_in_while) {
	const char* source = R"(
		fn main() : i32 {
			var i : i32 = 0;
			var after_match : i32 = 0;
			while i < 5 {
				i += 1;
				match i {
					case 2, 4:
						continue;
					case:
						{}
				}
				after_match += 1;
			}
			return after_match;
		}
	)";
	for (bool optimize : {false, true}) {
		EXPECT_EQ(3, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 5. Critical: STRUCT_LITERAL and TUPLE_LITERAL omit lowerImplicitConversion on field/element values.
TEST(ssa_reg_struct_and_tuple_literal_implicit_conv) {
	const char* source = R"(
		struct Box {
			opt : ?i32;
			u : union { i32, f32 };
			slice : []i32;
		}
		fn main() : i32 {
			var arr : [2]i32 = [10, 20];
			const b = Box { 42, 7, arr };
			var sum : i32 = 0;
			if const v = b.opt { sum += v; }
			const bu = b.u;
			match bu {
				case i32: sum += bu;
				case: {}
			}
			sum += b.slice[0] + b.slice[1];

			const t : tuple { ?i32, union { i32, f32 } } = .{ 100, 200 };
			if const tv = t[0] { sum += tv; }
			const tu = t[1];
			match tu {
				case i32: sum += tu;
				case: {}
			}
			return sum;
		}
	)";
	// 42 + 7 + 10 + 20 + 100 + 200 = 379
	for (bool optimize : {false, true}) {
		EXPECT_EQ(379, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 6. High: for &v in xs uses copy-in/copy-out, losing mutations on break/return and breaking aliasing.
TEST(ssa_reg_for_by_ref_break_preserves_mutation) {
	const char* source = R"(
		fn main() : i32 {
			var xs : [3]i32 = [1, 2, 3];
			for &v in xs {
				v = 99;
				break;
			}
			return xs[0];
		}
	)";
	for (bool optimize : {false, true}) {
		EXPECT_EQ(99, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 7. High: lowerImplicitConversion double-wraps ANY when the expression is already ANY.
TEST(ssa_reg_any_to_any_no_double_wrap) {
	const char* source = R"(
		fn unwrap(v : any) : i32 {
			match v {
				case i32: return v;
				case: return -1;
			}
		}
		fn forward(v : any) : i32 {
			return unwrap(v);
		}
		fn main() : i32 {
			return forward(42);
		}
	)";
	for (bool optimize : {false, true}) {
		EXPECT_EQ(42, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 8. High: comptime-known `if const v = nullable_expr` skips binding `v` in locals.
TEST(ssa_reg_comptime_if_const_nullable) {
	const char* source = R"(
		comptime cx : ?i32 = 42;
		fn main() : i32 {
			if const v = cx {
				return v;
			}
			return -1;
		}
	)";
	for (bool optimize : {false, true}) {
		EXPECT_EQ(42, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 9. High: recursive SsaTypeInfoBuilder::internType corrupts fields[] for structs with struct attributes.
TEST(ssa_reg_struct_with_struct_attribute_metadata) {
	const char* source = R"(
		#[Attr { 7, 1.5 }]
		struct Target {
			a : i32;
			b : i64;
		}
		struct Attr {
			tag : i32;
			weight : f32;
		}
		fn main() : i32 {
			var t : Target = { 1, 2 };
			return t.a + (t.b as i32);
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);

	const ex_type* target = nullptr;
	for (u32 i = 0, count = ex_bytecode_type_count(runtime.bytecode); i < count; ++i) {
		const ex_type* type = ex_bytecode_type(runtime.bytecode, i);
		if (ex_type_get_kind(type) == EX_TYPE_STRUCT && equalStrings(ex_type_get_name(type), toLs("ssa_reg_struct_with_struct_attribute_metadata.Target"))) {
			target = type;
			break;
		}
	}
	EXPECT_TRUE(target != nullptr);
	EXPECT_EQ(2u, ex_type_struct_field_count(target));
	EXPECT_TRUE(equalStrings(ex_type_struct_field_name(target, 0), toLs("a")));
	EXPECT_TRUE(equalStrings(ex_type_struct_field_name(target, 1), toLs("b")));
	EXPECT_EQ(EX_TYPE_I32, ex_type_get_kind(ex_type_struct_field_type(target, 0)));
	EXPECT_EQ(EX_TYPE_I64, ex_type_get_kind(ex_type_struct_field_type(target, 1)));
	CAPI_END(module);
	return true;
}

// 10. High: relocateConstSlices does not recurse into NULLABLE or UNION constants.
TEST(ssa_reg_comptime_nullable_and_union_slice_reloc) {
	const char* source = R"(
		comptime opt_str : ?[]const u8 = "hello";
		comptime uni_str : union { []const u8, i32 } = "world!";
		fn main() : i32 {
			var res : i32 = 0;
			var o : ?[]const u8 = opt_str;
			if const s = o {
				res += (s.length as i32) * 100 + (s[0] as i32);
			}
			var u : union { []const u8, i32 } = uni_str;
			match u {
				case []const u8:
					res += (u.length as i32) * 10 + (u[0] as i32);
				case:
					{}
			}
			return res;
		}
	)";
	std::vector<u8> saved;
	{
		CAPI_BEGIN(module, diagnostics);
		EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
		ex_bytecode* bc = ex_bytecode_compile(module, &module_host, nullptr);
		EXPECT_TRUE(bc != nullptr);
		auto writer = [](void* ud, const void* data, u64 size) {
			auto* vec = (std::vector<u8>*)ud;
			const u8* p = (const u8*)data;
			vec->insert(vec->end(), p, p + size);
		};
		EXPECT_EQ(EX_RESULT_OK, ex_bytecode_save(bc, writer, &saved));
		ex_bytecode_destroy(bc);
		CAPI_END(module);
	}
	// Reload in a brand-new host after the compiler arena has been destroyed.
	TestContext load_ctx;
	ex_bytecode* loaded = ex_bytecode_load(&load_ctx.host, saved.data(), (u32)saved.size());
	EXPECT_TRUE(loaded != nullptr);
	ex_runtime* rt = ex_runtime_create(loaded, &load_ctx.host, nullptr);
	EXPECT_TRUE(rt != nullptr);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(rt, toLs("main")));
	// "hello": len 5, 'h' = 104 -> 604; "world!": len 6, 'w' = 119 -> 179; total = 783
	EXPECT_EQ(783, ex_task_to_i32(rt, -1));
	test_runtime_destroy(rt);
	ex_bytecode_destroy(loaded);
	return true;
}

// 12. High: BYTECODE_IMAGE_VERSION must be bumped past 3 for the new 32-bit word-encoded ISA.
TEST(ssa_reg_bytecode_image_version_bumped) {
	const char* source = "fn main() : i32 { return 7; }";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	ex_bytecode* bytecode = ex_bytecode_compile(module, &module_host, nullptr);
	EXPECT_TRUE(bytecode != nullptr);

	std::vector<u8> bytes;
	auto writer = [](void* ud, const void* data, u64 size) {
		auto* vec = (std::vector<u8>*)ud;
		const u8* p = (const u8*)data;
		vec->insert(vec->end(), p, p + size);
	};
	EXPECT_EQ(EX_RESULT_OK, ex_bytecode_save(bytecode, writer, &bytes));
	EXPECT_TRUE(bytes.size() >= 8);
	u32 version = 0;
	memcpy(&version, bytes.data() + 4, sizeof(version));
	EXPECT_TRUE(version > 3u);

	ex_bytecode_destroy(bytecode);
	CAPI_END(module);
	return true;
}

// 13. High: indexed_fusion asserts/truncates when base_alloca offset > 65535.
TEST(ssa_reg_indexed_fusion_large_frame_u16_overflow) {
	const char* source = R"(
		var gi : i32 = 2;
		fn pick(i : i32) : i32 {
			var pad : [17000]i32 = undefined;
			var arr : [4]i32 = [10, 20, 30, 40];
			pad[0] = 1;
			return arr[i] + pad[0];
		}
		fn main() : i32 {
			return pick(gi);
		}
	)";
	for (bool optimize : {false, true}) {
		EXPECT_EQ(31, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 14. High: large aggregate parameter with unaligned prefix pushes unpacked scalar params past 1020.
TEST(ssa_reg_large_unaligned_param_overflow) {
	const char* source = R"(
		fn take(tag : u8, big : [300]i32, extra : i32) : i32 {
			return (tag as i32) + big[299] + extra;
		}
		fn main() : i32 {
			var arr : [300]i32 = undefined;
			arr[299] = 40;
			return take(2, arr, 5);
		}
	)";
	for (bool optimize : {false, true}) {
		EXPECT_EQ(47, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 15. Medium: indexed_fusion reorders BOUNDS_CHECK past intervening RHS side effects.
TEST(ssa_reg_bounds_check_before_rhs_side_effect) {
	const char* source = R"(
		var side_ran : i32 = 0;
		var gidx : i32 = 10;
		fn side() : i32 {
			side_ran = 1;
			return 42;
		}
		fn main() : i32 {
			var arr : [4]i32 = [1, 2, 3, 4];
			arr[gidx] = side();
			return arr[0];
		}
	)";
	for (bool optimize : {false, true}) {
		CAPI_BEGIN(module, diagnostics);
		EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
		ex_bytecode_compile_options opts = {};
		opts.optimize = optimize;
		ex_bytecode* bc = ex_bytecode_compile(module, &module_host, &opts);
		EXPECT_TRUE(bc != nullptr);
		ex_runtime* rt = ex_runtime_create(bc, &module_host, nullptr);
		EXPECT_TRUE(rt != nullptr);
		EXPECT_EQ(EX_CALL_RESULT_INDEX_OUT_OF_BOUNDS, test_call(rt, toLs("main")));
		EXPECT_EQ(0, test_global_i32(rt, 0));
		test_runtime_destroy(rt);
		ex_bytecode_destroy(bc);
		CAPI_END(module);
	}
	return true;
}

// 16. Medium: function IDENTIFIER with as_rvalue == false (e.g. passed as `any`) hits EX_ASSERT.
TEST(ssa_reg_address_taken_fn_ident_to_any) {
	const char* source = R"(
		fn add1(x : i32) : i32 { return x + 1; }
		fn inspect(v : any) : i32 {
			match v {
				case fn(i32) : i32: return v(4);
				case: return -1;
			}
		}
		fn main() : i32 {
			return inspect(add1);
		}
	)";
	for (bool optimize : {false, true}) {
		EXPECT_EQ(5, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 17. Medium: TYPE_MEMBER MIN/MAX ignores as_rvalue == false (e.g. passed as `any`).
TEST(ssa_reg_address_taken_type_member_min_max_to_any) {
	const char* source = R"(
		fn inspect(v : any) : i32 {
			match v {
				case i32: return v;
				case: return -1;
			}
		}
		fn main() : i32 {
			return inspect(i32::max);
		}
	)";
	for (bool optimize : {false, true}) {
		EXPECT_EQ(2147483647, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 18. Medium: unpacked tuple BRACKET ignores as_rvalue == false (e.g. passed to `any` params).
TEST(ssa_reg_address_taken_unpacked_tuple_elem_to_any) {
	const char* source = R"(
		fn unwrap(v : any) : i32 {
			match v {
				case i32: return v;
				case: return -1;
			}
		}
		fn pair_sum(a : any, b : any) : i32 {
			return unwrap(a) + unwrap(b);
		}
		fn main() : i32 {
			const t : tuple { i32, i32 } = .{ 10, 20 };
			return pair_sum(t...);
		}
	)";
	for (bool optimize : {false, true}) {
		EXPECT_EQ(30, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 19. SROA: non-escaping struct/tuple locals with field-level accesses & zero-init.
TEST(ssa_opt_sroa_struct_and_tuple) {
	const char* source = R"(
		struct Acc { x : i32; y : i32; }
		var gn : i32 = 10;
		fn main() : i32 {
			var a : Acc = zero;
			for i in 0..gn {
				a.x += i;
				a.y += i * 2;
			}
			var t : tuple { i32, i32 } = .{ a.x, a.y };
			t[0] += 5;
			return t[0] + t[1];
		}
	)";
	// sum(0..9) = 45 -> a.x = 45, a.y = 90 -> t[0] = 50 -> 50 + 90 = 140
	for (bool optimize : {false, true}) {
		EXPECT_EQ(140, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 20. LICM: loop-invariant pure expressions hoisted out of loop body.
TEST(ssa_opt_licm_invariant_expr) {
	const char* source = R"(
		var ga : i32 = 7;
		var gb : i32 = 3;
		fn main() : i32 {
			var sum : i32 = 0;
			const a = ga;
			const b = gb;
			for i in 0..10 {
				const inv = (a * b + 1) * 2;
				sum += inv + i;
			}
			return sum;
		}
	)";
	// inv = (21 + 1) * 2 = 44; 10 * 44 + 45 = 485
	for (bool optimize : {false, true}) {
		EXPECT_EQ(485, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 21. Strength reduction & algebraic simplification (unsigned div/mod by pow2, bitwise, float folding).
TEST(ssa_opt_strength_reduction_and_folding) {
	const char* source = R"(
		var gu : u32 = 100;
		fn main() : i32 {
			const q = gu / 8;     // 12
			const r = gu % 16;    // 4
			const z = (gu - gu) + (gu * 0) + (gu ^ gu);
			const f = (1.5 + 2.5) * 3.0; // 12.0
			return (q + r + z) as i32 + (f as i32);
		}
	)";
	for (bool optimize : {false, true}) {
		EXPECT_EQ(28, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 22. P1: emitCopy using MOV_32 for 1-/2-byte writes overwrites adjacent fields in packed structs & byte arrays.
TEST(ssa_reg_small_field_store_no_overwrite) {
	const char* source = R"(
		struct PackedU8 { a : u8; b : u8; c : u8; d : u8; }
		struct PackedU16 { a : u16; b : u16; }
		fn main() : i32 {
			var s : PackedU8 = { 1, 23, 45, 67 };
			s.a = 7;
			var s16 : PackedU16 = { 10, 200 };
			s16.a = 9;
			var arr : [8]u8 = [10, 20, 30, 40, 50, 60, 70, 80];
			arr[0] = 1;
			return (s.a as i32) + (s.b as i32) * 10 + (s.c as i32) * 100 + (s.d as i32) * 1000
				+ (s16.a as i32) + (s16.b as i32)
				+ (arr[0] as i32) + (arr[1] as i32) + (arr[2] as i32) + (arr[3] as i32);
		}
	)";
	// 7 + 230 + 4500 + 67000 + 9 + 200 + 1 + 20 + 30 + 40 = 72037
	for (bool optimize : {false, true}) {
		EXPECT_EQ(72037, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 23. P1: Scalar slots beyond the 256-register (2048-byte) window (e.g. 260 i64 params) assert/wrap.
TEST(ssa_reg_scalar_slots_beyond_register_window) {
	std::string src = "fn add_first_last(";
	for (int i = 0; i < 260; ++i) {
		if (i > 0) src += ", ";
		src += "p" + std::to_string(i) + " : i64";
	}
	src += ") : i64 { return p0 + p259; }\nfn main() : i32 { return add_first_last(";
	for (int i = 0; i < 260; ++i) {
		if (i > 0) src += ", ";
		src += std::to_string(i + 1);
	}
	src += ") as i32; }\n";
	// p0 = 1, p259 = 260 -> 261
	for (bool optimize : {false, true}) {
		EXPECT_EQ(261, inlineRun(src.c_str(), EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 24. P1: Long conditional branch (> 128 KB bytecode) overflows s16 in EX_OP_JZ/JNZ.
TEST(ssa_reg_long_conditional_branch) {
	std::string src = "var gflag : bool = false;\nfn main() : i32 {\n\tvar x : i32 = 0;\n\tif gflag {\n";
	for (int i = 0; i < 12000; ++i) {
		src += "\t\tx += 1;\n";
	}
	src += "\t}\n\treturn x;\n}\n";
	for (bool optimize : {false, true}) {
		EXPECT_EQ(0, inlineRun(src.c_str(), EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 25. Rule-driven algebraic simplification: integer identities, negation cancellation, factoring, and bitwise rules.
TEST(ssa_opt_algebra_int_and_bitwise_rules) {
	const char* source = R"(
		var ga : i32 = 17;
		var gb : i32 = 5;
		var gc : i32 = 3;
		fn main() : i32 {
			const a = ga;
			const b = gb;
			const c = gc;
			// Negation cancellation (including commutative (-b) + a -> a - b)
			const r1 = a + (-b);         // 12
			const r2 = (-b) + a;         // 12
			const r3 = a - (-b);         // 22
			const r4 = (-a) * (-b);      // 85
			const r5 = -(-a);            // 17
			// Factoring (commutative on MUL operands)
			const r6 = a * b + c * a;    // 17 * 8 = 136
			const r7 = b * a - a * c;    // 17 * 2 = 34
			// Additive / multiplicative identities
			const r8 = (0 + a) * 1 + (b * 0) + (0 - c) + (c * -1); // 17 + 0 - 3 - 3 = 11
			// Bitwise absorption, De Morgan, complement, xor
			const r9 = (a & (a | b)) + (b | (b & a));              // 17 + 5 = 22
			const r10 = ((~a) & (~b)) - (~(a | b));                // 0
			const r11 = ((~a) | (~b)) - (~(a & b));                // 0
			const r12 = (a & (~a)) + ((a | (~a)) + 1) + ((a ^ (~a)) + 1); // 0 + 0 + 0 = 0
			const r13 = ((~a) ^ (~b)) - (a ^ b);                   // 0
			const r14 = (a ^ -1) - (~a);                           // 0
			const r15 = (a & -1) + (b | 0) + (c ^ 0);              // 17 + 5 + 3 = 25
			return r1 + r2 + r3 + r4 + r5 + r6 + r7 + r8 + r9 + r10 + r11 + r12 + r13 + r14 + r15;
		}
	)";
	// 12 + 12 + 22 + 85 + 17 + 136 + 34 + 11 + 22 + 0 + 0 + 0 + 0 + 0 + 25 = 376
	for (bool optimize : {false, true}) {
		EXPECT_EQ(376, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 26. Rule-driven algebraic simplification: bool, comparison, select, and IEEE-754 float safety.
TEST(ssa_opt_algebra_bool_select_and_float_rules) {
	const char* source = R"(
		import "std:math"
		var ga : i32 = 10;
		var gb : i32 = 20;
		var gf : f64 = 6.0;
		var gneg : f64 = -1.0;
		fn main() : i32 {
			const cond = ga < gb;
			const b1 = (cond == true) and (cond != false);
			const b2 = ((not cond) == false) and not (ga >= gb);
			const s1 = (not cond) ? 100 : 7;    // 7
			const s2 = cond ? 13 : 13;          // 13
			const s3 = (cond ? true : false) ? 5 : 0;   // 5
			const s4 = (cond ? false : true) ? 0 : 9;   // 9
			const f1 = (gf * 1.0) + (gf / 1.0) + ((-gf) * (-1.0)) + ((-gf) / (-1.0)); // 6 + 6 + 6 + 6 = 24
			// IEEE-754 NaN safety: not (NaN < 1.0) must stay true, NaN == NaN must stay false
			const nan = sqrt_f64(gneg);
			const nan_ok = (not (nan < 1.0) and not (nan == nan)) ? 1 : 0;
			var r : i32 = s1 + s2 + s3 + s4 + (f1 as i32) + nan_ok;
			if b1 and b2 { r += 100; }
			return r;
		}
	)";
	// 7 + 13 + 5 + 9 + 24 + 1 + 100 = 159
	for (bool optimize : {false, true}) {
		EXPECT_EQ(159, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// A string literal passed as `cstr` gets a pointer-sized slot, but STRING_SLICE writes a 16-byte slice:
// its length clobbered the next slot (here the hoisted frame pointer of `r`, used by the second loop).
TEST(ssa_reg_cstr_literal_does_not_clobber_next_slot) {
	const char* source = R"(
		extern fn mark(name : cstr) : void;
		extern fn done() : void;
		struct P { a : i32; b : i32; c : i32; d : i32; }
		var gp : [2]P = undefined;
		var gn : i32 = 2;
		fn main() : i32 {
			gp[0] = P { 1, 2, 3, 4 };
			gp[1] = P { 10, 20, 30, 40 };
			var sum : i32 = 0;
			mark("first");
			for i in 0..gn { const d = gp[i]; sum += d.a + d.c; }
			done();
			mark("abcdefghijkl");
			for i in 0..gn { const r = gp[i]; sum += r.b + r.d; }
			done();
			return sum;
		}
	)";
	for (bool optimize : {false, true}) {
		CAPI_BEGIN(module, diagnostics);
		EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
		ex_bytecode_compile_options options = {};
		options.optimize = optimize;
		ex_bytecode* bytecode = ex_bytecode_compile(module, &module_host, &options);
		EXPECT_TRUE(bytecode != nullptr);
		ex_runtime* runtime = ex_runtime_create(bytecode, &module_host, nullptr);
		EXPECT_TRUE(runtime != nullptr);
		EXPECT_TRUE(ex_runtime_set_native_resolver(runtime, [](ex_runtime*, ex_native_function_desc, void*) -> ex_native_fn {
			return [](ex_runtime*, ex_call_frame) {};
		}, nullptr) == EX_RESULT_OK);
		EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
		EXPECT_EQ(110, ex_task_to_i32(runtime, -1));
		test_runtime_destroy(runtime);
		ex_bytecode_destroy(bytecode);
		CAPI_END(module);
	}
	return true;
}

TEST(ssa_emit_c_export_and_determinism) {
	const char* source = R"(
		import "std:math"
		import "std:mem"
		extern struct Pair { a : i32; b : i64; }
		extern fn puts(s : cstr) : i32;
		export fn add(a : i32, b : i32) : i32 { return a + b; }
		export fn make_pair(x : i32, y : i64) : Pair { return Pair { x, y }; }
		export fn sum_slice(nums : []const i32) : i64 {
			var total : i64 = 0;
			for v in nums { total += v as i64; }
			return total;
		}
		export fn math_and_mem(x : f64) : f64 {
			var buf : []byte = alloc(64, 16);
			free(buf);
			_ = puts("ok");
			return sin_f64(x);
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	auto emitToString = [&](const char* export_macro) -> std::string {
		std::string out;
		SsaEmitCOptions opts;
		opts.optimize = true;
		opts.export_macro = export_macro;
		bool ok = testEmitC(module, &module_host, opts, [](void* ud, const void* data, u64 size) {
			static_cast<std::string*>(ud)->append(static_cast<const char*>(data), (size_t)size);
		}, &out);
		return ok ? out : std::string();
	};
	std::string c1 = emitToString("EVOX_API");
	std::string c2 = emitToString("EVOX_API");
	EXPECT_TRUE(!c1.empty());
	EXPECT_TRUE(c1 == c2);
	EXPECT_TRUE(c1.find("#define EX_C_EXPORT EVOX_API") != std::string::npos);
	EXPECT_TRUE(c1.find("EX_C_EXPORT i32 add(") != std::string::npos);
	EXPECT_TRUE(c1.find("EX_C_EXPORT i64 sum_slice(ex_s") != std::string::npos);
	EXPECT_TRUE(c1.find("ex_c_mem_alloc(") != std::string::npos);
	EXPECT_TRUE(c1.find("sin(") != std::string::npos);
	CAPI_END(module);

	// Reject yield in freestanding C mode
	const char* yield_source = "export fn bad() : void { yield; }";
	{
		CAPI_BEGIN(module, diagnostics);
		EXPECT_TRUE(ex_module_compile(module, toLs(yield_source), makeStringView(__func__), nullptr, nullptr));
		std::string out;
		SsaEmitCOptions opts;
		bool ok = testEmitC(module, &module_host, opts, [](void* ud, const void* data, u64 size) {
			static_cast<std::string*>(ud)->append(static_cast<const char*>(data), (size_t)size);
		}, &out);
		EXPECT_TRUE(!ok);
		CAPI_END(module);
	}
	return true;
}

TEST(ssa_emit_c_raw_memory_bridge) {
	const char* source = R"(
		import "std:mem"
		export fn roundtrip_mem(n : i64) : i32 {
			var a : []byte = alloc(n as isize, 16);
			var b : []byte = alloc(n as isize, 16);
			memset(a, 0x2A);
			memcpy(b, a);
			memmove(b[1:n], b[0:n - 1]);
			var p : cptr = a as cptr;
			if p == null { free(a); free(b); return -1; }
			var addr : u64 = p as u64;
			var p2 : cptr = addr as cptr;
			var view : []byte = bytes_from_ptr(p2, n);
			var s : cstr = p2 as cstr;
			var p3 : cptr = s as cptr;
			var ok : i32 = 0;
			if p3 == p {
				if view[0] == b[1] { ok = 1; }
			}
			free(a);
			free(b);
			return ok;
		}
		export fn ptr_cast_roundtrip() : i32 {
			var x : i32 = 42;
			var p : cptr = (&x) as cptr;
			var px = p as ?*i32 else return 0;
			return px.*;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	std::string out;
	SsaEmitCOptions opts;
	opts.optimize = true;
	opts.export_macro = "EVOX_API";
	bool ok = testEmitC(module, &module_host, opts, [](void* ud, const void* data, u64 size) {
		static_cast<std::string*>(ud)->append(static_cast<const char*>(data), (size_t)size);
	}, &out);
	EXPECT_TRUE(ok);
	EXPECT_TRUE(out.find("ex_c_bytes_from_ptr(") != std::string::npos);
	EXPECT_TRUE(out.find("ex_c_mem_copy(") != std::string::npos);
	EXPECT_TRUE(out.find("ex_c_mem_move(") != std::string::npos);
	EXPECT_TRUE(out.find("ex_c_mem_set(") != std::string::npos);
	EXPECT_TRUE(out.find("(uintptr_t)") != std::string::npos);
	CAPI_END(module);

	// Verify only []byte as cptr is allowed (not []const byte or []i32)
	{
		const char* bad_const = "fn f(s : []const byte) : cptr { return s as cptr; }";
		CAPI_BEGIN(module, diagnostics);
		EXPECT_TRUE(!ex_module_compile(module, toLs(bad_const), makeStringView(__func__), nullptr, nullptr));
		CAPI_END(module);
	}
	{
		const char* bad_i32 = "fn f(s : []i32) : cptr { return s as cptr; }";
		CAPI_BEGIN(module, diagnostics);
		EXPECT_TRUE(!ex_module_compile(module, toLs(bad_i32), makeStringView(__func__), nullptr, nullptr));
		CAPI_END(module);
	}
	return true;
}

TEST(ssa_emit_c_c_fn_ptr_and_cstr) {
	const char* source = R"(
		import "std:mem"
		extern struct Host {
			cb : extern fn(i32, i32) : i32;
		}
		export fn add_cb(a : i32, b : i32) : i32 {
			return a + b;
		}
		export fn use_host(s : cstr) : i64 {
			var fp : extern fn(i32, i32) : i32 = (add_cb as cptr) as extern fn(i32, i32) : i32;
			var empty : extern fn(i32, i32) : i32 = null;
			var h : Host = Host { fp };
			var sum : i32 = 0;
			if empty == null { sum = h.cb(10, 32); }
			var bytes : []const u8 = cstr_bytes(s);
			return (sum as i64) + (bytes.length as i64);
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	std::string out;
	SsaEmitCOptions opts;
	opts.optimize = true;
	opts.export_macro = "EVOX_API";
	bool ok = testEmitC(module, &module_host, opts, [](void* ud, const void* data, u64 size) {
		static_cast<std::string*>(ud)->append(static_cast<const char*>(data), (size_t)size);
	}, &out);
	EXPECT_TRUE(ok);
	EXPECT_TRUE(out.find("ex_c_cstr_bytes(") != std::string::npos);
	EXPECT_TRUE(out.find("(void*)(uintptr_t)&add_cb") != std::string::npos);
	EXPECT_TRUE(out.find("null C function pointer call") != std::string::npos);
	CAPI_END(module);

	// Internal (non-export/non-extern) fn cannot be cast to cptr
	{
		const char* bad_internal = R"(
			fn helper(x : i32) : i32 { return x; }
			fn f() : cptr { return helper as cptr; }
		)";
		CAPI_BEGIN(module, diagnostics);
		EXPECT_TRUE(!ex_module_compile(module, toLs(bad_internal), makeStringView(__func__), nullptr, nullptr));
		CAPI_END(module);
	}
	return true;
}

// VM .NOT read 4 bytes (rd_u32) instead of 1 byte (rd_u8), so `not s.active` on a 1-byte bool
// with non-zero bytes in the upper 3 bytes of the register returned false instead of true.
TEST(ssa_reg_not_bool_ignores_upper_bytes) {
	const char* source = R"(
		struct State {
			active : bool;
			b1 : u8;
			b2 : u8;
			b3 : u8;
		}
		var g_sink : u32 = 0;
		fn check(p : *State, seed : u32) : i32 {
			// Dirty registers with non-zero upper bytes before loading 1-byte bools.
			var a : u32 = seed + 0x11223300;
			var b : u32 = a ^ 0x44556600;
			var c : u32 = b + 0x77889900;
			var d : u32 = c ^ 0xAABBCC00;
			g_sink = a ^ b ^ c ^ d;

			var out : i32 = 0;
			if not p.active { out += 10; }
			if p.active { out += 100; }

			var local : State = p.*;
			if not local.active { out += 1; }
			if local.active { out += 100; }
			return out;
		}
		fn main() : i32 {
			var s : State = State { .active = false, .b1 = 0xAA, .b2 = 0xBB, .b3 = 0xCC };
			return check(&s, 0x01020300);
		}
	)";
	for (bool optimize : {false, true}) {
		for (bool enable_jit : {false, true}) {
			CAPI_BEGIN(module, diagnostics);
			EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
			ex_bytecode_compile_options compile_opts = {};
			compile_opts.optimize = optimize;
			ex_bytecode* bytecode = ex_bytecode_compile(module, &module_host, &compile_opts);
			EXPECT_TRUE(bytecode != nullptr);
			ex_runtime_options rt_opts = {};
			rt_opts.enable_jit = enable_jit;
			ex_runtime* runtime = ex_runtime_create(bytecode, &module_host, &rt_opts);
			EXPECT_TRUE(runtime != nullptr);
			EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
			EXPECT_EQ(11, ex_task_to_i32(runtime, -1));
			test_runtime_destroy(runtime);
			ex_bytecode_destroy(bytecode);
			CAPI_END(module);
		}
	}
	return true;
}
