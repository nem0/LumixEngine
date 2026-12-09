TEST(ComptimeSameTypeBoolCast) {
	const char* source = R"(
		fn main() : bool {
			return true as bool;
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(BytecodeExplicitCastNumeric) {
	const char* source = R"(
		fn main() : f32 {
			return 1 as f32;
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode* bytecode = ex_bytecode_compile(module, &module_host, nullptr);
	EXPECT_TRUE(bytecode != nullptr);

	ex_runtime* runtime = ex_runtime_create(bytecode, nullptr, nullptr);
	EXPECT_TRUE(runtime != nullptr);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_FLOAT_EQ(1.0f, ex_task_to_f32(runtime, -1));

	test_runtime_destroy(runtime);
	ex_bytecode_destroy(bytecode);
	CAPI_END(module);
	return true;
}

TEST(BytecodeExplicitCastLargeIntegerToI64) {
	const char* source = R"(
		fn main() : i64 {
			return 2147483648 as i64;
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode* bytecode = ex_bytecode_compile(module, &module_host, nullptr);
	EXPECT_TRUE(bytecode != nullptr);

	ex_runtime* runtime = ex_runtime_create(bytecode, nullptr, nullptr);
	EXPECT_TRUE(runtime != nullptr);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_TRUE(ex_task_to_i64(runtime, -1) == 2147483648ll);

	test_runtime_destroy(runtime);
	ex_bytecode_destroy(bytecode);
	CAPI_END(module);
	return true;
}

TEST(BytecodeExplicitCastLargeIntegerToI64LocalAndArg) {
	const char* source = R"(
		fn take_i64(v : i64) : i64 {
			return v;
		}

		fn local() : i64 {
			const x : i64 = 2147483648 as i64;
			return x;
		}

		fn arg() : i64 {
			return take_i64(2147483648 as i64);
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode* bytecode = ex_bytecode_compile(module, &module_host, nullptr);
	EXPECT_TRUE(bytecode != nullptr);

	ex_runtime* runtime = ex_runtime_create(bytecode, nullptr, nullptr);
	EXPECT_TRUE(runtime != nullptr);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("local")));
	EXPECT_TRUE(ex_task_to_i64(runtime, -1) == 2147483648ll);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("arg")));
	EXPECT_TRUE(ex_task_to_i64(runtime, -1) == 2147483648ll);

	test_runtime_destroy(runtime);
	ex_bytecode_destroy(bytecode);
	CAPI_END(module);
	return true;
}

TEST(BytecodeExplicitCastEnumToInteger) {
	const char* source = R"(
		enum State {
			Idle,
			Running
		}
		fn main() : i32 {
			const s : State = .Running;
			return s as i32;
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode* bytecode = ex_bytecode_compile(module, &module_host, nullptr);
	EXPECT_TRUE(bytecode != nullptr);

	ex_runtime* runtime = ex_runtime_create(bytecode, nullptr, nullptr);
	EXPECT_TRUE(runtime != nullptr);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(1, ex_task_to_i32(runtime, -1));

	test_runtime_destroy(runtime);
	ex_bytecode_destroy(bytecode);
	CAPI_END(module);
	return true;
}

TEST(BytecodeExplicitCastEnumToFloatFails) {
	const char* source = R"(
		enum State {
			Idle,
			Running
		}
		fn main() : f64 {
			const s : State = .Running;
			return s as f64;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(RuntimeCasts) {
	const char* source = R"(
		fn to_f32() : f32 {
			const x : i32 = 10;
			return x as f32;
		}

		fn to_i32() : i32 {
			const x : f32 = 12.75;
			return x as i32;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("to_f32")));
	EXPECT_FLOAT_EQ(10, ex_task_to_f32(runtime, -1));
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("to_i32")));
	EXPECT_EQ(12, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(RuntimeScalarToSliceView) {
	const char* source = R"(
		fn main() : i32 {
			var value : i32 = 4;
			var values : []i32 = value[:];
			values[0] += 3;
			return value + values.length as i32;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(8, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(RuntimeScalarToSliceViewPassesAlias) {
	const char* source = R"(
		fn increment(values : []i32) : void {
			values[0] += 1;
		}

		fn main() : i32 {
			var value : i32 = 4;
			increment(value[:]);
			return value;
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

TEST(BoolToIntCastFails) {
	const char* source = R"(
		fn main() : i32 {
			const x : bool = true;
			return x as i32;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(IntToBoolCastFails) {
	const char* source = R"(
		fn main() : bool {
			const x : i32 = 1;
			return x as bool;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(FloatToEnumCastFails) {
	const char* return_source = R"(
		enum State {
			Idle,
			Running
		}

		fn to_state(v : f32) : State {
			return v as State;
		}
	)";
	EXPECT_COMPILE_FAIL(return_source);

	const char* local_source = R"(
		enum State {
			Idle,
			Running
		}

		fn main() : void {
			const x : f64 = 12.75;
			const s : State = x as State;
		}
	)";
	EXPECT_COMPILE_FAIL(local_source);

	return true;
}

TEST(IntegerToEnumCastAllowsAnyIntegerRuntime) {
	const char* source = R"(
		enum State {
			Idle,
			Running
		}
		fn to_state(v : i32) : State {
			return v as State;
		}

		fn to_i32(v : i32) : i32 {
			const s : State = v as State;
			return s as i32;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	test_push_i32(runtime, 123);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("to_state")));
	test_push_i32(runtime, ex_task_to_i32(runtime, -1));
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("to_i32")));
	EXPECT_EQ(123, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(IntegerSignExtensionRuntime) {
	const char* source = R"(
		fn main() : i32 {
			var i : i8 = -128;
			return i as i32;
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(-128, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(RuntimeCastOverflowBoundaries) {
	const char* source = R"(
		fn i8_from_127() : i32 { return 127 as i8 as i32; }
		fn i8_from_128() : i32 { return 128 as i8 as i32; }
		fn i8_from_255() : i32 { return 255 as i8 as i32; }

		fn u8_from_neg1() : i32 { return (-1 as u8) as i32; }
		fn u8_from_255() : i32 { return 255 as u8 as i32; }
		fn u8_from_256() : i32 { return 256 as u8 as i32; }

		fn i16_from_32767() : i32 { return 32767 as i16 as i32; }
		fn i16_from_32768() : i32 { return 32768 as i16 as i32; }
		fn i16_from_65535() : i32 { return 65535 as i16 as i32; }

		fn u16_from_neg1() : i32 { return (-1 as u16) as i32; }
		fn u16_from_65535() : i32 { return 65535 as u16 as i32; }
		fn u16_from_65536() : i32 { return 65536 as u16 as i32; }

		fn i32_from_2147483647() : i32 { return 2147483647 as i32; }
		fn i32_from_2147483648() : i32 { return 2147483648 as i32; }
		fn u32_from_neg1() : u64 { return (-1 as u32) as u64; }
		fn u32_from_4294967295() : u64 { return 4294967295 as u32 as u64; }
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("i8_from_127")));
	EXPECT_EQ(127, ex_task_to_i32(runtime, -1));
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("i8_from_128")));
	EXPECT_EQ(-128, ex_task_to_i32(runtime, -1));
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("i8_from_255")));
	EXPECT_EQ(-1, ex_task_to_i32(runtime, -1));

	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("u8_from_neg1")));
	EXPECT_EQ(255, ex_task_to_i32(runtime, -1));
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("u8_from_255")));
	EXPECT_EQ(255, ex_task_to_i32(runtime, -1));
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("u8_from_256")));
	EXPECT_EQ(0, ex_task_to_i32(runtime, -1));

	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("i16_from_32767")));
	EXPECT_EQ(32767, ex_task_to_i32(runtime, -1));
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("i16_from_32768")));
	EXPECT_EQ(-32768, ex_task_to_i32(runtime, -1));
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("i16_from_65535")));
	EXPECT_EQ(-1, ex_task_to_i32(runtime, -1));

	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("u16_from_neg1")));
	EXPECT_EQ(65535, ex_task_to_i32(runtime, -1));
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("u16_from_65535")));
	EXPECT_EQ(65535, ex_task_to_i32(runtime, -1));
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("u16_from_65536")));
	EXPECT_EQ(0, ex_task_to_i32(runtime, -1));

	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("i32_from_2147483647")));
	EXPECT_EQ(2147483647, ex_task_to_i32(runtime, -1));
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("i32_from_2147483648")));
	EXPECT_TRUE(ex_task_to_i32(runtime, -1) == (i32)0x80000000u);

	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("u32_from_neg1")));
	EXPECT_TRUE(ex_task_to_u64(runtime, -1) == 4294967295ull);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("u32_from_4294967295")));
	EXPECT_TRUE(ex_task_to_u64(runtime, -1) == 4294967295ull);
	CAPI_END(module);
	return true;
}

