// Red regression tests for concrete bugs identified in the compiler/SSA/runtime audit.

// 1. ex_bytecode_save / ex_bytecode_load omits ex_function_bc::return_type_index,
//    causing ex_function_result_type on loaded bytecode to return type_info[0].
TEST(AuditBytecodeLoadPreservesReturnTypeIndex) {
	TestContext context;
	ex_module* module = ex_module_create(&context.host);
	EXPECT_TRUE(module != nullptr);
	const char* source = R"(
		fn first() : i32 { return 1; }
		fn second() : f64 { return 2.5; }
	)";
	EXPECT_EQ(EX_RESULT_OK, ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode* original = ex_bytecode_compile(module, &context.host, nullptr);
	EXPECT_TRUE(original != nullptr);

	std::vector<u8> image;
	auto writer = [](void* userdata, const void* data, u64 size) {
		auto* out = static_cast<std::vector<u8>*>(userdata);
		const u8* bytes = static_cast<const u8*>(data);
		out->insert(out->end(), bytes, bytes + size);
	};
	EXPECT_EQ(EX_RESULT_OK, ex_bytecode_save(original, writer, &image));

	ex_bytecode* loaded = ex_bytecode_load(&context.host, image.data(), (u32)image.size());
	EXPECT_TRUE(loaded != nullptr);

	ex_runtime* orig_rt = ex_runtime_create(original, nullptr, nullptr);
	ex_runtime* load_rt = ex_runtime_create(loaded, nullptr, nullptr);
	EXPECT_TRUE(orig_rt != nullptr && load_rt != nullptr);

	u32 second_idx = 0xffffffffu;
	for (u32 i = 0; i < loaded->function_count; ++i) {
		if (equalStrings(loaded->functions[i].name, toLs("second"))) {
			second_idx = i;
			break;
		}
	}
	EXPECT_TRUE(second_idx != 0xffffffffu);

	const ex_type* orig_ret = ex_function_result_type(orig_rt, second_idx);
	const ex_type* load_ret = ex_function_result_type(load_rt, second_idx);
	EXPECT_TRUE(orig_ret != nullptr && load_ret != nullptr);
	EXPECT_EQ((int)EX_TYPE_F64, (int)ex_type_get_kind(orig_ret));
	EXPECT_EQ((int)EX_TYPE_F64, (int)ex_type_get_kind(load_ret));

	test_runtime_destroy(load_rt);
	test_runtime_destroy(orig_rt);
	ex_bytecode_destroy(loaded);
	ex_bytecode_destroy(original);
	ex_module_destroy(module);
	return true;
}

