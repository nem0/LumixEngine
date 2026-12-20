// Compiles `source` and returns the frame size of `main`, or 0 if it is absent.
static u32 mainFrameSize(const char* source, const char* test_name) {
	TestContext context;
	ex_module* module = ex_module_create(&context.host);
	if (!module) return 0;
	if (!ex_module_compile(module, toLs(source), makeStringView(test_name), nullptr, nullptr)) return 0;
	ex_bytecode* bytecode = ex_bytecode_compile(module, &context.host, nullptr);
	if (!bytecode) return 0;
	u32 frame_size = 0;
	for (u32 i = 0; i < bytecode->function_count; ++i) {
		if (equalStrings(bytecode->functions[i].name, "main")) {
			frame_size = bytecode->functions[i].frame_size;
			break;
		}
	}
	ex_bytecode_destroy(bytecode);
	return frame_size;
}

TEST(SliceExpressionsDoNotGrowFrame) {
	// Each `arr[:]` stashes its source in a temporary whose allocation is not
	// reused. Frame size should not
	// scale with how many slice expressions a function contains.
	const char* one = R"(
		fn take(s : []i32) : i32 { return s[0]; }

		fn main() : i32 {
			var values : [3]i32 = undefined;
			var total : i32 = 0;
			total += take(values[:]);
			return total;
		}
	)";
	const char* many = R"(
		fn take(s : []i32) : i32 { return s[0]; }

		fn main() : i32 {
			var values : [3]i32 = undefined;
			var total : i32 = 0;
			total += take(values[:]);
			total += take(values[:]);
			total += take(values[:]);
			total += take(values[:]);
			total += take(values[:]);
			total += take(values[:]);
			return total;
		}
	)";

	const u32 one_frame = mainFrameSize(one, __func__);
	const u32 many_frame = mainFrameSize(many, __func__);
	EXPECT_TRUE(one_frame != 0);
	EXPECT_TRUE(many_frame != 0);
	// The six-slice version does the same work in the same scope, so it needs no
	// more frame than the one-slice version.
	EXPECT_EQ(one_frame, many_frame);
	return true;
}

TEST(RegisterAllocatorReusesSequentialValues) {
	const char* one = R"(
		fn main() : i32 {
			var total : i32 = 0;
			total += 1 + 2;
			return total;
		}
	)";
	const char* many = R"(
		fn main() : i32 {
			var total : i32 = 0;
			total += 1 + 2;
			total += 3 + 4;
			total += 5 + 6;
			total += 7 + 8;
			return total;
		}
	)";
	const u32 one_frame = mainFrameSize(one, __func__);
	const u32 many_frame = mainFrameSize(many, __func__);
	EXPECT_TRUE(one_frame != 0);
	EXPECT_EQ(one_frame, many_frame);
	return true;
}