TEST(CastToUndefinedTypeFails) {
	const char* source = R"(
		fn main() : void {
			var i : i32 = 4;
			const x = i as foo;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(CastToValueFails) {
	const char* source = R"(
		fn foo() : void {}

		fn main() : void {
			var i : i32 = 4;
			const x = i as foo;
		}
	)";
	EXPECT_COMPILE_FAIL(source);

	const char* source2 = R"(
		fn foo() : void {}

		fn main() : void {
			var i : i32 = 4;
			var j : i32 = 5;
			const x = i as j;
		}
	)";
	EXPECT_COMPILE_FAIL(source2);

	const char* source3 = R"(
		fn foo() : void {}

		fn main() : void {
			var j : i32 = 5;
			const x = 4 as j;
		}
	)";
	EXPECT_COMPILE_FAIL(source3);

	const char* source4 = R"(
		fn foo() : void {}

		fn main() : void {
			var j : i32 = 5;
			const x = j as 4;
		}
	)";
	EXPECT_COMPILE_FAIL(source4);

	return true;

	const char* source5 = R"(
		struct Vec2 {
			x : i32;
			y : i32;
		}

		fn main() : void {
			const v : Vec2 = Vec2 { 1, 2 };
			const x : i32 = v as i32;
		}
	)";
	EXPECT_COMPILE_FAIL(source5);
	return true;
}

TEST(ExplicitCastRequired) {
	{
		const char* invalid = R"(
			fn main() : f32 {
				const x : i32 = 10;
				return x;
			}
		)";
		EXPECT_COMPILE_FAIL(invalid);
	}

	{
		const char* valid = R"(
			fn main() : f32 {
				const x : i32 = 10;
				return x as f32;
			}
		)";
		EXPECT_COMPILE(valid);
	}
	return true;
}
