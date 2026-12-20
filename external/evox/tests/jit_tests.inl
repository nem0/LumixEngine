// Regression tests for x64 JIT, AOT COFF emission, and SSA region pruning.

static ex_native_fn jitTestNativeResolver(ex_runtime* runtime, ex_native_function_desc function, void* userdata) {
	(void)runtime;
	(void)userdata;
	if (equalStrings(function.name, toLs("native_add"))) {
		return &nativeAddC;
	}
	return nullptr;
}

// Every opcode except YIELD is JIT/AOT-compiled, so tests that need a function to stay on the
// VM append an unreachable EX_OP_INVALID word to it: the JIT rejects the function, the VM never
// reaches the word. `storage` owns the patched code and must outlive the runtime.
static void forceVmFunction(ex_bytecode* bc, const char* name, std::vector<u8>& storage) {
	for (u32 i = 1; i < bc->function_count; ++i) {
		ex_function_bc& fn = bc->functions[i];
		if (!equalStrings(fn.name, toLs(name))) continue;
		storage.assign(fn.code, fn.code + fn.code_size);
		const u32 word = EX_INSN_ABC(EX_OP_INVALID, 0, 0, 0);
		storage.insert(storage.end(), (const u8*)&word, (const u8*)&word + sizeof(word));
		fn.code = storage.data();
		fn.code_size += (u32)sizeof(word);
		return;
	}
}

// 1. VM -> JIT -> JIT -> EX_OP_CALL_NATIVE must not corrupt task->call_depth on normal return.
TEST(JitNestedNativeCallPreservesCallDepth) {
	const char* source = R"(
		extern fn native_add(a : i32, b : i32) : i32;

		var g_after_count : i32 = 0;

		fn jit_inner(x : i32) : i32 {
			if x > 100 { return jit_inner(x - 1); }
			return native_add(x, 10);
		}

		fn jit_outer(x : i32) : i32 {
			if x > 100 { return jit_outer(x - 1); }
			return jit_inner(x) + 1;
		}

		fn main() : i32 {
			// main is forced onto the VM (forceVmFunction) so it invokes jit_outer
			// via the VM -> JIT trampoline.
			var a : [2]i32 = [1, 2];
			var b : [2]i32 = [1, 2];
			const same = a[:] == b[:];
			const r = jit_outer(same ? 5 : 0);
			g_after_count += 1;
			return r * 100 + g_after_count;
		}
	)";

	TestContext context;
	context.host.native_resolver = &jitTestNativeResolver;
	ex_module* module = ex_module_create(&context.host);
	EXPECT_TRUE(module != nullptr);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode_compile_options opts = { true };
	ex_bytecode* bc = ex_bytecode_compile(module, &context.host, &opts);
	EXPECT_TRUE(bc != nullptr);
	std::vector<u8> vm_main_code;
	forceVmFunction(bc, "main", vm_main_code);

	ex_runtime* rt = ex_runtime_create(bc, &context.host, nullptr);
	EXPECT_TRUE(rt != nullptr);
#if defined(_M_X64) || defined(__x86_64__)
	EXPECT_TRUE(rt->jit != nullptr);
	for (u32 i = 1; i < bc->function_count; ++i) {
		if (equalStrings(bc->functions[i].name, toLs("main"))) EXPECT_TRUE(rt->jit->entries[i] == nullptr);
		if (equalStrings(bc->functions[i].name, toLs("jit_outer"))) EXPECT_TRUE(rt->jit->entries[i] != nullptr);
		if (equalStrings(bc->functions[i].name, toLs("jit_inner"))) EXPECT_TRUE(rt->jit->entries[i] != nullptr);
	}
#endif
	ex_task* task = ex_task_create(rt);
	EXPECT_TRUE(task != nullptr);

	EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(task, toLs("main"), nullptr, 0));
	// Expected: r = (5 + 10) + 1 = 16, g_after_count = 1 => 1601
	EXPECT_EQ(1601, ex_task_to_i32(task, -1));
	EXPECT_EQ(0u, task->call_depth);

	// Also test top-level JIT -> JIT -> native call leaving task->call_depth == 0
	i32 arg = 5;
	EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(task, toLs("jit_outer"), &arg, sizeof(arg)));
	EXPECT_EQ(16, ex_task_to_i32(task, -1));
	EXPECT_EQ(0u, task->call_depth);

	ex_task_destroy(task);
	test_runtime_destroy(rt);
	ex_bytecode_destroy(bc);
	ex_module_destroy(module);
	return true;
}

// 2. Indirect call through a zero-initialized function value panics cleanly (and empty script slot returns INVALID_FUNCTION_CALL without crashing).
TEST(JitIndirectCallNullFunctionTrapsCleanly) {
	// 2a: Compiled Evox calling a `zero` function value from JIT -> invokes functions[0] trap and preserves caller frame.
	{
		const char* source = R"(
			fn main() : i32 {
				var h : fn() : i32 = zero;
				return h();
			}
		)";
		TestContext context;
		context.diagnostics.output_enabled = false;
		ex_module* module = ex_module_create(&context.host);
		EXPECT_TRUE(module != nullptr);
		EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
		ex_bytecode_compile_options opts = { true };
		ex_bytecode* bc = ex_bytecode_compile(module, &context.host, &opts);
		EXPECT_TRUE(bc != nullptr);
		ex_runtime* rt = ex_runtime_create(bc, &context.host, nullptr);
		EXPECT_TRUE(rt != nullptr);
		ex_task* task = ex_task_create(rt);
		EXPECT_TRUE(task != nullptr);
		EXPECT_EQ(EX_CALL_RESULT_PANIC, ex_call(task, toLs("main"), nullptr, 0));
		EXPECT_EQ(2u, ex_debug_stack_depth(task));
		EXPECT_TRUE(equalStrings(ex_debug_frame_function_name(task, 1), toLs("main")));
		ex_task_destroy(task);
		test_runtime_destroy(rt);
		ex_bytecode_destroy(bc);
		ex_module_destroy(module);
	}

	// 2b: Raw bytecode with empty/null functions[0].code -> must return INVALID_FUNCTION_CALL instead of dereferencing NULL.
	TestContext context;
	ex_bytecode bc = {};
	bc.host = &context.host;
	bc.arena = &context.host.arena;

	std::vector<u32> words;
	words.push_back(EX_INSN_AD(EX_OP_LOAD_I16, 0, 0)); // frame[0] = 0 (null code)
	words.push_back(EX_INSN_ABC(EX_OP_CALL_INDIRECT, 0, 0, 0));
	words.push_back(0u); // dst = 0
	words.push_back(0u); // arg_size = 0
	words.push_back(0u); // return_size = 0
	words.push_back(EX_INSN_ABC(EX_OP_RETURN_BASE, 0, 0, 0));

	ex_function_bc funcs[2] = {};
	funcs[1].name = toLs("call_null_fn");
	funcs[1].kind = EX_FUNCTION_SCRIPT;
	funcs[1].param_size = 0;
	funcs[1].return_size = 0;
	funcs[1].frame_size = 32;
	funcs[1].return_kind = EX_TYPE_VOID;
	funcs[1].code = (u8*)words.data();
	funcs[1].code_size = (u32)(words.size() * sizeof(u32));

	bc.functions = funcs;
	bc.function_count = 2;
	bc.function_capacity = 2;

	ex_runtime* rt = ex_runtime_create(&bc, &context.host, nullptr);
	EXPECT_TRUE(rt != nullptr);
#if defined(_M_X64) || defined(__x86_64__)
	EXPECT_TRUE(rt->jit != nullptr && rt->jit->entries[1] != nullptr);
#endif
	ex_task* task = ex_task_create(rt);
	EXPECT_TRUE(task != nullptr);
	EXPECT_EQ(EX_CALL_RESULT_INVALID_FUNCTION_CALL, ex_call(task, toLs("call_null_fn"), nullptr, 0));

	ex_task_destroy(task);
	test_runtime_destroy(rt);
	return true;
}

