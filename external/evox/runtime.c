#include "bytecode.h"
#include "jit.h"
#include "platform.h"

 // TODO lot of silent failures here, should be handled better

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include <string.h>

#if defined(_MSC_VER)
	#define EX_FORCE_INLINE __forceinline
#elif defined(__GNUC__) || defined(__clang__)
	#define EX_FORCE_INLINE inline __attribute__((always_inline))
#else
	#define EX_FORCE_INLINE inline
#endif

typedef struct ex_string_box {
	ex_string_view value;
} ex_string_box;

typedef struct ex_runtime_slice {
	const void* data;
	i64 length;
} ex_runtime_slice;

static void* runtime_allocate_host(ex_host* host, size_t size, size_t align) {
	if (host->allocator.allocate) return host->allocator.allocate(host->allocator.user_data, size, align);
	return ex_platform_allocate(size, align);
}

static void runtime_deallocate_host(ex_host* host, void* ptr) {
	if (!ptr) return;
	if (host->allocator.allocate) {
		if (host->allocator.deallocate) host->allocator.deallocate(host->allocator.user_data, ptr);
	} else {
		ex_platform_deallocate(ptr);
	}
}

ex_string_view ex_arg_read_string(ex_call_frame* frame) {
	ex_runtime_slice slice = {NULL, 0};
	memcpy(&slice, frame->args, sizeof(slice));
	frame->args += sizeof(slice);
	return (ex_string_view){(const char*)slice.data, slice.length};
}

// Content equality for slice values. Floats are compared element-wise because
// NaN is not equal to itself and +0.0 equals -0.0 despite differing bits; every
// other element kind the compiler admits here is an integral scalar whose bytes
// carry no padding, so those go through memcmp.
static int runtime_slice_equal(ex_runtime_slice a, ex_runtime_slice b, u32 element_size, ex_type_kind element_kind) {
	if (a.length != b.length) return 0;
	if (a.length == 0) return 1;
	if (!a.data || !b.data) return 0;
	if (a.data == b.data) return 1;
	if (element_kind == EX_TYPE_F32) {
		for (i64 i = 0; i < a.length; ++i) {
			f32 lhs, rhs;
			memcpy(&lhs, (const u8*)a.data + i * sizeof(f32), sizeof(lhs));
			memcpy(&rhs, (const u8*)b.data + i * sizeof(f32), sizeof(rhs));
			if (!(lhs == rhs)) return 0;
		}
		return 1;
	}
	if (element_kind == EX_TYPE_F64) {
		for (i64 i = 0; i < a.length; ++i) {
			f64 lhs, rhs;
			memcpy(&lhs, (const u8*)a.data + i * sizeof(f64), sizeof(lhs));
			memcpy(&rhs, (const u8*)b.data + i * sizeof(f64), sizeof(rhs));
			if (!(lhs == rhs)) return 0;
		}
		return 1;
	}
	return memcmp(a.data, b.data, (size_t)a.length * element_size) == 0;
}

#define EX_STACK_CAPACITY_BYTES (65536u * 8u)

static const ex_function_bc* runtime_find_function_by_name(const ex_bytecode* bytecode, ex_string_view name, i32* out_index) {
	if (!bytecode) return NULL;
	for (u32 i = 1; i < bytecode->function_count; ++i) { // 0 is the reserved invalid function
		const ex_string_view function_name = bytecode->functions[i].name;
		if (function_name.length != name.length) continue;
		bool equal = true;
		for (i64 j = 0; j < name.length; ++j) {
			if (function_name.begin[j] != name.begin[j]) {
				equal = false;
				break;
			}
		}
		if (equal) {
			if (out_index) *out_index = (i32)i;
			return &bytecode->functions[i];
		}
	}
	return NULL;
}

#define EX_STRING_RING_BYTES (65536u)
#define EX_INITIAL_CALL_STACK_CAPACITY (64u)

void ex_result_string(ex_runtime* runtime, ex_call_frame* frame, ex_string_view value) {
	static const char empty[] = "";
	const i64 size = value.begin ? value.length : 0;
	const char* result_ptr = empty;
	if (size > 0) {
		const u64 needed = (u64)size + 1u;
		char* copy = NULL;
		if (needed <= EX_STRING_RING_BYTES) {
			if (!runtime->string_ring) {
				runtime->string_ring = (u8*)runtime_allocate_host(runtime->host, EX_STRING_RING_BYTES, 1u);
				runtime->string_ring_size = runtime->string_ring ? EX_STRING_RING_BYTES : 0u;
				runtime->string_ring_cursor = 0u;
			}
			if (runtime->string_ring) {
				if (runtime->string_ring_cursor + (u32)needed > runtime->string_ring_size) {
					runtime->string_ring_cursor = 0u;
				}
				copy = (char*)(runtime->string_ring + runtime->string_ring_cursor);
				runtime->string_ring_cursor += (u32)needed;
			}
		}
		if (!copy) {
			copy = (char*)runtime->arena->allocate(runtime->arena->user_data, (size_t)needed, 1u);
			if (!copy) return;
		}
		memcpy(copy, value.begin, (size_t)size);
		copy[size] = '\0';
		result_ptr = copy;
	}

	ex_runtime_slice slice = {result_ptr, size};
	memcpy(frame->result, &slice, sizeof(slice));
	frame->result += sizeof(slice);
}

static int runtime_string_equals_cstr(ex_string_view value, const char* cstr) {
	for (i64 i = 0; i < value.length; ++i) {
		if (cstr[i] == '\0' || value.begin[i] != cstr[i]) return 0;
	}
	return cstr[value.length] == '\0';
}

static void runtime_native_sin_f32(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f32, value); EX_TYPED_RESULT(frame, f32, sinf(value)); }
static void runtime_native_cos_f32(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f32, value); EX_TYPED_RESULT(frame, f32, cosf(value)); }
static void runtime_native_sqrt_f32(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f32, value); EX_TYPED_RESULT(frame, f32, sqrtf(value)); }
static void runtime_native_sin_f64(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f64, value); EX_TYPED_RESULT(frame, f64, sin(value)); }
static void runtime_native_cos_f64(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f64, value); EX_TYPED_RESULT(frame, f64, cos(value)); }
static void runtime_native_sqrt_f64(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f64, value); EX_TYPED_RESULT(frame, f64, sqrt(value)); }
static void runtime_native_pow_f32(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f32, base); EX_ARG(frame, f32, exponent); EX_TYPED_RESULT(frame, f32, powf(base, exponent)); }
static void runtime_native_pow_f64(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f64, base); EX_ARG(frame, f64, exponent); EX_TYPED_RESULT(frame, f64, pow(base, exponent)); }
static void runtime_native_atan2_f32(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f32, y); EX_ARG(frame, f32, x); EX_TYPED_RESULT(frame, f32, atan2f(y, x)); }
static void runtime_native_atan2_f64(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f64, y); EX_ARG(frame, f64, x); EX_TYPED_RESULT(frame, f64, atan2(y, x)); }
static void runtime_native_floor_f32(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f32, value); EX_TYPED_RESULT(frame, f32, floorf(value)); }
static void runtime_native_floor_f64(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f64, value); EX_TYPED_RESULT(frame, f64, floor(value)); }
static void runtime_native_ceil_f32(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f32, value); EX_TYPED_RESULT(frame, f32, ceilf(value)); }
static void runtime_native_ceil_f64(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f64, value); EX_TYPED_RESULT(frame, f64, ceil(value)); }
static void runtime_native_round_f32(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f32, value); EX_TYPED_RESULT(frame, f32, roundf(value)); }
static void runtime_native_round_f64(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f64, value); EX_TYPED_RESULT(frame, f64, round(value)); }
static void runtime_native_abs_f32(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f32, value); EX_TYPED_RESULT(frame, f32, fabsf(value)); }
static void runtime_native_abs_f64(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f64, value); EX_TYPED_RESULT(frame, f64, fabs(value)); }
static void runtime_native_tan_f32(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f32, value); EX_TYPED_RESULT(frame, f32, tanf(value)); }
static void runtime_native_tan_f64(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f64, value); EX_TYPED_RESULT(frame, f64, tan(value)); }
static void runtime_native_asin_f32(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f32, value); EX_TYPED_RESULT(frame, f32, asinf(value)); }
static void runtime_native_asin_f64(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f64, value); EX_TYPED_RESULT(frame, f64, asin(value)); }
static void runtime_native_acos_f32(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f32, value); EX_TYPED_RESULT(frame, f32, acosf(value)); }
static void runtime_native_acos_f64(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f64, value); EX_TYPED_RESULT(frame, f64, acos(value)); }
static void runtime_native_atan_f32(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f32, value); EX_TYPED_RESULT(frame, f32, atanf(value)); }
static void runtime_native_atan_f64(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f64, value); EX_TYPED_RESULT(frame, f64, atan(value)); }
static void runtime_native_exp_f32(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f32, value); EX_TYPED_RESULT(frame, f32, expf(value)); }
static void runtime_native_exp_f64(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f64, value); EX_TYPED_RESULT(frame, f64, exp(value)); }
static void runtime_native_log_f32(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f32, value); EX_TYPED_RESULT(frame, f32, logf(value)); }
static void runtime_native_log_f64(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f64, value); EX_TYPED_RESULT(frame, f64, log(value)); }
static void runtime_native_hypot_f32(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f32, a); EX_ARG(frame, f32, b); EX_TYPED_RESULT(frame, f32, hypotf(a, b)); }
static void runtime_native_hypot_f64(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f64, a); EX_ARG(frame, f64, b); EX_TYPED_RESULT(frame, f64, hypot(a, b)); }
static void runtime_native_fmod_f32(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f32, a); EX_ARG(frame, f32, b); EX_TYPED_RESULT(frame, f32, fmodf(a, b)); }
static void runtime_native_fmod_f64(ex_runtime* runtime, ex_call_frame frame) { (void)runtime; EX_ARG(frame, f64, a); EX_ARG(frame, f64, b); EX_TYPED_RESULT(frame, f64, fmod(a, b)); }

/* std:random seedEntropy() : u32. A non-zero value that differs from run to run: the wall clock, the CPU time, a counter and an address,
   mixed by splitmix64. Not for cryptography. */
static void runtime_native_seed_entropy(ex_runtime* runtime, ex_call_frame frame) {
	static u64 counter = 0;
	u64 z = (u64)time(NULL) * 0x9E3779B97F4A7C15ull;
	z ^= (u64)clock() << 20;
	z ^= (u64)(uintptr_t)runtime;
	z += (++counter) * 0xBF58476D1CE4E5B9ull;
	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
	z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
	z ^= z >> 31;
	u32 value = (u32)(z ^ (z >> 32));
	if (value == 0u) value = 1u;
	EX_TYPED_RESULT(frame, u32, value);
}

/* std:mem alloc(size, align) : byte[]. Allocates `size` bytes of heap memory. */
static void runtime_native_alloc(ex_runtime* runtime, ex_call_frame frame) {
	(void)runtime;
	EX_ARG(frame, i64, size);
	EX_ARG(frame, i64, align);
	void* ptr = size > 0 ? runtime_allocate_host(runtime->host, (size_t)size, (size_t)align) : NULL;
	i64 actual = ptr ? size : 0;
	memcpy(frame.result, &ptr, sizeof(ptr));
	memcpy(frame.result + sizeof(ptr), &actual, sizeof(actual));
}

/* std:mem free(memory : byte[]) : void. */
static void runtime_native_free(ex_runtime* runtime, ex_call_frame frame) {
	(void)runtime;
	EX_ARG(frame, void*, ptr);
	EX_ARG(frame, i64, size);
	(void)size;
	runtime_deallocate_host(runtime->host, ptr);
}