// 2. passMem2Reg forwards a pre-IF load past a single store inside an IF branch
//    because local_cur is only invalidated when store_count[a] != 1.
TEST(AuditSsaMem2RegDoesNotForwardLoadPastSingleStoreInIf) {
	const char* source = R"(
		fn compute(cond : bool) : i32 {
			var x : i32 = undefined;
			const before = x;
			if cond {
				x = 42;
			}
			return x + before;
		}
		fn main() : i32 {
			return compute(true);
		}
	)";
	for (bool optimize : {false, true}) {
		EXPECT_EQ(42, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 4. passFlattenBlocks decrements CONTINUE depth when flattening a BLOCK,
//    corrupting `continue outer` inside a nested loop within a `for` body block.
TEST(AuditSsaFlattenBlocksPreservesOuterContinueDepth) {
	const char* source = R"(
		fn main() : i32 {
			var i : i32 = 0;
			var after_for : i32 = 0;
			var steps : i32 = 0;
			outer: while i < 3 {
				i += 1;
				for j in 0..1 {
					var k : i32 = 0;
					while k < 2 {
						steps += 1;
						if steps > 20 { return -1; }
						k += 1;
						if i == 2 {
							continue outer;
						}
					}
				}
				after_for += 1;
			}
			return after_for;
		}
	)";
	for (bool optimize : {false, true}) {
		EXPECT_EQ(2, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 5. evalComptime evaluates UNTYPED_INT binary ops using unsigned u64 arithmetic,
//    breaking signed comparisons and signed division on negative untyped integers.
TEST(AuditComptimeUntypedIntSignedComparisonAndDivision) {
	const char* source = R"(
		comptime lt_ok = -1 < 0;
		comptime div_val = -10 / 2;
		fn main() : i32 {
			if not lt_ok { return -999; }
			return div_val;
		}
	)";
	EXPECT_EQ(-5, inlineRun(source, EX_CALL_RESULT_OK, false));
	return true;
}

// 6. cloneExpression drops StructFieldDecl::attributes when instantiating a generic
//    struct returned from a comptime type function.
TEST(AuditTemplateClonePreservesStructAndFieldAttributes) {
	TestContext context;
	ex_module* module = ex_module_create(&context.host);
	EXPECT_TRUE(module != nullptr);
	const char* source = R"(
		struct tag { value : i32; }
		fn Box(T : comptime type) : type {
			return struct {
				#[tag { 7 }]
				value : T;
			};
		}
		fn main() : Box(i32) {
			return Box(i32) { 123 };
		}
	)";
	EXPECT_EQ(EX_RESULT_OK, ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	RuntimeGuard runtime(module, &context.host);
	EXPECT_TRUE(runtime);

	u32 main_idx = 0xffffffffu;
	for (u32 i = 0; i < runtime.bytecode->function_count; ++i) {
		if (equalStrings(runtime.bytecode->functions[i].name, toLs("main"))) {
			main_idx = i;
			break;
		}
	}
	EXPECT_TRUE(main_idx != 0xffffffffu);

	const ex_type* box_type = ex_function_result_type(runtime.runtime, main_idx);
	EXPECT_TRUE(box_type != nullptr);
	EXPECT_EQ((int)EX_TYPE_STRUCT, (int)ex_type_get_kind(box_type));
	EXPECT_EQ(1u, ex_type_struct_field_attribute_count(box_type, 0));

	ex_module_destroy(module);
	return true;
}

// 7. Calling ex_module_compile on multiple roots with the same module duplicates
//    StructExpression::operators, making operator overloads ambiguous on the second root.
TEST(AuditModuleCompileMultipleRootsDoesNotDuplicateOperators) {
	TestContext context;
	context.diagnostics.output_enabled = false;
	ex_module* module = ex_module_create(&context.host);
	EXPECT_TRUE(module != nullptr);

	const EvoxImportFile import_files[] = {
		{
			toLs("vec.evox"),
			toLs(R"(
				struct Vec2 { x : i32; y : i32; }
				operator +(a : Vec2, b : Vec2) : Vec2 {
					return Vec2 { a.x + b.x, a.y + b.y };
				}
			)")
		},
	};
	EvoxImportFiles imports = { import_files, lengthOf(import_files) };

	const char* root_a = R"(
		import "vec.evox";
		fn root_a() : i32 {
			const v = Vec2 { 1, 2 } + Vec2 { 3, 4 };
			return v.x + v.y;
		}
	)";
	const char* root_b = R"(
		import "vec.evox";
		fn root_b() : i32 {
			const v = Vec2 { 5, 6 } + Vec2 { 7, 8 };
			return v.x + v.y;
		}
	)";

	EXPECT_EQ(EX_RESULT_OK, ex_module_compile(module, toLs(root_a), toLs("root_a.evox"), &resolveEvoxImportC, &imports));
	EXPECT_EQ(EX_RESULT_OK, ex_module_compile(module, toLs(root_b), toLs("root_b.evox"), &resolveEvoxImportC, &imports));

	ex_module_destroy(module);
	return true;
}

// 8. Debugger step-over patches EX_OP_BREAK into every function of the shared ex_bytecode,
//    breaking a sibling ex_task running concurrently / re-entrantly via a host native callback.
TEST(AuditDebuggerStepDoesNotBreakSiblingTask) {
	TestContext context;
	ex_module* module = ex_module_create(&context.host);
	EXPECT_TRUE(module != nullptr);
	const char* source = R"(
		extern fn run_sibling() : i32;
		fn helper() : i32 {
			const a : i32 = 20;
			const b : i32 = 22;
			return a + b;
		}
		fn main() : i32 {
			const x : i32 = run_sibling();
			return x;
		}
	)";
	const ex_string_view unit_path = makeStringView(__func__);
	EXPECT_EQ(EX_RESULT_OK, ex_module_compile(module, toLs(source), unit_path, nullptr, nullptr));

	ex_bytecode* bc = ex_bytecode_compile(module, &context.host, nullptr);
	EXPECT_TRUE(bc != nullptr);
	ex_runtime* rt = ex_runtime_create(bc, nullptr, nullptr);
	EXPECT_TRUE(rt != nullptr);
	ex_task* task_a = ex_task_create(rt);
	ex_task* task_b = ex_task_create(rt);
	EXPECT_TRUE(task_a != nullptr && task_b != nullptr);

	struct SiblingState {
		ex_task* task_b = nullptr;
		ex_call_result call_res = EX_CALL_RESULT_RUNTIME_ERROR;
		i32 helper_val = 0;
	};
	static SiblingState g_sibling_state;
	g_sibling_state = { task_b, EX_CALL_RESULT_RUNTIME_ERROR, 0 };

	EXPECT_EQ(EX_RESULT_OK, ex_runtime_set_native_resolver(rt, [](ex_runtime*, ex_native_function_desc, void*) -> ex_native_fn {
		return [](ex_runtime*, ex_call_frame frame) {
			g_sibling_state.call_res = ex_call(g_sibling_state.task_b, toLs("helper"), nullptr, 0);
			if (g_sibling_state.call_res == EX_CALL_RESULT_OK) {
				g_sibling_state.helper_val = ex_task_to_i32(g_sibling_state.task_b, -1);
			}
			EX_RESULT(frame, g_sibling_state.helper_val);
		};
	}, nullptr));

	// Set a breakpoint on `const x : i32 = run_sibling();` (line 9 of raw string).
	EXPECT_EQ(EX_RESULT_OK, ex_debug_set_breakpoint(bc, unit_path, 9, nullptr));

	EXPECT_EQ(EX_CALL_RESULT_SUSPENDED, ex_call(task_a, toLs("main"), nullptr, 0));
	// Stepping over `run_sibling()` arms step traps across the whole bytecode,
	// so `task_b` executing `helper()` inside the native callback hits EX_OP_BREAK.
	ex_call_result step_res = ex_debug_resume(task_a, EX_DEBUG_STEP_OVER);
	EXPECT_TRUE(step_res == EX_CALL_RESULT_SUSPENDED || step_res == EX_CALL_RESULT_OK);
	EXPECT_EQ((int)EX_CALL_RESULT_OK, (int)g_sibling_state.call_res);
	EXPECT_EQ(42, g_sibling_state.helper_val);

	ex_task_destroy(task_b);
	ex_task_destroy(task_a);
	test_runtime_destroy(rt);
	ex_bytecode_destroy(bc);
	ex_module_destroy(module);
	return true;
}