// 3. JIT -> CALL_INDIRECT -> non-JITted VM script callee trapping must preserve callee frame, stack depth, and single panic report.
TEST(JitIndirectCallVmCalleeTrapPreservesFrameAndDepth) {
	const char* source = R"(
		fn vm_div0(d : i32) : i32 {
			var a : [2]i32 = [1, 2];
			var b : [2]i32 = [1, 2];
			const extra : i32 = (a[:] == b[:]) ? 10 : 0;
			return extra / d;
		}

		fn vm_panic(flag : i32) : i32 {
			var a : [2]i32 = [1, 2];
			var b : [2]i32 = [1, 2];
			if a[:] == b[:] and flag != 0 {
				panic("indirect vm boom");
			}
			return 0;
		}

		fn call_div0() : i32 {
			const cb : fn(i32) : i32 = vm_div0;
			return cb(0);
		}

		fn call_panic() : i32 {
			const cb : fn(i32) : i32 = vm_panic;
			return cb(1);
		}
	)";

	TestContext context;
	context.diagnostics.output_enabled = false;
	ex_module* module = ex_module_create(&context.host);
	EXPECT_TRUE(module != nullptr);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode_compile_options opts = { true };
	ex_bytecode* bc = ex_bytecode_compile(module, &context.host, &opts);
	EXPECT_TRUE(bc != nullptr);
	std::vector<u8> vm_div0_code, vm_panic_code;
	forceVmFunction(bc, "vm_div0", vm_div0_code);
	forceVmFunction(bc, "vm_panic", vm_panic_code);

	ex_runtime* rt = ex_runtime_create(bc, &context.host, nullptr);
	EXPECT_TRUE(rt != nullptr);
#if defined(_M_X64) || defined(__x86_64__)
	EXPECT_TRUE(rt->jit != nullptr);
	for (u32 i = 1; i < bc->function_count; ++i) {
		if (equalStrings(bc->functions[i].name, toLs("vm_div0"))) EXPECT_TRUE(rt->jit->entries[i] == nullptr);
		if (equalStrings(bc->functions[i].name, toLs("vm_panic"))) EXPECT_TRUE(rt->jit->entries[i] == nullptr);
		if (equalStrings(bc->functions[i].name, toLs("call_div0"))) EXPECT_TRUE(rt->jit->entries[i] != nullptr);
		if (equalStrings(bc->functions[i].name, toLs("call_panic"))) EXPECT_TRUE(rt->jit->entries[i] != nullptr);
	}
#endif
	ex_task* task = ex_task_create(rt);
	EXPECT_TRUE(task != nullptr);

	// 3a: Division by zero inside VM callee reached via JIT CALL_INDIRECT
	EXPECT_EQ(EX_CALL_RESULT_DIVISION_BY_ZERO, ex_call(task, toLs("call_div0"), nullptr, 0));
	EXPECT_EQ(2u, ex_debug_stack_depth(task));
	EXPECT_TRUE(equalStrings(ex_debug_frame_function_name(task, 0), toLs("vm_div0")));
	EXPECT_TRUE(equalStrings(ex_debug_frame_function_name(task, 1), toLs("call_div0")));

	ex_task_destroy(task);
	task = ex_task_create(rt);
	EXPECT_TRUE(task != nullptr);

	// 3b: Panic inside VM callee reached via JIT CALL_INDIRECT (must report error once and keep callee frame)
	context.diagnostics.size = 0;
	EXPECT_EQ(EX_CALL_RESULT_PANIC, ex_call(task, toLs("call_panic"), nullptr, 0));
	EXPECT_EQ(2u, ex_debug_stack_depth(task));
	EXPECT_TRUE(equalStrings(ex_debug_frame_function_name(task, 0), toLs("vm_panic")));
	EXPECT_TRUE(equalStrings(ex_debug_frame_function_name(task, 1), toLs("call_panic")));
	ex_debug_event ev = {};
	EXPECT_EQ(EX_RESULT_OK, ex_debug_pause_event(task, &ev));
	EXPECT_TRUE(equalStrings(ev.message, toLs("indirect vm boom")));
	// Single diagnostic line "<func>:<line>: indirect vm boom\n" (~65 bytes), not printed twice
	EXPECT_TRUE(context.diagnostics.size > 0u && context.diagnostics.size < 96u);

	ex_task_destroy(task);
	test_runtime_destroy(rt);
	ex_bytecode_destroy(bc);
	ex_module_destroy(module);
	return true;
}

// 4. EX_OP_CAST from EX_TYPE_ENUM with bit 31 set must zero-extend in JIT, matching VM.
TEST(JitCastEnumHighBitMatchesVm) {
	auto run_cast = [](ex_type_kind dst_kind) -> bool {
		TestContext context;
		ex_bytecode bc = {};
		bc.host = &context.host;
		bc.arena = &context.host.arena;

		const u32 kinds = (u32)EX_TYPE_ENUM | ((u32)dst_kind << 8);
		std::vector<u32> words;
		// r0 = 0x80000001 (2147483649u); CAST r0, r0 (ENUM -> dst_kind); RETURN_BASE
		words.push_back(EX_INSN_ABC(EX_OP_LOAD_CONST_32, 0, 0, 0));
		words.push_back(0x80000001u);
		words.push_back(EX_INSN_ABC(EX_OP_CAST, 0, 0, 0));
		words.push_back(kinds);
		words.push_back(EX_INSN_ABC(EX_OP_RETURN_BASE, 0, 0, 0));

		ex_function_bc funcs[2] = {};
		funcs[1].name = toLs("cast_enum");
		funcs[1].kind = EX_FUNCTION_SCRIPT;
		funcs[1].param_size = 0;
		funcs[1].return_size = 8;
		funcs[1].frame_size = 16;
		funcs[1].return_kind = dst_kind;
		funcs[1].code = (u8*)words.data();
		funcs[1].code_size = (u32)(words.size() * sizeof(u32));

		bc.functions = funcs;
		bc.function_count = 2;
		bc.function_capacity = 2;

		ex_runtime_options vm_opts = { false };
		ex_runtime* rt_jit = ex_runtime_create(&bc, &context.host, nullptr);
		ex_runtime* rt_vm = ex_runtime_create(&bc, &context.host, &vm_opts);
		EXPECT_TRUE(rt_jit != nullptr && rt_vm != nullptr);
		EXPECT_TRUE(rt_vm->jit == nullptr);

		ex_task* tj = ex_task_create(rt_jit);
		ex_task* tv = ex_task_create(rt_vm);

		EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(tj, toLs("cast_enum"), nullptr, 0));
		EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(tv, toLs("cast_enum"), nullptr, 0));
		if (dst_kind == EX_TYPE_I64) {
			EXPECT_EQ(2147483649ll, ex_task_to_i64(tv, -1));
			EXPECT_EQ(ex_task_to_i64(tv, -1), ex_task_to_i64(tj, -1));
		} else if (dst_kind == EX_TYPE_U64) {
			EXPECT_EQ(2147483649ull, ex_task_to_u64(tv, -1));
			EXPECT_EQ(ex_task_to_u64(tv, -1), ex_task_to_u64(tj, -1));
		} else {
			EXPECT_TRUE(ex_task_to_f64(tv, -1) == 2147483649.0);
			EXPECT_TRUE(ex_task_to_f64(tv, -1) == ex_task_to_f64(tj, -1));
		}

		ex_task_destroy(tj);
		ex_task_destroy(tv);
		test_runtime_destroy(rt_jit);
		test_runtime_destroy(rt_vm);
		return true;
	};

	EXPECT_TRUE(run_cast(EX_TYPE_I64));
	EXPECT_TRUE(run_cast(EX_TYPE_U64));
	EXPECT_TRUE(run_cast(EX_TYPE_F64));
	return true;
}