static void runtime_bind_builtin_callbacks(ex_runtime* runtime) {
	// The compiler marks only extern functions from std:math, std:mem and std:random as
	// builtins, so checking is_builtin_native here excludes same-named user
	// functions from other units.
	for (u32 i = 0; i < runtime->bytecode->function_count; ++i) {
		const ex_function_bc* fn = &runtime->bytecode->functions[i];
		if (fn->kind != EX_FUNCTION_NATIVE || !fn->is_builtin_native) continue;
		if (runtime_string_equals_cstr(fn->name, "sin")) runtime->native_callbacks[i] = &runtime_native_sin_f32;
		else if (runtime_string_equals_cstr(fn->name, "cos")) runtime->native_callbacks[i] = &runtime_native_cos_f32;
		else if (runtime_string_equals_cstr(fn->name, "sqrt")) runtime->native_callbacks[i] = &runtime_native_sqrt_f32;
		else if (runtime_string_equals_cstr(fn->name, "sin_f64")) runtime->native_callbacks[i] = &runtime_native_sin_f64;
		else if (runtime_string_equals_cstr(fn->name, "cos_f64")) runtime->native_callbacks[i] = &runtime_native_cos_f64;
		else if (runtime_string_equals_cstr(fn->name, "sqrt_f64")) runtime->native_callbacks[i] = &runtime_native_sqrt_f64;
		else if (runtime_string_equals_cstr(fn->name, "pow")) runtime->native_callbacks[i] = &runtime_native_pow_f32;
		else if (runtime_string_equals_cstr(fn->name, "pow_f64")) runtime->native_callbacks[i] = &runtime_native_pow_f64;
		else if (runtime_string_equals_cstr(fn->name, "atan2")) runtime->native_callbacks[i] = &runtime_native_atan2_f32;
		else if (runtime_string_equals_cstr(fn->name, "atan2_f64")) runtime->native_callbacks[i] = &runtime_native_atan2_f64;
		else if (runtime_string_equals_cstr(fn->name, "floor")) runtime->native_callbacks[i] = &runtime_native_floor_f32;
		else if (runtime_string_equals_cstr(fn->name, "floor_f64")) runtime->native_callbacks[i] = &runtime_native_floor_f64;
		else if (runtime_string_equals_cstr(fn->name, "ceil")) runtime->native_callbacks[i] = &runtime_native_ceil_f32;
		else if (runtime_string_equals_cstr(fn->name, "ceil_f64")) runtime->native_callbacks[i] = &runtime_native_ceil_f64;
		else if (runtime_string_equals_cstr(fn->name, "round")) runtime->native_callbacks[i] = &runtime_native_round_f32;
		else if (runtime_string_equals_cstr(fn->name, "round_f64")) runtime->native_callbacks[i] = &runtime_native_round_f64;
		else if (runtime_string_equals_cstr(fn->name, "abs")) runtime->native_callbacks[i] = &runtime_native_abs_f32;
		else if (runtime_string_equals_cstr(fn->name, "abs_f64")) runtime->native_callbacks[i] = &runtime_native_abs_f64;
		else if (runtime_string_equals_cstr(fn->name, "tan")) runtime->native_callbacks[i] = &runtime_native_tan_f32;
		else if (runtime_string_equals_cstr(fn->name, "tan_f64")) runtime->native_callbacks[i] = &runtime_native_tan_f64;
		else if (runtime_string_equals_cstr(fn->name, "asin")) runtime->native_callbacks[i] = &runtime_native_asin_f32;
		else if (runtime_string_equals_cstr(fn->name, "asin_f64")) runtime->native_callbacks[i] = &runtime_native_asin_f64;
		else if (runtime_string_equals_cstr(fn->name, "acos")) runtime->native_callbacks[i] = &runtime_native_acos_f32;
		else if (runtime_string_equals_cstr(fn->name, "acos_f64")) runtime->native_callbacks[i] = &runtime_native_acos_f64;
		else if (runtime_string_equals_cstr(fn->name, "atan")) runtime->native_callbacks[i] = &runtime_native_atan_f32;
		else if (runtime_string_equals_cstr(fn->name, "atan_f64")) runtime->native_callbacks[i] = &runtime_native_atan_f64;
		else if (runtime_string_equals_cstr(fn->name, "exp")) runtime->native_callbacks[i] = &runtime_native_exp_f32;
		else if (runtime_string_equals_cstr(fn->name, "exp_f64")) runtime->native_callbacks[i] = &runtime_native_exp_f64;
		else if (runtime_string_equals_cstr(fn->name, "log")) runtime->native_callbacks[i] = &runtime_native_log_f32;
		else if (runtime_string_equals_cstr(fn->name, "log_f64")) runtime->native_callbacks[i] = &runtime_native_log_f64;
		else if (runtime_string_equals_cstr(fn->name, "hypot")) runtime->native_callbacks[i] = &runtime_native_hypot_f32;
		else if (runtime_string_equals_cstr(fn->name, "hypot_f64")) runtime->native_callbacks[i] = &runtime_native_hypot_f64;
		else if (runtime_string_equals_cstr(fn->name, "fmod")) runtime->native_callbacks[i] = &runtime_native_fmod_f32;
		else if (runtime_string_equals_cstr(fn->name, "fmod_f64")) runtime->native_callbacks[i] = &runtime_native_fmod_f64;
		else if (runtime_string_equals_cstr(fn->name, "seedEntropy")) runtime->native_callbacks[i] = &runtime_native_seed_entropy;
		else if (runtime_string_equals_cstr(fn->name, "alloc")) runtime->native_callbacks[i] = &runtime_native_alloc;
		else if (runtime_string_equals_cstr(fn->name, "free")) runtime->native_callbacks[i] = &runtime_native_free;
	}
}

static bool runtime_has_source_map_offset(const ex_function_bc* fn, u32 code_offset) {
	if (!fn) return false;
	u32 lo = 0u;
	u32 hi = fn->source_map_count;
	while (lo < hi) {
		const u32 mid = lo + ((hi - lo) >> 1);
		const u32 off = fn->source_map[mid].code_offset;
		if (off == code_offset) return true;
		if (off < code_offset) lo = mid + 1u;
		else hi = mid;
	}
	return false;
}

// Resolves the source location active at `code_offset` (the instruction about to
// execute) in `fn`, for the debug event reported at a suspend point. Mirrors
// debugger.c's runtime_source_at, which serves the same lookup for
// ex_debug_frame_location; kept separate since the two files are independent
// translation units and this is a handful of lines.
static bool runtime_debug_frame_location(const ex_bytecode* bytecode, const ex_function_bc* fn, u32 code_offset, ex_debug_location* out_location) {
	if (!fn || fn->source_map_count == 0u) return false;
	u32 lo = 0u;
	u32 hi = fn->source_map_count;
	while (lo < hi) {
		const u32 mid = lo + ((hi - lo) >> 1);
		if (fn->source_map[mid].code_offset <= code_offset) lo = mid + 1u;
		else hi = mid;
	}
	if (lo == 0u) return false;
	const ex_bytecode_source_map_entry* result = &fn->source_map[lo - 1u];
	if (!bytecode || result->location_index >= bytecode->location_count) return false;
	const ex_bytecode_location* loc = &bytecode->locations[result->location_index];
	out_location->source_name = bytecode->units[loc->unit_index].source_name;
	out_location->line = loc->line;
	out_location->column = loc->column;
	return true;
}

static void runtime_report_error(const ex_task* task, const ex_function_bc* function, const u8* ip, ex_string_view message) {
	if (!task->host->print) return;
	ex_debug_location location;
	if (runtime_debug_frame_location(task->bytecode, function, (u32)(ip - function->code), &location) && location.source_name.begin) {
		static const char separator[] = ": ";
		char line_buffer[10];
		char* line = line_buffer + sizeof(line_buffer);
		u32 line_number = location.line;
		do {
			*--line = (char)('0' + line_number % 10u);
			line_number /= 10u;
		} while (line_number != 0u);
		task->host->print(task->host->diagnostics_userdata, location.source_name);
		task->host->print(task->host->diagnostics_userdata, (ex_string_view){separator, 1u});
		task->host->print(task->host->diagnostics_userdata, (ex_string_view){line, line_buffer + sizeof(line_buffer) - line});
		task->host->print(task->host->diagnostics_userdata, (ex_string_view){separator + 1u, sizeof(separator) - 2u});
	}
	static const char newline[] = "\n";
	task->host->print(task->host->diagnostics_userdata, message);
	task->host->print(task->host->diagnostics_userdata, (ex_string_view){newline, sizeof(newline) - 1u});
}

static const ex_bytecode_breakpoint* runtime_find_breakpoint(const ex_bytecode* bytecode, const u8* code) {
	for (u32 i = 0; i < bytecode->breakpoint_count; ++i) {
		const ex_bytecode_breakpoint* breakpoint = &bytecode->breakpoints[i];
		if (breakpoint->code == code) return breakpoint;
	}
	return NULL;
}

static bool runtime_grow_call_stack(ex_task* task, u32 min_capacity) {
	const u32 max_cap = EX_MAX_CALL_DEPTH + 1u;
	if (min_capacity > max_cap) return false;
	if (task->call_stack_capacity >= min_capacity) return true;
	u32 new_cap = task->call_stack_capacity == 0u ? EX_INITIAL_CALL_STACK_CAPACITY : task->call_stack_capacity * 2u;
	while (new_cap < min_capacity && new_cap < max_cap) new_cap *= 2u;
	if (new_cap > max_cap) new_cap = max_cap;
	runtime_call_frame* grown = (runtime_call_frame*)runtime_allocate_host(task->host, sizeof(runtime_call_frame) * (size_t)new_cap, sizeof(void*));
	if (!grown) return false;
	const u32 copy_count = task->call_depth < task->call_stack_capacity ? task->call_depth : task->call_stack_capacity;
	if (task->call_stack && copy_count > 0u) {
		memcpy(grown, task->call_stack, sizeof(runtime_call_frame) * (size_t)copy_count);
	}
	if (new_cap > copy_count) {
		memset(grown + copy_count, 0, sizeof(runtime_call_frame) * (size_t)(new_cap - copy_count));
	}
	runtime_deallocate_host(task->host, task->call_stack);
	task->call_stack = grown;
	task->call_stack_capacity = new_cap;
	return true;
}

static EX_FORCE_INLINE bool runtime_ensure_call_stack(ex_task* task) {
	return task->call_depth < task->call_stack_capacity || runtime_grow_call_stack(task, task->call_depth + 1u);
}

static EX_FORCE_INLINE ex_call_result runtime_enter_script_call(
	ex_task* task,
	const ex_function_bc** function,
	const u8** ip,
	const ex_function_bc* callee,
	u8* callee_frame,
	u8* caller_stack_top
) {
	if (!callee || !callee->code || callee->code_size == 0u) return EX_CALL_RESULT_INVALID_FUNCTION_CALL;
	if (task->call_depth >= EX_MAX_CALL_DEPTH) return EX_CALL_RESULT_CALL_DEPTH;
	if (!runtime_ensure_call_stack(task)) return EX_CALL_RESULT_OUT_OF_MEMORY;
	u8* callee_stack_top = callee_frame + callee->frame_size;
	if (callee_stack_top > task->stack_end) return EX_CALL_RESULT_STACK_OVERFLOW;

	task->call_stack[task->call_depth] = (runtime_call_frame){ *function, *ip, task->frame, caller_stack_top };
	task->call_depth++;
	*function = callee;
	*ip = callee->code;
	task->frame = callee_frame;
	task->stack_top = callee_stack_top;
	return EX_CALL_RESULT_OK;
}

static EX_FORCE_INLINE bool runtime_invoke_native(ex_task* task, u32 function_index, const ex_function_bc* function, u8* args, u8** result_stack_top, ex_string_view* panic_message) {
	ex_runtime* owner = task->runtime;
	if (function_index >= owner->native_callback_count) return false; // TODO can this even happen?
	ex_native_fn callback = owner->native_callbacks[function_index];
	if (!callback) {
		if (!owner->native_resolver) return false;

		const ex_native_function_desc desc = {
			function->unit_path,
			function->name,
			(int)function_index,
			function->param_size,
			function->return_size
		};
		callback = owner->native_resolver(owner, desc, owner->native_resolver_userdata);
		owner->native_callbacks[function_index] = callback;
		if (!callback) return false;
	}

	u8* stack_top = args + function->return_size;
	if (stack_top > task->stack_end) return false;

	const ex_call_frame frame = { args, args, panic_message };
	callback(owner, frame);
	if (panic_message->begin) return false;
	if (result_stack_top) *result_stack_top = stack_top;
	return true;
}

ex_call_result ex_jit_call_native(ex_task* task, u8* caller_frame, u64 callee_and_arg_off, u64 caller_and_bc_off, u32 jit_depth) {
	const u32 callee_index = (u32)(callee_and_arg_off >> 32);
	const u32 arg_off = (u32)(callee_and_arg_off & 0xffffffffull);
	const u32 caller_index = (u32)(caller_and_bc_off >> 32);
	const u32 caller_bc_off = (u32)(caller_and_bc_off & 0xffffffffull);

	task->jit_trap_from_vm = false;
	if (callee_index == 0u || callee_index >= task->bytecode->function_count) {
		return EX_CALL_RESULT_INVALID_FUNCTION_CALL;
	}
	if (!runtime_grow_call_stack(task, jit_depth + 1u)) {
		return EX_CALL_RESULT_OUT_OF_MEMORY;
	}

	const ex_function_bc* callee = &task->bytecode->functions[callee_index];
	const ex_function_bc* caller_fn = caller_index < task->bytecode->function_count
		? &task->bytecode->functions[caller_index] : NULL;
	const u32 saved_depth = task->call_depth;
	u8* const saved_frame = task->frame;
	u8* const saved_top = task->stack_top;
	u8* const caller_top = caller_fn ? caller_frame + caller_fn->frame_size : saved_top;
	const u8* const caller_ip = (caller_fn && caller_fn->code && caller_bc_off <= caller_fn->code_size)
		? caller_fn->code + caller_bc_off : (caller_fn ? caller_fn->code : NULL);

	if (jit_depth > saved_depth) {
		memset(task->call_stack + saved_depth, 0, sizeof(runtime_call_frame) * (size_t)(jit_depth - saved_depth));
	}
	task->frame = caller_frame;
	task->stack_top = caller_top;
	task->call_stack[jit_depth] = (runtime_call_frame){ caller_fn, caller_ip, caller_frame, caller_top };
	task->call_depth = jit_depth + 1u;

	ex_string_view panic_message = { NULL, 0 };
	const bool native_ok = runtime_invoke_native(task, callee_index, callee, caller_frame + arg_off, NULL, &panic_message);

	task->call_depth = saved_depth;
	task->frame = saved_frame;
	task->stack_top = saved_top;

	if (!native_ok) {
		if (panic_message.begin) {
			task->pause_event.message = panic_message;
			return EX_CALL_RESULT_PANIC;
		}
		return EX_CALL_RESULT_INVALID_FUNCTION_CALL;
	}
	return EX_CALL_RESULT_OK;
}

typedef union ex_reg {
	i64 i;
	u64 u;
	i32 i32v;
	u32 u32v;
	i16 i16v;
	u16 u16v;
	i8 i8v;
	u8 u8v;
	f32 f32v;
	f64 f64v;
	u8* ptr;
} ex_reg;

static EX_FORCE_INLINE u64 runtime_read_u64_safe(const u8** ip_ptr) {
	u64 v = 0;
	memcpy(&v, *ip_ptr, sizeof(v));
	*ip_ptr += sizeof(v);
	return v;
}
static EX_FORCE_INLINE u32 runtime_read_u32_safe(const u8** ip_ptr) {
	u32 v = 0;
	memcpy(&v, *ip_ptr, sizeof(v));
	*ip_ptr += sizeof(v);
	return v;
}
static EX_FORCE_INLINE i32 runtime_read_i32_safe(const u8** ip_ptr) {
	i32 v = 0;
	memcpy(&v, *ip_ptr, sizeof(v));
	*ip_ptr += sizeof(v);
	return v;
}
#define runtime_read_u64() runtime_read_u64_safe(&ip)
#define runtime_read_u32() runtime_read_u32_safe(&ip)
#define runtime_read_i32() runtime_read_i32_safe(&ip)