#ifndef EX_SELF_HOSTED
// 9. Structured SSA mem2reg promotes mutable scalars across IF and LOOP into
//    LOOP PARAMs and REGION_RESULTs, using standalone SsaModule (no ex_bytecode).
TEST(StructuredSsaMem2RegPromotesLoopAndIfScalars) {
	TestContext context;
	ex_module* module = ex_module_create(&context.host);
	EXPECT_TRUE(module != nullptr);
	const char* source = R"(
		fn main() : i32 {
			var sum : i32 = 0;
			var i : i32 = 0;
			while i < 10 {
				if (i % 2) == 0 {
					sum += i;
				} else {
					sum += 1;
				}
				i += 1;
			}
			return sum;
		}
	)";
	EXPECT_EQ(EX_RESULT_OK, ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_arena ssa_arena = {};
	ex_default_arena_create(&ssa_arena);
	SsaModule* ssa_mod = ssaLowerAstModule(module, &context.host, ssa_arena);
	EXPECT_TRUE(ssa_mod != nullptr);
	EXPECT_TRUE(ssaVerifyModule(*ssa_mod, &context.host));

	ssaOptimizeModule(*ssa_mod, &context.host);
	EXPECT_TRUE(ssaVerifyModule(*ssa_mod, &context.host));

	const SsaFunction* main_fn = nullptr;
	for (i32 i = 0; i < ssa_mod->functions.size(); ++i) {
		if (ssa_mod->functions[i] && equalStrings(ssa_mod->functions[i]->name, toLs("main"))) {
			main_fn = ssa_mod->functions[i];
			break;
		}
	}
	EXPECT_TRUE(main_fn != nullptr);

	u32 live_scalar_allocas = 0;
	u32 loop_with_params_and_results = 0;
	for (i32 i = 0; i < main_fn->insts.size(); ++i) {
		const SsaInst& inst = main_fn->insts[i];
		if (inst.op == SsaOp::ALLOCA && ssaTypeIsScalar(ssa_mod->getType(inst.aux_u32).kind)) {
			++live_scalar_allocas;
		}
		if (inst.op == SsaOp::LOOP && inst.extra_count >= 2 && inst.result_count >= 1) {
			++loop_with_params_and_results;
		}
	}
	EXPECT_EQ(0u, live_scalar_allocas);
	EXPECT_TRUE(loop_with_params_and_results >= 1u);

	ex_bytecode* bc = ssaEmitBytecode(*ssa_mod, &context.host, ssa_arena, true);
	EXPECT_TRUE(bc != nullptr);
	ex_runtime* rt = ex_runtime_create(bc, nullptr, nullptr);
	ex_task* task = ex_task_create(rt);
	EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(task, toLs("main"), nullptr, 0));
	// evens: 0+2+4+6+8 = 20; odds: 5 * 1 = 5; total = 25
	EXPECT_EQ(25, ex_task_to_i32(task, -1));

	ex_task_destroy(task);
	test_runtime_destroy(rt);
	ex_bytecode_destroy(bc);
	ex_default_arena_destroy(&ssa_arena);
	ex_module_destroy(module);
	return true;
}
#endif

