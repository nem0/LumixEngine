TEST(ArrayOfEnums) {
	const char* source = R"(
		enum State {
			Idle,
			Running
		}

		fn main() : i32 {
            var b : [4]State = undefined;
			var c = State.Running;
			b[0] = .Idle;
			b[1] = State.Running;
			b[2] = c;
			b[3] = b[1];
            return b[0] as i32;
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(StaticArrayTypecheckAndIndexing) {
	const char* source = R"(
		fn main() : i32 {
			var d : [4]i32 = undefined;
			d[0] = 40;
			d[1] = 2;
			return d[0] + d[1];
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(ArrayLiteralInfersFixedArray) {
	const char* source = R"(
		fn main() : i32 {
			var values = [1, 2, 3];
			return values[0] + values[2];
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(ArrayLiteralChecksExpectedFixedArrayType) {
	const char* source = R"(
		fn main() : i32 {
			var values : [3]i32 = [1, 2, 3];
			return values[1];
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(ArrayLiteralConvertsToSlice) {
	const char* source = R"(
		fn main() : i32 {
			var values : []i32 = [1, 2, 3];
			return values[2];
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(GlobalStructSliceLiteralRetainsNestedStringSlices) {
	const char* source = R"(
		struct TowerType {
			model : []const u8;
			weapon : []const u8;
			range : f32;
			damage : f32;
			fire_rate : f32;
			ammo : []const u8;
			speed : f32;
			rotation_speed : f32;
			cost : i32;
		}

		const TOWERS : []TowerType = [
			{"tower_defense/models/tower-round-build-c.fbx", "tower_defense/models/weapon-cannon.fbx", 10, 20, 1, "tower_defense/models/weapon-ammo-cannonball.fbx", 5, 1, 100},
			{"tower_defense/models/tower-round-build-a.fbx", "tower_defense/models/weapon-turret.fbx", 12, 25, 0.8, "tower_defense/models/weapon-ammo-bullet.fbx", 8, 2, 150}
		];

		fn main() : i32 {
			const tower = TOWERS[1];
			return tower.model[0] as i32
				+ tower.weapon[21] as i32
				+ tower.ammo[21] as i32
				+ tower.cost;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	// 't' + 'w' + 'w' + 150
	EXPECT_EQ(504, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(GlobalSliceInitializerRetainsReturnedArray) {
	const char* source = R"(
		fn makeValues() : [3]i32 {
			return [10, 20, 12];
		}

		const values : []i32 = makeValues();

		fn main() : i32 {
			return values[0] + values[1] + values[2];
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

TEST(ArrayLiteralInfersNestedArrays) {
	const char* source = R"(
		fn main() : i32 {
			var values = [[1, 2], [3, 4]];
			return values[0][1] + values[1][0];
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(ArrayLiteralCanInitializeComptimeArray) {
	const char* source = R"(
		comptime values : [3]i32 = [1, 2, 3];
		fn main() : i32 {
			return values[0] + values[2];
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(ArrayLiteralCanBePassedAsSlice) {
	const char* source = R"(
		fn first(values : []i32) : i32 { return values[0]; }
		fn main() : i32 { return first([7, 8, 9]); }
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(ArrayLiteralAllowsExpectedElementConversion) {
	const char* source = R"(
		fn main() : f32 {
			var values : [2]f32 = [1, 2];
			return values[0] + values[1];
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(ArrayLiteralRejectsWrongFixedArrayLength) {
	const char* source = R"(
		fn main() : void {
			var values : [2]i32 = [1, 2, 3];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(ArrayLiteralRejectsIncompatibleElement) {
	const char* source = R"(
		fn main() : void {
			var values : [2]i32 = [1, "bad"];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(ArrayLiteralRejectsEmptyLiteral) {
	const char* source = R"(
		fn main() : void {
			var values = [];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(StaticArrayConstantIndexOutOfRangeFails) {
	const char* source = R"(
		fn main() : void {
			var d : [4]i32 = undefined;
			d[99] = 1;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(StaticArrayNegativeSizeFails) {
	const char* source = R"(
		fn main() : void {
			var d : [-1]i32 = undefined;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(StaticArrayZeroSizeFails) {
	const char* source = R"(
		fn main() : void {
			var d : [0]i32 = undefined;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(PostfixArraySyntaxFails) {
	const char* source = R"(
		fn main() : void {
			var d : i32[4] = undefined;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(IndexMustBeInteger) {
	const char* source = R"(
		fn main() : void {
			var d : [4]i32 = undefined;
			d[1.5] = 1;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(StaticArrayDifferentSizesDoNotTypecheck) {
	const char* source = R"(
		fn main() : void {
			var a : [4]i32 = undefined;
			var b : [8]i32 = undefined;
			a = b;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(IndexingRequiresArrayTypeFails) {
	const char* source = R"(
		fn main() : void {
			const x : i32 = 1;
			const y = x[0];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(IndexingWithMultipleArgumentsFails) {
	const char* source = R"(
		fn main() : void {
			var values : [4]i32 = undefined;
			const x = values[0, 1];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(MethodCallOnArrayElement) {
	const char* source = R"(
		struct Vec2 {
			x : f32;
			y : f32;
		};

		fn foo(v : Vec2) : void {}

		fn main(v : i32) : f32 {
			var a : [4]Vec2 = undefined;
			a[0] = Vec2 { 0, 0 };
			a[0].foo();
			return a[0].x;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(BytecodeStaticSizedArrayLocal) {
	const char* source = R"(
		fn main() : i32 {
			var values : [3]i32 = undefined;
			return 42;
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode* bytecode = ex_bytecode_compile(module, &module_host, nullptr);
	EXPECT_TRUE(bytecode != nullptr);

	CAPI_END(module);
	return true;
}

TEST(BytecodeStaticSizedArrayIndexing) {
	const char* source = R"(
		fn main() : i32 {
			var values : [3]i32 = undefined;
			values[0] = 20;
			values[1] = 22;
			return values[0] + values[1];
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode* bytecode = ex_bytecode_compile(module, &module_host, nullptr);
	EXPECT_TRUE(bytecode != nullptr);

	CAPI_END(module);
	return true;
}

TEST(BytecodeGlobalStructArrayFieldDynamicIndexing) {
	const char* source = R"(
		struct Storage {
			values : [4]i32;
		}

		var storage : Storage = undefined;

		fn main() : i32 {
			for i in 0..4 {
				storage.values[i] = i + 10;
			}
			return storage.values[0] + storage.values[1] + storage.values[2] + storage.values[3];
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode* bytecode = ex_bytecode_compile(module, &module_host, nullptr);
	EXPECT_TRUE(bytecode != nullptr);
	ex_runtime* runtime = ex_runtime_create(bytecode, nullptr, nullptr);
	EXPECT_TRUE(runtime != nullptr);

	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(46, ex_task_to_i32(runtime, -1));

	test_runtime_destroy(runtime);
	ex_bytecode_destroy(bytecode);
	CAPI_END(module);
	return true;
}

TEST(BytecodeGlobalStructArrayFieldEntitySizedIndexing) {
	const char* source = R"(
		struct Entity {
			index : i32;
			world : cptr;
		}

		struct Piece {
			entities : [4]Entity;
		}

		var piece : Piece = undefined;

		fn make_entity(index : i32) : Entity {
			return Entity { index, null };
		}

		fn main() : i32 {
			for i in 0..4 {
				piece.entities[i] = make_entity(i);
			}
			return piece.entities[0].index + piece.entities[1].index + piece.entities[2].index + piece.entities[3].index;
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode* bytecode = ex_bytecode_compile(module, &module_host, nullptr);
	EXPECT_TRUE(bytecode != nullptr);
	ex_runtime* runtime = ex_runtime_create(bytecode, nullptr, nullptr);
	EXPECT_TRUE(runtime != nullptr);

	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(6, ex_task_to_i32(runtime, -1));

	test_runtime_destroy(runtime);
	ex_bytecode_destroy(bytecode);
	CAPI_END(module);
	return true;
}

TEST(BytecodeTemporaryArrayIndexing) {
	const char* source = R"(
		fn make() : [3]i32 {
			var values : [3]i32 = undefined;
			values[0] = 10;
			values[1] = 32;
			values[2] = 99;
			return values;
		}

		fn main() : i32 {
			return make()[1];
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode* bytecode = ex_bytecode_compile(module, &module_host, nullptr);
	EXPECT_TRUE(bytecode != nullptr);

	ex_runtime* runtime = ex_runtime_create(bytecode, nullptr, nullptr);
	EXPECT_TRUE(runtime != nullptr);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(32, ex_task_to_i32(runtime, -1));

	test_runtime_destroy(runtime);
	ex_bytecode_destroy(bytecode);
	CAPI_END(module);
	return true;
}

TEST(BytecodeCompoundAssignArrayIndexEvaluatedOnce) {
	const char* source = R"(
		var hits : i32 = 0;

		fn idx() : i32 {
			hits += 1;
			return 1;
		}

		fn main() : i32 {
			var values : [3]i32 = undefined;
			values[1] = 41;
			values[idx()] += 1;
			return hits * 100 + values[1];
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode* bytecode = ex_bytecode_compile(module, &module_host, nullptr);
	EXPECT_TRUE(bytecode != nullptr);

	CAPI_END(module);
	return true;
}

TEST(BytecodeUndefinedArrayArgumentUsesFullByteSize) {
	const char* source = R"(
		fn consume(values : [3]i32) : void {}

		fn main() : i32 {
			var poison : i32 = 123;
			consume(undefined);
			return poison;
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode* bytecode = ex_bytecode_compile(module, &module_host, nullptr);
	EXPECT_TRUE(bytecode != nullptr);

	ex_runtime* runtime = ex_runtime_create(bytecode, nullptr, nullptr);
	EXPECT_TRUE(runtime != nullptr);

	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(123, ex_task_to_i32(runtime, -1));

	test_runtime_destroy(runtime);
	ex_bytecode_destroy(bytecode);
	CAPI_END(module);
	return true;
}

TEST(BytecodePointerParameterArrayCall) {
	const char* source = R"(
		fn bump(value : *i32) : void {
			value.* += 2;
		}

		fn main() : i32 {
			var values : [3]i32 = undefined;
			values[0] = 20;
			values[1] = 20;
			bump(&values[1]);
			return values[0] + values[1];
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

TEST(NullableIndexingRequiresNullCheckFails) {
	const char* source = R"(
		fn main() : void {
			var values : ?[4]i32 = undefined;
			const x = values[0];
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(StructStaticArrayTypechecks) {
	const char* source = R"(
		struct Pair {
			a : i32;
			b : i32;
		}

		fn main() : void {
			var pairs : [3]Pair = undefined;
			pairs[0] = Pair { 1, 2 };
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(MultiDimensionalStaticArrayDeclaration) {
	const char* source = R"(
		fn main() : void {
			var matrix : [2][3]i32 = undefined;
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(MultiDimensionalStaticArrayIndexing) {
	const char* source = R"(
		fn main() : i32 {
			var matrix : [2][3]i32 = undefined;
			matrix[0][0] = 10;
			matrix[0][1] = 20;
			matrix[1][2] = 30;
			return matrix[0][0] + matrix[0][1] + matrix[1][2];
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(BytecodeMultiDimensionalStaticArrayIndexing) {
	const char* source = R"(
		fn main() : i32 {
			var matrix : [2][3]i32 = undefined;
			matrix[0][0] = 10;
			matrix[0][1] = 20;
			matrix[1][2] = 30;
			return matrix[0][0] + matrix[0][1] + matrix[1][2];
		}
	)";

	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	ex_bytecode* bytecode = ex_bytecode_compile(module, &module_host, nullptr);
	EXPECT_TRUE(bytecode != nullptr);

	ex_runtime* runtime = ex_runtime_create(bytecode, nullptr, nullptr);
	EXPECT_TRUE(runtime != nullptr);

	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(60, ex_task_to_i32(runtime, -1));

	test_runtime_destroy(runtime);
	ex_bytecode_destroy(bytecode);
	CAPI_END(module);
	return true;
}

TEST(ThreeDimensionalStaticArray) {
	const char* source = R"(
		fn main() : i32 {
			var cube : [2][2][2]i32 = undefined;
			cube[0][0][0] = 1;
			cube[1][1][1] = 8;
			return cube[0][0][0] + cube[1][1][1];
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(BytecodeFourDimensionalStaticArrayIndexing) {
	const char* source = R"(
		fn main() : i32 {
			var values : [2][2][2][2]i32 = undefined;
			var a : i32 = 1;
			var b : i32 = 0;
			var c : i32 = 1;
			var d : i32 = 0;
			values[a][b][c][d] = 42;
			return values[a][b][c][d];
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

TEST(MultiDimensionalArrayOutOfBoundsInnerDimensionFails) {
	const char* source = R"(
		fn main() : void {
			var matrix : [2][3]i32 = undefined;
			matrix[0][5] = 1;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(MultiDimensionalArrayOutOfBoundsOuterDimensionFails) {
	const char* source = R"(
		fn main() : void {
			var matrix : [2][3]i32 = undefined;
			matrix[3][0] = 1;
		}
	)";
	EXPECT_COMPILE_FAIL(source);
	return true;
}

TEST(ArrayOfNullableInt) {
	const char* source = R"(
		fn main() : void {
			var values : [4]?i32 = undefined;
			values[0] = 42;
			values[1] = null;
			if const x = values[0] {
			}
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(SliceOfNullableArray) {
	const char* source = R"(
		fn main() : void {
			var arrays : []?[3]i32 = undefined;
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(SliceOfNullableArrayOfNullableInt) {
	const char* source = R"(
		fn main() : void {
			var values : []?[3]?i32 = undefined;
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(NullableSliceOfArray) {
	const char* source = R"(
		fn main() : void {
			var arrays : ?[][3]i32 = undefined;
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(ArrayOfSliceOfNullableInt) {
	const char* source = R"(
		fn main() : void {
			var values : [4][]?i32 = undefined;
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(MultiDimensionalArrayOfNullableInt) {
	const char* source = R"(
		fn main() : void {
			var matrix : [2][3]?i32 = undefined;
			matrix[0][1] = 42;
			matrix[1][2] = null;
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

TEST(ArrayOfNullableArrays) {
	const char* source = R"(
		fn main() : void {
			var arrays : [3]?[2]i32 = undefined;
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}


TEST(ArrayLiteralForms) {
	const char* source = R"(
		fn foo(a : $T, b : $R) : void {}
		struct Value { value : i32; }

		fn main() : void {
			var a1 : [3]i32 = ([1, 2, 3]);
			var a2 : [3]i32 = [1, 2, 3];
			var nested = [[1]];
			foo([1, 2, 3], [4, 5, 6]);
			for value in [Value { 1 }, Value { 2 }] {}
		}
	)";
	EXPECT_COMPILE(source);
	return true;
}

// `.length` of an array is comptime-known, so the checker stores a comptime value on the
// member expression. Its type must be usable by the bytecode compiler, which reads
// `comptime_value.type` to pick the value kind.
TEST(ArrayLengthRuntime) {
	const char* source = R"(
		fn main() : i32 {
			var values : [3]i32 = [1, 2, 3];
			return values.length as i32;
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

// The result type is isize, so narrowing to i32 has to emit a conversion.
TEST(ArrayLengthNarrowedToI32Runtime) {
	const char* source = R"(
		fn main() : i32 {
			var values : [3]i32 = [1, 2, 3];
			var count : i32 = values.length as i32;
			return count * 10 + values[0];
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(31, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(ArrayLengthInArithmeticRuntime) {
	const char* source = R"(
		fn main() : i32 {
			var values : [4]i32 = [1, 2, 3, 4];
			var total : isize = values.length + values.length;
			return total as i32;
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


// Iterating an rvalue array (a literal or a call result) used to read garbage: the element address was built from the rvalue itself.
TEST(ForOverArrayRvalue) {
	const char* source = R"(
		fn len(s : []const u8) : i32 { return s.length as i32; }
		fn arr() : [3]i32 { return [4, 5, 6]; }
		fn main() : i32 {
			var total : i32 = 0;
			for id in ["topbar", "nav", "crewbar"] { total += len(id); }      // 6 + 3 + 7
			for v in arr() { total += v; }                                    // 15
			for i, v in [10, 20] { total += v + (i as i32); }                 // 31
			return total;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(16 + 15 + 31, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}


// an index that is an untyped constant expression (comptime N - 1) used to reach the bytecode emitter still untyped: arithmeticKindIndex asserted.
// It must also run: the folded index has to be the right value, not just compile
TEST(ArrayIndexedByUntypedConstantExpression) {
	const char* source = R"(
		comptime N = 4;
		var g : [N]i32 = zero;
		var h : [N]f32 = zero;

		fn main() : i32 {
			g[N - 1] = 40;
			h[N - 2] = 2.0;
			var local : [N]i32 = zero;
			local[N - 1] = 3;
			const s : []i32 = g[0:N];
			return g[N - 1] + s[N - 1] / 40 + (h[N - 2] as i32) + local[N - 1] * 100;
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));

	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(343, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

// A global's array size is evaluated before its expression is type-checked, so `.length`
// cannot rely on the resolved type of the expression it is applied to.
TEST(ArraySizeFromReflectionSequenceLength) {
	const char* source = R"(
		enum Kind : i32 { A, B, C }
		var g : [Kind::values.length]i32 = zero;
		fn main() : i32 { return g.length as i32; }
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(3, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(ArraySizeFromBoundReflectionSequenceLength) {
	const char* source = R"(
		enum Kind : i32 { A, B, C, D }
		comptime ALL = Kind::values;
		var g : [ALL.length]i32 = zero;
		fn main() : i32 { return g.length as i32; }
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(4, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(ArraySizeFromComptimeArrayAndStringLength) {
	const char* source = R"(
		comptime VALUES = [1, 2, 3];
		comptime NAME = "lumix";
		struct S {
			a : [VALUES.length]i32;
			b : [NAME.length]i32;
		}
		fn main() : i32 {
			var s : S = zero;
			return (s.a.length as i32) * 10 + (s.b.length as i32);
		}
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(35, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(ArraySizeFromLengthInsideFunction) {
	const char* source = R"(
		enum Kind : i32 { A, B }
		fn main() : i32 {
			var local : [Kind::values.length]i32 = zero;
			return local.length as i32;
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

// `length` stays an ordinary name for enum members.
TEST(ArraySizeFromEnumMemberNamedLength) {
	const char* source = R"(
		enum Size : i32 { length = 5 }
		var g : [Size.length as i32]i32 = zero;
		fn main() : i32 { return g.length as i32; }
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(5, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}

TEST(ArraySizeFromLengthOfUnknownNameFails) {
	EXPECT_COMPILE_FAIL(R"(
		var g : [MISSING.length]i32 = zero;
	)");
	return true;
}

TEST(ArraySizeFromReflectedLengthInTemplate) {
	const char* source = R"(
		enum Two : i32 { A, B }
		enum Three : i32 { A, B, C }
		fn count(value : $T) : i32 {
			var local : [T::values.length]i32 = zero;
			return local.length as i32;
		}
		fn main() : i32 { return count(Two.A) * 10 + count(Three.A); }
	)";
	CAPI_BEGIN(module, diagnostics);
	EXPECT_TRUE(ex_module_compile(module, toLs(source), makeStringView(__func__), nullptr, nullptr));
	CAPI_RUNTIME(module, runtime);
	EXPECT_EQ(EX_CALL_RESULT_OK, test_call(runtime, toLs("main")));
	EXPECT_EQ(23, ex_task_to_i32(runtime, -1));
	CAPI_END(module);
	return true;
}