static double runtime_numeric_to_double(const u8* value, ex_type_kind kind) {
	switch (kind) {
		case EX_TYPE_BOOL: return (value && value[0] != 0u) ? 1.0 : 0.0;
		case EX_TYPE_I8:   { i8 v = 0; memcpy(&v, value, 1); return (double)v; }
		case EX_TYPE_U8:   { u8 v = 0; memcpy(&v, value, 1); return (double)v; }
		case EX_TYPE_I16:  { i16 v = 0; memcpy(&v, value, 2); return (double)v; }
		case EX_TYPE_U16:  { u16 v = 0; memcpy(&v, value, 2); return (double)v; }
		case EX_TYPE_I32: { i32 v = 0; memcpy(&v, value, 4); return (double)v; }
		case EX_TYPE_ENUM: { u32 v = 0; memcpy(&v, value, 4); return (double)v; }
		case EX_TYPE_U32:  { u32 v = 0; memcpy(&v, value, 4); return (double)v; }
		case EX_TYPE_I64:  { i64 v = 0; memcpy(&v, value, 8); return (double)v; }
		case EX_TYPE_U64:  { u64 v = 0; memcpy(&v, value, 8); return (double)v; }
		case EX_TYPE_F32:  { f32 v = 0; memcpy(&v, value, 4); return (double)v; }
		case EX_TYPE_F64:  { f64 v = 0; memcpy(&v, value, 8); return v; }
		default:           return 0.0;
	}
}

static i64 runtime_numeric_to_i64(const u8* value, ex_type_kind kind) {
	switch (kind) {
		case EX_TYPE_BOOL: return (value && value[0] != 0u) ? 1 : 0;
		case EX_TYPE_I8:   { i8 v = 0; memcpy(&v, value, 1); return (i64)v; }
		case EX_TYPE_U8:   { u8 v = 0; memcpy(&v, value, 1); return (i64)v; }
		case EX_TYPE_I16:  { i16 v = 0; memcpy(&v, value, 2); return (i64)v; }
		case EX_TYPE_U16:  { u16 v = 0; memcpy(&v, value, 2); return (i64)v; }
		case EX_TYPE_I32: { i32 v = 0; memcpy(&v, value, 4); return (i64)v; }
		case EX_TYPE_ENUM: { u32 v = 0; memcpy(&v, value, 4); return (i64)v; }
		case EX_TYPE_U32:  { u32 v = 0; memcpy(&v, value, 4); return (i64)v; }
		case EX_TYPE_I64:  { i64 v = 0; memcpy(&v, value, 8); return v; }
		case EX_TYPE_U64:  { u64 v = 0; memcpy(&v, value, 8); return (i64)v; }
		case EX_TYPE_F32:  { f32 v = 0; memcpy(&v, value, 4); return (i64)v; }
		case EX_TYPE_F64:  { f64 v = 0; memcpy(&v, value, 8); return (i64)v; }
		default:           return 0;
	}
}

static u64 runtime_numeric_to_u64(const u8* value, ex_type_kind kind) {
	switch (kind) {
		case EX_TYPE_BOOL: return (value && value[0] != 0u) ? 1u : 0u;
		case EX_TYPE_I8:   { i8 v = 0; memcpy(&v, value, 1); return (u64)v; }
		case EX_TYPE_U8:   { u8 v = 0; memcpy(&v, value, 1); return (u64)v; }
		case EX_TYPE_I16:  { i16 v = 0; memcpy(&v, value, 2); return (u64)v; }
		case EX_TYPE_U16:  { u16 v = 0; memcpy(&v, value, 2); return (u64)v; }
		case EX_TYPE_I32: { i32 v = 0; memcpy(&v, value, 4); return (u64)v; }
		case EX_TYPE_ENUM: { u32 v = 0; memcpy(&v, value, 4); return (u64)v; }
		case EX_TYPE_U32:  { u32 v = 0; memcpy(&v, value, 4); return (u64)v; }
		case EX_TYPE_I64:  { i64 v = 0; memcpy(&v, value, 8); return (u64)v; }
		case EX_TYPE_U64:  { u64 v = 0; memcpy(&v, value, 8); return v; }
		case EX_TYPE_F32:  { f32 v = 0; memcpy(&v, value, 4); return (u64)v; }
		case EX_TYPE_F64:  { f64 v = 0; memcpy(&v, value, 8); return (u64)v; }
		default:           return 0u;
	}
}