// 5. EX_OP_CAST from f32/f64 to bool must match between JIT and VM (including fractional & negative values).
TEST(JitCastFloatToBoolMatchesVm) {
	auto run_cast = [](bool is_f64) -> bool {
		TestContext context;
		ex_bytecode bc = {};
		bc.host = &context.host;
		bc.arena = &context.host.arena;

		const u32 src_kind = is_f64 ? (u32)EX_TYPE_F64 : (u32)EX_TYPE_F32;
		const u32 kinds = src_kind | ((u32)EX_TYPE_BOOL << 8);
		std::vector<u32> words;
		// r0 holds param (f32 or f64); CAST r0, r0 (src -> BOOL); RETURN_BASE
		words.push_back(EX_INSN_ABC(EX_OP_CAST, 0, 0, 0));
		words.push_back(kinds);
		words.push_back(EX_INSN_ABC(EX_OP_RETURN_BASE, 0, 0, 0));

		ex_function_bc funcs[2] = {};
		funcs[1].name = toLs("cast_fb");
		funcs[1].kind = EX_FUNCTION_SCRIPT;
		funcs[1].param_size = is_f64 ? 8u : 4u;
		funcs[1].return_size = 1u;
		funcs[1].frame_size = 16u;
		funcs[1].return_kind = EX_TYPE_BOOL;
		funcs[1].code = (u8*)words.data();
		funcs[1].code_size = (u32)(words.size() * sizeof(u32));

		bc.functions = funcs;
		bc.function_count = 2;
		bc.function_capacity = 2;

		ex_runtime_options vm_opts = { false };
		ex_runtime* rt_jit = ex_runtime_create(&bc, &context.host, nullptr);
		ex_runtime* rt_vm = ex_runtime_create(&bc, &context.host, &vm_opts);
		EXPECT_TRUE(rt_jit != nullptr && rt_vm != nullptr);
		EXPECT_TRUE(rt_vm->jit == nullptr);

		ex_task* tj = ex_task_create(rt_jit);
		ex_task* tv = ex_task_create(rt_vm);

		const double vals[] = { 0.0, -0.0, 0.5, -0.5, 1.5 };
		const int expected[] = { 0, 0, 1, 1, 1 };
		for (u32 i = 0; i < 5u; ++i) {
			if (is_f64) {
				double v = vals[i];
				EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(tj, toLs("cast_fb"), &v, sizeof(v)));
				EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(tv, toLs("cast_fb"), &v, sizeof(v)));
			} else {
				float v = (float)vals[i];
				EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(tj, toLs("cast_fb"), &v, sizeof(v)));
				EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(tv, toLs("cast_fb"), &v, sizeof(v)));
			}
			EXPECT_EQ(expected[i], ex_task_to_bool(tj, -1));
			EXPECT_EQ(expected[i], ex_task_to_bool(tv, -1));
		}

		ex_task_destroy(tj);
		ex_task_destroy(tv);
		test_runtime_destroy(rt_jit);
		test_runtime_destroy(rt_vm);
		return true;
	};

	EXPECT_TRUE(run_cast(false));
	EXPECT_TRUE(run_cast(true));
	return true;
}

// 6. AOT COFF .obj emission must succeed even when 0 functions are JIT-eligible (VM-fallback module).
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
TEST(AotEmitCoffObjSucceedsForVmOnlyModule) {
	const char* source = R"(
		fn main() : bool {
			var a : [2]i32 = [1, 2];
			var b : [2]i32 = [1, 2];
			return a[:] == b[:];
		}
	)";

	TestContext context;
	ex_module* module = ex_module_create(&context.host);
	EXPECT_TRUE(module != nullptr);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode_compile_options opts = { true };
	ex_bytecode* bc = ex_bytecode_compile(module, &context.host, &opts);
	EXPECT_TRUE(bc != nullptr);

	const char* tmp_path = "evox_test_vm_only_aot.tmp.obj";
	remove(tmp_path);
	const bool ok = ex_jit_emit_coff_obj(bc, tmp_path, "ex_aot_image");
	remove(tmp_path);
	EXPECT_TRUE(ok);

	ex_bytecode_destroy(bc);
	ex_module_destroy(module);
	return true;
}
#endif

// 7. EX_OP_LOAD_PTR / EX_OP_STORE_PTR with size == 16 must handle overlapping 8-byte ranges like memmove.
TEST(JitLoadStorePtr16OverlapMatchesMemmove) {
	// Build a minimal bytecode function:
	// frame layout:
	//   [0..24)  : three i64s (a=11, b=22, c=33)
	//   [32..40) : ptr = frame + 0
	// Test 1: LOAD_PTR dst=8, ptr_off=32, offset=0, size=16 (copies [0..16) -> [8..24), overlapping!)
	//         Expected result in [8..24): (11, 22).
	// Test 2: STORE_PTR ptr_off=32, offset=8, src_off=0, size=16 (copies [0..16) -> [8..24), overlapping!)
	//         Expected result in [8..24): (11, 22).
	auto run_case = [](bool is_store) -> bool {
		TestContext context;
		ex_bytecode bc = {};
		bc.host = &context.host;
		bc.arena = &context.host.arena;

		std::vector<u32> words;
		// r0 = 11, r1 = 22, r2 = 33
		words.push_back(EX_INSN_AD(EX_OP_LOAD_I16_64, 0, 11));
		words.push_back(EX_INSN_AD(EX_OP_LOAD_I16_64, 1, 22));
		words.push_back(EX_INSN_AD(EX_OP_LOAD_I16_64, 2, 33));
		// r4 (off 32) = FRAME_PTR(0)
		words.push_back(EX_INSN_ABC(EX_OP_FRAME_PTR, 4, 0, 0));
		words.push_back(0u);
		if (!is_store) {
			// LOAD_PTR: dst_off=8, ptr_off=32, offset=0, size=16
			words.push_back(EX_INSN_ABC(EX_OP_LOAD_PTR, 0, 0, 0));
			words.push_back(8u);
			words.push_back(32u);
			words.push_back(0u);
			words.push_back(16u);
		} else {
			// STORE_PTR: ptr_off=32, offset=8, src_off=0, size=16
			words.push_back(EX_INSN_ABC(EX_OP_STORE_PTR, 0, 0, 0));
			words.push_back(32u);
			words.push_back(8u);
			words.push_back(0u);
			words.push_back(16u);
		}
		// Compute r0 = r1 * 100 + r2 (expected 11 * 100 + 22 = 1122; buggy overlap gives 11 * 100 + 11 = 1111)
		words.push_back(EX_INSN_AD(EX_OP_LOAD_I16_64, 5, 100));
		words.push_back(EX_INSN_ABC(EX_OP_MUL_I64, 1, 1, 5));
		words.push_back(EX_INSN_ABC(EX_OP_ADD_I64, 0, 1, 2));
		words.push_back(EX_INSN_ABC(EX_OP_RETURN_BASE, 0, 0, 0));

		ex_function_bc funcs[2] = {};
		funcs[1].name = toLs("test_overlap");
		funcs[1].kind = EX_FUNCTION_SCRIPT;
		funcs[1].param_size = 0;
		funcs[1].return_size = 8;
		funcs[1].frame_size = 64;
		funcs[1].return_kind = EX_TYPE_I64;
		funcs[1].code = (u8*)words.data();
		funcs[1].code_size = (u32)(words.size() * sizeof(u32));

		bc.functions = funcs;
		bc.function_count = 2;
		bc.function_capacity = 2;

		ex_runtime_options vm_opts = { false };
		ex_runtime* rt_jit = ex_runtime_create(&bc, &context.host, nullptr);
		ex_runtime* rt_vm = ex_runtime_create(&bc, &context.host, &vm_opts);
		EXPECT_TRUE(rt_jit != nullptr && rt_vm != nullptr);
		EXPECT_TRUE(rt_vm->jit == nullptr);

		ex_task* tj = ex_task_create(rt_jit);
		ex_task* tv = ex_task_create(rt_vm);

		EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(tj, toLs("test_overlap"), nullptr, 0));
		EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(tv, toLs("test_overlap"), nullptr, 0));
		EXPECT_EQ(1122ll, ex_task_to_i64(tv, -1));
		EXPECT_EQ(1122ll, ex_task_to_i64(tj, -1));

		ex_task_destroy(tj);
		ex_task_destroy(tv);
		test_runtime_destroy(rt_jit);
		test_runtime_destroy(rt_vm);
		return true;
	};

	EXPECT_TRUE(run_case(false));
	EXPECT_TRUE(run_case(true));
	return true;
}