#ifndef EX_SELF_HOSTED
// 10. BCE eliminates BOUNDS_CHECK on promoted LOOP PARAM induction variables.
TEST(StructuredSsaBceEliminatesPromotedLoopBoundsCheck) {
	TestContext context;
	ex_module* module = ex_module_create(&context.host);
	EXPECT_TRUE(module != nullptr);
	const char* source = R"(
		fn main() : i32 {
			var arr : [8]i32 = [1, 2, 3, 4, 5, 6, 7, 8];
			var sum : i32 = 0;
			for i in 0..8 {
				sum += arr[i];
			}
			return sum;
		}
	)";
	EXPECT_EQ(EX_RESULT_OK, ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_arena ssa_arena = {};
	ex_default_arena_create(&ssa_arena);
	SsaModule* ssa_mod = ssaLowerAstModule(module, &context.host, ssa_arena);
	EXPECT_TRUE(ssa_mod != nullptr);
	ssaOptimizeModule(*ssa_mod, &context.host);
	EXPECT_TRUE(ssaVerifyModule(*ssa_mod, &context.host));

	const SsaFunction* main_fn = nullptr;
	for (i32 i = 0; i < ssa_mod->functions.size(); ++i) {
		if (ssa_mod->functions[i] && equalStrings(ssa_mod->functions[i]->name, toLs("main"))) {
			main_fn = ssa_mod->functions[i];
			break;
		}
	}
	EXPECT_TRUE(main_fn != nullptr);

	u32 live_bounds_checks = 0;
	for (i32 i = 0; i < main_fn->insts.size(); ++i) {
		if (main_fn->insts[i].op == SsaOp::BOUNDS_CHECK) ++live_bounds_checks;
	}
	EXPECT_EQ(0u, live_bounds_checks);

	ex_bytecode* bc = ssaEmitBytecode(*ssa_mod, &context.host, ssa_arena, true);
	EXPECT_TRUE(bc != nullptr);
	ex_runtime* rt = ex_runtime_create(bc, nullptr, nullptr);
	ex_task* task = ex_task_create(rt);
	EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(task, toLs("main"), nullptr, 0));
	EXPECT_EQ(36, ex_task_to_i32(task, -1));

	ex_task_destroy(task);
	test_runtime_destroy(rt);
	ex_bytecode_destroy(bc);
	ex_default_arena_destroy(&ssa_arena);
	ex_module_destroy(module);
	return true;
}
#endif