// Runs either a fresh call to `function` or a previously suspended
// frame. The task stack is already parked at the correct state when
// `resume_frame` is non-NULL, so fresh-call setup is skipped in that case.
static ex_call_result runtime_execute_function(ex_task* task, const ex_function_bc* fn, const runtime_call_frame* resume_frame) {
	const u8* ip;
	u8* frame = NULL;
	ex_reg* regs = NULL;
	u32 insn = 0;
	ex_op op = (ex_op)0;
	ex_string_view panic_message = {NULL, 0};
	ex_call_result call_result = EX_CALL_RESULT_SUSPENDED;
	ex_call_result failure_result = EX_CALL_RESULT_OK;
	bool trap_already_reified = false;
	const ex_function_bc* const functions = task->bytecode->functions;
	u8* const stack_end = task->stack_end;
	runtime_restore_point* initial;
	if (resume_frame) {
		EX_ASSERT(fn == resume_frame->function);
		fn = resume_frame->function;
		ip = resume_frame->ip;
		EX_ASSERT(task->has_call_start);
		initial = &task->call_start;
		task->frame = resume_frame->frame;
		task->stack_top = resume_frame->stack_top;
		frame = resume_frame->frame;
		regs = (ex_reg*)frame;
		task->is_suspended = false;

		const bool resume_from_yield = task->pause_event.reason == EX_DEBUG_PAUSE_YIELD;
		const ex_bytecode_breakpoint* breakpoint = runtime_find_breakpoint(task->bytecode, ip);
		if (breakpoint && !resume_from_yield) {
			memcpy(&insn, ip, 4u);
			op = EX_DEC_OP(insn);
			ip += 4u;
			goto runtime_execute_function_dispatch;
		}
		if (breakpoint) {
			task->pause_event.reason = EX_DEBUG_PAUSE_BREAKPOINT;
			task->pause_event.message = (ex_string_view){NULL, 0};
			goto runtime_execute_function_suspend;
		}
	} else {
		EX_ASSERT(fn);
		ip = fn->code;
		EX_ASSERT(task->stack_top >= task->stack + fn->param_size);
		if (task->has_call_start) return EX_CALL_RESULT_CALL_DEPTH;

		initial = &task->call_start;
		task->has_call_start = true;
		*initial = (runtime_restore_point){ task->frame, task->stack_top, task->result_size, task->call_depth };

		u8* args = task->stack_top - fn->param_size;
		if (fn->kind == EX_FUNCTION_NATIVE) {
			task->result_size = 0u;
			u8* result_stack_top = NULL;
			if (!runtime_invoke_native(task, (u32)(fn - task->bytecode->functions), fn, args, &result_stack_top, &panic_message)) goto runtime_execute_function_fail;

			task->stack_top = result_stack_top;
			task->result_size = fn->return_size;
			task->frame = initial->frame;
			task->call_depth = initial->call_depth;
			task->has_call_start = false;
			return EX_CALL_RESULT_OK;
		}

		u8* frame_stack_top = args + fn->frame_size;
		if (frame_stack_top > task->stack_end) goto runtime_execute_function_fail;

		if (task->runtime->jit && task->step_action == EX_DEBUG_CONTINUE && task->bytecode->breakpoint_count == 0u) {
			const u32 fn_idx = (u32)(fn - task->bytecode->functions);
			if (fn_idx < task->runtime->jit->function_count && task->runtime->jit->entries[fn_idx]) {
				task->frame = args;
				task->stack_top = frame_stack_top;
				task->jit_trap_from_vm = false;
				const ex_call_result jres = task->runtime->jit->trampoline(task, args, task->runtime->jit->entries[fn_idx]);
				if (jres == EX_CALL_RESULT_OK) {
					task->step_action = EX_DEBUG_CONTINUE;
					task->stack_top = args + fn->return_size;
					task->result_size = fn->return_size;
					task->frame = initial->frame;
					task->call_depth = initial->call_depth;
					task->has_call_start = false;
					return EX_CALL_RESULT_OK;
				}
				fn = task->suspended_frame.function;
				ip = task->suspended_frame.ip;
				task->frame = task->suspended_frame.frame;
				task->stack_top = task->suspended_frame.stack_top;
				task->call_depth = task->jit_trap_depth;
				trap_already_reified = task->jit_trap_from_vm;
				task->jit_trap_from_vm = false;
				if (jres == EX_CALL_RESULT_PANIC) panic_message = task->pause_event.message;
				failure_result = jres;
				goto runtime_execute_function_fail;
			}
		}

		task->frame = args;
		task->stack_top = frame_stack_top;
	}

#define R_I32(r) (regs[(u32)(r)].i32v)
#define R_U32(r) (regs[(u32)(r)].u32v)
#define R_I64(r) (regs[(u32)(r)].i)
#define R_U64(r) (regs[(u32)(r)].u)
#define R_F32(r) (regs[(u32)(r)].f32v)
#define R_F64(r) (regs[(u32)(r)].f64v)
#define R_U8(r)  (regs[(u32)(r)].u8v)
#define R_I8(r)  (regs[(u32)(r)].i8v)
#define R_U16(r) (regs[(u32)(r)].u16v)
#define R_I16(r) (regs[(u32)(r)].i16v)
#define R_PTR(r) (regs[(u32)(r)].ptr)

#define W_I32(r, v) (regs[(u32)(r)].i32v = (v))
#define W_U32(r, v) (regs[(u32)(r)].u32v = (v))
#define W_I64(r, v) (regs[(u32)(r)].i = (v))
#define W_U64(r, v) (regs[(u32)(r)].u = (v))
#define W_F32(r, v) (regs[(u32)(r)].f32v = (v))
#define W_F64(r, v) (regs[(u32)(r)].f64v = (v))
#define W_U8(r, v)  (regs[(u32)(r)].u8v = (v))
#define W_I8(r, v)  (regs[(u32)(r)].i8v = (v))
#define W_U16(r, v) (regs[(u32)(r)].u16v = (v))
#define W_I16(r, v) (regs[(u32)(r)].i16v = (v))
#define W_PTR(r, v) (regs[(u32)(r)].ptr = (v))

	frame = task->frame;
	regs = (ex_reg*)frame;
	EX_ASSERT(((uintptr_t)frame & 7u) == 0u);
	for (;;) {
		if (task->step_action != EX_DEBUG_CONTINUE || task->bytecode->breakpoint_count != 0u) {
			if (task->step_action != EX_DEBUG_CONTINUE) {
				const u32 code_offset = (u32)(ip - fn->code);
				if (runtime_has_source_map_offset(fn, code_offset)) {
					ex_debug_location location;
					bool pause_for_step = runtime_debug_frame_location(task->bytecode, fn, code_offset, &location);
					if (pause_for_step && location.line == task->step_start_line && task->call_depth == task->step_start_call_depth) pause_for_step = false;
					if (pause_for_step && task->step_action == EX_DEBUG_STEP_OVER) pause_for_step = task->call_depth <= task->step_start_call_depth;
					else if (pause_for_step && task->step_action != EX_DEBUG_STEP_INTO) pause_for_step = task->call_depth < task->step_start_call_depth;
					if (pause_for_step) {
						task->pause_event.reason = EX_DEBUG_PAUSE_STEP;
						task->pause_event.message = (ex_string_view){NULL, 0};
						goto runtime_execute_function_suspend;
					}
				}
			}
			if (task->bytecode->breakpoint_count != 0u && runtime_find_breakpoint(task->bytecode, ip)) {
				task->pause_event.reason = EX_DEBUG_PAUSE_BREAKPOINT;
				task->pause_event.message = (ex_string_view){NULL, 0};
				goto runtime_execute_function_suspend;
			}
		}
		memcpy(&insn, ip, 4u);
		ip += 4u;
		op = EX_DEC_OP(insn);

	runtime_execute_function_dispatch:
		switch (op) {
			case EX_OP_LOAD_I16:
				W_I32(EX_DEC_A(insn), (i32)EX_DEC_S16(insn));
				break;
			case EX_OP_LOAD_I16_64:
				W_I64(EX_DEC_A(insn), (i64)EX_DEC_S16(insn));
				break;
			case EX_OP_LOAD_CONST_32:
				W_U32(EX_DEC_A(insn), runtime_read_u32());
				break;
			case EX_OP_LOAD_CONST_64:
				W_U64(EX_DEC_A(insn), runtime_read_u64());
				break;
			case EX_OP_MOV_32:
				W_U32(EX_DEC_A(insn), R_U32(EX_DEC_B(insn)));
				break;
			case EX_OP_MOV_64:
				W_U64(EX_DEC_A(insn), R_U64(EX_DEC_B(insn)));
				break;
			case EX_OP_STRING_SLICE: {
				const u32 dst_off = runtime_read_u32();
				const u32 idx = runtime_read_u32();
				ex_string_view str = task->bytecode->strings[idx];
				u8* sl = frame + dst_off;
				memcpy(sl, &str.begin, sizeof(str.begin));
				i64 len = str.length;
				memcpy(sl + sizeof(void*), &len, 8u);
				break;
			}
			case EX_OP_COPY: {
				const u32 dst_off = runtime_read_u32();
				const u32 src_off = runtime_read_u32();
				const u32 size = runtime_read_u32();
				memmove(frame + dst_off, frame + src_off, size);
				break;
			}
			case EX_OP_MEMZERO: {
				const u32 dst_off = runtime_read_u32();
				const u32 size = runtime_read_u32();
				memset(frame + dst_off, 0, size);
				break;
			}
			case EX_OP_LOAD_F8:
				W_U32(EX_DEC_A(insn), (u32)frame[EX_DEC_U16(insn)]);
				break;
			case EX_OP_LOAD_F16: {
				u16 v;
				memcpy(&v, frame + EX_DEC_U16(insn), 2u);
				W_U32(EX_DEC_A(insn), v);
				break;
			}
			case EX_OP_LOAD_F32:
				memcpy(frame + ((u32)EX_DEC_A(insn) << 3), frame + EX_DEC_U16(insn), 4u);
				break;
			case EX_OP_LOAD_F64:
				memcpy(frame + ((u32)EX_DEC_A(insn) << 3), frame + EX_DEC_U16(insn), 8u);
				break;
			case EX_OP_STORE_F8:
				frame[EX_DEC_U16(insn)] = R_U8(EX_DEC_A(insn));
				break;
			case EX_OP_STORE_F16:
				memcpy(frame + EX_DEC_U16(insn), frame + ((u32)EX_DEC_A(insn) << 3), 2u);
				break;
			case EX_OP_STORE_F32:
				memcpy(frame + EX_DEC_U16(insn), frame + ((u32)EX_DEC_A(insn) << 3), 4u);
				break;
			case EX_OP_STORE_F64:
				memcpy(frame + EX_DEC_U16(insn), frame + ((u32)EX_DEC_A(insn) << 3), 8u);
				break;
			case EX_OP_FRAME_PTR:
				W_PTR(EX_DEC_A(insn), frame + runtime_read_u32());
				break;
			case EX_OP_GLOBAL_PTR:
				W_PTR(EX_DEC_A(insn), task->globals + runtime_read_u32());
				break;
			case EX_OP_CONST_PTR:
				W_PTR(EX_DEC_A(insn), task->bytecode->const_data + runtime_read_u32());
				break;
			case EX_OP_LOAD_PTR_32: {
				u8* p = R_PTR(EX_DEC_B(insn));
				if (!p) goto runtime_execute_function_fail;
				memcpy(frame + ((u32)EX_DEC_A(insn) << 3), p + EX_DEC_C(insn), 4u);
				break;
			}
			case EX_OP_LOAD_PTR_64: {
				u8* p = R_PTR(EX_DEC_B(insn));
				if (!p) goto runtime_execute_function_fail;
				memcpy(frame + ((u32)EX_DEC_A(insn) << 3), p + EX_DEC_C(insn), 8u);
				break;
			}
			case EX_OP_STORE_PTR_32: {
				u8* p = R_PTR(EX_DEC_A(insn));
				if (!p) goto runtime_execute_function_fail;
				memcpy(p + EX_DEC_C(insn), frame + ((u32)EX_DEC_B(insn) << 3), 4u);
				break;
			}
			case EX_OP_STORE_PTR_64: {
				u8* p = R_PTR(EX_DEC_A(insn));
				if (!p) goto runtime_execute_function_fail;
				memcpy(p + EX_DEC_C(insn), frame + ((u32)EX_DEC_B(insn) << 3), 8u);
				break;
			}
			case EX_OP_LOAD_PTR: {
				const u32 dst_off = runtime_read_u32();
				const u32 ptr_off = runtime_read_u32();
				const u32 offset = runtime_read_u32();
				const u32 size = runtime_read_u32();
				u8* p = NULL;
				memcpy(&p, frame + ptr_off, sizeof(p));
				if (!p) goto runtime_execute_function_fail;
				memmove(frame + dst_off, p + offset, size);
				break;
			}
			case EX_OP_STORE_PTR: {
				const u32 ptr_off = runtime_read_u32();
				const u32 offset = runtime_read_u32();
				const u32 src_off = runtime_read_u32();
				const u32 size = runtime_read_u32();
				u8* p = NULL;
				memcpy(&p, frame + ptr_off, sizeof(p));
				if (!p) goto runtime_execute_function_fail;
				memmove(p + offset, frame + src_off, size);
				break;
			}
			case EX_OP_LOAD_INDEXED_32: {
				const u32 aux = runtime_read_u32();
				const u32 base_off = aux & 0xffffu;
				const u32 len = aux >> 16;
				const u32 idx = R_U32(EX_DEC_B(insn));
				if (len != 0u && idx >= len) goto runtime_execute_function_fail;
				const u32 esz = EX_DEC_C(insn);
				if (esz == 4u) memcpy(frame + ((u32)EX_DEC_A(insn) << 3), frame + base_off + (u64)idx * 4u, 4u);
				else if (esz == 8u) memcpy(frame + ((u32)EX_DEC_A(insn) << 3), frame + base_off + (u64)idx * 8u, 8u);
				else memcpy(frame + ((u32)EX_DEC_A(insn) << 3), frame + base_off + (u64)idx * esz, esz);
				break;
			}
			case EX_OP_LOAD_INDEXED_64: {
				const u32 aux = runtime_read_u32();
				const u32 base_off = aux & 0xffffu;
				const u32 len = aux >> 16;
				const u64 idx = R_U64(EX_DEC_B(insn));
				if (len != 0u && idx >= len) goto runtime_execute_function_fail;
				const u32 esz = EX_DEC_C(insn);
				if (esz == 4u) memcpy(frame + ((u32)EX_DEC_A(insn) << 3), frame + base_off + idx * 4u, 4u);
				else if (esz == 8u) memcpy(frame + ((u32)EX_DEC_A(insn) << 3), frame + base_off + idx * 8u, 8u);
				else memcpy(frame + ((u32)EX_DEC_A(insn) << 3), frame + base_off + idx * esz, esz);
				break;
			}
			case EX_OP_STORE_INDEXED_32: {
				const u32 aux = runtime_read_u32();
				const u32 base_off = aux & 0xffffu;
				const u32 len = aux >> 16;
				const u32 idx = R_U32(EX_DEC_B(insn));
				if (len != 0u && idx >= len) goto runtime_execute_function_fail;
				const u32 esz = EX_DEC_C(insn);
				if (esz == 4u) memcpy(frame + base_off + (u64)idx * 4u, frame + ((u32)EX_DEC_A(insn) << 3), 4u);
				else if (esz == 8u) memcpy(frame + base_off + (u64)idx * 8u, frame + ((u32)EX_DEC_A(insn) << 3), 8u);
				else memcpy(frame + base_off + (u64)idx * esz, frame + ((u32)EX_DEC_A(insn) << 3), esz);
				break;
			}
			case EX_OP_STORE_INDEXED_64: {
				const u32 aux = runtime_read_u32();
				const u32 base_off = aux & 0xffffu;
				const u32 len = aux >> 16;
				const u64 idx = R_U64(EX_DEC_B(insn));
				if (len != 0u && idx >= len) goto runtime_execute_function_fail;
				const u32 esz = EX_DEC_C(insn);
				if (esz == 4u) memcpy(frame + base_off + idx * 4u, frame + ((u32)EX_DEC_A(insn) << 3), 4u);
				else if (esz == 8u) memcpy(frame + base_off + idx * 8u, frame + ((u32)EX_DEC_A(insn) << 3), 8u);
				else memcpy(frame + base_off + idx * esz, frame + ((u32)EX_DEC_A(insn) << 3), esz);
				break;
			}
			case EX_OP_BOUNDS_CHECK: {
				const u64 length = runtime_read_u64();
				const ex_type_kind kind = (ex_type_kind)EX_DEC_B(insn);
				u8* idx_ptr = frame + ((u32)EX_DEC_A(insn) << 3);
				if (runtime_numeric_to_u64(idx_ptr, kind) >= length) goto runtime_execute_function_fail;
				break;
			}
			case EX_OP_SLICE: {
				const u32 dst_off = runtime_read_u32();
				const u32 src_off = runtime_read_u32();
				const u32 begin_off = runtime_read_u32();
				const u32 end_off = runtime_read_u32();
				const u32 element_size = runtime_read_u32();
				void* base_ptr = NULL;
				i64 length = 0, begin = 0, end = 0;
				memcpy(&base_ptr, frame + src_off, sizeof(base_ptr));
				memcpy(&length, frame + src_off + sizeof(void*), 8u);
				memcpy(&begin, frame + begin_off, 8u);
				memcpy(&end, frame + end_off, 8u);
				if (begin < 0 || end < begin || (u64)end > (u64)length) goto runtime_execute_function_fail;
				u8* base = (u8*)base_ptr;
				void* new_base = base ? base + (u64)begin * element_size : NULL;
				const i64 sub_len = end - begin;
				memcpy(frame + dst_off, &new_base, sizeof(new_base));
				memcpy(frame + dst_off + sizeof(void*), &sub_len, 8u);
				break;
			}
			case EX_OP_SLICE_REF: {
				const u32 slice_off = runtime_read_u32();
				const u32 element_size = runtime_read_u32();
				void* base_ptr = NULL;
				i64 length = 0;
				memcpy(&base_ptr, frame + slice_off, sizeof(base_ptr));
				memcpy(&length, frame + slice_off + sizeof(void*), 8u);
				const u32 idx_reg = EX_DEC_B(insn);
				const ex_type_kind idx_kind = (ex_type_kind)EX_DEC_C(insn);
				const u64 idx = (idx_kind == EX_TYPE_I64) ? (u64)R_I64(idx_reg)
					: (idx_kind == EX_TYPE_I32) ? (u64)(i64)R_I32(idx_reg)
					: runtime_numeric_to_u64(frame + (idx_reg << 3), idx_kind);
				if (!base_ptr || idx >= (u64)length) goto runtime_execute_function_fail;
				W_PTR(EX_DEC_A(insn), (u8*)base_ptr + idx * element_size);
				break;
			}
			case EX_OP_SLICE_EQ: {
				const u32 lhs_off = runtime_read_u32();
				const u32 rhs_off = runtime_read_u32();
				const u32 element_size = runtime_read_u32();
				ex_runtime_slice lhs = {NULL, 0}, rhs = {NULL, 0};
				memcpy(&lhs, frame + lhs_off, sizeof(lhs));
				memcpy(&rhs, frame + rhs_off, sizeof(rhs));
				W_U32(EX_DEC_A(insn), (u32)(runtime_slice_equal(lhs, rhs, element_size, (ex_type_kind)EX_DEC_B(insn)) ? 1u : 0u));
				break;
			}
			case EX_OP_PANIC: {
				const u32 msg_off = runtime_read_u32();
				ex_runtime_slice message = {NULL, 0};
				memcpy(&message, frame + msg_off, sizeof(message));
				panic_message.begin = (const char*)message.data;
				panic_message.length = message.length > 0 ? (u64)message.length : 0;
				failure_result = EX_CALL_RESULT_PANIC;
				goto runtime_execute_function_fail;
			}
			case EX_OP_RETURN: {
				const u32 src = runtime_read_u32();
				const u32 size = runtime_read_u32();
				if (size > 0u) {
					u8* src_ptr = frame + src;
					memmove(frame, src_ptr, size);
					task->stack_top = frame + size;
				}
				else {
					task->stack_top = frame;
				}
				if (task->call_depth == initial->call_depth) {
					task->step_action = EX_DEBUG_CONTINUE;
					task->result_size = size;
					task->frame = initial->frame;
					task->has_call_start = false;
					return EX_CALL_RESULT_OK;
				}
				const runtime_call_frame caller = task->call_stack[--task->call_depth];
				fn = caller.function;
				ip = caller.ip;
				task->frame = caller.frame;
				frame = caller.frame;
				regs = (ex_reg*)frame;
				task->stack_top = caller.stack_top;
				break;
			}
			case EX_OP_CALL_DIRECT_S: {
				const u32 callee_index = EX_DEC_U16(insn);
				u8* callee_frame = frame + ((u32)EX_DEC_A(insn) << 3);
				const ex_function_bc* callee = &functions[callee_index];
				u8* callee_stack_top = callee_frame + callee->frame_size;
				if (task->call_depth >= EX_MAX_CALL_DEPTH) {
					failure_result = EX_CALL_RESULT_CALL_DEPTH;
					goto runtime_execute_function_fail;
				}
				if (!runtime_ensure_call_stack(task)) {
					failure_result = EX_CALL_RESULT_OUT_OF_MEMORY;
					goto runtime_execute_function_fail;
				}
				if (callee_stack_top > stack_end) {
					failure_result = EX_CALL_RESULT_STACK_OVERFLOW;
					goto runtime_execute_function_fail;
				}
				if (task->runtime->jit && task->step_action == EX_DEBUG_CONTINUE && task->bytecode->breakpoint_count == 0u
					&& callee_index < task->runtime->jit->function_count && task->runtime->jit->fast_entries[callee_index]) {
					const u32 saved_depth = task->call_depth;
					task->call_stack[task->call_depth++] = (runtime_call_frame){ fn, ip, frame, task->stack_top };
					task->jit_trap_from_vm = false;
					const ex_call_result jres = task->runtime->jit->trampoline(task, callee_frame, task->runtime->jit->fast_entries[callee_index]);
					if (jres != EX_CALL_RESULT_OK) {
						fn = task->suspended_frame.function;
						ip = task->suspended_frame.ip;
						task->frame = task->suspended_frame.frame;
						task->stack_top = task->suspended_frame.stack_top;
						task->call_depth = task->jit_trap_depth;
						trap_already_reified = task->jit_trap_from_vm;
						task->jit_trap_from_vm = false;
						if (jres == EX_CALL_RESULT_PANIC) panic_message = task->pause_event.message;
						failure_result = jres;
						goto runtime_execute_function_fail;
					}
					task->call_depth = saved_depth;
					break;
				}
				task->call_stack[task->call_depth++] = (runtime_call_frame){ fn, ip, frame, task->stack_top };
				fn = callee;
				ip = callee->code + callee->fast_entry_offset;
				frame = callee_frame;
				regs = (ex_reg*)frame;
				task->frame = callee_frame;
				task->stack_top = callee_stack_top;
				break;
			}
			case EX_OP_CALL_DIRECT: {
				const u32 callee_index = runtime_read_u32();
				const u32 arg_base = runtime_read_u32();
				u8* callee_frame = frame + arg_base;
				const ex_function_bc* callee = &functions[callee_index];
				u8* callee_stack_top = callee_frame + callee->frame_size;
				if (task->call_depth >= EX_MAX_CALL_DEPTH) {
					failure_result = EX_CALL_RESULT_CALL_DEPTH;
					goto runtime_execute_function_fail;
				}
				if (!runtime_ensure_call_stack(task)) {
					failure_result = EX_CALL_RESULT_OUT_OF_MEMORY;
					goto runtime_execute_function_fail;
				}
				if (callee_stack_top > stack_end) {
					failure_result = EX_CALL_RESULT_STACK_OVERFLOW;
					goto runtime_execute_function_fail;
				}
				if (task->runtime->jit && task->step_action == EX_DEBUG_CONTINUE && task->bytecode->breakpoint_count == 0u
					&& callee_index < task->runtime->jit->function_count && task->runtime->jit->fast_entries[callee_index]) {
					const u32 saved_depth = task->call_depth;
					task->call_stack[task->call_depth++] = (runtime_call_frame){ fn, ip, frame, task->stack_top };
					task->jit_trap_from_vm = false;
					const ex_call_result jres = task->runtime->jit->trampoline(task, callee_frame, task->runtime->jit->fast_entries[callee_index]);
					if (jres != EX_CALL_RESULT_OK) {
						fn = task->suspended_frame.function;
						ip = task->suspended_frame.ip;
						task->frame = task->suspended_frame.frame;
						task->stack_top = task->suspended_frame.stack_top;
						task->call_depth = task->jit_trap_depth;
						trap_already_reified = task->jit_trap_from_vm;
						task->jit_trap_from_vm = false;
						if (jres == EX_CALL_RESULT_PANIC) panic_message = task->pause_event.message;
						failure_result = jres;
						goto runtime_execute_function_fail;
					}
					task->call_depth = saved_depth;
					break;
				}
				task->call_stack[task->call_depth++] = (runtime_call_frame){ fn, ip, frame, task->stack_top };
				fn = callee;
				ip = callee->code + callee->fast_entry_offset;
				frame = callee_frame;
				regs = (ex_reg*)frame;
				task->frame = callee_frame;
				task->stack_top = callee_stack_top;
				break;
			}
			case EX_OP_CALL_NATIVE: {
				const u32 callee_index = runtime_read_u32();
				const u32 arg_base = runtime_read_u32();
				u8* caller_top = task->stack_top;
				const ex_function_bc* callee = &task->bytecode->functions[callee_index];
				if (!runtime_ensure_call_stack(task)) {
					failure_result = EX_CALL_RESULT_OUT_OF_MEMORY;
					goto runtime_execute_function_fail;
				}
				task->frame = frame;
				task->call_stack[task->call_depth++] = (runtime_call_frame){ fn, ip, frame, caller_top };
				const bool native_ok = runtime_invoke_native(task, callee_index, callee, frame + arg_base, NULL, &panic_message);
				--task->call_depth;
				if (!native_ok) goto runtime_execute_function_fail;
				frame = task->frame;
				regs = (ex_reg*)frame;
				task->stack_top = caller_top;
				break;
			}
			case EX_OP_CALL_INDIRECT: {
				const u32 dst = runtime_read_u32();
				const u32 arg_size = runtime_read_u32();
				const u32 return_size = runtime_read_u32();
				(void)return_size;
				const u32 arg = dst + 4u;
				u8* callee_ptr = frame + dst;
				u32 callee_index = 0;
				memcpy(&callee_index, callee_ptr, sizeof(callee_index));
				u8* caller_top = task->stack_top;
				if (callee_index >= task->bytecode->function_count) goto runtime_execute_function_fail;
				const ex_function_bc* callee = &task->bytecode->functions[callee_index];

				// The function-value slot at dst is no longer needed once
				// callee_index is read out of it above; shift the argument
				// bytes down over it so the callee's params sit at frame
				// offset 0 relative to `dst`, exactly like CALL_DIRECT's
				// arg_base. This is what lets the rest of this case be a
				// straight copy of CALL_DIRECT's push-onto-call_stack path
				// below, with zero special-casing needed in EX_OP_RETURN: the
				// callee's own RETURN deposits its result at its frame
				// (== dst), which is exactly where the caller expects it.
				if (arg_size > 0u) memmove(frame + dst, frame + arg, arg_size);

				if (callee->kind == EX_FUNCTION_NATIVE) {
					if (!runtime_ensure_call_stack(task)) {
						failure_result = EX_CALL_RESULT_OUT_OF_MEMORY;
						goto runtime_execute_function_fail;
					}
					task->frame = frame;
					task->call_stack[task->call_depth++] = (runtime_call_frame){ fn, ip, frame, caller_top };
					const bool native_ok = runtime_invoke_native(task, callee_index, callee, frame + dst, NULL, &panic_message);
					--task->call_depth;
					if (!native_ok) goto runtime_execute_function_fail;
					frame = task->frame;
					regs = (ex_reg*)frame;
					task->stack_top = caller_top;
					break;
				}

				ex_call_result enter_result = runtime_enter_script_call(task, &fn, &ip, callee, frame + dst, caller_top);
				if (enter_result != EX_CALL_RESULT_OK) {
					failure_result = enter_result;
					goto runtime_execute_function_fail;
				}
				frame = task->frame;
				regs = (ex_reg*)frame;
				break;
			}
			case EX_OP_CAST: {
				const u32 kinds = runtime_read_u32();
				const ex_type_kind src_kind = (ex_type_kind)(kinds & 0xffu);
				const ex_type_kind dst_kind = (ex_type_kind)((kinds >> 8) & 0xffu);
				const u32 dst_reg = EX_DEC_A(insn);
				u8* src_ptr = frame + ((u32)EX_DEC_B(insn) << 3);
				switch (dst_kind) {
					case EX_TYPE_BOOL:
						if (src_kind == EX_TYPE_F32) { f32 v = 0; memcpy(&v, src_ptr, 4); W_U32(dst_reg, v != 0.0f ? 1u : 0u); }
						else if (src_kind == EX_TYPE_F64) { f64 v = 0; memcpy(&v, src_ptr, 8); W_U32(dst_reg, v != 0.0 ? 1u : 0u); }
						else W_U32(dst_reg, runtime_numeric_to_u64(src_ptr, src_kind) != 0u ? 1u : 0u);
						break;
					case EX_TYPE_I8:   W_I8(dst_reg,  (i8)runtime_numeric_to_i64(src_ptr, src_kind)); break;
					case EX_TYPE_U8:   W_U8(dst_reg,  (u8)runtime_numeric_to_u64(src_ptr, src_kind)); break;
					case EX_TYPE_I16:  W_I16(dst_reg, (i16)runtime_numeric_to_i64(src_ptr, src_kind)); break;
					case EX_TYPE_U16:  W_U16(dst_reg, (u16)runtime_numeric_to_u64(src_ptr, src_kind)); break;
					case EX_TYPE_I32:
					case EX_TYPE_ENUM: W_I32(dst_reg, (i32)runtime_numeric_to_i64(src_ptr, src_kind)); break;
					case EX_TYPE_U32:  W_U32(dst_reg, (u32)runtime_numeric_to_u64(src_ptr, src_kind)); break;
					case EX_TYPE_I64:  W_I64(dst_reg, runtime_numeric_to_i64(src_ptr, src_kind)); break;
					case EX_TYPE_U64:  W_U64(dst_reg, runtime_numeric_to_u64(src_ptr, src_kind)); break;
					case EX_TYPE_F32:  W_F32(dst_reg, (f32)runtime_numeric_to_double(src_ptr, src_kind)); break;
					case EX_TYPE_F64:  W_F64(dst_reg, runtime_numeric_to_double(src_ptr, src_kind)); break;
					default: break;
				}
				break;
			}
			case EX_OP_ADD_I32: W_U32(EX_DEC_A(insn), R_U32(EX_DEC_B(insn)) + R_U32(EX_DEC_C(insn))); break;
			case EX_OP_SUB_I32: W_U32(EX_DEC_A(insn), R_U32(EX_DEC_B(insn)) - R_U32(EX_DEC_C(insn))); break;
			case EX_OP_MUL_I32: W_U32(EX_DEC_A(insn), R_U32(EX_DEC_B(insn)) * R_U32(EX_DEC_C(insn))); break;
			case EX_OP_ADD_I64: W_U64(EX_DEC_A(insn), R_U64(EX_DEC_B(insn)) + R_U64(EX_DEC_C(insn))); break;
			case EX_OP_SUB_I64: W_U64(EX_DEC_A(insn), R_U64(EX_DEC_B(insn)) - R_U64(EX_DEC_C(insn))); break;
			case EX_OP_MUL_I64: W_U64(EX_DEC_A(insn), R_U64(EX_DEC_B(insn)) * R_U64(EX_DEC_C(insn))); break;
			case EX_OP_ADD_F32: W_F32(EX_DEC_A(insn), R_F32(EX_DEC_B(insn)) + R_F32(EX_DEC_C(insn))); break;
			case EX_OP_SUB_F32: W_F32(EX_DEC_A(insn), R_F32(EX_DEC_B(insn)) - R_F32(EX_DEC_C(insn))); break;
			case EX_OP_MUL_F32: W_F32(EX_DEC_A(insn), R_F32(EX_DEC_B(insn)) * R_F32(EX_DEC_C(insn))); break;
			case EX_OP_DIV_F32: { const f32 r = R_F32(EX_DEC_C(insn)); if (r == 0.0f) goto runtime_execute_function_fail; W_F32(EX_DEC_A(insn), R_F32(EX_DEC_B(insn)) / r); break; }
			case EX_OP_ADD_F64: W_F64(EX_DEC_A(insn), R_F64(EX_DEC_B(insn)) + R_F64(EX_DEC_C(insn))); break;
			case EX_OP_SUB_F64: W_F64(EX_DEC_A(insn), R_F64(EX_DEC_B(insn)) - R_F64(EX_DEC_C(insn))); break;
			case EX_OP_MUL_F64: W_F64(EX_DEC_A(insn), R_F64(EX_DEC_B(insn)) * R_F64(EX_DEC_C(insn))); break;
			case EX_OP_DIV_F64: { const f64 r = R_F64(EX_DEC_C(insn)); if (r == 0.0) goto runtime_execute_function_fail; W_F64(EX_DEC_A(insn), R_F64(EX_DEC_B(insn)) / r); break; }
			case EX_OP_ADD_I32_S8: W_U32(EX_DEC_A(insn), R_U32(EX_DEC_B(insn)) + (u32)(i32)EX_DEC_S8C(insn)); break;
			case EX_OP_ADD_I64_S8: W_U64(EX_DEC_A(insn), R_U64(EX_DEC_B(insn)) + (u64)(i64)EX_DEC_S8C(insn)); break;
			case EX_OP_INC_I32: { const u32 r = EX_DEC_A(insn); W_U32(r, R_U32(r) + 1u); break; }
			case EX_OP_DEC_I32: { const u32 r = EX_DEC_A(insn); W_U32(r, R_U32(r) - 1u); break; }
			case EX_OP_INC_I64: { const u32 r = EX_DEC_A(insn); W_U64(r, R_U64(r) + 1ull); break; }
			case EX_OP_DEC_I64: { const u32 r = EX_DEC_A(insn); W_U64(r, R_U64(r) - 1ull); break; }
			case EX_OP_MADD_F32:  { const u32 d = runtime_read_u32(); W_F32(EX_DEC_A(insn), R_F32(EX_DEC_B(insn)) * R_F32(EX_DEC_C(insn)) + R_F32(d)); break; }
			case EX_OP_MADD_F64:  { const u32 d = runtime_read_u32(); W_F64(EX_DEC_A(insn), R_F64(EX_DEC_B(insn)) * R_F64(EX_DEC_C(insn)) + R_F64(d)); break; }
			case EX_OP_MSUB_F32:  { const u32 d = runtime_read_u32(); W_F32(EX_DEC_A(insn), R_F32(EX_DEC_B(insn)) * R_F32(EX_DEC_C(insn)) - R_F32(d)); break; }
			case EX_OP_MSUB_F64:  { const u32 d = runtime_read_u32(); W_F64(EX_DEC_A(insn), R_F64(EX_DEC_B(insn)) * R_F64(EX_DEC_C(insn)) - R_F64(d)); break; }
			case EX_OP_NMADD_F32: { const u32 d = runtime_read_u32(); W_F32(EX_DEC_A(insn), R_F32(d) - R_F32(EX_DEC_B(insn)) * R_F32(EX_DEC_C(insn))); break; }
			case EX_OP_NMADD_F64: { const u32 d = runtime_read_u32(); W_F64(EX_DEC_A(insn), R_F64(d) - R_F64(EX_DEC_B(insn)) * R_F64(EX_DEC_C(insn))); break; }
			case EX_OP_NMSUB_F32: { const u32 d = runtime_read_u32(); W_F32(EX_DEC_A(insn), -(R_F32(EX_DEC_B(insn)) * R_F32(EX_DEC_C(insn))) - R_F32(d)); break; }
			case EX_OP_NMSUB_F64: { const u32 d = runtime_read_u32(); W_F64(EX_DEC_A(insn), -(R_F64(EX_DEC_B(insn)) * R_F64(EX_DEC_C(insn))) - R_F64(d)); break; }
			case EX_OP_DIV_I8:  { i8 r = R_I8(EX_DEC_C(insn)); if (r == 0) goto runtime_execute_function_fail; i8 l = R_I8(EX_DEC_B(insn)); W_I8(EX_DEC_A(insn), (l == -128 && r == -1) ? -128 : (i8)(l / r)); break; }
			case EX_OP_DIV_U8:  { u8 r = R_U8(EX_DEC_C(insn)); if (r == 0) goto runtime_execute_function_fail; W_U8(EX_DEC_A(insn), (u8)(R_U8(EX_DEC_B(insn)) / r)); break; }
			case EX_OP_DIV_I16: { i16 r = R_I16(EX_DEC_C(insn)); if (r == 0) goto runtime_execute_function_fail; i16 l = R_I16(EX_DEC_B(insn)); W_I16(EX_DEC_A(insn), (l == -32768 && r == -1) ? -32768 : (i16)(l / r)); break; }
			case EX_OP_DIV_U16: { u16 r = R_U16(EX_DEC_C(insn)); if (r == 0) goto runtime_execute_function_fail; W_U16(EX_DEC_A(insn), (u16)(R_U16(EX_DEC_B(insn)) / r)); break; }
			case EX_OP_DIV_I32: { i32 r = R_I32(EX_DEC_C(insn)); if (r == 0) goto runtime_execute_function_fail; i32 l = R_I32(EX_DEC_B(insn)); W_I32(EX_DEC_A(insn), (l == INT32_MIN && r == -1) ? INT32_MIN : (l / r)); break; }
			case EX_OP_DIV_U32: { u32 r = R_U32(EX_DEC_C(insn)); if (r == 0) goto runtime_execute_function_fail; W_U32(EX_DEC_A(insn), R_U32(EX_DEC_B(insn)) / r); break; }
			case EX_OP_DIV_I64: { i64 r = R_I64(EX_DEC_C(insn)); if (r == 0) goto runtime_execute_function_fail; i64 l = R_I64(EX_DEC_B(insn)); W_I64(EX_DEC_A(insn), (l == INT64_MIN && r == -1) ? INT64_MIN : (l / r)); break; }
			case EX_OP_DIV_U64: { u64 r = R_U64(EX_DEC_C(insn)); if (r == 0) goto runtime_execute_function_fail; W_U64(EX_DEC_A(insn), R_U64(EX_DEC_B(insn)) / r); break; }
			case EX_OP_MOD_I8:  { i8 r = R_I8(EX_DEC_C(insn)); if (r == 0) goto runtime_execute_function_fail; i8 l = R_I8(EX_DEC_B(insn)); W_I8(EX_DEC_A(insn), (l == -128 && r == -1) ? 0 : (i8)(l % r)); break; }
			case EX_OP_MOD_U8:  { u8 r = R_U8(EX_DEC_C(insn)); if (r == 0) goto runtime_execute_function_fail; W_U8(EX_DEC_A(insn), (u8)(R_U8(EX_DEC_B(insn)) % r)); break; }
			case EX_OP_MOD_I16: { i16 r = R_I16(EX_DEC_C(insn)); if (r == 0) goto runtime_execute_function_fail; i16 l = R_I16(EX_DEC_B(insn)); W_I16(EX_DEC_A(insn), (l == -32768 && r == -1) ? 0 : (i16)(l % r)); break; }
			case EX_OP_MOD_U16: { u16 r = R_U16(EX_DEC_C(insn)); if (r == 0) goto runtime_execute_function_fail; W_U16(EX_DEC_A(insn), (u16)(R_U16(EX_DEC_B(insn)) % r)); break; }
			case EX_OP_MOD_I32: { i32 r = R_I32(EX_DEC_C(insn)); if (r == 0) goto runtime_execute_function_fail; i32 l = R_I32(EX_DEC_B(insn)); W_I32(EX_DEC_A(insn), (l == INT32_MIN && r == -1) ? 0 : (l % r)); break; }
			case EX_OP_MOD_U32: { u32 r = R_U32(EX_DEC_C(insn)); if (r == 0) goto runtime_execute_function_fail; W_U32(EX_DEC_A(insn), R_U32(EX_DEC_B(insn)) % r); break; }
			case EX_OP_MOD_I64: { i64 r = R_I64(EX_DEC_C(insn)); if (r == 0) goto runtime_execute_function_fail; i64 l = R_I64(EX_DEC_B(insn)); W_I64(EX_DEC_A(insn), (l == INT64_MIN && r == -1) ? 0 : (l % r)); break; }
			case EX_OP_MOD_U64: { u64 r = R_U64(EX_DEC_C(insn)); if (r == 0) goto runtime_execute_function_fail; W_U64(EX_DEC_A(insn), R_U64(EX_DEC_B(insn)) % r); break; }
			case EX_OP_NEG_I32: W_U32(EX_DEC_A(insn), (u32)(0u - R_U32(EX_DEC_B(insn)))); break;
			case EX_OP_NEG_I64: W_U64(EX_DEC_A(insn), (u64)(0ull - R_U64(EX_DEC_B(insn)))); break;
			case EX_OP_NEG_F32: W_F32(EX_DEC_A(insn), -R_F32(EX_DEC_B(insn))); break;
			case EX_OP_NEG_F64: W_F64(EX_DEC_A(insn), -R_F64(EX_DEC_B(insn))); break;
			case EX_OP_SQRT_F32: W_F32(EX_DEC_A(insn), sqrtf(R_F32(EX_DEC_B(insn)))); break;
			case EX_OP_SQRT_F64: W_F64(EX_DEC_A(insn), sqrt(R_F64(EX_DEC_B(insn)))); break;
			case EX_OP_NOT:     W_U32(EX_DEC_A(insn), R_U8(EX_DEC_B(insn)) == 0u ? 1u : 0u); break;
			case EX_OP_BNOT_32: W_U32(EX_DEC_A(insn), ~R_U32(EX_DEC_B(insn))); break;
			case EX_OP_BNOT_64: W_U64(EX_DEC_A(insn), ~R_U64(EX_DEC_B(insn))); break;
			case EX_OP_BAND_32: W_U32(EX_DEC_A(insn), R_U32(EX_DEC_B(insn)) & R_U32(EX_DEC_C(insn))); break;
			case EX_OP_BAND_64: W_U64(EX_DEC_A(insn), R_U64(EX_DEC_B(insn)) & R_U64(EX_DEC_C(insn))); break;
			case EX_OP_BOR_32:  W_U32(EX_DEC_A(insn), R_U32(EX_DEC_B(insn)) | R_U32(EX_DEC_C(insn))); break;
			case EX_OP_BOR_64:  W_U64(EX_DEC_A(insn), R_U64(EX_DEC_B(insn)) | R_U64(EX_DEC_C(insn))); break;
			case EX_OP_BXOR_32: W_U32(EX_DEC_A(insn), R_U32(EX_DEC_B(insn)) ^ R_U32(EX_DEC_C(insn))); break;
			case EX_OP_BXOR_64: W_U64(EX_DEC_A(insn), R_U64(EX_DEC_B(insn)) ^ R_U64(EX_DEC_C(insn))); break;
			case EX_OP_SHL_8:   { u64 c = R_U64(EX_DEC_C(insn)); W_U8(EX_DEC_A(insn),  c >= 8u  ? 0u : (u8)(R_U8(EX_DEC_B(insn)) << c)); break; }
			case EX_OP_SHL_16:  { u64 c = R_U64(EX_DEC_C(insn)); W_U16(EX_DEC_A(insn), c >= 16u ? 0u : (u16)(R_U16(EX_DEC_B(insn)) << c)); break; }
			case EX_OP_SHL_32:  { u64 c = R_U64(EX_DEC_C(insn)); W_U32(EX_DEC_A(insn), c >= 32u ? 0u : (R_U32(EX_DEC_B(insn)) << c)); break; }
			case EX_OP_SHL_64:  { u64 c = R_U64(EX_DEC_C(insn)); W_U64(EX_DEC_A(insn), c >= 64u ? 0u : (R_U64(EX_DEC_B(insn)) << c)); break; }
			case EX_OP_SHR_I8:  { u64 c = R_U64(EX_DEC_C(insn)); i8  v = R_I8(EX_DEC_B(insn));  W_I8(EX_DEC_A(insn),  c >= 8u  ? (v < 0 ? -1 : 0) : (i8)(v >> c)); break; }
			case EX_OP_SHR_U8:  { u64 c = R_U64(EX_DEC_C(insn)); W_U8(EX_DEC_A(insn),  c >= 8u  ? 0u : (u8)(R_U8(EX_DEC_B(insn)) >> c)); break; }
			case EX_OP_SHR_I16: { u64 c = R_U64(EX_DEC_C(insn)); i16 v = R_I16(EX_DEC_B(insn)); W_I16(EX_DEC_A(insn), c >= 16u ? (v < 0 ? -1 : 0) : (i16)(v >> c)); break; }
			case EX_OP_SHR_U16: { u64 c = R_U64(EX_DEC_C(insn)); W_U16(EX_DEC_A(insn), c >= 16u ? 0u : (u16)(R_U16(EX_DEC_B(insn)) >> c)); break; }
			case EX_OP_SHR_I32: { u64 c = R_U64(EX_DEC_C(insn)); i32 v = R_I32(EX_DEC_B(insn)); W_I32(EX_DEC_A(insn), c >= 32u ? (v < 0 ? -1 : 0) : (v >> c)); break; }
			case EX_OP_SHR_U32: { u64 c = R_U64(EX_DEC_C(insn)); W_U32(EX_DEC_A(insn), c >= 32u ? 0u : (R_U32(EX_DEC_B(insn)) >> c)); break; }
			case EX_OP_SHR_I64: { u64 c = R_U64(EX_DEC_C(insn)); i64 v = R_I64(EX_DEC_B(insn)); W_I64(EX_DEC_A(insn), c >= 64u ? (v < 0 ? -1 : 0) : (v >> c)); break; }
			case EX_OP_SHR_U64: { u64 c = R_U64(EX_DEC_C(insn)); W_U64(EX_DEC_A(insn), c >= 64u ? 0u : (R_U64(EX_DEC_B(insn)) >> c)); break; }
			case EX_OP_EQ:
			case EX_OP_NE:
			case EX_OP_LT:
			case EX_OP_LE:
			case EX_OP_GT:
			case EX_OP_GE: {
				const ex_type_kind kind = (ex_type_kind)runtime_read_u32();
				const u32 rb = EX_DEC_B(insn);
				const u32 rc = EX_DEC_C(insn);
				int res = 0;
				switch (kind) {
					case EX_TYPE_BOOL: case EX_TYPE_U8: { u8 l = R_U8(rb), r = R_U8(rc); res = op == EX_OP_EQ ? l == r : op == EX_OP_NE ? l != r : op == EX_OP_LT ? l < r : op == EX_OP_LE ? l <= r : op == EX_OP_GT ? l > r : l >= r; break; }
					case EX_TYPE_I8: { i8 l = R_I8(rb), r = R_I8(rc); res = op == EX_OP_EQ ? l == r : op == EX_OP_NE ? l != r : op == EX_OP_LT ? l < r : op == EX_OP_LE ? l <= r : op == EX_OP_GT ? l > r : l >= r; break; }
					case EX_TYPE_I16: { i16 l = R_I16(rb), r = R_I16(rc); res = op == EX_OP_EQ ? l == r : op == EX_OP_NE ? l != r : op == EX_OP_LT ? l < r : op == EX_OP_LE ? l <= r : op == EX_OP_GT ? l > r : l >= r; break; }
					case EX_TYPE_U16: { u16 l = R_U16(rb), r = R_U16(rc); res = op == EX_OP_EQ ? l == r : op == EX_OP_NE ? l != r : op == EX_OP_LT ? l < r : op == EX_OP_LE ? l <= r : op == EX_OP_GT ? l > r : l >= r; break; }
					case EX_TYPE_I32: case EX_TYPE_ENUM: { i32 l = R_I32(rb), r = R_I32(rc); res = op == EX_OP_EQ ? l == r : op == EX_OP_NE ? l != r : op == EX_OP_LT ? l < r : op == EX_OP_LE ? l <= r : op == EX_OP_GT ? l > r : l >= r; break; }
					case EX_TYPE_U32: case EX_TYPE_FUNCTION: { u32 l = R_U32(rb), r = R_U32(rc); res = op == EX_OP_EQ ? l == r : op == EX_OP_NE ? l != r : op == EX_OP_LT ? l < r : op == EX_OP_LE ? l <= r : op == EX_OP_GT ? l > r : l >= r; break; }
					case EX_TYPE_I64: { i64 l = R_I64(rb), r = R_I64(rc); res = op == EX_OP_EQ ? l == r : op == EX_OP_NE ? l != r : op == EX_OP_LT ? l < r : op == EX_OP_LE ? l <= r : op == EX_OP_GT ? l > r : l >= r; break; }
					case EX_TYPE_U64: case EX_TYPE_CPTR: { u64 l = R_U64(rb), r = R_U64(rc); res = op == EX_OP_EQ ? l == r : op == EX_OP_NE ? l != r : op == EX_OP_LT ? l < r : op == EX_OP_LE ? l <= r : op == EX_OP_GT ? l > r : l >= r; break; }
					case EX_TYPE_F32: { f32 l = R_F32(rb), r = R_F32(rc); res = op == EX_OP_EQ ? l == r : op == EX_OP_NE ? l != r : op == EX_OP_LT ? l < r : op == EX_OP_LE ? l <= r : op == EX_OP_GT ? l > r : l >= r; break; }
					case EX_TYPE_F64: { f64 l = R_F64(rb), r = R_F64(rc); res = op == EX_OP_EQ ? l == r : op == EX_OP_NE ? l != r : op == EX_OP_LT ? l < r : op == EX_OP_LE ? l <= r : op == EX_OP_GT ? l > r : l >= r; break; }
					default: break;
				}
				W_U32(EX_DEC_A(insn), (u32)res);
				break;
			}
			case EX_OP_JE_I32:  { const i32 off = runtime_read_i32(); if (R_I32(EX_DEC_A(insn)) == R_I32(EX_DEC_B(insn))) ip += off; break; }
			case EX_OP_JNE_I32: { const i32 off = runtime_read_i32(); if (R_I32(EX_DEC_A(insn)) != R_I32(EX_DEC_B(insn))) ip += off; break; }
			case EX_OP_JLT_I32: { const i32 off = runtime_read_i32(); if (R_I32(EX_DEC_A(insn)) <  R_I32(EX_DEC_B(insn))) ip += off; break; }
			case EX_OP_JLE_I32: { const i32 off = runtime_read_i32(); if (R_I32(EX_DEC_A(insn)) <= R_I32(EX_DEC_B(insn))) ip += off; break; }
			case EX_OP_JGT_I32: { const i32 off = runtime_read_i32(); if (R_I32(EX_DEC_A(insn)) >  R_I32(EX_DEC_B(insn))) ip += off; break; }
			case EX_OP_JGE_I32: { const i32 off = runtime_read_i32(); if (R_I32(EX_DEC_A(insn)) >= R_I32(EX_DEC_B(insn))) ip += off; break; }
			case EX_OP_JE_I64:  { const i32 off = runtime_read_i32(); if (R_I64(EX_DEC_A(insn)) == R_I64(EX_DEC_B(insn))) ip += off; break; }
			case EX_OP_JNE_I64: { const i32 off = runtime_read_i32(); if (R_I64(EX_DEC_A(insn)) != R_I64(EX_DEC_B(insn))) ip += off; break; }
			case EX_OP_JLT_I64: { const i32 off = runtime_read_i32(); if (R_I64(EX_DEC_A(insn)) <  R_I64(EX_DEC_B(insn))) ip += off; break; }
			case EX_OP_JLE_I64: { const i32 off = runtime_read_i32(); if (R_I64(EX_DEC_A(insn)) <= R_I64(EX_DEC_B(insn))) ip += off; break; }
			case EX_OP_JGT_I64: { const i32 off = runtime_read_i32(); if (R_I64(EX_DEC_A(insn)) >  R_I64(EX_DEC_B(insn))) ip += off; break; }
			case EX_OP_JGE_I64: { const i32 off = runtime_read_i32(); if (R_I64(EX_DEC_A(insn)) >= R_I64(EX_DEC_B(insn))) ip += off; break; }
			case EX_OP_JLT_F64: { const i32 off = runtime_read_i32(); if (!(R_F64(EX_DEC_A(insn)) >= R_F64(EX_DEC_B(insn)))) ip += off; break; }
			case EX_OP_JLE_F64: { const i32 off = runtime_read_i32(); if (!(R_F64(EX_DEC_A(insn)) >  R_F64(EX_DEC_B(insn)))) ip += off; break; }
			case EX_OP_JGT_F64: { const i32 off = runtime_read_i32(); if (!(R_F64(EX_DEC_A(insn)) <= R_F64(EX_DEC_B(insn)))) ip += off; break; }
			case EX_OP_JGE_F64: { const i32 off = runtime_read_i32(); if (!(R_F64(EX_DEC_A(insn)) <  R_F64(EX_DEC_B(insn)))) ip += off; break; }
			case EX_OP_JE_I32_S8:  { const i32 off = runtime_read_i32(); if (R_I32(EX_DEC_A(insn)) == (i32)(i8)EX_DEC_B(insn)) ip += off; break; }
			case EX_OP_JNE_I32_S8: { const i32 off = runtime_read_i32(); if (R_I32(EX_DEC_A(insn)) != (i32)(i8)EX_DEC_B(insn)) ip += off; break; }
			case EX_OP_JLT_I32_S8: { const i32 off = runtime_read_i32(); if (R_I32(EX_DEC_A(insn)) <  (i32)(i8)EX_DEC_B(insn)) ip += off; break; }
			case EX_OP_JLE_I32_S8: { const i32 off = runtime_read_i32(); if (R_I32(EX_DEC_A(insn)) <= (i32)(i8)EX_DEC_B(insn)) ip += off; break; }
			case EX_OP_JGT_I32_S8: { const i32 off = runtime_read_i32(); if (R_I32(EX_DEC_A(insn)) >  (i32)(i8)EX_DEC_B(insn)) ip += off; break; }
			case EX_OP_JGE_I32_S8: { const i32 off = runtime_read_i32(); if (R_I32(EX_DEC_A(insn)) >= (i32)(i8)EX_DEC_B(insn)) ip += off; break; }
			case EX_OP_INC_JLT_I32: { const i32 off = runtime_read_i32(); const u32 r = EX_DEC_A(insn); const i32 v = R_I32(r) + 1; W_I32(r, v); if (v < R_I32(EX_DEC_B(insn))) ip += off; break; }
			case EX_OP_INC_JLT_I64: { const i32 off = runtime_read_i32(); const u32 r = EX_DEC_A(insn); const i64 v = R_I64(r) + 1; W_I64(r, v); if (v < R_I64(EX_DEC_B(insn))) ip += off; break; }
			case EX_OP_JUMP:
				ip += (ptrdiff_t)EX_DEC_S24(insn) * 4;
				break;
			case EX_OP_JZ:  { const i32 off = runtime_read_i32(); if (R_U8(EX_DEC_A(insn)) == 0u) ip += off; break; }
			case EX_OP_JNZ: { const i32 off = runtime_read_i32(); if (R_U8(EX_DEC_A(insn)) != 0u) ip += off; break; }
			case EX_OP_RETURN_BASE: {
				if (task->call_depth == initial->call_depth) {
					const u32 size = fn->return_size;
					task->step_action = EX_DEBUG_CONTINUE;
					task->stack_top = frame + size;
					task->result_size = size;
					task->frame = initial->frame;
					task->has_call_start = false;
					return EX_CALL_RESULT_OK;
				}
				task->call_depth--;
				const runtime_call_frame caller = task->call_stack[task->call_depth];
				fn = caller.function;
				ip = caller.ip;
				task->frame = caller.frame;
				frame = caller.frame;
				regs = (ex_reg*)frame;
				task->stack_top = caller.stack_top;
				break;
			}
			case EX_OP_YIELD: {
				task->suspended_yield_destination = runtime_read_u32();
				task->suspended_yield_type = runtime_read_u32();
				task->suspended_yield_size = runtime_read_u32();
				task->pause_event.reason = EX_DEBUG_PAUSE_YIELD;
				task->pause_event.message = (ex_string_view){NULL, 0};
				goto runtime_execute_function_suspend;
			}
			case EX_OP_BREAK:
			default:
				goto runtime_execute_function_fail;
		}
	}

#undef R_I32
#undef R_U32
#undef R_I64
#undef R_U64
#undef R_F32
#undef R_F64
#undef R_U8
#undef R_I8
#undef R_U16
#undef R_I16
#undef R_PTR
#undef W_I32
#undef W_U32
#undef W_I64
#undef W_U64
#undef W_F32
#undef W_F64
#undef W_U8
#undef W_I8
#undef W_U16
#undef W_I16
#undef W_PTR

runtime_execute_function_fail:
	if (!trap_already_reified) {
		const u32 code_offset = (u32)(ip - fn->code);
		const ex_bytecode_source_map_entry* entry = NULL;
		for (u32 i = 0; i < fn->source_map_count; ++i) {
			if (fn->source_map[i].code_offset >= code_offset) break;
			entry = &fn->source_map[i];
		}
		ip = entry ? fn->code + entry->code_offset : fn->code;
	}
	call_result = 	(op >= EX_OP_DIV_I8 && op <= EX_OP_DIV_U64) || op == EX_OP_DIV_F32 || op == EX_OP_DIV_F64 ? EX_CALL_RESULT_DIVISION_BY_ZERO
					: (op >= EX_OP_MOD_I8 && op <= EX_OP_MOD_U64) ? EX_CALL_RESULT_MODULO_BY_ZERO
					: (op >= EX_OP_LOAD_INDEXED_32 && op <= EX_OP_SLICE_REF) ? EX_CALL_RESULT_INDEX_OUT_OF_BOUNDS
					: (op == EX_OP_CALL_DIRECT || op == EX_OP_CALL_NATIVE || op == EX_OP_CALL_INDIRECT) ? EX_CALL_RESULT_INVALID_FUNCTION_CALL
					: EX_CALL_RESULT_RUNTIME_ERROR;
	if (panic_message.begin) failure_result = EX_CALL_RESULT_PANIC;
	if (failure_result != EX_CALL_RESULT_OK) call_result = failure_result;
	if (call_result == EX_CALL_RESULT_PANIC && !trap_already_reified) runtime_report_error(task, fn, ip, panic_message);
	// A task error suspends using the same reified frame as EX_OP_BREAK;
	// state is left exactly as-is instead of being unwound.
	task->pause_event.reason = EX_DEBUG_PAUSE_ERROR;
	task->pause_event.message = call_result == EX_CALL_RESULT_PANIC ? panic_message : (ex_string_view){NULL, 0};

runtime_execute_function_suspend:
	// A completed STEP_OUT reports the call site the stepped-out frame
	// returned into rather than the first statement boundary reached after the
	// return (the trap this pause fires on). The caller's frame on
	// call_stack[call_depth] was saved with ip as the return address just past
	// its CALL_DIRECT (the same convention debugger.c's
	// debug_frame_lookup_offset relies on), so ip - 1 resolves back to the
	// call statement. The suspension itself stays parked at the real resume
	// point (the boundary trap) so a CONTINUE re-executes correctly.
	const int step_out_completed =
		task->step_action == EX_DEBUG_STEP_OUT &&
		task->pause_event.reason == EX_DEBUG_PAUSE_STEP &&
		task->call_depth < task->step_start_call_depth;
	task->step_action = EX_DEBUG_CONTINUE;
	task->suspended_frame = (runtime_call_frame){ fn, ip, task->frame, task->stack_top };
	task->is_suspended = true;
	if (step_out_completed && task->call_depth < task->call_stack_capacity) {
		const runtime_call_frame* caller = &task->call_stack[task->call_depth];
		if (caller->function && caller->ip > caller->function->code) {
			const u32 caller_offset = (u32)(caller->ip - 1u - caller->function->code);
			if (runtime_debug_frame_location(task->bytecode, caller->function, caller_offset, &task->pause_event.location)) {
				return EX_CALL_RESULT_SUSPENDED;
			}
		}
	}
	if (!runtime_debug_frame_location(task->bytecode, fn, (u32)(ip - fn->code), &task->pause_event.location)) {
		task->pause_event.location = (ex_debug_location){ {NULL, 0}, 0u, 0u };
	}
	return call_result;
}