#ifndef EX_SELF_HOSTED
// 8. passPruneRegionValues must not leave dangling uses of NOP'd LOOP PARAMs when it prunes
//    a dead loop-carried value cycle on the final optimizer iteration (iter 7).
TEST(SsaPruneRegionValuesDeadCycleLeavesValidIr) {
	// Chain 7 IF-region forwards so that `rr6` simplifies to 0 at the end of iter 6:
	//   - iter 0..6: `rr_k = (b ? (rr_{k-1} + 0) : 0)` folds `rr_{k-1} + 0 -> 0` in passSimplify,
	//     then passPruneRegionValues forwards `rr_k -> 0` (1 stage per iteration).
	//   - iter 7 (final iteration): passSimplify folds `(rr6 != 0) ? dead : 0` to `0`, exposing
	//     the dead loop-carried cycle `dead = dead + 1`. passDCE cannot delete `dead + 1` while
	//     CONTINUE still uses it, so passPruneRegionValues must also NOP dead pure consumers of
	//     the pruned LOOP PARAM before ssaOptimizeFunction finishes and runs ssaVerifyFunction.
	const char* source = R"(
		fn f(b : bool, n : i32) : i32 {
			var r0 : i32 = 0;
			if b { r0 = 0; } else { r0 = 0; }
			var r1 : i32 = 0;
			if b { r1 = r0 + 0; } else { r1 = 0; }
			var r2 : i32 = 0;
			if b { r2 = r1 + 0; } else { r2 = 0; }
			var r3 : i32 = 0;
			if b { r3 = r2 + 0; } else { r3 = 0; }
			var r4 : i32 = 0;
			if b { r4 = r3 + 0; } else { r4 = 0; }
			var r5 : i32 = 0;
			if b { r5 = r4 + 0; } else { r5 = 0; }
			var r6 : i32 = 0;
			if b { r6 = r5 + 0; } else { r6 = 0; }

			var i : i32 = 0;
			var dead : i32 = 1;
			var out : i32 = 0;
			while i < n {
				dead = dead + 1;
				out = (r6 != 0) ? dead : i;
				i = i + 1;
			}
			return out;
		}

		fn main() : i32 {
			return f(true, 10);
		}
	)";

	TestContext context;
	ex_module* module = ex_module_create(&context.host);
	EXPECT_TRUE(module != nullptr);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_arena ssa_arena = {};
	ex_default_arena_create(&ssa_arena);
	{
		SsaModule* ssa_mod = ssaLowerAstModule(module, &context.host, ssa_arena);
		EXPECT_TRUE(ssa_mod != nullptr);
		EXPECT_TRUE(ssaVerifyModule(*ssa_mod, &context.host));
		ssaOptimizeModule(*ssa_mod, &context.host);
		EXPECT_TRUE(ssaVerifyModule(*ssa_mod, &context.host));

		ex_bytecode* bc = ssaEmitBytecode(*ssa_mod, &context.host, ssa_arena, true);
		EXPECT_TRUE(bc != nullptr);
		ex_runtime* rt = ex_runtime_create(bc, &context.host, nullptr);
		EXPECT_TRUE(rt != nullptr);
		ex_task* task = ex_task_create(rt);
		EXPECT_TRUE(task != nullptr);
		EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(task, toLs("main"), nullptr, 0));
		EXPECT_EQ(9, ex_task_to_i32(task, -1));

		ex_task_destroy(task);
		test_runtime_destroy(rt);
		ex_bytecode_destroy(bc);
	}
	ex_default_arena_destroy(&ssa_arena);
	ex_module_destroy(module);
	return true;
}
#endif

// 9. Deep JIT recursion (> 128 levels) calling a non-JITted script via CALL_INDIRECT must grow
//    call_stack safely without heap over-read or overflow.
TEST(JitDeepRecursionIndirectFallbackGrowsCallStackSafely) {
	const char* source = R"(
		fn vm_leaf(x : i32) : i32 {
			var a : [2]i32 = [1, 2];
			var b : [2]i32 = [1, 2];
			const add : i32 = (a[:] == b[:]) ? 7 : 0;
			return x + add;
		}

		fn vm_leaf_div0(d : i32) : i32 {
			var a : [2]i32 = [1, 2];
			var b : [2]i32 = [1, 2];
			const v : i32 = (a[:] == b[:]) ? 10 : 0;
			return v / d;
		}

		fn recurse(n : i32, cb : fn(i32) : i32) : i32 {
			if n <= 0 { return cb(5); }
			return recurse(n - 1, cb);
		}

		fn recurse_trap(n : i32, cb : fn(i32) : i32) : i32 {
			if n <= 0 { return cb(0); }
			return recurse_trap(n - 1, cb);
		}

		fn main_ok() : i32 {
			return recurse(150, vm_leaf);
		}

		fn main_trap() : i32 {
			return recurse_trap(150, vm_leaf_div0);
		}
	)";

	TestContext context;
	context.diagnostics.output_enabled = false;
	ex_module* module = ex_module_create(&context.host);
	EXPECT_TRUE(module != nullptr);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode_compile_options opts = { true };
	ex_bytecode* bc = ex_bytecode_compile(module, &context.host, &opts);
	EXPECT_TRUE(bc != nullptr);

	ex_runtime* rt = ex_runtime_create(bc, &context.host, nullptr);
	EXPECT_TRUE(rt != nullptr);
	ex_task* task = ex_task_create(rt);
	EXPECT_TRUE(task != nullptr);

	EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(task, toLs("main_ok"), nullptr, 0));
	EXPECT_EQ(12, ex_task_to_i32(task, -1));
	EXPECT_EQ(0u, task->call_depth);

	ex_task_destroy(task);
	task = ex_task_create(rt);
	EXPECT_TRUE(task != nullptr);

	EXPECT_EQ(EX_CALL_RESULT_DIVISION_BY_ZERO, ex_call(task, toLs("main_trap"), nullptr, 0));
	// main_trap (1) + 151 recurse_trap frames + vm_leaf_div0 (1) = 153
	EXPECT_EQ(153u, ex_debug_stack_depth(task));
	EXPECT_TRUE(equalStrings(ex_debug_frame_function_name(task, 0), toLs("vm_leaf_div0")));
	EXPECT_TRUE(equalStrings(ex_debug_frame_function_name(task, 1), toLs("recurse_trap")));
	EXPECT_TRUE(equalStrings(ex_debug_frame_function_name(task, 152), toLs("main_trap")));

	ex_task_destroy(task);
	test_runtime_destroy(rt);
	ex_bytecode_destroy(bc);
	ex_module_destroy(module);
	return true;
}