TEST(RegisterAllocatorPreservesValuesAcrossCalls) {
	const char* source = R"(
		fn add_one(value : i32) : i32 { return value + 1; }
		fn main() : i32 {
			var lhs = 20 + 1;
			return lhs + add_one(20);
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(test_call(runtime, toLs("main")), EX_CALL_RESULT_OK);
	EXPECT_EQ(42, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceBoundsCanContainSliceExpressions) {
	const char* source = R"(
		fn main() : i32 {
			var values = [10, 20, 30, 40];
			var indices = [0, 1];
			var tail = values[indices[:].length:];
			return tail[0];
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(30, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceTypeSyntax) {
	const char* source = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			var slice : []i32 = values[:];
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(BytecodeSliceStructFieldElementStore) {
	const char* source = R"(
		struct Point { x : i32; }
		struct Points { values : []Point; }

		fn main() : i32 {
			var storage : [1]Point = [Point { 1 }];
			var points : Points = Points { storage[:] };
			points.values[0].x = 42;
			return storage[0].x;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(42, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceCreationFromArray) {
	const char* source = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			const first : []i32 = values[1:3];
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(SliceCreationFromArrayShorthandForms) {
	const char* source = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			const tail = values[1:];
			const head = values[:3];
			const whole = values[:];
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(SliceCreationFromSliceShorthandForms) {
	const char* source = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			const whole = values[:];
			const tail = whole[1:];
			const head = whole[:3];
			const full = whole[:];
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(SliceImplicitConversion) {
	const char* source = R"(
		fn consume(values : []i32) : void {}

		fn main() : void {
			var values : [4]i32 = undefined;
			consume(values);
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(ConstSliceTypeSyntaxAndConversion) {
	const char* source = R"(
		fn inspect(values : []const i32) : i32 {
			return values[0] + values.length as i32;
		}

		fn main() : i32 {
			var values : [2]i32 = [4, 5];
			var writable : []i32 = values[:];
			var readable : []const i32 = writable;
			return inspect(readable) + inspect(values);
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(12, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(ConstSliceRejectsElementWrite) {
	const char* source = R"(
		fn main() : void {
			var values : [2]i32 = [1, 2];
			var readable : []const i32 = values[:];
			readable[0] = 3;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(ConstSliceRejectsMutableConversion) {
	const char* source = R"(
		fn mutate(values : []i32) : void {}

		fn main() : void {
			var values : [2]i32 = [1, 2];
			var readable : []const i32 = values[:];
			mutate(readable);
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(ConstArrayCanCreateReadOnlySlice) {
	const char* source = R"(
		fn inspect(values : []const i32) : i32 {
			return values[1];
		}

		fn main() : i32 {
			const values : [2]i32 = [7, 9];
			return inspect(values[:]);
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(9, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(ConstSliceReslicePreservesReadOnlyType) {
	const char* source = R"(
		fn main() : void {
			var values : [3]i32 = [2, 4, 6];
			var readable : []const i32 = values[:];
			var subview = readable[1:];
			subview[0] = 8;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(ConstSliceCanBeReturned) {
	const char* source = R"(
		fn view(values : []const i32) : []const i32 {
			return values;
		}

		fn main() : i32 {
			var values : [2]i32 = [8, 9];
			const readable : []const i32 = view(values[:]);
			return readable[1];
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(9, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(ConstArrayRejectsMutableSliceConversion) {
	const char* source = R"(
		fn mutate(values : []i32) : void {}

		fn main() : void {
			const values : [2]i32 = [1, 2];
			mutate(values);
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(ConstArrayRejectsMutableSliceInitializer) {
	const char* source = R"(
		fn main() : void {
			const values : [2]i32 = [1, 2];
			var view : []i32 = values;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(ConstArrayRejectsMutableSliceAssignment) {
	const char* source = R"(
		fn main() : void {
			var storage : [2]i32 = [0, 0];
			var view : []i32 = storage;
			const values : [2]i32 = [1, 2];
			view = values;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(ConstArrayRejectsMutableSliceReturn) {
	const char* source = R"(
		fn view() : []i32 {
			const values : [2]i32 = [1, 2];
			return values;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(ConstArrayFieldRejectsMutableSliceConversion) {
	const char* source = R"(
		struct Values {
			items : [2]i32;
		}

		fn main() : void {
			const values = Values { [1, 2] };
			var view : []i32 = values.items;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(NestedConstSliceTypechecks) {
	const char* source = R"(
		fn inspect(values : [][]const i32) : i32 {
			return values[0][1];
		}

		fn main() : i32 {
			var values : [1][2]i32 = [[3, 7]];
			var rows : [1][]const i32 = [values[0][:]];
			return inspect(rows[:]);
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(ScalarSliceViewTypeInferenceAndLength) {
	const char* source = R"(
		fn main() : i32 {
			var value : i32 = 7;
			var view = value[:];
			view[0] = 11;
			return value + view.length as i32;
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(12, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(ConstScalarCanCreateReadOnlySlice) {
	const char* source = R"(
		fn inspect(value : []const i32) : i32 {
			return value[0];
		}

		fn main() : i32 {
			const value : i32 = 7;
			var view = value[:];
			return inspect(view);
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(7, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(ComptimeScalarCannotCreateReadOnlySlice) {
	const char* source = R"(
		fn inspect(value : []const i32) : i32 {
			return value[0];
		}

		fn main() : i32 {
			comptime value : i32 = 7;
			var view = value[:];
			return inspect(view);
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(ComptimeScalarCannotCreateMutableSlice) {
	const char* source = R"(
		fn main() : void {
			comptime value : i32 = 7;
			var view : []i32 = value[:];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(ScalarSliceViewSupportsPrimitiveTypes) {
	const char* source = R"(
		fn main() : i32 {
			var signed : i8 = -3;
			var unsigned : u64 = 7;
			var real : f32 = 2.5;
			var signed_view = signed[:];
			var unsigned_view = unsigned[:];
			var real_view = real[:];
			signed_view[0] = 4;
			unsigned_view[0] = 9;
			real_view[0] = 3.5;
			return signed as i32 + unsigned as i32 + real as i32
				+ signed_view.length as i32 + unsigned_view.length as i32 + real_view.length as i32;
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(19, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(ScalarSliceViewWorksForPointerParameters) {
	const char* source = R"(
		fn update(value : *i32) : void {
			var view : []i32 = value.*[:];
			view[0] += 5;
		}

		fn main() : i32 {
			var value : i32 = 10;
			update(&value);
			return value;
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(15, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(ScalarSliceViewWorksForFieldsAndArrayElements) {
	const char* source = R"(
		struct Pair {
			first : i32;
			second : i32;
		}

		fn main() : i32 {
			var pair = Pair { 2, 3 };
			var values : [2]i32 = [4, 5];
			var first = pair.first[:];
			var second = values[1][:];
			first[0] += 10;
			second[0] += 20;
			return pair.first + values[1] + first.length as i32 + second.length as i32;
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(39, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(ScalarSliceViewCanBeReslicedAndCopied) {
	const char* source = R"(
		fn consume(values : []i32) : i32 {
			return values[0];
		}

		fn main() : i32 {
			var value : i32 = 21;
			var view : []i32 = value[:];
			var subview : []i32 = view[:];
			var copy : []i32 = subview;
			copy[0] += 1;
			return consume(subview) + copy.length as i32;
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(23, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(ScalarSliceViewRejectsNonAddressableSources) {
	const char* literal_source = R"(
		fn main() : void {
			var view : []i32 = 4[:];
		}
	)";
	EXPECT_COMPILE_FAIL(literal_source);

	const char* expression_source = R"(
		fn main() : void {
			var value : i32 = 4;
			var view : []i32 = (value + 1)[:];
		}
	)";
	EXPECT_COMPILE_FAIL(expression_source);

	const char* comptime_source = R"(
		fn main() : void {
			comptime value : i32 = 4;
			var view : []i32 = value[:];
		}
	)";
	EXPECT_COMPILE_FAIL(comptime_source);

	const char* parameter_source = R"(
		fn view(value : i32) : []i32 {
			return value[:];
		}
	)";
	EXPECT_COMPILE_FAIL(parameter_source);

	const char* array_parameter_source = R"(
		fn view(values : [2]i32) : []i32 {
			return values[:];
		}
	)";
	EXPECT_COMPILE_FAIL(array_parameter_source);

	const char* const_field_source = R"(
		struct Pair {
			value : i32;
		}

		fn main() : void {
			const pair = Pair { 4 };
			var view : []i32 = pair.value[:];
		}
	)";
	EXPECT_COMPILE_FAIL(const_field_source);
	return true;
}

TEST(SliceImplicitConversionFromTemporaryArray) {
	const char* source = R"(
		fn consume(values : []i32) : i32 {
			return values[0] + values[1];
		}

		fn make() : [2]i32 {
			var values : [2]i32 = undefined;
			values[0] = 17;
			values[1] = 25;
			return values;
		}

		fn main() : i32 {
			return consume(make());
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode* bytecode = ex_bytecode_compile(module, &module_host, nullptr);
	EXPECT_TRUE(bytecode != nullptr);

	ex_runtime* runtime = ex_runtime_create(bytecode, nullptr, nullptr);
	EXPECT_TRUE(runtime != nullptr);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(42, ex_task_to_i32(runtime, -1));

	test_runtime_destroy(runtime);
	ex_bytecode_destroy(bytecode);
	CAPI_END(module);
	return true;
}

TEST(SliceAssignmentAndReturn) {
	const char* source = R"(
		fn identity(values : []i32) : []i32 {
			const copy : []i32 = values;
			return copy;
		}

		fn main() : void {
			var values : [4]i32 = undefined;
			const slice : []i32 = identity(values[:]);
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(SliceReversedBoundsFail) {
	const char* prerequisite = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			var slice : []i32 = values[1:3];
		}
	)";
	EXPECT_COMPILE(prerequisite);

	const char* source = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			var slice : []i32 = values[3:1];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(SliceOutOfRangeEndFail) {
	const char* prerequisite = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			var slice : []i32 = values[0:4];
		}
	)";
	EXPECT_COMPILE(prerequisite);

	const char* source = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			var slice : []i32 = values[0:10];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(SliceNegativeBeginFail) {
	const char* source = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			var slice : []i32 = values[-1:4];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(SliceMustHaveColon) {
	const char* source = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			var slice : []i32 = values[4];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(SliceNegativeEndFail) {
	const char* prerequisite = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			var slice : []i32 = values[0:4];
		}
	)";
	EXPECT_COMPILE(prerequisite);

	const char* source = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			var slice : []i32 = values[1:-1];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(SliceNonIntegerBeginFail) {
	const char* prerequisite = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			var slice : []i32 = values[0:4];
		}
	)";
	EXPECT_COMPILE(prerequisite);

	const char* source = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			var slice : []i32 = values["abc":4];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(SliceNonIntegerEndFail) {
	const char* prerequisite = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			var slice : []i32 = values[0:4];
		}
	)";
	EXPECT_COMPILE(prerequisite);

	const char* source = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			var slice : []i32 = values[0:"abc"];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(SliceImplicitConversionLengthRuntime) {
	const char* source = R"(
		fn get_length(s : []i32) : isize {
			return s.length;
		}

		fn main() : i32 {
			var values : [4]i32 = undefined;
			return get_length(values) as i32;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(4, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceIndexMustBeIntegerFail) {
	const char* prerequisite = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			var slice : []i32 = values[:];
			const x = slice[1];
		}
	)";
	EXPECT_COMPILE(prerequisite);

	const char* source = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			var slice : []i32 = values[:];
			const x = slice[1.5];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(SliceLengthAndIndexRuntime) {
	const char* source = R"(
		fn main() : i32 {
			var values : [4]i32 = undefined;
			values[0] = 3;
			values[1] = 5;
			values[2] = 7;
			values[3] = 11;
			const slice : []i32 = values[1:3];
			return (slice.length as i32) * 100 + slice[0] * 10 + slice[1];
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(257, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceAliasesBackingArrayRuntime) {
	const char* source = R"(
		fn main() : i32 {
			var values : [3]i32 = undefined;
			values[0] = 1;
			values[1] = 2;
			values[2] = 3;
			var slice : []i32 = values[1:3];
			slice[0] = 40;
			return values[1] + slice[1];
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(43, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceFromSliceRuntime) {
	const char* source = R"(
		fn main() : i32 {
			var values : [4]i32 = undefined;
			values[0] = 3;
			values[1] = 5;
			values[2] = 7;
			values[3] = 11;
			const slice : []i32 = values[1:4];
			const sub : []i32 = slice[1:];
			return (sub.length as i32) * 100 + sub[0] * 10 + sub[1];
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(281, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceOutOfRangeStartFail) {
	const char* prerequisite = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			var slice : []i32 = values[3:];
		}
	)";
	EXPECT_COMPILE(prerequisite);

	const char* source = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			var slice : []i32 = values[5:];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(SliceZeroLengthRuntime) {
	const char* source = R"(
		fn main() : i32 {
			var values : [4]i32 = undefined;
			const slice : []i32 = values[2:2];
			return slice.length as i32;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(0, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceNullInitializationRuntime) {
	const char* source = R"(
		fn main() : i32 {
			var slice : []i32 = null;
			return slice.length as i32;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(0, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceIterationRuntime) {
	const char* source = R"(
		fn sum(values : []i32) : i32 {
			var total : i32 = 0;
			var i : isize = 0;
			while i < values.length {
				total += values[i];
				i += 1;
			}
			return total;
		}

		fn main() : i32 {
			var values : [4]i32 = undefined;
			values[0] = 1;
			values[1] = 2;
			values[2] = 3;
			values[3] = 4;
			return sum(values[1:3]);
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(5, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceReturnAliasesOriginalRuntime) {
	const char* source = R"(
		fn get_slice(values : []i32) : []i32 {
			return values[1:3];
		}

		fn main() : i32 {
			var values : [4]i32 = undefined;
			values[0] = 10;
			values[1] = 20;
			values[2] = 30;
			values[3] = 40;
			var s : []i32 = get_slice(values[:]);
			s[0] = 99;
			return values[1];
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(99, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceRuntimeOutOfBoundsFails) {
	const char* source = R"(
		fn main(i : i32) : i32 {
			var values : [3]i32 = undefined;
			values[0] = 1;
			values[1] = 2;
			values[2] = 3;
			const slice : []i32 = values[1:3];
			return slice[i];
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	test_diagnostics.output_enabled = false;
	test_push_i32(runtime, 2);
	EXPECT_EQ(EX_CALL_RESULT_INDEX_OUT_OF_BOUNDS, test_call(runtime, toLs("main")));
	CAPI_END(module);
	return true;
}

TEST(SliceElementWriteThroughParameterRuntime) {
	const char* source = R"(
		fn fill(values : []i32) : void {
			values[0] = 42;
		}

		fn main() : i32 {
			var values : [4]i32 = undefined;
			values[0] = 0;
			fill(values);
			return values[0];
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(42, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceI32IndexWriteThroughParameterRuntime) {
	const char* source = R"(
		fn main() : i32 {
			var values : [3]i32 = undefined;
			var slice : []i32 = values[:];
			var i : i32 = 0;
			while i < 3 {
				slice[i] = i;
				i += 1;
			}
			return values[0] + values[1] + values[2];
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(3, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceU8IndexReadWriteRuntime) {
	const char* source = R"(
		fn fetch(values : []i32, i : u8) : i32 {
			return values[i];
		}

		fn main() : i32 {
			var values : [4]i32 = undefined;
			values[0] = 10;
			values[1] = 20;
			values[2] = 30;
			values[3] = 40;
			var slice : []i32 = values[:];
			var i : u8 = 2;
			slice[i] = 99;
			return fetch(values, 0) + slice[i] + slice[i + 1];
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(149, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceU32IndexOutOfBoundsFails) {
	const char* source = R"(
		fn main(i : u32) : i32 {
			var values : [3]i32 = undefined;
			values[0] = 7;
			const slice : []i32 = values[:];
			return slice[i];
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	test_diagnostics.output_enabled = false;
	test_push_u32(runtime, 3);
	EXPECT_EQ(EX_CALL_RESULT_INDEX_OUT_OF_BOUNDS, test_call(runtime, toLs("main")));
	CAPI_END(module);
	return true;
}

TEST(SliceCastIndexFieldReadRuntime) {
	const char* source = R"(
		struct P {
			x : i32;
			y : i32;
		}

		fn main() : i32 {
			var ps : [3]P = undefined;
			ps[0] = P { 1, 2 };
			ps[1] = P { 3, 4 };
			ps[2] = P { 5, 6 };
			var s : []P = ps[:];
			var i : i32 = 2;
			return s[i as i64].y + s[i].x;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(11, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceStructFieldReadRuntime) {
	const char* source = R"(
		struct Body {
			x : i32;
			y : i32;
		}

		fn main() : i32 {
			var bodies : [3]Body = undefined;
			bodies[0] = Body { 7, 3 };
			bodies[1] = Body { 20, 30 };
			var slice : []Body = bodies[:];
			return slice[1].y + slice[0].x;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(37, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceStructFieldWriteThroughParameterRuntime) {
	const char* source = R"(
		struct Body {
			x : i32;
			y : i32;
		}

		fn advance(bodies : []Body) : void {
			for i in 0..bodies.length {
				bodies[i].x -= 1;
				bodies[i].y = 100;
			}
		}

		fn main() : i32 {
			var bodies : [2]Body = undefined;
			bodies[0] = Body { 10, 0 };
			bodies[1] = Body { 20, 0 };
			advance(bodies);
			return bodies[0].x + bodies[1].x + bodies[1].y;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(128, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceStructFieldPointerOutOfBoundsFails) {
	const char* source = R"(
		struct Body {
			x : i32;
		}

		fn main(i : i32) : i32 {
			var bodies : [2]Body = undefined;
			var slice : []Body = bodies[:];
			slice[i].x = 1;
			return slice[0].x;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	test_diagnostics.output_enabled = false;
	test_push_i32(runtime, 2);
	EXPECT_EQ(EX_CALL_RESULT_INDEX_OUT_OF_BOUNDS, test_call(runtime, toLs("main")));
	CAPI_END(module);
	return true;
}

TEST(SliceEqualityComparesContentRuntime) {
	const char* source = R"(
		fn main() : i32 {
			var left : [3]i32 = undefined;
			var right : [3]i32 = undefined;
			left[0] = 1; left[1] = 2; left[2] = 3;
			right[0] = 1; right[1] = 2; right[2] = 3;
			var result : i32 = 0;
			if left[:] == right[:] { result += 1; }
			right[2] = 4;
			if left[:] == right[:] { result += 10; }
			if left[:] != right[:] { result += 100; }
			return result;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(101, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceEqualityUnequalLengthsAreUnequal) {
	const char* source = R"(
		fn main() : i32 {
			var values : [4]i32 = undefined;
			values[0] = 1; values[1] = 2; values[2] = 3; values[3] = 4;
			const two = values[0:2];
			const three = values[0:3];
			if two == three { return 0; }
			if two != three { return 42; }
			return 0;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(42, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceEqualitySameStorageIsEqual) {
	const char* source = R"(
		fn main() : i32 {
			var values : [4]i32 = undefined;
			values[0] = 7; values[1] = 8; values[2] = 9; values[3] = 10;
			const whole = values[:];
			const same = values[:];
			if whole == same { return 42; }
			return 0;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(42, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceEqualityMixesMutableAndConstViews) {
	const char* source = R"(
		fn main() : i32 {
			var values : [2]i32 = undefined;
			values[0] = 5; values[1] = 6;
			const writable : []i32 = values[:];
			const readable : []const i32 = values[:];
			if writable == readable { return 42; }
			return 0;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(42, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceEqualityEmptyAndNullSlicesAreEqual) {
	const char* source = R"(
		fn main() : i32 {
			var values : [4]i32 = undefined;
			const empty = values[2:2];
			const cleared : []i32 = null;
			if empty == cleared { return 42; }
			return 0;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(42, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceEqualityAcceptsEnumElements) {
	const char* source = R"(
		enum State { Idle, Running }

		fn main() : i32 {
			var left : [2]State = undefined;
			var right : [2]State = undefined;
			left[0] = .Idle; left[1] = .Running;
			right[0] = .Idle; right[1] = .Running;
			if left[:] == right[:] { return 42; }
			return 0;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(42, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceEqualityComparesFloatsNumericallyNotBitwise) {
	// +0.0 and -0.0 are equal but have different bit patterns, so a memcmp
	// implementation would report these slices as different.
	const char* source = R"(
		fn main() : i32 {
			var left : [2]f32 = undefined;
			var right : [2]f32 = undefined;
			left[0] = 0.0; left[1] = 1.5;
			right[0] = -0.0; right[1] = 1.5;
			if left[:] == right[:] { return 42; }
			return 0;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(42, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceEqualityComparesF64Elements) {
	const char* source = R"(
		fn main() : i32 {
			var left : [2]f64 = undefined;
			var right : [2]f64 = undefined;
			left[0] = 0.0; left[1] = 2.25;
			right[0] = -0.0; right[1] = 2.25;
			var result : i32 = 0;
			if left[:] == right[:] { result += 42; }
			right[1] = 2.5;
			if left[:] != right[:] { result += 1; }
			return result;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(43, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceEqualityRejectsStructElementsFails) {
	const char* source = R"(
		struct Point { x : i32; }

		fn main() : void {
			var left : [2]Point = undefined;
			var right : [2]Point = undefined;
			const equal = left[:] == right[:];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(SliceEqualityRejectsStructElementsWithOperatorFails) {
	// An `operator ==` on the element type does not make slices of it comparable.
	const char* source = R"(
		struct Point { x : i32; }

		operator ==(a : Point, b : Point) : bool {
			return a.x == b.x;
		}

		fn main() : void {
			var left : [2]Point = undefined;
			var right : [2]Point = undefined;
			const equal = left[:] == right[:];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(SliceEqualityRejectsSliceElementsFails) {
	const char* source = R"(
		fn main() : void {
			var values : [2][]i32 = undefined;
			const equal = values[:] == values[:];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(SliceEqualityRejectsDifferentElementTypesFails) {
	const char* source = R"(
		fn main() : void {
			var ints : [4]i32 = undefined;
			var floats : [4]f32 = undefined;
			const equal = ints[:] == floats[:];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(SliceEqualityRejectsSameSizedDifferentElementTypesFails) {
	// i32 and u32 have the same size; equality still requires the same element type.
	const char* source = R"(
		fn main() : void {
			var signed_values : [4]i32 = undefined;
			var unsigned_values : [4]u32 = undefined;
			const equal = signed_values[:] == unsigned_values[:];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(SliceEqualityOfArraysRequiresSlicing) {
	// Static arrays have no built-in equality (see ArrayEqualityFails); slicing
	// them is the spelling that works.
	const char* source = R"(
		fn main() : i32 {
			var left : [3]i32 = undefined;
			var right : [3]i32 = undefined;
			left[0] = 1; left[1] = 2; left[2] = 3;
			right[0] = 1; right[1] = 2; right[2] = 3;
			if left[:] == right[:] { return 42; }
			return 0;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(42, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceEqualityOnFunctionParameters) {
	const char* source = R"(
		fn same(a : []const u8, b : []const u8) : bool {
			return a == b;
		}

		fn main() : i32 {
			if same("lumix", "lumix") and not same("lumix", "script") { return 42; }
			return 0;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(42, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

// A comptime slice folds `.length` to a constant; the folded value must still carry a
// concrete type through bytecode generation.
TEST(ComptimeSliceLengthRuntime) {
	const char* source = R"(
		comptime text = "lumix";

		fn main() : i32 {
			return text.length as i32;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(5, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(ComptimeSliceLengthNarrowedToI32Runtime) {
	const char* source = R"(
		comptime text = "lumix";

		fn main() : i32 {
			var count : i32 = text.length as i32;
			return count * 10;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(50, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceOfArrayFieldThroughPointerParameter) {
	// `b.data[0:b.len]` where b is a pointer parameter: the array address is b itself, so the slice length
	// must not be read from whatever happens to follow the parameter in the frame.
	const char* source = R"(
		struct Buf { data : [32]u8; len : i32; }

		fn view(b : *Buf) : []const u8 { return b.data[0:b.len]; }

		fn main() : i32 {
			var b : Buf = undefined;
			b.len = 12;
			const first = view(&b);
			b.len = 20;
			const second = view(&b);
			return (first.length + second.length) as i32;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(32, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(SliceLoopBCEEliminatesSliceRef) {
	const char* source = R"(
		fn sum_slice(s : []const i32) : i32 {
			var acc : i32 = 0;
			var i : isize = 0;
			const n = s.length;
			while i < n {
				acc += s[i];
				i += 1;
			}
			return acc;
		}

		fn main() : i32 {
			var arr : [5]i32 = undefined;
			arr[0] = 10; arr[1] = 20; arr[2] = 30; arr[3] = 40; arr[4] = 50;
			return sum_slice(arr[0:5]);
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	ex_bytecode_compile_options opts = { true };
	ex_bytecode* bc = ex_bytecode_compile(module, &module_host, &opts);
	EXPECT_TRUE(bc != nullptr);

	bool found_fn = false;
	for (u32 fi = 1; fi < bc->function_count; ++fi) {
		const ex_function_bc* fn = &bc->functions[fi];
		if (fn->name.length == 9 && memcmp(fn->name.begin, "sum_slice", 9) == 0) {
			found_fn = true;
			for (u32 off = 0; off < fn->code_size; ) {
				u32 insn = 0;
				memcpy(&insn, fn->code + off, 4);
				ex_op op = EX_DEC_OP(insn);
				EXPECT_TRUE(op != EX_OP_SLICE_REF);
				off += (1u + ex_op_extra_words(op)) * 4u;
			}
		}
	}
	EXPECT_TRUE(found_fn);

	ex_runtime* rt = ex_runtime_create(bc, &module_host, nullptr);
	EXPECT_TRUE(rt != nullptr);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(rt, toLs("main")));
	EXPECT_EQ(150, ex_task_to_i32(rt, -1));
	test_runtime_destroy(rt);
	ex_bytecode_destroy(bc);
	CAPI_END(module);
	return true;
}

TEST(SliceLoopBCEGuardedMultiSlice) {
	const char* source = R"(
		fn add_slices(dst : []i32, src : []const i32) : void {
			const n = src.length;
			if dst.length < n { return; }
			var i : isize = 0;
			while i < n {
				dst[i] += src[i];
				i += 1;
			}
		}

		fn main() : i32 {
			var a : [4]i32 = undefined;
			a[0] = 1; a[1] = 2; a[2] = 3; a[3] = 4;
			var b : [4]i32 = undefined;
			b[0] = 10; b[1] = 20; b[2] = 30; b[3] = 40;
			add_slices(a[0:4], b[0:4]);
			return a[0] + a[1] + a[2] + a[3];
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	ex_bytecode_compile_options opts = { true };
	ex_bytecode* bc = ex_bytecode_compile(module, &module_host, &opts);
	EXPECT_TRUE(bc != nullptr);

	bool found_fn = false;
	for (u32 fi = 1; fi < bc->function_count; ++fi) {
		const ex_function_bc* fn = &bc->functions[fi];
		if (fn->name.length == 10 && memcmp(fn->name.begin, "add_slices", 10) == 0) {
			found_fn = true;
			for (u32 off = 0; off < fn->code_size; ) {
				u32 insn = 0;
				memcpy(&insn, fn->code + off, 4);
				ex_op op = EX_DEC_OP(insn);
				EXPECT_TRUE(op != EX_OP_SLICE_REF);
				off += (1u + ex_op_extra_words(op)) * 4u;
			}
		}
	}
	EXPECT_TRUE(found_fn);

	ex_runtime* rt = ex_runtime_create(bc, &module_host, nullptr);
	EXPECT_TRUE(rt != nullptr);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(rt, toLs("main")));
	EXPECT_EQ(110, ex_task_to_i32(rt, -1));
	test_runtime_destroy(rt);
	ex_bytecode_destroy(bc);
	CAPI_END(module);
	return true;
}

TEST(SliceLoopBCEStillTrapsOutOfBounds) {
	const char* source = R"(
		fn sum_mismatch(a : []const i32, b : []const i32) : i32 {
			var acc : i32 = 0;
			var i : isize = 0;
			const n = a.length;
			while i < n {
				acc += a[i] + b[i];
				i += 1;
			}
			return acc;
		}

		fn main() : i32 {
			var a : [4]i32 = undefined;
			a[0] = 1; a[1] = 2; a[2] = 3; a[3] = 4;
			var b : [2]i32 = undefined;
			b[0] = 10; b[1] = 20;
			return sum_mismatch(a[0:4], b[0:2]);
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_INDEX_OUT_OF_BOUNDS, test_call(runtime, toLs("main")));
	CAPI_END(module);
	return true;
}