u32 ex_jit_slice_equal(const u8* lhs, const u8* rhs, u32 element_size, u32 element_kind) {
	ex_runtime_slice a = {NULL, 0}, b = {NULL, 0};
	memcpy(&a, lhs, sizeof(a));
	memcpy(&b, rhs, sizeof(b));
	return runtime_slice_equal(a, b, element_size, (ex_type_kind)element_kind) ? 1u : 0u;
}

ex_call_result ex_jit_call_indirect_fallback(ex_task* task, u8* caller_frame, u64 callee_and_arg_off, u64 caller_and_bc_off, u32 jit_depth) {
	const u32 callee_index = (u32)(callee_and_arg_off >> 32);
	const u32 arg_off = (u32)(callee_and_arg_off & 0xffffffffull);
	const u32 caller_index = (u32)(caller_and_bc_off >> 32);
	const u32 caller_bc_off = (u32)(caller_and_bc_off & 0xffffffffull);

	task->jit_trap_from_vm = false;
	if (callee_index >= task->bytecode->function_count) {
		return EX_CALL_RESULT_INVALID_FUNCTION_CALL;
	}
	const ex_function_bc* callee = &task->bytecode->functions[callee_index];
	if (callee->kind == EX_FUNCTION_NATIVE) {
		return ex_jit_call_native(task, caller_frame, callee_and_arg_off, caller_and_bc_off, jit_depth);
	}
	if (!callee->code || callee->code_size == 0u) {
		return EX_CALL_RESULT_INVALID_FUNCTION_CALL;
	}
	if (jit_depth >= EX_MAX_CALL_DEPTH) return EX_CALL_RESULT_CALL_DEPTH;
	if (!runtime_grow_call_stack(task, jit_depth + 1u)) return EX_CALL_RESULT_OUT_OF_MEMORY;

	u8* const arg_ptr = caller_frame + arg_off;
	if (arg_ptr + callee->frame_size > task->stack_end) return EX_CALL_RESULT_STACK_OVERFLOW;

	const u32 saved_depth = task->call_depth;
	const bool saved_has = task->has_call_start;
	const runtime_restore_point saved_start = task->call_start;
	u8* const saved_frame = task->frame;
	u8* const saved_top = task->stack_top;
	const u32 saved_result = task->result_size;

	// Clear any unpopulated JIT frames between saved_depth and jit_depth, and populate
	// call_stack[jit_depth] with the immediate JIT caller so VM/native stack walks stay valid.
	if (jit_depth > saved_depth) {
		memset(task->call_stack + saved_depth, 0, sizeof(runtime_call_frame) * (size_t)(jit_depth - saved_depth));
	}
	const ex_function_bc* caller_fn = caller_index < task->bytecode->function_count
		? &task->bytecode->functions[caller_index] : NULL;
	u8* const caller_top = caller_fn ? caller_frame + caller_fn->frame_size : saved_top;
	const u8* const caller_ip = (caller_fn && caller_fn->code && caller_bc_off <= caller_fn->code_size)
		? caller_fn->code + caller_bc_off : (caller_fn ? caller_fn->code : NULL);
	task->call_stack[jit_depth] = (runtime_call_frame){ caller_fn, caller_ip, caller_frame, caller_top };

	task->call_depth = jit_depth + 1u;
	task->has_call_start = false;
	task->stack_top = arg_ptr + callee->param_size;
	const ex_call_result res = runtime_execute_function(task, callee, NULL);

	task->has_call_start = saved_has;
	task->call_start = saved_start;
	if (res == EX_CALL_RESULT_OK) {
		task->call_depth = saved_depth;
		task->frame = saved_frame;
		task->stack_top = saved_top;
		task->result_size = saved_result;
	} else {
		task->jit_trap_depth = task->call_depth;
		task->jit_trap_from_vm = true;
	}
	return res;
}