// 10. VM CALL_DIRECT -> JIT callee failing with EX_CALL_RESULT_RUNTIME_ERROR (null ptr deref)
//     must return RUNTIME_ERROR, not INVALID_FUNCTION_CALL from the stale CALL_DIRECT opcode.
TEST(VmCallDirectToJitRuntimeErrorPreservesErrorCode) {
	TestContext context;
	ex_bytecode bc = {};
	bc.host = &context.host;
	bc.arena = &context.host.arena;

	// Function 1 (VM-only via the unreachable EX_OP_INVALID tail): calls Function 2 via EX_OP_CALL_DIRECT.
	std::vector<u32> vm_words;
	vm_words.push_back(EX_INSN_ABC(EX_OP_CALL_DIRECT, 0, 0, 0));
	vm_words.push_back(2u);  // callee_index = 2
	vm_words.push_back(32u); // arg_base = 32
	vm_words.push_back(EX_INSN_ABC(EX_OP_RETURN_BASE, 0, 0, 0));
	vm_words.push_back(EX_INSN_ABC(EX_OP_INVALID, 0, 0, 0));

	// Function 2 (JIT-compiled): dereferences null pointer -> EX_CALL_RESULT_RUNTIME_ERROR.
	std::vector<u32> jit_words;
	jit_words.push_back(EX_INSN_AD(EX_OP_LOAD_I16_64, 1, 0)); // r1 = NULL
	jit_words.push_back(EX_INSN_ABC(EX_OP_LOAD_PTR_32, 0, 1, 0)); // *(r1 + 0) -> TRAP_RUNTIME
	jit_words.push_back(EX_INSN_ABC(EX_OP_RETURN_BASE, 0, 0, 0));

	ex_function_bc funcs[3] = {};
	funcs[1].name = toLs("vm_caller");
	funcs[1].kind = EX_FUNCTION_SCRIPT;
	funcs[1].frame_size = 64;
	funcs[1].code = (u8*)vm_words.data();
	funcs[1].code_size = (u32)(vm_words.size() * sizeof(u32));

	funcs[2].name = toLs("jit_null_deref");
	funcs[2].kind = EX_FUNCTION_SCRIPT;
	funcs[2].frame_size = 32;
	funcs[2].code = (u8*)jit_words.data();
	funcs[2].code_size = (u32)(jit_words.size() * sizeof(u32));

	bc.functions = funcs;
	bc.function_count = 3;
	bc.function_capacity = 3;

	ex_runtime* rt = ex_runtime_create(&bc, &context.host, nullptr);
	EXPECT_TRUE(rt != nullptr);
#if defined(_M_X64) || defined(__x86_64__)
	EXPECT_TRUE(rt->jit != nullptr && rt->jit->entries[1] == nullptr && rt->jit->entries[2] != nullptr);
#endif
	ex_task* task = ex_task_create(rt);
	EXPECT_TRUE(task != nullptr);
	EXPECT_EQ(EX_CALL_RESULT_RUNTIME_ERROR, ex_call(task, toLs("vm_caller"), nullptr, 0));

	ex_task_destroy(task);
	test_runtime_destroy(rt);
	return true;
}

static u32 g_native_seen_depth = 0;
static char g_native_seen_top_fn[64] = {};
static u8* g_native_seen_frame = nullptr;

static void nativeInspectStackC(ex_runtime* runtime, ex_call_frame frame) {
	ex_task* task = test_task_for_runtime(runtime);
	g_native_seen_depth = ex_debug_stack_depth(task);
	g_native_seen_frame = task->frame;
	g_native_seen_top_fn[0] = '\0';
	if (g_native_seen_depth > 0u) {
		ex_string_view name = ex_debug_frame_function_name(task, 0u);
		if (name.begin && name.length > 0) {
			size_t n = (size_t)name.length < sizeof(g_native_seen_top_fn) - 1 ? (size_t)name.length : sizeof(g_native_seen_top_fn) - 1;
			memcpy(g_native_seen_top_fn, name.begin, n);
			g_native_seen_top_fn[n] = '\0';
		}
	}
	EX_RESULT(frame, (i32)g_native_seen_depth);
}

static ex_native_fn jitInspectNativeResolver(ex_runtime* runtime, ex_native_function_desc function, void* userdata) {
	(void)runtime; (void)userdata;
	if (equalStrings(function.name, toLs("inspect_stack"))) return &nativeInspectStackC;
	return nullptr;
}

// 11. Natives called from JIT must see a valid caller frame on call_stack (and never read OOB at depth > 64).
TEST(JitNativeCallExposesValidCallerFrameAndNeverReadsOob) {
	const char* source = R"(
		extern fn inspect_stack() : i32;

		fn call_native_leaf(n : i32) : i32 {
			if n > 0 { return call_native_leaf(n - 1); }
			return inspect_stack();
		}

		fn main_shallow() : i32 {
			return call_native_leaf(0);
		}

		fn main_deep() : i32 {
			return call_native_leaf(80);
		}
	)";

	TestContext context;
	context.host.native_resolver = &jitInspectNativeResolver;
	ex_module* module = ex_module_create(&context.host);
	EXPECT_TRUE(module != nullptr);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode_compile_options opts = { true };
	ex_bytecode* bc = ex_bytecode_compile(module, &context.host, &opts);
	EXPECT_TRUE(bc != nullptr);

	ex_runtime* rt = ex_runtime_create(bc, &context.host, nullptr);
	EXPECT_TRUE(rt != nullptr);
	ex_task* task = test_task_for_runtime(rt);
	EXPECT_TRUE(task != nullptr);

	// Shallow call: top frame visible to native must be "call_native_leaf"
	g_native_seen_depth = 0;
	g_native_seen_top_fn[0] = '\0';
	EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(task, toLs("main_shallow"), nullptr, 0));
	EXPECT_TRUE(g_native_seen_depth >= 1u);
	EXPECT_TRUE(strcmp(g_native_seen_top_fn, "call_native_leaf") == 0);

	// Deep call (> 64): call_depth seen by native must stay within call_stack_capacity and top frame must be valid
	g_native_seen_depth = 0;
	g_native_seen_top_fn[0] = '\0';
	EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(task, toLs("main_deep"), nullptr, 0));
	EXPECT_TRUE(g_native_seen_depth >= 1u && g_native_seen_depth <= task->call_stack_capacity);
	EXPECT_TRUE(strcmp(g_native_seen_top_fn, "call_native_leaf") == 0);

	test_runtime_destroy(rt);
	ex_bytecode_destroy(bc);
	ex_module_destroy(module);
	return true;
}

// 12. Pinned leaf JIT function trapping must spill pinned GPR/XMM locals to frame so debugger reads live values.
TEST(JitPinnedLeafTrapSpillsLocalsForDebugger) {
	const char* source = R"(
		fn leaf_div0(n : i32, d : i32) : f64 {
			var acc : i32 = 0;
			var fsum : f64 = 1.5;
			for i in 0..n {
				acc = acc + 7;
				fsum = fsum + 2.0;
			}
			// Trap on division by zero after loop updated pinned locals `acc` and `fsum`
			const q : i32 = acc / d;
			return fsum + (q as f64);
		}
	)";

	TestContext context;
	context.diagnostics.output_enabled = false;
	ex_module* module = ex_module_create(&context.host);
	EXPECT_TRUE(module != nullptr);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	// Keep allocas/locals unpromoted enough or with -O0? Actually with -O0 locals stay in alloca slots
	// (which are 8-byte aligned scalar slots in the register window and ARE pinned by jit_compute_pinmap!).
	ex_bytecode_compile_options opts = { false };
	ex_bytecode* bc = ex_bytecode_compile(module, &context.host, &opts);
	EXPECT_TRUE(bc != nullptr);

	ex_runtime* rt = ex_runtime_create(bc, &context.host, nullptr);
	EXPECT_TRUE(rt != nullptr);
	ex_task* task = ex_task_create(rt);
	EXPECT_TRUE(task != nullptr);

	struct Args { i32 n; i32 d; } args = { 6, 0 };
	EXPECT_EQ(EX_CALL_RESULT_DIVISION_BY_ZERO, ex_call(task, toLs("leaf_div0"), &args, sizeof(args)));

	bool found_acc = false, found_fsum = false;
	i32 acc_val = 0;
	f64 fsum_val = 0.0;
	const u32 local_count = ex_debug_frame_local_count(task, 0);
	for (u32 i = 0; i < local_count; ++i) {
		ex_string_view name = ex_debug_local_name(task, 0, i);
		u32 sz = 0;
		void* ptr = ex_debug_local_value(task, 0, i, &sz);
		if (equalStrings(name, toLs("acc")) && ptr && sz == sizeof(i32)) {
			memcpy(&acc_val, ptr, sizeof(i32));
			found_acc = true;
		}
		if (equalStrings(name, toLs("fsum")) && ptr && sz == sizeof(f64)) {
			memcpy(&fsum_val, ptr, sizeof(f64));
			found_fsum = true;
		}
	}
	EXPECT_TRUE(found_acc);
	EXPECT_TRUE(found_fsum);
	EXPECT_EQ(42, acc_val);
	EXPECT_TRUE(fsum_val == 13.5);

	ex_task_destroy(task);
	test_runtime_destroy(rt);
	ex_bytecode_destroy(bc);
	ex_module_destroy(module);
	return true;
}

