#pragma once

#include "bytecode.h"

#ifdef __cplusplus
extern "C" {
#endif

#define EX_AOT_ABI_VERSION 2u
#define EX_AOT_NO_FUNC 0xffffffffu

typedef ex_call_result (*ex_jit_trampoline_fn)(ex_task* task, u8* frame, void* target);

typedef enum ex_jit_math_unary {
	EX_JIT_MATH_SIN = 0,
	EX_JIT_MATH_COS,
	EX_JIT_MATH_TAN,
	EX_JIT_MATH_ASIN,
	EX_JIT_MATH_ACOS,
	EX_JIT_MATH_ATAN,
	EX_JIT_MATH_EXP,
	EX_JIT_MATH_LOG,
	EX_JIT_MATH_FLOOR,
	EX_JIT_MATH_CEIL,
	EX_JIT_MATH_ROUND,
	EX_JIT_MATH_ABS,
	EX_JIT_MATH_UNARY_COUNT
} ex_jit_math_unary;

typedef struct ex_jit_helpers {
	void* (*memmove_fn)(void*, const void*, size_t);
	void* (*memset_fn)(void*, int, size_t);
	ex_call_result (*call_native)(ex_task* task, u8* caller_frame, u64 callee_and_arg_off, u64 caller_and_bc_off, u32 jit_depth);
	ex_call_result (*call_indirect_fallback)(ex_task* task, u8* caller_frame, u64 callee_and_arg_off, u64 caller_and_bc_off, u32 jit_depth);
	void (*on_trap)(ex_task* task, u32 func_idx, u32 bc_off, u8* frame);
	void (*on_unwind)(ex_task* task, u32 func_idx, u32 bc_off, u8* frame);
	void (*on_panic)(ex_task* task, u32 func_idx, u32 bc_off, u8* frame, u32 msg_off);
	// `lhs` / `rhs` point at {data, length} slice pairs; returns 1 when equal, 0 otherwise.
	u32 (*slice_eq)(const u8* lhs, const u8* rhs, u32 element_size, u32 element_kind);
	f32 (*math_f32[EX_JIT_MATH_UNARY_COUNT])(f32);
	f64 (*math_f64[EX_JIT_MATH_UNARY_COUNT])(f64);
} ex_jit_helpers;

// Descriptor exported by an AOT-compiled script .obj/.dll as symbol `ex_aot_image`.
// Offsets are relative to `code_base`; EX_AOT_NO_FUNC means VM fallback.
typedef struct ex_aot_module {
	u32 abi_version;
	u32 function_count;
	u64 bytecode_hash;
	const u8* code_base;
	u32 code_size;
	u32 trampoline_offset;
	const u32* entry_offsets;
	const u32* fast_entry_offsets;
	const u8* bytecode_data;
	u32 bytecode_size;
	u32 reserved;
} ex_aot_module;

typedef struct ex_jit_state {
	void* code_buf;
	size_t code_size;
	ex_jit_trampoline_fn trampoline;
	void** entries;
	void** fast_entries;
	u32* frame_sizes;
	u32 function_count;
	u32 compiled_count;
	bool owns_code;
	ex_jit_helpers helpers;
} ex_jit_state;

ex_jit_state* ex_jit_compile_runtime(ex_runtime* runtime);
ex_jit_state* ex_jit_attach_aot(ex_runtime* runtime, const ex_aot_module* mod);
void ex_jit_destroy(ex_jit_state* jit, ex_host* host);

u64 ex_jit_bytecode_hash(const ex_bytecode* bc);
bool ex_jit_compile_pic(
	const ex_bytecode* bc,
	bool allow_empty,
	u8** out_code,
	u32* out_code_size,
	u32** out_entry_offs,
	u32** out_fast_offs,
	u32* out_compiled
);
bool ex_jit_emit_coff_obj(const ex_bytecode* bc, const char* out_path, const char* symbol_name);

// Attaches an AOT-compiled module (from a linked .obj or LoadLibrary .dll) to a runtime.
// Replaces any existing JIT state; returns true on success (ABI/hash match).
bool ex_runtime_attach_aot(ex_runtime* runtime, const ex_aot_module* mod);

// Creates a runtime bound directly to an AOT-compiled module without invoking the runtime JIT.
ex_runtime* ex_runtime_create_aot(ex_bytecode* bytecode, ex_host* host, const ex_aot_module* mod);

// Helpers implemented in runtime.c, called from JIT/AOT code
ex_call_result ex_jit_call_native(ex_task* task, u8* caller_frame, u64 callee_and_arg_off, u64 caller_and_bc_off, u32 jit_depth);
ex_call_result ex_jit_call_indirect_fallback(ex_task* task, u8* caller_frame, u64 callee_and_arg_off, u64 caller_and_bc_off, u32 jit_depth);
u32 ex_jit_slice_equal(const u8* lhs, const u8* rhs, u32 element_size, u32 element_kind);

#ifdef __cplusplus
}
#endif