static ex_runtime* runtime_create_base(ex_bytecode* bytecode, ex_host* host) {
	if (!bytecode) return NULL;
	if (!host) host = bytecode->host;
	if (!host || !host->arena.allocate) return NULL;

	ex_runtime* runtime = (ex_runtime*)runtime_allocate_host(host, sizeof(ex_runtime), sizeof(void*));
	if (runtime) memset(runtime, 0, sizeof(ex_runtime));
	if (!runtime) return NULL;

	runtime->bytecode = bytecode;
	runtime->host = host;
	// installed before the global initializers run, they may call extern functions
	runtime->native_resolver = host->native_resolver;
	runtime->native_resolver_userdata = host->native_resolver_userdata;
	runtime->arena = &host->arena;
	runtime->global_size = bytecode->global_size;
	runtime->globals = (u8*)runtime_allocate_host(runtime->host, bytecode->global_size ? bytecode->global_size : 1u, 1u);
	if (runtime->globals) memset(runtime->globals, 0, bytecode->global_size ? bytecode->global_size : 1u);
	if (!runtime->globals) {
		runtime_deallocate_host(host, runtime);
		return NULL;
	}
	if (bytecode->function_count > 0u) {
		runtime->native_callbacks = (ex_native_fn*)runtime_allocate_host(runtime->host, sizeof(ex_native_fn) * (size_t)bytecode->function_count, sizeof(void*));
		if (runtime->native_callbacks) memset(runtime->native_callbacks, 0, sizeof(ex_native_fn) * (size_t)bytecode->function_count);
		if (!runtime->native_callbacks) {
			runtime_deallocate_host(runtime->host, runtime->globals);
			runtime_deallocate_host(runtime->host, runtime);
			return NULL;
		}
		runtime->native_callback_count = bytecode->function_count;
		runtime_bind_builtin_callbacks(runtime);
	}
	return runtime;
}