#ifndef EX_SELF_HOSTED
// 13. passPruneRegionValues must not NOP pure values still referenced by uncompacted terminators.
TEST(SsaPruneRegionValuesPreservesUncompactedTerminatorOperands) {
	TestContext context;
	ex_arena ssa_arena = {};
	ex_default_arena_create(&ssa_arena);
	{
		// Build a valid SSA function:
		//   v0 = CONST_INT 1
		//   v1 = CONST_INT 2
		//   v_pure = ADD(v0, v1)       // pure value used only by BREAK inside `if false`
		//   v_false = CONST_BOOL false
		//   blk = BLOCK -> (i32) {
		//       if (v_false) {
		//           BREAK depth=0 (v_pure)
		//       }
		//       YIELD_BLOCK (v0)
		//   }
		//   r0 = REGION_RESULT(blk, 0)
		//   RETURN r0
		// Iter 0: passSimplify turns `if (v_false)` into NOP (detaching b_then with BREAK(v_pure)).
		// Iter 1: passFlattenBlocks flattens `blk` (skipping the NOP'd IF), turning `blk` into NOP.
		//         Then passPruneRegionValues cannot find BREAK's target (`term_target == INVALID`),
		//         so it skips compacting BREAK yet NOPs `v_pure` -> dangling NOP operand!
		SsaModule mod(ssa_arena);
		SsaFunction fn(ssa_arena);
		fn.name = toLs("orphan_term");
		fn.has_body = true;
		fn.return_type = SSA_TYPE_I32;

		SsaBlockId entry = fn.createBlock(ssa_arena, SSA_INVALID_BLOCK, SSA_INVALID_VAL);
		fn.entry_block = entry;

		auto mkInst = [](SsaOp op, SsaTypeId ty) {
			SsaInst inst = {};
			inst.op = op;
			inst.type = ty;
			inst.op0 = SSA_INVALID_VAL;
			inst.op1 = SSA_INVALID_VAL;
			inst.op2 = SSA_INVALID_VAL;
			inst.blocks.block0 = SSA_INVALID_BLOCK;
			inst.blocks.block1 = SSA_INVALID_BLOCK;
			return inst;
		};

		SsaInst c0 = mkInst(SsaOp::CONST_INT, SSA_TYPE_I32); c0.imm_u64 = 1;
		SsaVal v0 = fn.addInst(entry, c0, SSA_INVALID_LOC);
		SsaInst c1 = mkInst(SsaOp::CONST_INT, SSA_TYPE_I32); c1.imm_u64 = 2;
		SsaVal v1 = fn.addInst(entry, c1, SSA_INVALID_LOC);
		SsaInst p_i = mkInst(SsaOp::ADD, SSA_TYPE_I32); p_i.op0 = v0; p_i.op1 = v1;
		SsaVal v_pure = fn.addInst(entry, p_i, SSA_INVALID_LOC);
		SsaInst cf = mkInst(SsaOp::CONST_BOOL, SSA_TYPE_BOOL); cf.imm_u64 = 0;
		SsaVal v_false = fn.addInst(entry, cf, SSA_INVALID_LOC);

		SsaInst blk_i = mkInst(SsaOp::BLOCK, SSA_TYPE_VOID);
		blk_i.result_start = fn.addRegionResultTypes(&c0.type, 1);
		blk_i.result_count = 1;
		SsaVal blk_val = fn.addInst(entry, blk_i, SSA_INVALID_LOC);
		SsaBlockId blk_body = fn.createBlock(ssa_arena, entry, blk_val);
		fn.insts[(i32)blk_val].blocks.block0 = blk_body;

		SsaInst if_i = mkInst(SsaOp::IF, SSA_TYPE_VOID); if_i.op0 = v_false;
		SsaVal if_val = fn.addInst(blk_body, if_i, SSA_INVALID_LOC);
		SsaBlockId b_then = fn.createBlock(ssa_arena, blk_body, if_val);
		fn.insts[(i32)if_val].blocks.block0 = b_then;

		SsaInst brk = mkInst(SsaOp::BREAK, SSA_TYPE_VOID); brk.aux_u32 = 0;
		brk.extra_start = fn.addExtraVals(&v_pure, 1);
		brk.extra_count = 1;
		fn.addInst(b_then, brk, SSA_INVALID_LOC);

		SsaInst yb = mkInst(SsaOp::YIELD_BLOCK, SSA_TYPE_VOID);
		yb.extra_start = fn.addExtraVals(&v0, 1);
		yb.extra_count = 1;
		fn.addInst(blk_body, yb, SSA_INVALID_LOC);

		SsaInst rr = mkInst(SsaOp::REGION_RESULT, SSA_TYPE_I32); rr.op0 = blk_val; rr.aux_u32 = 0;
		SsaVal r0 = fn.addInst(entry, rr, SSA_INVALID_LOC);
		SsaInst ret_i = mkInst(SsaOp::RETURN, SSA_TYPE_VOID); ret_i.op0 = r0;
		fn.addInst(entry, ret_i, SSA_INVALID_LOC);

		EXPECT_TRUE(ssaVerifyFunction(mod, fn, &context.host));
		ssaOptimizeFunction(mod, fn, &context.host);

		// Verify no non-NOP instruction references any NOP operand (including extra_vals)
		bool any_dangling_nop = false;
		for (i32 i = 0; i < fn.insts.size(); ++i) {
			const SsaInst& inst = fn.insts[i];
			if (inst.op == SsaOp::NOP) continue;
			ssaForEachOperand(fn, inst, [&](SsaVal opv) {
				if (opv < (SsaVal)fn.insts.size() && fn.insts[(i32)opv].op == SsaOp::NOP) any_dangling_nop = true;
			});
		}
		EXPECT_TRUE(!any_dangling_nop);
	}
	ex_default_arena_destroy(&ssa_arena);
	return true;
}
#endif

static ex_task* g_jit_native_depth_task = nullptr;
static u32 g_jit_native_observed_depth = 0;
static ex_string_view g_jit_native_observed_caller = { nullptr, 0 };

static void nativeInspectDepthC(ex_runtime* runtime, ex_call_frame frame) {
	(void)runtime;
	if (g_jit_native_depth_task) {
		g_jit_native_observed_depth = ex_debug_stack_depth(g_jit_native_depth_task);
		g_jit_native_observed_caller = ex_debug_frame_function_name(g_jit_native_depth_task, 0);
	}
	i32 res = (i32)g_jit_native_observed_depth;
	memcpy(frame.result, &res, sizeof(res));
}

static ex_native_fn jitDepthNativeResolver(ex_runtime* runtime, ex_native_function_desc function, void* userdata) {
	(void)runtime;
	(void)userdata;
	if (equalStrings(function.name, toLs("inspect_stack"))) {
		return &nativeInspectDepthC;
	}
	return nullptr;
}