#ifndef EX_SELF_HOSTED
// 11. Hardened ssa_verify rejects invalid CALL_DIRECT arity, BREAK arity, and REGION_RESULT type.
TEST(StructuredSsaVerifyRejectsMalformedIr) {
	ex_arena arena = {};
	ex_default_arena_create(&arena);
	SsaModule mod(arena);

	SsaFunction* callee = (SsaFunction*)arena.allocate(arena.user_data, sizeof(SsaFunction), alignof(SsaFunction));
	new (NewPlaceholder(), callee) SsaFunction(arena);
	callee->func_index = 0;
	callee->return_type = SSA_TYPE_I32;
	callee->param_types.push(SSA_TYPE_I32);
	mod.functions.push(callee);

	// Case A: CALL_DIRECT with wrong arg count
	{
		SsaFunction fn(arena);
		fn.has_body = true;
		fn.return_type = SSA_TYPE_I32;
		fn.entry_block = fn.createBlock(arena, SSA_INVALID_BLOCK, SSA_INVALID_VAL);
		SsaInst call = {};
		call.op = SsaOp::CALL_DIRECT;
		call.type = SSA_TYPE_I32;
		call.aux_u32 = 0;
		call.extra_count = 0; // callee expects 1 arg
		SsaVal rv = fn.addInst(fn.entry_block, call, SSA_INVALID_LOC);
		SsaInst ret = {};
		ret.op = SsaOp::RETURN;
		ret.op0 = rv;
		fn.addInst(fn.entry_block, ret, SSA_INVALID_LOC);
		EXPECT_TRUE(!ssaVerifyFunction(mod, fn, nullptr));
	}

	// Case B: BREAK with wrong result arity for target BLOCK
	{
		SsaFunction fn(arena);
		fn.has_body = true;
		fn.return_type = SSA_TYPE_VOID;
		fn.entry_block = fn.createBlock(arena, SSA_INVALID_BLOCK, SSA_INVALID_VAL);
		SsaVal blk_id = (SsaVal)fn.insts.size();
		SsaBlockId body = fn.createBlock(arena, fn.entry_block, blk_id);
		SsaTypeId rtype = SSA_TYPE_I32;
		SsaInst blk = {};
		blk.op = SsaOp::BLOCK;
		blk.blocks.block0 = body;
		blk.result_count = 1;
		blk.result_start = fn.addRegionResultTypes(&rtype, 1);
		fn.addInst(fn.entry_block, blk, SSA_INVALID_LOC);
		SsaInst br = {};
		br.op = SsaOp::BREAK;
		br.aux_u32 = 0;
		br.extra_count = 0; // block expects 1 result
		fn.addInst(body, br, SSA_INVALID_LOC);
		SsaInst ret = {};
		ret.op = SsaOp::RETURN;
		fn.addInst(fn.entry_block, ret, SSA_INVALID_LOC);
		EXPECT_TRUE(!ssaVerifyFunction(mod, fn, nullptr));
	}

	// Case C: REGION_RESULT type mismatch
	{
		SsaFunction fn(arena);
		fn.has_body = true;
		fn.return_type = SSA_TYPE_VOID;
		fn.entry_block = fn.createBlock(arena, SSA_INVALID_BLOCK, SSA_INVALID_VAL);
		SsaVal blk_id = (SsaVal)fn.insts.size();
		SsaBlockId body = fn.createBlock(arena, fn.entry_block, blk_id);
		SsaTypeId rtype = SSA_TYPE_I32;
		SsaInst blk = {};
		blk.op = SsaOp::BLOCK;
		blk.blocks.block0 = body;
		blk.result_count = 1;
		blk.result_start = fn.addRegionResultTypes(&rtype, 1);
		fn.addInst(fn.entry_block, blk, SSA_INVALID_LOC);
		SsaInst c = {};
		c.op = SsaOp::CONST_INT;
		c.type = SSA_TYPE_I32;
		c.imm_u64 = 1;
		SsaVal cv = fn.addInst(body, c, SSA_INVALID_LOC);
		SsaInst yb = {};
		yb.op = SsaOp::YIELD_BLOCK;
		yb.extra_count = 1;
		yb.extra_start = fn.addExtraVals(&cv, 1);
		fn.addInst(body, yb, SSA_INVALID_LOC);
		SsaInst rr = {};
		rr.op = SsaOp::REGION_RESULT;
		rr.op0 = blk_id;
		rr.aux_u32 = 0;
		rr.type = SSA_TYPE_F64; // mismatch with SSA_TYPE_I32
		fn.addInst(fn.entry_block, rr, SSA_INVALID_LOC);
		SsaInst ret = {};
		ret.op = SsaOp::RETURN;
		fn.addInst(fn.entry_block, ret, SSA_INVALID_LOC);
		EXPECT_TRUE(!ssaVerifyFunction(mod, fn, nullptr));
	}

	ex_default_arena_destroy(&arena);
	return true;
}
#endif