static bool runtime_run_global_init(ex_runtime* runtime) {
	const ex_bytecode* bytecode = runtime->bytecode;
	if (bytecode->has_global_init && bytecode->function_count > 0u) {
		// Global initialization gets a private stack, but its writes target the
		// runtime-global storage. A suspension during creation is unsupported.
		ex_task* init_task = ex_task_create(runtime);
		if (!init_task || runtime_execute_function(init_task, &bytecode->functions[bytecode->function_count - 1u], NULL) != EX_CALL_RESULT_OK) {
			if (init_task) ex_task_destroy(init_task);
			return false;
		}
		ex_task_destroy(init_task);
	}
	return true;
}

ex_runtime* ex_runtime_create(ex_bytecode* bytecode, ex_host* host, const ex_runtime_options* options) {
	ex_runtime* runtime = runtime_create_base(bytecode, host);
	if (!runtime) return NULL;
	const bool enable_jit = options ? options->enable_jit : true;
	if (enable_jit) {
		runtime->jit = ex_jit_compile_runtime(runtime);
	}
	if (!runtime_run_global_init(runtime)) {
		ex_runtime_destroy(runtime);
		return NULL;
	}
	return runtime;
}

ex_runtime* ex_runtime_create_aot(ex_bytecode* bytecode, ex_host* host, const ex_aot_module* mod) {
	if (!mod) return NULL;
	ex_runtime* runtime = runtime_create_base(bytecode, host);
	if (!runtime) return NULL;
	runtime->jit = ex_jit_attach_aot(runtime, mod);
	if (!runtime->jit || !runtime_run_global_init(runtime)) {
		ex_runtime_destroy(runtime);
		return NULL;
	}
	return runtime;
}