// 14. Native calls from nested JIT frames must report the real JIT call depth (R14), not stale task->call_depth.
TEST(JitNativeCallSeesCurrentCallDepth) {
	const char* source = R"(
		extern fn inspect_stack() : i32;

		fn c_direct(x : i32) : i32 {
			if x > 100 { return c_direct(x - 1); }
			return inspect_stack();
		}
		fn b_direct(x : i32) : i32 {
			if x > 100 { return b_direct(x - 1); }
			return c_direct(x) + 1;
		}
		fn a_direct(x : i32) : i32 {
			if x > 100 { return a_direct(x - 1); }
			return b_direct(x) + 1;
		}

		fn c_indirect(x : i32) : i32 {
			if x > 100 { return c_indirect(x - 1); }
			const cb : fn() : i32 = inspect_stack;
			return cb();
		}
		fn b_indirect(x : i32) : i32 {
			if x > 100 { return b_indirect(x - 1); }
			return c_indirect(x) + 1;
		}
		fn a_indirect(x : i32) : i32 {
			if x > 100 { return a_indirect(x - 1); }
			return b_indirect(x) + 1;
		}
	)";

	TestContext context;
	context.host.native_resolver = &jitDepthNativeResolver;
	ex_module* module = ex_module_create(&context.host);
	EXPECT_TRUE(module != nullptr);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode_compile_options opts = { true };
	ex_bytecode* bc = ex_bytecode_compile(module, &context.host, &opts);
	EXPECT_TRUE(bc != nullptr);

	ex_runtime* rt = ex_runtime_create(bc, &context.host, nullptr);
	EXPECT_TRUE(rt != nullptr);
	ex_task* task = ex_task_create(rt);
	EXPECT_TRUE(task != nullptr);

	// 14a: Direct EX_OP_CALL_NATIVE from a_direct -> b_direct -> c_direct
	i32 arg = 0;
	g_jit_native_depth_task = task;
	g_jit_native_observed_depth = 0;
	g_jit_native_observed_caller = { nullptr, 0 };
	EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(task, toLs("a_direct"), &arg, sizeof(arg)));
	EXPECT_EQ(3u, g_jit_native_observed_depth);
	EXPECT_TRUE(equalStrings(g_jit_native_observed_caller, toLs("c_direct")));
	EXPECT_EQ(5, ex_task_to_i32(task, -1));
	EXPECT_EQ(0u, task->call_depth);

	// 14b: Indirect EX_OP_CALL_INDIRECT -> ex_jit_call_indirect_fallback -> ex_jit_call_native
	g_jit_native_observed_depth = 0;
	g_jit_native_observed_caller = { nullptr, 0 };
	EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(task, toLs("a_indirect"), &arg, sizeof(arg)));
	EXPECT_EQ(3u, g_jit_native_observed_depth);
	EXPECT_TRUE(equalStrings(g_jit_native_observed_caller, toLs("c_indirect")));
	EXPECT_EQ(5, ex_task_to_i32(task, -1));
	EXPECT_EQ(0u, task->call_depth);

	g_jit_native_depth_task = nullptr;
	ex_task_destroy(task);
	test_runtime_destroy(rt);
	ex_bytecode_destroy(bc);
	ex_module_destroy(module);
	return true;
}

struct FailingJitAllocState {
	ex_allocator orig;
	bool fail;
};

static void* failingJitAllocate(void* user_data, size_t size, size_t alignment) {
	FailingJitAllocState* st = (FailingJitAllocState*)user_data;
	if (st->fail) return nullptr;
	if (st->orig.allocate) return st->orig.allocate(st->orig.user_data, size, alignment);
	return ex_platform_allocate(size, alignment);
}

static void failingJitDeallocate(void* user_data, void* ptr) {
	FailingJitAllocState* st = (FailingJitAllocState*)user_data;
	if (st->orig.deallocate) {
		st->orig.deallocate(st->orig.user_data, ptr);
		return;
	}
	ex_platform_deallocate(ptr);
}

// 15. When ex_jit_on_trap fails to grow task->call_stack, call_depth must not exceed call_stack_capacity.
TEST(JitTrapCallStackAllocFailureCapsDepth) {
	const char* source = R"(
		fn recurse(n : i32, d : i32) : i32 {
			if n <= 0 {
				return 10 / d;
			}
			return 1 + recurse(n - 1, d);
		}
	)";

	TestContext context;
	FailingJitAllocState alloc_state = { context.host.allocator, false };
	context.host.allocator.user_data = &alloc_state;
	context.host.allocator.allocate = &failingJitAllocate;
	context.host.allocator.deallocate = &failingJitDeallocate;

	ex_module* module = ex_module_create(&context.host);
	EXPECT_TRUE(module != nullptr);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode_compile_options opts = { true };
	ex_bytecode* bc = ex_bytecode_compile(module, &context.host, &opts);
	EXPECT_TRUE(bc != nullptr);

	ex_runtime* rt = ex_runtime_create(bc, &context.host, nullptr);
	EXPECT_TRUE(rt != nullptr);
	ex_task* task = ex_task_create(rt);
	EXPECT_TRUE(task != nullptr);
	EXPECT_EQ(64u, task->call_stack_capacity);

	alloc_state.fail = true;
	struct Args { i32 n; i32 d; } args = { 80, 0 };
	const ex_call_result expected_res = rt->jit ? EX_CALL_RESULT_DIVISION_BY_ZERO : EX_CALL_RESULT_OUT_OF_MEMORY;
	EXPECT_EQ(expected_res, ex_call(task, toLs("recurse"), &args, sizeof(args)));
	alloc_state.fail = false;

	EXPECT_TRUE(task->call_depth <= task->call_stack_capacity);
	const u32 depth = ex_debug_stack_depth(task);
	EXPECT_TRUE(depth >= 1u && depth <= 1u + task->call_stack_capacity);
	for (u32 i = 0; i < depth; ++i) {
		EXPECT_TRUE(equalStrings(ex_debug_frame_function_name(task, i), toLs("recurse")));
	}

	ex_task_destroy(task);
	test_runtime_destroy(rt);
	ex_bytecode_destroy(bc);
	ex_module_destroy(module);
	return true;
}

// 12. Ops that used to fall back to the VM (8/16-bit div/mod/shift, slice ==, u64 <-> float casts,
//     small-int bounds checks) are compiled, and the JIT matches the VM bit-for-bit, traps included.
TEST(JitCompilesFormerVmOnlyOpsAndMatchesVm) {
	const char* source = R"(
		fn div_i8(x : i64, y : i64) : i64 { return ((x as i8) / (y as i8)) as i64; }
		fn mod_i8(x : i64, y : i64) : i64 { return ((x as i8) % (y as i8)) as i64; }
		fn div_u8(x : i64, y : i64) : i64 { return ((x as u8) / (y as u8)) as i64; }
		fn mod_u8(x : i64, y : i64) : i64 { return ((x as u8) % (y as u8)) as i64; }
		fn div_i16(x : i64, y : i64) : i64 { return ((x as i16) / (y as i16)) as i64; }
		fn mod_i16(x : i64, y : i64) : i64 { return ((x as i16) % (y as i16)) as i64; }
		fn div_u16(x : i64, y : i64) : i64 { return ((x as u16) / (y as u16)) as i64; }
		fn mod_u16(x : i64, y : i64) : i64 { return ((x as u16) % (y as u16)) as i64; }
		fn shl_u8(x : i64, y : i64) : i64 { return ((x as u8) << (y as u8)) as i64; }
		fn shr_u8(x : i64, y : i64) : i64 { return ((x as u8) >> (y as u8)) as i64; }
		fn shr_i8(x : i64, y : i64) : i64 { return ((x as i8) >> (y as i8)) as i64; }
		fn shl_u16(x : i64, y : i64) : i64 { return ((x as u16) << (y as u16)) as i64; }
		fn shr_u16(x : i64, y : i64) : i64 { return ((x as u16) >> (y as u16)) as i64; }
		fn shr_i16(x : i64, y : i64) : i64 { return ((x as i16) >> (y as i16)) as i64; }
		fn slice_eq_i32(x : i64, y : i64) : i64 {
			var a : [3]i32 = [1, 2, x as i32];
			var b : [3]i32 = [1, 2, y as i32];
			if a[:] == b[:] { return 1; }
			return 0;
		}
		fn slice_eq_f64(x : i64, y : i64) : i64 {
			var a : [2]f64 = [1.5, (x as f64) / 0.0];
			var b : [2]f64 = [1.5, (y as f64) / 0.0];
			if a[:] == b[:] { return 1; }
			return 0;
		}
		fn u64_to_f64(x : i64, y : i64) : f64 { return ((x as u64) + (y as u64)) as f64; }
		fn u64_to_f32(x : i64, y : i64) : f32 { return ((x as u64) + (y as u64)) as f32; }
		fn f64_to_u64(x : i64, y : i64) : u64 { return ((x as f64) * (y as f64)) as u64; }
		fn f32_to_u64(x : i64, y : i64) : u64 { return ((x as f32) * (y as f32)) as u64; }
		fn index_u8(x : i64, y : i64) : i64 {
			var a : [4]i64 = [10, 20, 30, 40];
			const i = (x + y) as u8;
			return a[i];
		}
		fn index_i16(x : i64, y : i64) : i64 {
			var a : [4]i64 = [10, 20, 30, 40];
			const i = (x + y) as i16;
			return a[i];
		}
	)";

	TestContext context;
	context.diagnostics.output_enabled = false;
	ex_module* module = ex_module_create(&context.host);
	EXPECT_TRUE(module != nullptr);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode_compile_options opts = { true };
	ex_bytecode* bc = ex_bytecode_compile(module, &context.host, &opts);
	EXPECT_TRUE(bc != nullptr);

	ex_runtime_options vm_opts = { false };
	ex_runtime* vm_rt = ex_runtime_create(bc, &context.host, &vm_opts);
	ex_runtime* jit_rt = ex_runtime_create(bc, &context.host, nullptr);
	EXPECT_TRUE(vm_rt != nullptr && jit_rt != nullptr);