// 12. Aligned direct-call ABI (fast_entry_offset) works identically across direct calls,
//     indirect calls, host ex_call (packed args), and save/load round-trips.
TEST(AlignedDirectCallAbiHasFastEntryAndWorksAcrossAllCallPaths) {
	TestContext context;
	ex_module* module = ex_module_create(&context.host);
	EXPECT_TRUE(module != nullptr);
	const char* source = R"(
		fn mix(a : bool, b : i32, c : i16, d : i32) : i32 {
			return (a ? b : -b) + (c as i32) + d;
		}
		fn call_direct() : i32 {
			return mix(true, 100, 20, 3);
		}
		fn call_indirect() : i32 {
			var f : fn(bool, i32, i16, i32) : i32 = mix;
			return f(false, 100, 20, 3);
		}
	)";
	EXPECT_EQ(EX_RESULT_OK, ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode_compile_options opts = { true };
	ex_bytecode* original = ex_bytecode_compile(module, &context.host, &opts);
	EXPECT_TRUE(original != nullptr);

	u32 mix_idx = 0xffffffffu;
	for (u32 i = 0; i < original->function_count; ++i) {
		if (equalStrings(original->functions[i].name, toLs("mix"))) {
			mix_idx = i;
			break;
		}
	}
	EXPECT_TRUE(mix_idx != 0xffffffffu);
	EXPECT_TRUE(original->functions[mix_idx].fast_entry_offset > 0u);

	std::vector<u8> image;
	auto writer = [](void* userdata, const void* data, u64 size) {
		auto* out = static_cast<std::vector<u8>*>(userdata);
		const u8* bytes = static_cast<const u8*>(data);
		out->insert(out->end(), bytes, bytes + size);
	};
	EXPECT_EQ(EX_RESULT_OK, ex_bytecode_save(original, writer, &image));

	ex_bytecode* loaded = ex_bytecode_load(&context.host, image.data(), (u32)image.size());
	EXPECT_TRUE(loaded != nullptr);
	EXPECT_EQ(original->functions[mix_idx].fast_entry_offset, loaded->functions[mix_idx].fast_entry_offset);

	ex_runtime* rt = ex_runtime_create(loaded, nullptr, nullptr);
	ex_task* task = ex_task_create(rt);
	EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(task, toLs("call_direct"), nullptr, 0));
	EXPECT_EQ(123, ex_task_to_i32(task, -1));

	EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(task, toLs("call_indirect"), nullptr, 0));
	EXPECT_EQ(-77, ex_task_to_i32(task, -1));

	// Host ex_call with packed (bool, i32, i16, i32)
	u8 packed[1 + 4 + 2 + 4];
	u8 a = 1; i32 b = 50; i16 c = 7; i32 d = 5;
	memcpy(packed + 0, &a, 1);
	memcpy(packed + 1, &b, 4);
	memcpy(packed + 5, &c, 2);
	memcpy(packed + 7, &d, 4);
	EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(task, toLs("mix"), packed, (u32)sizeof(packed)));
	EXPECT_EQ(62, ex_task_to_i32(task, -1));

	ex_task_destroy(task);
	test_runtime_destroy(rt);
	ex_bytecode_destroy(loaded);
	ex_bytecode_destroy(original);
	ex_module_destroy(module);
	return true;
}