void ex_runtime_destroy(ex_runtime* runtime) {
	if (!runtime) return;
	ex_jit_destroy(runtime->jit, runtime->host);
	runtime_deallocate_host(runtime->host, runtime->string_ring);
	runtime_deallocate_host(runtime->host, runtime->globals);
	runtime_deallocate_host(runtime->host, runtime->native_callbacks);
	runtime_deallocate_host(runtime->host, runtime);
}

ex_task* ex_task_create(ex_runtime* runtime) {
	if (!runtime || !runtime->bytecode) return NULL;
	ex_task* task = (ex_task*)runtime_allocate_host(runtime->host, sizeof(ex_task), sizeof(void*));
	if (task) memset(task, 0, sizeof(ex_task));
	if (!task) return NULL;

	task->runtime = runtime;
	task->host = runtime->host;
	task->bytecode = runtime->bytecode;
	task->globals = runtime->globals;
	task->stack = (u8*)runtime_allocate_host(runtime->host, EX_STACK_CAPACITY_BYTES, sizeof(void*));
	if (task->stack) memset(task->stack, 0, EX_STACK_CAPACITY_BYTES);
	if (!task->stack) {
		runtime_deallocate_host(runtime->host, task);
		return NULL;
	}
	task->call_stack = (runtime_call_frame*)runtime_allocate_host(runtime->host, sizeof(runtime_call_frame) * EX_INITIAL_CALL_STACK_CAPACITY, sizeof(void*));
	if (!task->call_stack) {
		runtime_deallocate_host(runtime->host, task->stack);
		runtime_deallocate_host(runtime->host, task);
		return NULL;
	}
	task->call_stack_capacity = EX_INITIAL_CALL_STACK_CAPACITY;
	task->stack_end = task->stack + EX_STACK_CAPACITY_BYTES;
	task->stack_top = task->stack;
	task->frame = task->stack;
	task->result_size = 0u;
	task->call_depth = 0u;
	task->has_call_start = false;
	task->is_suspended = false;
	task->step_action = EX_DEBUG_CONTINUE;
	task->state = EX_TASK_READY;
	return task;
}

void ex_task_destroy(ex_task* task) {
	if (!task) return;
	runtime_deallocate_host(task->runtime->host, task->call_stack);
	runtime_deallocate_host(task->runtime->host, task->stack);
	runtime_deallocate_host(task->runtime->host, task);
}

ex_task_state ex_task_get_state(const ex_task* task) {
	return task ? task->state : EX_TASK_FAILED;
}
ex_result ex_runtime_set_native_resolver(ex_runtime* runtime, ex_native_resolver_fn resolver, void* userdata) {
	if (!runtime) return EX_RESULT_INVALID_ARGUMENT;
	runtime->native_resolver = resolver;
	runtime->native_resolver_userdata = userdata;
	return EX_RESULT_OK;
}

static void task_read_value(ex_task* task, i32 index, void* out, u32 size) {
	if (!task || !out) return;
	u8* p = NULL;
	if (index == -1) {
		if (task->result_size > 0u && task->stack_top >= task->stack + task->result_size)
			p = task->stack_top - task->result_size;
	} else if (index >= 0) {
		p = task->stack + (u32)index * size;
		if (p + size > task->stack_top) p = NULL;
	}
	if (p) memcpy(out, p, size);
}

const void* ex_task_result(ex_task* task, u32* size) {
	if (size) *size = 0u;
	if (!task || task->result_size == 0u || task->stack_top < task->stack + task->result_size) return NULL;
	if (size) *size = task->result_size;
	return task->stack_top - task->result_size;
}

i32 ex_task_to_bool(ex_task* task, i32 index) { u8 v = 0; task_read_value(task, index, &v, 1u); return v != 0u; }
i8 ex_task_to_i8(ex_task* task, i32 index) { i8 v = 0; task_read_value(task, index, &v, 1u); return v; }
u8 ex_task_to_u8(ex_task* task, i32 index) { u8 v = 0; task_read_value(task, index, &v, 1u); return v; }
i16 ex_task_to_i16(ex_task* task, i32 index) { i16 v = 0; task_read_value(task, index, &v, 2u); return v; }
u16 ex_task_to_u16(ex_task* task, i32 index) { u16 v = 0; task_read_value(task, index, &v, 2u); return v; }
i32 ex_task_to_i32(ex_task* task, i32 index) { i32 v = 0; task_read_value(task, index, &v, 4u); return v; }
u32 ex_task_to_u32(ex_task* task, i32 index) { u32 v = 0; task_read_value(task, index, &v, 4u); return v; }
i64 ex_task_to_i64(ex_task* task, i32 index) { i64 v = 0; task_read_value(task, index, &v, 8u); return v; }
u64 ex_task_to_u64(ex_task* task, i32 index) { u64 v = 0; task_read_value(task, index, &v, 8u); return v; }
float ex_task_to_f32(ex_task* task, i32 index) { float v = 0.0f; task_read_value(task, index, &v, 4u); return v; }
double ex_task_to_f64(ex_task* task, i32 index) { double v = 0.0; task_read_value(task, index, &v, 8u); return v; }

ex_string_view ex_task_to_string(ex_task* task, i32 index) {
	ex_runtime_slice slice = {NULL, 0};
	task_read_value(task, index, &slice, (u32)sizeof(slice));
	return (ex_string_view){(const char*)slice.data, slice.length};
}

void* ex_task_to_ptr(ex_task* task, i32 index) {
	void* value = NULL;
	task_read_value(task, index, &value, (u32)sizeof(value));
	return value;
}

static ex_call_result runtime_call_function(ex_task* task, const ex_function_bc* function, const void* args, u32 args_size) {
	if (args_size != function->param_size) {
		task->state = EX_TASK_FAILED;
		return EX_CALL_RESULT_INVALID_ARGUMENT;
	}
	if (args_size > 0u && !args) {
		task->state = EX_TASK_FAILED;
		return EX_CALL_RESULT_INVALID_ARGUMENT;
	}
	if (function->param_size > EX_STACK_CAPACITY_BYTES) {
		task->state = EX_TASK_FAILED;
		return EX_CALL_RESULT_INVALID_ARGUMENT;
	}

	task->stack_top = task->stack;
	task->frame = task->stack;
	task->result_size = 0u;
	task->call_depth = 0u;
	task->has_call_start = false;
	task->is_suspended = false;
	if (args_size) memcpy(task->stack, args, args_size);
	task->stack_top += args_size;

	task->executing = true;
	const ex_call_result result = runtime_execute_function(task, function, NULL);
	task->executing = false;
	if (task->is_suspended) task->state = EX_TASK_SUSPENDED;
	else if (result == EX_CALL_RESULT_OK) task->state = EX_TASK_READY;
	else task->state = EX_TASK_FAILED;
	return result;
}

ex_call_result ex_call(ex_task* task, ex_string_view function_name, const void* args, u32 args_size) {
	if (!task) return EX_CALL_RESULT_INVALID_ARGUMENT;
	if (task->executing || task->is_suspended) return EX_CALL_RESULT_INVALID_STATE;

	task->result_size = 0u;
	const ex_function_bc* function = runtime_find_function_by_name(task->bytecode, function_name, NULL);
	if (!function) return EX_CALL_RESULT_FUNCTION_NOT_FOUND;
	return runtime_call_function(task, function, args, args_size);
}

ex_call_result ex_call_function(ex_task* task, u32 function_index, const void* args, u32 args_size) {
	if (!task) return EX_CALL_RESULT_INVALID_ARGUMENT;
	if (task->executing || task->is_suspended) return EX_CALL_RESULT_INVALID_STATE;

	task->result_size = 0u;
	if (function_index >= task->bytecode->function_count) return EX_CALL_RESULT_FUNCTION_NOT_FOUND;
	return runtime_call_function(task, &task->bytecode->functions[function_index], args, args_size);
}

ex_call_result ex_task_resume_suspended(ex_task* task) {
	if (!task) return EX_CALL_RESULT_INVALID_ARGUMENT;
	if (!task->is_suspended) return EX_CALL_RESULT_NOT_SUSPENDED;
	return runtime_execute_function(task, task->suspended_frame.function, &task->suspended_frame);
}

ex_call_result ex_task_resume(ex_task* task, const ex_type* type, const void* data, u32 size) {
	if (!task) return EX_CALL_RESULT_INVALID_ARGUMENT;
	if (task->executing) return EX_CALL_RESULT_ALREADY_EXECUTING;
	if (!task->is_suspended) return EX_CALL_RESULT_NOT_SUSPENDED;
	if (task->pause_event.reason != EX_DEBUG_PAUSE_YIELD) return EX_CALL_RESULT_NOT_RESUMABLE;

	const bool expects_value = task->suspended_yield_type != EX_TYPE_INDEX_NONE;
	if (!expects_value) {
		if (type || data || size != 0u) return EX_CALL_RESULT_INVALID_YIELD_VALUE;
	}
	else {
		if (!type || type->bytecode != task->bytecode
			|| task->suspended_yield_type >= task->bytecode->type_info_count
			|| type != &task->bytecode->type_info[task->suspended_yield_type]
			|| !data || size != task->suspended_yield_size)
		{
			return EX_CALL_RESULT_INVALID_YIELD_VALUE;
		}
		memcpy(task->suspended_frame.frame + task->suspended_yield_destination, data, size);
	}

	task->executing = true;
	const ex_call_result result = ex_task_resume_suspended(task);
	task->executing = false;
	if (task->is_suspended) task->state = EX_TASK_SUSPENDED;
	else if (result == EX_CALL_RESULT_OK) task->state = EX_TASK_READY;
	else task->state = EX_TASK_FAILED;
	return result;
}

ex_type_kind ex_bytecode_runtime_result_kind(ex_runtime* runtime, ex_string_view function_name) {
	const ex_function_bc* fn = runtime_find_function_by_name(runtime->bytecode, function_name, NULL);
	return fn ? fn->return_kind : EX_TYPE_INVALID;
}

const ex_type* ex_bytecode_runtime_result_type(ex_runtime* runtime, ex_string_view function_name) {
	const ex_function_bc* fn = runtime_find_function_by_name(runtime->bytecode, function_name, NULL);
	return fn ? ex_bytecode_type(runtime->bytecode, fn->return_type_index) : NULL;
}

i32 ex_runtime_find_function(ex_runtime* runtime, ex_string_view unit_path, ex_string_view function_name) {
	if (!runtime || !runtime->bytecode) return -1;
	const ex_bytecode* bytecode = runtime->bytecode;
	for (u32 i = 0; i < bytecode->function_count; ++i) {
		const ex_function_bc* function = &bytecode->functions[i];
		if (function->name.length != function_name.length || function->unit_path.length != unit_path.length) continue;
		if (function_name.length > 0 && memcmp(function->name.begin, function_name.begin, (size_t)function_name.length) != 0) continue;
		if (unit_path.length > 0 && memcmp(function->unit_path.begin, unit_path.begin, (size_t)unit_path.length) != 0) continue;
		return (i32)i;
	}
	return -1;
}

ex_type_kind ex_function_result_kind(ex_runtime* runtime, u32 function_index) {
	if (!runtime || function_index >= runtime->bytecode->function_count) return EX_TYPE_INVALID;
	return runtime->bytecode->functions[function_index].return_kind;
}

const ex_type* ex_function_result_type(ex_runtime* runtime, u32 function_index) {
	if (!runtime || function_index >= runtime->bytecode->function_count) return NULL;
	return ex_bytecode_type(runtime->bytecode, runtime->bytecode->functions[function_index].return_type_index);
}