#if defined(_M_X64) || defined(__x86_64__)
	EXPECT_TRUE(jit_rt->jit != nullptr);
	for (u32 i = 1; i < bc->function_count; ++i) {
		if (bc->functions[i].kind == EX_FUNCTION_SCRIPT) EXPECT_TRUE(jit_rt->jit->entries[i] != nullptr);
	}
#endif

	struct Case { const char* fn; i64 x; i64 y; };
	static const Case cases[] = {
		{"div_i8", -128, -1}, {"div_i8", -100, 7}, {"div_i8", 5, 0},
		{"mod_i8", -128, -1}, {"mod_i8", -100, 7}, {"mod_i8", 5, 0},
		{"div_u8", 250, 7}, {"div_u8", 5, 0}, {"mod_u8", 250, 7}, {"mod_u8", 5, 256},
		{"div_i16", -32768, -1}, {"div_i16", -30000, 7}, {"div_i16", 5, 0},
		{"mod_i16", -32768, -1}, {"mod_i16", -30001, 7}, {"mod_i16", 5, 65536},
		{"div_u16", 65000, 7}, {"div_u16", 5, 0}, {"mod_u16", 65001, 7}, {"mod_u16", 5, 0},
		{"shl_u8", 0x81, 1}, {"shl_u8", 0x81, 7}, {"shl_u8", 0x81, 8}, {"shl_u8", 0x81, 200},
		{"shr_u8", 0x81, 1}, {"shr_u8", 0x81, 8},
		{"shr_i8", -128, 1}, {"shr_i8", -128, 7}, {"shr_i8", -128, 8}, {"shr_i8", -128, 100}, {"shr_i8", 100, 100},
		{"shl_u16", 0x8001, 1}, {"shl_u16", 0x8001, 16}, {"shr_u16", 0x8001, 15}, {"shr_u16", 0x8001, 16},
		{"shr_i16", -32768, 3}, {"shr_i16", -32768, 16}, {"shr_i16", 1000, 16},
		{"slice_eq_i32", 7, 7}, {"slice_eq_i32", 7, 8},
		{"slice_eq_f64", 1, 1}, {"slice_eq_f64", 0, 0}, {"slice_eq_f64", 1, -1},
		{"u64_to_f64", 0, 1}, {"u64_to_f64", INT64_MAX, 1}, {"u64_to_f64", -1, 0}, {"u64_to_f64", -2049, 0},
		{"u64_to_f64", 0x1fffffffffffff, 0}, {"u64_to_f64", 0x20000000000001, 0},
		{"u64_to_f32", -1, 0}, {"u64_to_f32", 0x1000000, 1}, {"u64_to_f32", -0x7ffffffffffffc01, 0}, {"u64_to_f32", 3, 4},
		{"f64_to_u64", 3, 7}, {"f64_to_u64", 0x40000000, 0x40000000}, {"f64_to_u64", 0x40000000, 0x7ffffff0},
		{"f64_to_u64", 0x10000000, 0xfffffff0},
		{"f32_to_u64", 3, 7}, {"f32_to_u64", 0x40000000, 0x40000000}, {"f32_to_u64", 0x80000000, 0xffff0000},
		{"index_u8", 1, 2}, {"index_u8", 2, 2}, {"index_u8", 256, 0},
		{"index_i16", 0, 3}, {"index_i16", -1, 0}, {"index_i16", 2, 2},
	};

	for (const Case& c : cases) {
		ex_task* vm_task = ex_task_create(vm_rt);
		ex_task* jit_task = ex_task_create(jit_rt);
		EXPECT_TRUE(vm_task != nullptr && jit_task != nullptr);
		const i64 args[2] = { c.x, c.y };
		const ex_call_result vm_res = ex_call(vm_task, toLs(c.fn), args, sizeof(args));
		const ex_call_result jit_res = ex_call(jit_task, toLs(c.fn), args, sizeof(args));
		if (vm_res != jit_res) printf("  %s(%lld, %lld): vm=%d jit=%d\n", c.fn, (long long)c.x, (long long)c.y, (int)vm_res, (int)jit_res);
		EXPECT_EQ((int)vm_res, (int)jit_res);
		if (vm_res == EX_CALL_RESULT_OK) {
			u32 vm_size = 0, jit_size = 0;
			const void* vm_val = ex_task_result(vm_task, &vm_size);
			const void* jit_val = ex_task_result(jit_task, &jit_size);
			EXPECT_EQ(vm_size, jit_size);
			const bool same = vm_size == jit_size && memcmp(vm_val, jit_val, vm_size) == 0;
			if (!same) printf("  %s(%lld, %lld): vm and jit results differ\n", c.fn, (long long)c.x, (long long)c.y);
			EXPECT_TRUE(same);
		}
		ex_task_destroy(vm_task);
		ex_task_destroy(jit_task);
	}

	// Spot-check a few values against C so a shared VM/JIT bug cannot hide.
	{
		ex_task* task = ex_task_create(jit_rt);
		const i64 a1[2] = { -128, -1 };
		EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(task, toLs("div_i8"), a1, sizeof(a1)));
		EXPECT_EQ(-128, (int)ex_task_to_i64(task, -1));
		const i64 a2[2] = { -1, 0 };
		EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(task, toLs("u64_to_f32"), a2, sizeof(a2)));
		EXPECT_TRUE(ex_task_to_f32(task, -1) == 18446744073709551616.0f);
		const i64 a3[2] = { 0x40000000, 0x7ffffff0 };
		EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(task, toLs("f64_to_u64"), a3, sizeof(a3)));
		EXPECT_TRUE(ex_task_to_u64(task, -1) == (u64)0x40000000 * (u64)0x7ffffff0);
		const i64 a4[2] = { 5, 0 };
		EXPECT_EQ(EX_CALL_RESULT_MODULO_BY_ZERO, ex_call(task, toLs("mod_u16"), a4, sizeof(a4)));
		ex_task_destroy(task);
	}

	test_runtime_destroy(jit_rt);
	test_runtime_destroy(vm_rt);
	ex_bytecode_destroy(bc);
	ex_module_destroy(module);
	return true;
}