// 13. Cycle-aware parallel copy handles cyclic loop-carried variable swaps cleanly.
TEST(CycleAwareParallelCopyHandlesLoopSwapCorrectly) {
	const char* source = R"(
		fn main() : i32 {
			var a : i32 = 1;
			var b : i32 = 2;
			var c : i32 = 3;
			var i : i32 = 0;
			while i < 7 {
				const t = a;
				a = b;
				b = c;
				c = t;
				i += 1;
			}
			// 7 rotations of (1, 2, 3) -> 7 % 3 == 1 rotation -> (2, 3, 1)
			return a * 100 + b * 10 + c;
		}
	)";
	for (bool optimize : {false, true}) {
		EXPECT_EQ(231, inlineRun(source, EX_CALL_RESULT_OK, optimize));
	}
	return true;
}

// 14. Single-source EX_OP_LIST metadata walks emitted bytecode instructions accurately.
TEST(OpcodeMetadataTableMatchesBytecodeStream) {
	TestContext context;
	ex_module* module = ex_module_create(&context.host);
	EXPECT_TRUE(module != nullptr);
	const char* source = R"(
		fn sum_arr() : i32 {
			var arr : [4]i32 = [10, 20, 30, 40];
			var s : i32 = 0;
			for i in 0..4 {
				s += arr[i];
			}
			return s;
		}
	)";
	EXPECT_EQ(EX_RESULT_OK, ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode_compile_options opts = { true };
	ex_bytecode* bc = ex_bytecode_compile(module, &context.host, &opts);
	EXPECT_TRUE(bc != nullptr);

	for (u32 fi = 0; fi < bc->function_count; ++fi) {
		const ex_function_bc& fn = bc->functions[fi];
		u32 pc = 0;
		while (pc < fn.code_size) {
			EXPECT_TRUE(pc + 4u <= fn.code_size);
			u32 insn = 0;
			memcpy(&insn, fn.code + pc, 4u);
			ex_op op = EX_DEC_OP(insn);
			EXPECT_TRUE(op > EX_OP_INVALID && op < EX_OP_COUNT);
			EXPECT_TRUE(strcmp(ex_op_name(op), "UNKNOWN") != 0);
			u32 insn_bytes = (1u + ex_op_extra_words(op)) * 4u;
			EXPECT_TRUE(pc + insn_bytes <= fn.code_size);
			pc += insn_bytes;
		}
		EXPECT_EQ(fn.code_size, pc);
	}

	ex_bytecode_destroy(bc);
	ex_module_destroy(module);
	return true;
}

