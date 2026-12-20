TEST(CallLocalFunctionUsesArgumentHint) {
	EXPECT_COMPILE(R"(
		enum State { Ready }
		fn run(state : State) : i32 { return 42; }
		fn main() : i32 {
			const callback : fn(State) : i32 = run;
			return callback(.Ready);
		}
	)");
	return true;
}

TEST(CallFunctionFieldWinsOverUFCS) {
	const char* source = R"(
		struct Handler { invoke : fn(i32) : i32; }
		fn invoke(handler : Handler, value : i32) : i32 { return 0; }
		fn identity(value : i32) : i32 { return value; }
		fn main() : i32 {
			const handler = Handler { identity };
			return handler.invoke(42);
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

TEST(NestedCallArgumentReturningEnum) {
	const char* source = R"(
		enum Color { WHITE, BLACK }
		fn enemy(color : Color) : Color { return color == .WHITE ? .BLACK : .WHITE; }
		fn attacked(x : i32, z : i32, color : Color) : bool { return color == .BLACK and x == 1 and z == 1; }
		fn check(color : Color) : bool { return attacked(1, 1, enemy(color)); }
		fn main() : bool { return check(.WHITE); }
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	RuntimeGuard runtime(module, &module_host, true);
	EXPECT_TRUE(runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_TRUE(ex_task_to_bool(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(OptimizedConditionalOnParameter) {
	const char* source = R"(
		fn choose(condition : bool) : i32 {
			var value : i32 = condition ? 1 : 2;
			if condition { value = 3; }
			return value;
		}
		fn main() : i32 { return choose(true); }
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	RuntimeGuard runtime(module, &module_host, true);
	EXPECT_TRUE(runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(3, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(CallNonFunctionFieldDoesNotFallBackToUFCS) {
	EXPECT_COMPILE_FAIL(R"(
		struct Handler { invoke : i32; }
		fn invoke(handler : Handler) : i32 { return 42; }
		fn main() : i32 {
			const handler = Handler { 0 };
			return handler.invoke();
		}
	)");
	return true;
}

TEST(CallEnumVariantThroughInstanceDoesNotFallBackToUFCS) {
	EXPECT_COMPILE_FAIL(R"(
		enum State { Ready }
		fn Ready(state : State) : i32 { return 42; }
		fn main() : i32 {
			const state = State.Ready;
			return state.Ready();
		}
	)");
	return true;
}

TEST(CallTrailingCommaFails) {
	EXPECT_COMPILE_FAIL(R"(
		fn foo(value : i32) : void {}
		fn main() : void { foo(1,); }
	)");
	return true;
}

TEST(ParameterAssignmentFails) {
	const char* source = R"(
		fn foo(a : i32) : void {
			a = 2;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(FunctionCallAssignmentFails) {
	const char* source = R"(
		fn foo() : i32 {
			return 0;
		}

		fn main() : void {
			foo() = 42;
		}
	)";
	EXPECT_COMPILE_FAIL(source);

	const char* indexed_source = R"(
		fn foo() : [4]i32 {
			var d : [4]i32 = undefined;
			return d;
		}

		fn main() : void {
			foo()[1] = 1;
		}
	)";
	EXPECT_COMPILE_FAIL(indexed_source);
	return true;
}

TEST(FunctionCallWrongArityFails) {
	const char* source = R"(
		fn foo(a : i32) : i32 {
			return a;
		}

		fn main() : i32 {
			return foo();
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(FirstClassFunctionLiteralInfersTypedVariable) {
	const char* source = R"(
		const foo = fn() : i32 {
			return 1;
		};

		fn main() : i32 {
			const bar : fn() : i32 = foo;
			return bar();
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(GlobalFunctionLiteralCanRecursivelyCallItself) {
	const char* source = R"(
		const sum_to = fn(n : i32) : i32 {
			if n == 0 {
				return 0;
			}
			return n + sum_to(n - 1);
		};

		fn main() : i32 {
			return sum_to(6);
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(21, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(FirstClassFunctionLiteralCanBePassedAsArgument) {
	const char* source = R"(
		fn call(f : fn() : i32) : i32 {
			return f();
		}

		const foo = fn() : i32 {
			return 1;
		};

		fn main() : i32 {
			return call(foo);
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(FirstClassFunctionLiteralArityMismatchFails) {
	const char* source = R"(
		const foo = fn() : i32 {
			return 1;
		};

		fn main() : void {
			const bar : fn(i32) : i32 = foo;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(FirstClassFunctionLiteralCanNotBeReassigned) {
	const char* source = R"(
		fn main() : void {
			const foo = fn() : i32 {
				return 1;
			};
			foo = fn() : i32 {
				return 2;
			};
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(FirstClassFunctionLiteralSignatureMismatchFails) {
	const char* source = R"(
		fn main() : void {
			const foo = fn() : i32 {
				return 1;
			};
			const bar : fn() : void = foo;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(NullableFirstClassFunctionGlobalCannotBeCalledDirectly) {
	const char* source = R"(
		var maybe_add : ?fn(i32) : i32 = fn(v : i32) : i32 {
			return v + 1;
		};

		fn main() : i32 {
			return maybe_add(41);
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(CallingFailedImportedValueSymbolFails) {
	const char* source = R"(
		import "a" as a;

		fn main() : void {
			a.broken();
		}
	)";
	const char* a_source = R"(
		var broken = missing;
	)";
	EvoxImportFile file = { toLs("a"), toLs(a_source) };
	EvoxImportFiles files = { &file, 1 };
	EXPECT_COMPILE_FAIL_WITH_IMPORTS(source, files);
	return true;
}

TEST(FirstClassFunctionLiteralMemberAccessFails) {
	const char* source = R"(
		const foo = fn() : i32 {
			return 1;
		};

		fn main() : void {
			const value = foo.bar;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(MemberAccessOnFailedCallBaseDoesNotCrash) {
	const char* source = R"(
		fn main() : void {
			foo().bar;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(LeadingDotCallFailsCleanly) {
	EXPECT_COMPILE_FAIL(R"(
		fn main() : void {
			.missing();
		}
	)");
	return true;
}

TEST(FirstClassFunctionSignatureMismatchFails) {
	const char* source = R"(
		fn to_float(a : i32) : f32 {
			return a as f32;
		}

		fn main() : void {
			const f : fn(i32) : i32 = to_float;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(FunctionParameterTypeResolutionFailureFails) {
	const char* source = R"(
		fn main() : void {
		}

		fn bad(a : missing_type, b : i32) : i32 {
			return b;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(NestedFunctionDeclarationsFail) {
	const char* source = R"(
		fn apply(f : fn(i32, i32) : i32, a : i32, b : i32) : i32 {
			return f(a, b);
		}

		fn main() : i32 {
			fn add(a : i32, b : i32) : i32 {
				return a + b;
			}

			fn mul(a : i32, b : i32) : i32 {
				return a * b;
			}

			const f = add;
			return apply(f, 20, 2) + mul(5, 4);
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(BytecodeFunctionValueLocal) {
	const char* source = R"(
		fn add_one(v : i32) : i32 {
			return v + 1;
		}

		fn main() : i32 {
			const f : fn(i32) : i32 = add_one;
			return f(41);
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

TEST(BytecodeIndirectFunctionCall) {
	const char* source = R"(
		fn add_one(v : i32) : i32 {
			return v + 1;
		}

		fn apply(f : fn(i32) : i32, value : i32) : i32 {
			return f(value);
		}

		fn main() : i32 {
			return apply(add_one, 41);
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

TEST(BytecodeIndirectFunctionCallWithAggregateArgument) {
	const char* source = R"(
		struct Pair {
			first : i32;
			second : i32;
		}

		fn sum(value : Pair) : i32 {
			return value.first + value.second;
		}

		fn main() : i32 {
			const f : fn(Pair) : i32 = sum;
			return f(Pair { 20, 22 });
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



TEST(BytecodeGlobalFunctionLiteral) {
   const char* source = R"(
           const foo = fn() : i32 {
                   return 1;
           };

           fn main() : i32 {
                   return foo();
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

TEST(BytecodeGlobalFunctionVariable) {
   const char* source = R"(
           var foo = fn() : i32 {
                   return 1;
           };

           fn main() : i32 {
                   return foo();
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

struct LazyNativeResolverState {
	int calls = 0;
	bool return_callback = true;
};

static void lazyNativeValue(ex_runtime*, ex_call_frame frame) {
	EX_RESULT(frame, 42);
}

static ex_native_fn lazyNativeResolver(ex_runtime*, ex_native_function_desc function, void* userdata) {
	LazyNativeResolverState* state = (LazyNativeResolverState*)userdata;
	++state->calls;
	if (!state->return_callback) return nullptr;
	if (!equalStrings(function.unit_path, "testLazyNativeResolver") || !equalStrings(function.name, "lazy_value")) return nullptr;
	return &lazyNativeValue;
}

TEST(LazyNativeResolverBindsOnFirstUse) {
	const char* source = R"(
		extern fn unused() : i32;
		extern fn lazy_value() : i32;

		fn main() : i32 {
			return lazy_value() + lazy_value();
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView("testLazyNativeResolver"), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);

	LazyNativeResolverState state;
	EXPECT_EQ(EX_RESULT_OK, ex_runtime_set_native_resolver(test_vm(runtime), &lazyNativeResolver, &state));
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(84, ex_task_to_i32(runtime, -1));
	EXPECT_EQ(1, state.calls);
	CAPI_END(module);
	return true;
}

TEST(LazyNativeResolverRetriesMissingFunction) {
	const char* source = R"(
		extern fn lazy_value() : i32;
		fn main() : i32 { return lazy_value(); }
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView("testLazyNativeResolver"), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);

	LazyNativeResolverState state;
	state.return_callback = false;
	EXPECT_EQ(EX_RESULT_OK, ex_runtime_set_native_resolver(test_vm(runtime), &lazyNativeResolver, &state));
	test_diagnostics.output_enabled = false;
	EXPECT_EQ(EX_CALL_RESULT_INVALID_FUNCTION_CALL, test_call(runtime, toLs("main")));
	// Runtime errors suspend the runtime; abandon that failed call before
	// trying the resolver again.
	test_abort(runtime);
	state.return_callback = true;
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(42, ex_task_to_i32(runtime, -1));
	EXPECT_EQ(2, state.calls);
	CAPI_END(module);
	return true;
}

TEST(testNativeFunctionCall) {
	const char* source = R"(
		extern fn native_add(a : i32, b : i32) : i32;

		fn main() : i32 {
			return native_add(20, 22);
		}
	)";

	CAPI_BEGIN(module, diagnostics);

	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_TRUE(ex_runtime_set_native_resolver(test_vm(runtime), [](ex_runtime*, ex_native_function_desc, void*) -> ex_native_fn {
		return &nativeAddC;
	}, nullptr) == EX_RESULT_OK);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(42, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(ScriptNativeScriptReentry) {
	const char* source = R"(
		extern fn bridge(value : i32) : i32;

		fn helper(value : i32) : i32 {
			return value + 1;
		}

		fn main() : i32 {
			return bridge(41);
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_TRUE(ex_runtime_set_native_resolver(test_vm(runtime), [](ex_runtime*, ex_native_function_desc, void*) -> ex_native_fn {
		return [](ex_runtime* runtime, ex_call_frame frame) {
			EX_ARG(frame, i32, value);
			ex_task* helper_task = ex_task_create(runtime);
			if (!helper_task) return;
			ex_call_result result = ex_call(helper_task, toLs("helper"), &value, sizeof(value));
			if (result == EX_CALL_RESULT_OK) EX_RESULT(frame, ex_task_to_i32(helper_task, -1));
			ex_task_destroy(helper_task);
		};
	}, nullptr) == EX_RESULT_OK);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(42, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

// Indirect call whose return (8 bytes) is wider than the consumed 4-byte
// function-value slot it is delivered into, nested inside an expression with
// live temps below the arg window. Exercises the overlapping result
// relocation in the indirect-call runtime path.
TEST(IndirectCallWideReturnInNestedExpression) {
	const char* source = R"(
		fn big(a : i64, b : i64) : i64 {
			return a * 1000 + b;
		}

		fn apply(f : fn(i64, i64) : i64, a : i64, b : i64) : i64 {
			return 1 + f(a, b);
		}

		fn main() : i64 {
			return apply(big, 4, 2);
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_TRUE(4003 == ex_task_to_i64(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(FunctionNamedSinCompilesAndRuns) {
	const char* source = R"(
		fn sin() : i32 {
			return 41;
		}

		fn main() : i32 {
			return sin() + 1;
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

TEST(FunctionNamedLengthCompilesAndRuns) {
	const char* source = R"(
		fn length(v : i32) : i32 {
			return v + 1;
		}

		fn main() : i32 {
			return length(41);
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

TEST(NativeFunctionsAreEnumeratedByUnit) {
	const char* source = R"(
		extern fn first() : void;
		extern fn second(v : i32) : i32;
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	EXPECT_EQ(1, ex_module_get_unit_count(module));
	ex_unit* unit = ex_module_get_unit(module, 0);
	EXPECT_TRUE(unit);
	EXPECT_TRUE(equalStrings(ex_unit_get_path(unit), __func__));
	EXPECT_EQ(2, ex_unit_get_native_function_count(unit));
	EXPECT_TRUE(equalStrings(ex_unit_get_native_function_name(unit, 0), "first"));
	EXPECT_TRUE(equalStrings(ex_unit_get_native_function_name(unit, 1), "second"));
	CAPI_END(module);
	return true;
}

TEST(ExternSinDoesNotAutoBindBuiltin) {
	const char* source = R"(
		extern fn sin(v : f32) : f32;

		fn main() : f32 {
			return sin(0.5);
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	test_diagnostics.output_enabled = false;
	EXPECT_EQ(EX_CALL_RESULT_INVALID_FUNCTION_CALL, test_call(runtime, toLs("main")));
	CAPI_END(module);
	return true;
}

TEST(FrameStackOverflowFailsCleanly) {
	const char* source = R"(
		fn huge_frame() : void {
			var values : [131072]u32 = undefined;
		}

		fn main() : void {
			huge_frame();
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	test_diagnostics.output_enabled = false;
	EXPECT_EQ(EX_CALL_RESULT_STACK_OVERFLOW, test_call(runtime, toLs("main")));
	CAPI_END(module);
	return true;
}

TEST(DeepRecursionFailsCleanly) {
	// The flat interpreter call loop bounds script call depth (EX_MAX_CALL_DEPTH)
	// and reports a call-depth error instead of overflowing the C stack.
	const char* source = R"(
		fn deep(n : i32) : i32 {
			if n == 0 {
				return 0;
			}
			return deep(n - 1);
		}

		fn main() : i32 {
			return deep(100000);
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	test_diagnostics.output_enabled = false;
	EXPECT_EQ(EX_CALL_RESULT_CALL_DEPTH, test_call(runtime, toLs("main")));
	CAPI_END(module);
	return true;
}

// A value receiver with an address is passed as a pointer: local, field, element, through a pointer.
TEST(UFCSAutoAddressModifiesReceiver) {
	const char* source = R"(
		struct Counter { value : i32; }
		fn add(c : *Counter, v : i32) : void { c.value += v; }
		fn get(c : *const Counter) : i32 { return c.value; }
		struct Holder { counter : Counter; }
		fn main() : i32 {
			var local : Counter = Counter { 1 };
			local.add(2);
			var holder : Holder = Holder { Counter { 10 } };
			holder.counter.add(20);
			var array : [2]Counter = zero;
			array[1].add(100);
			const pointer : *Holder = &holder;
			pointer.counter.add(1000);
			pointer.*.counter.add(10000);
			return local.get() + holder.counter.get() + array[1].get();
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(11133, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

// Template arguments are inferred from the address of the receiver.
TEST(UFCSAutoAddressGenericReceiver) {
	const char* source = R"(
		fn Box(T : comptime type) : type { return struct { item : T; }; }
		fn set(b : *Box($T), v : T) : void { b.item = v; }
		fn get(b : *const Box($T)) : T { return b.item; }
		struct Holder { box : Box(i32); }
		fn main() : i32 {
			var holder : Holder = zero;
			holder.box.set(42);
			return holder.box.get();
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

// A const value can be passed to a pointer-to-const parameter.
TEST(UFCSAutoAddressConstReceiverToConstPointer) {
	const char* source = R"(
		struct Counter { value : i32; }
		fn add(c : *Counter, v : i32) : void { c.value += v; }
		fn get(c : *const Counter) : i32 { return c.value; }
		fn main() : i32 {
			const counter : Counter = Counter { 7 };
			return counter.get();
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

// A by-value first parameter still receives the value.
TEST(UFCSByValueReceiverIsNotAddressed) {
	const char* source = R"(
		struct Counter { value : i32; }
		fn bumped(c : Counter) : i32 { return c.value + 1; }
		fn main() : i32 {
			var counter : Counter = Counter { 1 };
			return counter.bumped();
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(2, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

// Constness carries over to the address.
TEST(UFCSAutoAddressConstReceiverToMutablePointer) {
	const char* source = R"(
		struct Counter { value : i32; }
		fn add(c : *Counter, v : i32) : void { c.value += v; }
		fn get(c : *const Counter) : i32 { return c.value; }
		fn main() : i32 {
			const counter : Counter = Counter { 7 };
			counter.add(1);
			return 0;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

// Constness carries over for templates too.
TEST(UFCSAutoAddressConstReceiverGeneric) {
	const char* source = R"(
		fn Box(T : comptime type) : type { return struct { item : T; }; }
		fn set(b : *Box($T), v : T) : void { b.item = v; }
		fn main() : i32 {
			const box : Box(i32) = zero;
			box.set(1);
			return 0;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

// A temporary has no address.
TEST(UFCSAutoAddressTemporaryReceiver) {
	const char* source = R"(
		struct Counter { value : i32; }
		fn add(c : *Counter, v : i32) : void { c.value += v; }
		fn get(c : *const Counter) : i32 { return c.value; }
		fn make() : Counter { return Counter { 1 }; }
		fn main() : i32 {
			make().add(1);
			return 0;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

// Only method syntax takes the address.
TEST(AutoAddressDoesNotApplyToPlainCalls) {
	const char* source = R"(
		struct Counter { value : i32; }
		fn add(c : *Counter, v : i32) : void { c.value += v; }
		fn get(c : *const Counter) : i32 { return c.value; }
		fn main() : i32 {
			var counter : Counter = Counter { 1 };
			add(counter, 1);
			return 0;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}