// 15. Setting breakpoints keeps ex_bytecode strictly immutable and allows ex_bytecode_save.
TEST(ImmutableBytecodeBreakpointsDoNotMutateCodeAndAllowSave) {
	TestContext context;
	ex_module* module = ex_module_create(&context.host);
	EXPECT_TRUE(module != nullptr);
	const char* source = R"(
		fn main() : i32 {
			const a : i32 = 20;
			const b : i32 = 22;
			return a + b;
		}
	)";
	const ex_string_view unit_path = makeStringView(__func__);
	EXPECT_EQ(EX_RESULT_OK, ex_module_compile(module, toLs(source), unit_path, nullptr, nullptr));

	ex_bytecode* bc = ex_bytecode_compile(module, &context.host, nullptr);
	EXPECT_TRUE(bc != nullptr);

	u32 main_idx = 0xffffffffu;
	for (u32 i = 0; i < bc->function_count; ++i) {
		if (equalStrings(bc->functions[i].name, toLs("main"))) { main_idx = i; break; }
	}
	EXPECT_TRUE(main_idx != 0xffffffffu);

	const ex_function_bc& fn = bc->functions[main_idx];
	std::vector<u8> snapshot(fn.code, fn.code + fn.code_size);

	EXPECT_EQ(EX_RESULT_OK, ex_debug_set_breakpoint(bc, unit_path, 4, nullptr));
	// Bytecode bytes must be completely unchanged.
	EXPECT_EQ(0, memcmp(snapshot.data(), fn.code, fn.code_size));

	// ex_bytecode_save must succeed while breakpoints are set.
	std::vector<u8> image;
	auto writer = [](void* userdata, const void* data, u64 size) {
		auto* out = static_cast<std::vector<u8>*>(userdata);
		const u8* bytes = static_cast<const u8*>(data);
		out->insert(out->end(), bytes, bytes + size);
	};
	EXPECT_EQ(EX_RESULT_OK, ex_bytecode_save(bc, writer, &image));

	// Breakpoint still triggers properly on original bytecode.
	ex_runtime* rt = ex_runtime_create(bc, nullptr, nullptr);
	ex_task* task = ex_task_create(rt);
	EXPECT_EQ(EX_CALL_RESULT_SUSPENDED, ex_call(task, toLs("main"), nullptr, 0));
	ex_debug_event ev = {};
	EXPECT_EQ(EX_RESULT_OK, ex_debug_pause_event(task, &ev));
	EXPECT_EQ((int)EX_DEBUG_PAUSE_BREAKPOINT, (int)ev.reason);
	EXPECT_EQ(EX_CALL_RESULT_OK, ex_debug_resume(task, EX_DEBUG_CONTINUE));
	EXPECT_EQ(42, ex_task_to_i32(task, -1));

	// Loaded image runs cleanly without breakpoints.
	ex_bytecode* loaded = ex_bytecode_load(&context.host, image.data(), (u32)image.size());
	EXPECT_TRUE(loaded != nullptr);
	ex_runtime* lrt = ex_runtime_create(loaded, nullptr, nullptr);
	ex_task* ltask = ex_task_create(lrt);
	EXPECT_EQ(EX_CALL_RESULT_OK, ex_call(ltask, toLs("main"), nullptr, 0));
	EXPECT_EQ(42, ex_task_to_i32(ltask, -1));

	ex_task_destroy(ltask);
	test_runtime_destroy(lrt);
	ex_bytecode_destroy(loaded);
	ex_task_destroy(task);
	test_runtime_destroy(rt);
	ex_bytecode_destroy(bc);
	ex_module_destroy(module);
	return true;
}

// 16. ex_task struct footprint stays compact (< 1 KB instead of ~360 KB).
TEST(ExTaskFootprintIsCompact) {
	EXPECT_TRUE(sizeof(ex_task) < 1024u);
	return true;
}

// 17. Repeated ex_result_string calls reuse the runtime string ring instead of leaking runtime->arena.
TEST(NativeResultStringRingReusesMemoryInLoop) {
	TestContext context;
	ex_module* module = ex_module_create(&context.host);
	EXPECT_TRUE(module != nullptr);
	const char* source = R"(
		extern fn get_label() : []const u8;
		fn main() : i32 {
			var total : i32 = 0;
			var i : i32 = 0;
			while i < 5000 {
				const s = get_label();
				total += s.length as i32;
				i += 1;
			}
			return total;
		}
	)";
	EXPECT_EQ(EX_RESULT_OK, ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	RuntimeGuard runtime(module, &context.host);
	EXPECT_TRUE(runtime);
	EXPECT_EQ(EX_RESULT_OK, ex_runtime_set_native_resolver(runtime.runtime, [](ex_runtime*, ex_native_function_desc, void*) -> ex_native_fn {
		return [](ex_runtime* rt, ex_call_frame frame) {
			static const char msg[] = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
			ex_result_string(rt, &frame, makeStringView(msg));
		};
	}, nullptr));

	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(5000 * 64, ex_task_to_i32(runtime.get(), -1));
	EXPECT_TRUE(runtime.runtime->string_ring != nullptr);
	EXPECT_EQ(65536u, runtime.runtime->string_ring_size);

	ex_module_destroy(module);
	return true;
}

// 18. Reflecting ::types on a union with > 4 members works (does not misuse non-contiguous ExpArray::data()).
TEST(UnionWithMoreThanFourMembersTypesReflection) {
	const char* source = R"(
		comptime U = union { i8, i16, i32, i64, f32, f64 };
		fn main() : i32 {
			var count : i32 = 0;
			unroll for t in U::types {
				count += sizeof(t) as i32;
			}
			return count;
		}
	)";
	// 1 + 2 + 4 + 8 + 4 + 8 = 27
	EXPECT_EQ(27, inlineRun(source, EX_CALL_RESULT_OK, false));
	return true;
}
