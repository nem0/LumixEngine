/*
 * evoxc.c - Standalone Evox runner/compiler
 * Usage: evoxc [--import-dir DIR] [--dump-bytecode] <script.evox> [function_name] [args...]
 *
 * Compiles and runs a Evox file. If function_name is provided,
 * calls that function with the remaining arguments. Otherwise, calls main().
 */

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "evox.h"
#include "bytecode.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

/* Private formatter and C emitter entry points; intentionally not part of the public API. */
extern ex_result evoxc_format_source(ex_string_view source, ex_arena* arena, ex_string_view* formatted);
extern ex_result evoxc_emit_c(
	ex_module* module,
	ex_host* host,
	bool optimize,
	const char* export_macro,
	ex_write_fn write,
	void* userdata
);

typedef struct evoxc_context {
	ex_host host;
	char* source;
	ex_module* module;
	ex_bytecode* bytecode;
	ex_runtime* runtime;
	ex_task* task;
} evoxc_context;

#ifdef _WIN32
typedef struct evoxc_worker_arg {
	struct evoxc_pool* pool;
	u32 worker_index;
} evoxc_worker_arg;

typedef struct evoxc_pool {
	CRITICAL_SECTION lock;
	CONDITION_VARIABLE cv_start;
	CONDITION_VARIABLE cv_done;
	HANDLE threads[16];
	evoxc_worker_arg args[16];
	u32 num_workers;
	u32 generation;
	u32 active_workers;
	int shutdown;
	ex_parallel_task_fn task;
	void* task_userdata;
	u32 count;
	volatile LONG next;
} evoxc_pool;

static void evoxc_pool_run_chunk(evoxc_pool* pool, u32 worker_index) {
	const u32 count = pool->count;
	const ex_parallel_task_fn task = pool->task;
	void* ud = pool->task_userdata;
	const LONG step = count >= pool->num_workers * 8u ? 8 : 1;
	for (;;) {
		LONG start = InterlockedExchangeAdd(&pool->next, step);
		if (start >= (LONG)count) break;
		u32 end = (u32)(start + step);
		if (end > count) end = count;
		for (u32 i = (u32)start; i < end; ++i) {
			task(ud, i, worker_index);
		}
	}
}

static DWORD WINAPI evoxc_worker_proc(LPVOID param) {
	evoxc_worker_arg* arg = (evoxc_worker_arg*)param;
	evoxc_pool* pool = arg->pool;
	const u32 wi = arg->worker_index;
	u32 seen_gen = 0;
	for (;;) {
		EnterCriticalSection(&pool->lock);
		while (!pool->shutdown && pool->generation == seen_gen) {
			SleepConditionVariableCS(&pool->cv_start, &pool->lock, INFINITE);
		}
		if (pool->shutdown) {
			LeaveCriticalSection(&pool->lock);
			return 0;
		}
		seen_gen = pool->generation;
		LeaveCriticalSection(&pool->lock);

		evoxc_pool_run_chunk(pool, wi);

		EnterCriticalSection(&pool->lock);
		pool->active_workers -= 1;
		if (pool->active_workers == 0) {
			WakeConditionVariable(&pool->cv_done);
		}
		LeaveCriticalSection(&pool->lock);
	}
}

static void evoxc_pool_init(evoxc_pool* pool) {
	memset(pool, 0, sizeof(*pool));
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	u32 n = si.dwNumberOfProcessors;
	if (n < 1) n = 1;
	if (n > 16) n = 16;
	pool->num_workers = n;
	if (n <= 1) return;
	InitializeCriticalSection(&pool->lock);
	InitializeConditionVariable(&pool->cv_start);
	InitializeConditionVariable(&pool->cv_done);
	for (u32 i = 1; i < n; ++i) {
		pool->args[i].pool = pool;
		pool->args[i].worker_index = i;
		pool->threads[i] = CreateThread(NULL, 0, evoxc_worker_proc, &pool->args[i], 0, NULL);
	}
}

static void evoxc_pool_destroy(evoxc_pool* pool) {
	if (pool->num_workers <= 1) return;
	EnterCriticalSection(&pool->lock);
	pool->shutdown = 1;
	WakeAllConditionVariable(&pool->cv_start);
	LeaveCriticalSection(&pool->lock);
	for (u32 i = 1; i < pool->num_workers; ++i) {
		if (pool->threads[i]) {
			WaitForSingleObject(pool->threads[i], INFINITE);
			CloseHandle(pool->threads[i]);
			pool->threads[i] = NULL;
		}
	}
	DeleteCriticalSection(&pool->lock);
}

static void evoxc_parallel_for(void* userdata, u32 count, ex_parallel_task_fn task, void* task_userdata) {
	evoxc_pool* pool = (evoxc_pool*)userdata;
	if (!pool || pool->num_workers <= 1 || count <= 1) {
		for (u32 i = 0; i < count; ++i) task(task_userdata, i, 0);
		return;
	}
	EnterCriticalSection(&pool->lock);
	pool->task = task;
	pool->task_userdata = task_userdata;
	pool->count = count;
	pool->next = 0;
	pool->active_workers = pool->num_workers - 1;
	pool->generation += 1;
	WakeAllConditionVariable(&pool->cv_start);
	LeaveCriticalSection(&pool->lock);

	evoxc_pool_run_chunk(pool, 0);

	EnterCriticalSection(&pool->lock);
	while (pool->active_workers > 0) {
		SleepConditionVariableCS(&pool->cv_done, &pool->lock, INFINITE);
	}
	LeaveCriticalSection(&pool->lock);
}
#endif

static const ex_host g_host_template = {
	.arena = {NULL, NULL, NULL},
	.diagnostics_userdata = NULL,
	.print = NULL,
	.diagnostic = NULL,
	.allocator = {NULL, NULL, NULL}
};

static ex_string_view ex_from_cstr(const char* str) {
	return (ex_string_view){str, str ? (i64)strlen(str) : 0};
}

typedef struct evoxc_import_context { const char* directory; const char* core_directory; const char* plugins_directory; } evoxc_import_context;

static int evoxc_import_resolver(void* userdata, ex_string_view path, ex_string_view alias, ex_string_view* source) {
	(void)alias;
	evoxc_import_context* ctx = (evoxc_import_context*)userdata;
	if (!ctx || !ctx->directory || !source) return 0;
	const char* prefix = "";
	size_t prefix_len = 0;
	if (path.length >= 5 && memcmp(path.begin, "core:", 5) == 0) {
		prefix = "core"; prefix_len = 4; path.begin += 5; path.length -= 5;
	} else if (path.length >= 4 && memcmp(path.begin, "std:", 4) == 0) {
		prefix = "std"; prefix_len = 3; path.begin += 4; path.length -= 4;
	}
	// "<plugin>:<name>" resolves to <plugins_directory>/<plugin>/scripts/<name>.evox
	char* plugin_prefix = NULL;
	if (!prefix_len && ctx->plugins_directory) {
		const char* colon = (const char*)memchr(path.begin, ':', (size_t)path.length);
		if (colon && colon != path.begin) {
			size_t plugin_len = (size_t)(colon - path.begin);
			plugin_prefix = (char*)malloc(plugin_len + sizeof("/scripts"));
			if (!plugin_prefix) return 0;
			memcpy(plugin_prefix, path.begin, plugin_len);
			memcpy(plugin_prefix + plugin_len, "/scripts", sizeof("/scripts"));
			prefix = plugin_prefix; prefix_len = plugin_len + 8;
			path.length -= (i64)(plugin_len + 1); path.begin = colon + 1;
		}
	}
	const char* root = plugin_prefix ? ctx->plugins_directory : prefix_len && ctx->core_directory ? ctx->core_directory : ctx->directory;
	const size_t root_len = strlen(root);
	const int has_extension = path.length >= 5 && memcmp(path.begin + path.length - 5, ".evox", 5) == 0;
	const size_t capacity = root_len + 1 + prefix_len + (prefix_len ? 1 : 0) + (size_t)path.length + (has_extension ? 0 : 5) + 1;
	char* filename = (char*)malloc(capacity);
	if (!filename) return 0;
	int written = prefix_len
		? snprintf(filename, capacity, "%s/%.*s/%.*s%s", root, (int)prefix_len, prefix, (int)path.length, path.begin, has_extension ? "" : ".evox")
		: snprintf(filename, capacity, "%s/%.*s%s", root, (int)path.length, path.begin, has_extension ? "" : ".evox");
	free(plugin_prefix);
	if (written < 0 || (size_t)written >= capacity) { free(filename); return 0; }
	FILE* file = fopen(filename, "rb");
	if (!file) { fprintf(stderr, "Cannot resolve import '%.*s' at %s\n", (int)path.length, path.begin, filename); free(filename); return 0; }
	free(filename);
	if (fseek(file, 0, SEEK_END) != 0) { fclose(file); return 0; }
	long size = ftell(file);
	if (size < 0 || fseek(file, 0, SEEK_SET) != 0) { fclose(file); return 0; }
	char* contents = (char*)malloc((size_t)size + 1);
	if (!contents) { fclose(file); return 0; }
	size_t read = fread(contents, 1, (size_t)size, file);
	fclose(file);
	contents[read] = '\0';
	*source = (ex_string_view){contents, (i64)read};
	return 1;
}

static const char* evoxc_result_name(ex_call_result result) {
	switch (result) {
		case EX_CALL_RESULT_FUNCTION_NOT_FOUND: return "function not found";
		case EX_CALL_RESULT_INVALID_ARGUMENT: return "invalid arguments";
		case EX_CALL_RESULT_INVALID_STATE: return "invalid task state";
		case EX_CALL_RESULT_ALREADY_EXECUTING: return "task already executing";
		case EX_CALL_RESULT_NOT_SUSPENDED: return "task is not suspended";
		case EX_CALL_RESULT_NOT_RESUMABLE: return "task suspension is not resumable";
		case EX_CALL_RESULT_OUT_OF_MEMORY: return "out of memory";
		case EX_CALL_RESULT_RUNTIME_ERROR: return "script runtime error";
		case EX_CALL_RESULT_DIVISION_BY_ZERO: return "division by zero";
		case EX_CALL_RESULT_MODULO_BY_ZERO: return "modulo by zero";
		case EX_CALL_RESULT_INDEX_OUT_OF_BOUNDS: return "index out of bounds";
		case EX_CALL_RESULT_INVALID_FUNCTION_CALL: return "invalid function call";
		case EX_CALL_RESULT_PANIC: return "panic";
		case EX_CALL_RESULT_STACK_OVERFLOW: return "stack overflow";
		case EX_CALL_RESULT_CALL_DEPTH: return "call depth exceeded";
		case EX_CALL_RESULT_SUSPENDED: return "execution suspended";
		case (ex_call_result)EX_RESULT_FAILURE: return "internal failure";
		default: return "unknown error";
	}
}

static ex_unit* evoxc_find_native_function(ex_module* module, const char* name, int* out_function_index) {
	const size_t name_size = strlen(name);
	for (int unit_index = 0, unit_count = ex_module_get_unit_count(module); unit_index < unit_count; ++unit_index) {
		ex_unit* unit = ex_module_get_unit(module, unit_index);
		for (int function_index = 0, function_count = ex_unit_get_native_function_count(unit); function_index < function_count; ++function_index) {
			const ex_string_view function_name = ex_unit_get_native_function_name(unit, function_index);
			if (function_name.length != name_size) continue;
			if (memcmp(function_name.begin, name, name_size) == 0) {
				*out_function_index = function_index;
				return unit;
			}
		}
	}
	return NULL;
}

static void evoxc_file_write_cb(void* userdata, const void* data, u64 size) {
	FILE* out = (FILE*)userdata;
	if (out && data && size > 0) fwrite(data, 1, (size_t)size, out);
}

static void evoxc_print_string(FILE* out, ex_string_view value) {
	if (!value.begin) return;
	fwrite(value.begin, 1, value.length, out);
}

static void evoxc_write_result(FILE* out, ex_task* task, ex_type_kind kind) {
	switch (kind) {
		case EX_TYPE_VOID:
			break;
		case EX_TYPE_BOOL:
			fputs(ex_task_to_bool(task, -1) ? "true" : "false", out);
			break;
		case EX_TYPE_I8:
		case EX_TYPE_I16:
		case EX_TYPE_I32:
		case EX_TYPE_ENUM:
		case EX_TYPE_UNTYPED_INT:
			fprintf(out, "%d", ex_task_to_i32(task, -1));
			break;
		case EX_TYPE_U8:
		case EX_TYPE_U16:
		case EX_TYPE_U32:
			fprintf(out, "%u", ex_task_to_u32(task, -1));
			break;
		case EX_TYPE_I64:
			fprintf(out, "%lld", (long long)ex_task_to_i64(task, -1));
			break;
		case EX_TYPE_U64:
			fprintf(out, "%llu", (unsigned long long)ex_task_to_u64(task, -1));
			break;
		case EX_TYPE_F32:
			fprintf(out, "%f", ex_task_to_f32(task, -1));
			break;
		case EX_TYPE_F64:
			fprintf(out, "%lf", ex_task_to_f64(task, -1));
			break;
		default:
			fprintf(out, "<%d>", (int)kind);
			break;
	}
}

static int evoxc_append_arg(u8** data, u32* size, const void* value, u32 value_size) {
	u8* grown = (u8*)realloc(*data, (size_t)*size + value_size);
	if (!grown) return 0;
	memcpy(grown + *size, value, value_size);
	*data = grown;
	*size += value_size;
	return 1;
}

static void evoxc_diagnostics_print(void* userdata, ex_string_view msg) {
	(void)userdata;
	ex_host* host = (ex_host*)userdata;
	(void)host;
	evoxc_print_string(stderr, msg);
}

static void evoxc_native_print(ex_runtime* runtime, ex_call_frame frame) {
	(void)runtime;
	EX_STRING_ARG(frame, val);
	evoxc_print_string(stdout, val);
	putchar('\n');
}

static ex_native_fn evoxc_native_resolver(ex_runtime* runtime, ex_native_function_desc function, void* userdata) {
	(void)runtime;
	(void)userdata;
	return function.name.length == 5 && memcmp(function.name.begin, "print", 5) == 0
		? &evoxc_native_print
		: NULL;
}

static const char* evoxc_type_name(ex_type_kind kind) {
	switch (kind) {
		case EX_TYPE_VOID: return "void";
		case EX_TYPE_BOOL: return "bool";
		case EX_TYPE_I8: return "i8";
		case EX_TYPE_I16: return "i16";
		case EX_TYPE_I32: return "i32";
		case EX_TYPE_I64: return "i64";
		case EX_TYPE_U8: return "u8";
		case EX_TYPE_U16: return "u16";
		case EX_TYPE_U32: return "u32";
		case EX_TYPE_U64: return "u64";
		case EX_TYPE_F32: return "f32";
		case EX_TYPE_F64: return "f64";
		case EX_TYPE_ENUM: return "enum";
		case EX_TYPE_STRUCT: return "struct";
		case EX_TYPE_TUPLE: return "tuple";
		case EX_TYPE_FUNCTION: return "function";
		case EX_TYPE_CPTR: return "cptr";
		case EX_TYPE_SLICE: return "slice";
	}
	return "invalid";
}

static const char* evoxc_opcode_name(ex_op op) {
	return ex_op_name(op);
}

static u32 evoxc_read_u32(const u8* code, u32 size, u32* pc) {
	u32 value = 0;
	if (*pc + sizeof(value) <= size) memcpy(&value, code + *pc, sizeof(value));
	*pc += (u32)sizeof(value);
	return value;
}

static i32 evoxc_read_i32(const u8* code, u32 size, u32* pc) {
	i32 value = 0;
	if (*pc + sizeof(value) <= size) memcpy(&value, code + *pc, sizeof(value));
	*pc += (u32)sizeof(value);
	return value;
}

static u64 evoxc_read_u64(const u8* code, u32 size, u32* pc) {
	u64 value = 0;
	if (*pc + sizeof(value) <= size) memcpy(&value, code + *pc, sizeof(value));
	*pc += (u32)sizeof(value);
	return value;
}

static const ex_bytecode_source_map_entry* evoxc_source_at(const ex_function_bc* fn, u32 code_offset) {
	const ex_bytecode_source_map_entry* result = NULL;
	for (u32 i = 0; i < fn->source_map_count; ++i) {
		const ex_bytecode_source_map_entry* entry = &fn->source_map[i];
		if (entry->code_offset > code_offset) break;
		result = entry;
	}
	return result;
}

static void evoxc_append_source_line(char* output, size_t* output_size, size_t output_capacity, const char* source, u32 line) {
	const char* begin = source;
	if (!begin || line == 0) return;
	for (u32 current = 1; current < line && *begin; ++current) {
		while (*begin && *begin != '\n') ++begin;
		if (*begin == '\n') ++begin;
	}
	if (!*begin) return;
	const char* end = begin;
	while (*end && *end != '\r' && *end != '\n') ++end;
	if (*output_size < output_capacity) {
		int written = snprintf(output + *output_size, output_capacity - *output_size, " // %.*s", (int)(end - begin), begin);
		if (written > 0) *output_size += (size_t)written;
	}
}

static void evoxc_appendf(char* output, size_t* output_size, size_t output_capacity, const char* format, ...) {
	if (*output_size >= output_capacity) return;
	va_list args;
	va_start(args, format);
	int written = vsnprintf(output + *output_size, output_capacity - *output_size, format, args);
	va_end(args);
	if (written > 0) *output_size += (size_t)written;
}

static void evoxc_dump_bytecode(const ex_bytecode* bytecode, const char* source_text) {
	for (u32 function_index = 0; function_index < bytecode->function_count; ++function_index) {
		const ex_function_bc* fn = &bytecode->functions[function_index];
		printf("function %u %.*s (%s, params=%u, frame=%u, returns=%u)\n",
			function_index,
			fn->name.begin ? (int)(fn->name.length) : 0,
			fn->name.begin ? fn->name.begin : function_index == 0u ? "<null_function>" : "<global_init>",
			fn->kind == EX_FUNCTION_NATIVE ? "native" : "script",
			fn->param_size, fn->frame_size, fn->return_size);

		for (u32 pc = 0; pc + 4 <= fn->code_size;) {
			char line[4096];
			size_t line_size = 0;
			const u32 offset = pc;
			const u32 insn = evoxc_read_u32(fn->code, fn->code_size, &pc);
			const ex_op op = EX_DEC_OP(insn);
			const u32 a = EX_DEC_A(insn);
			const u32 b = EX_DEC_B(insn);
			const u32 c = EX_DEC_C(insn);
			const ex_bytecode_source_map_entry* source = evoxc_source_at(fn, offset);
			#define printf(...) evoxc_appendf(line, &line_size, sizeof(line), __VA_ARGS__)
			printf("  %04u: %-20s", offset, evoxc_opcode_name(op));
			switch (op) {
			case EX_OP_LOAD_I16:
			case EX_OP_LOAD_I16_64:
				printf(" r%u = %d", a, (int)EX_DEC_S16(insn));
				break;
			case EX_OP_LOAD_CONST_32: {
				const u32 val = evoxc_read_u32(fn->code, fn->code_size, &pc);
				printf(" r%u = 0x%08x", a, val);
				break;
			}
			case EX_OP_LOAD_CONST_64: {
				const u64 val = evoxc_read_u64(fn->code, fn->code_size, &pc);
				printf(" r%u = 0x%016llx", a, (unsigned long long)val);
				break;
			}
			case EX_OP_MOV_32:
			case EX_OP_MOV_64:
			case EX_OP_NEG_I32:
			case EX_OP_NEG_I64:
			case EX_OP_NEG_F32:
			case EX_OP_NEG_F64:
			case EX_OP_SQRT_F32:
			case EX_OP_SQRT_F64:
			case EX_OP_NOT:
			case EX_OP_BNOT_32:
			case EX_OP_BNOT_64:
				printf(" r%u, r%u", a, b);
				break;
			case EX_OP_STRING_SLICE: {
				const u32 dst = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 str = evoxc_read_u32(fn->code, fn->code_size, &pc);
				printf(" dst=%u, string=%u", dst, str);
				break;
			}
			case EX_OP_COPY: {
				const u32 dst = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 src = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 sz = evoxc_read_u32(fn->code, fn->code_size, &pc);
				printf(" dst=%u, src=%u, size=%u", dst, src, sz);
				break;
			}
			case EX_OP_MEMZERO: {
				const u32 dst = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 sz = evoxc_read_u32(fn->code, fn->code_size, &pc);
				printf(" dst=%u, size=%u", dst, sz);
				break;
			}
			case EX_OP_LOAD_F8:
			case EX_OP_LOAD_F16:
			case EX_OP_LOAD_F32:
			case EX_OP_LOAD_F64:
				printf(" r%u = frame[%u]", a, EX_DEC_U16(insn));
				break;
			case EX_OP_STORE_F8:
			case EX_OP_STORE_F16:
			case EX_OP_STORE_F32:
			case EX_OP_STORE_F64:
				printf(" frame[%u] = r%u", EX_DEC_U16(insn), a);
				break;
			case EX_OP_FRAME_PTR:
			case EX_OP_GLOBAL_PTR:
			case EX_OP_CONST_PTR: {
				const u32 off = evoxc_read_u32(fn->code, fn->code_size, &pc);
				printf(" r%u, offset=%u", a, off);
				break;
			}
			case EX_OP_LOAD_PTR_32:
			case EX_OP_LOAD_PTR_64:
				printf(" r%u = *(r%u + %u)", a, b, c);
				break;
			case EX_OP_STORE_PTR_32:
			case EX_OP_STORE_PTR_64:
				printf(" *(r%u + %u) = r%u", a, c, b);
				break;
			case EX_OP_LOAD_PTR: {
				const u32 dst = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 ptr = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 off = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 sz = evoxc_read_u32(fn->code, fn->code_size, &pc);
				printf(" dst=%u, ptr=%u, offset=%u, size=%u", dst, ptr, off, sz);
				break;
			}
			case EX_OP_STORE_PTR: {
				const u32 ptr = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 off = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 src = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 sz = evoxc_read_u32(fn->code, fn->code_size, &pc);
				printf(" ptr=%u, offset=%u, src=%u, size=%u", ptr, off, src, sz);
				break;
			}
			case EX_OP_LOAD_INDEXED_32:
			case EX_OP_LOAD_INDEXED_64:
			case EX_OP_STORE_INDEXED_32:
			case EX_OP_STORE_INDEXED_64: {
				const u32 aux = evoxc_read_u32(fn->code, fn->code_size, &pc);
				printf(" r%u, idx=r%u, elem=%u, base=%u, len=%u", a, b, c, aux & 0xffffu, aux >> 16);
				break;
			}
			case EX_OP_BOUNDS_CHECK: {
				const u64 length = evoxc_read_u64(fn->code, fn->code_size, &pc);
				printf(" idx=r%u, type=%s, length=%llu", a, evoxc_type_name((ex_type_kind)b), (unsigned long long)length);
				break;
			}
			case EX_OP_SLICE: {
				const u32 dst = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 src = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 begin = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 end = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 elem = evoxc_read_u32(fn->code, fn->code_size, &pc);
				printf(" dst=%u, src=%u, begin=%u, end=%u, elem=%u", dst, src, begin, end, elem);
				break;
			}
			case EX_OP_SLICE_REF: {
				const u32 slice_off = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 elem = evoxc_read_u32(fn->code, fn->code_size, &pc);
				printf(" r%u, slice=%u, idx=r%u, type=%s, elem=%u", a, slice_off, b, evoxc_type_name((ex_type_kind)c), elem);
				break;
			}
			case EX_OP_SLICE_EQ: {
				const u32 lhs = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 rhs = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 elem = evoxc_read_u32(fn->code, fn->code_size, &pc);
				printf(" r%u, lhs=%u, rhs=%u, type=%s, elem=%u", a, lhs, rhs, evoxc_type_name((ex_type_kind)b), elem);
				break;
			}
			case EX_OP_ADD_I32_S8:
			case EX_OP_ADD_I64_S8:
				printf(" r%u, r%u, %d", a, b, (int)EX_DEC_S8C(insn));
				break;
			case EX_OP_INC_I32:
			case EX_OP_DEC_I32:
			case EX_OP_INC_I64:
			case EX_OP_DEC_I64:
				printf(" r%u", a);
				break;
			case EX_OP_MADD_F32:
			case EX_OP_MADD_F64:
			case EX_OP_MSUB_F32:
			case EX_OP_MSUB_F64:
			case EX_OP_NMADD_F32:
			case EX_OP_NMADD_F64:
			case EX_OP_NMSUB_F32:
			case EX_OP_NMSUB_F64: {
				const u32 addend = evoxc_read_u32(fn->code, fn->code_size, &pc);
				printf(" r%u, r%u, r%u, r%u", a, b, c, addend);
				break;
			}
			case EX_OP_ADD_I32: case EX_OP_SUB_I32: case EX_OP_MUL_I32:
			case EX_OP_ADD_I64: case EX_OP_SUB_I64: case EX_OP_MUL_I64:
			case EX_OP_ADD_F32: case EX_OP_SUB_F32: case EX_OP_MUL_F32: case EX_OP_DIV_F32:
			case EX_OP_ADD_F64: case EX_OP_SUB_F64: case EX_OP_MUL_F64: case EX_OP_DIV_F64:
			case EX_OP_DIV_I8: case EX_OP_DIV_U8: case EX_OP_DIV_I16: case EX_OP_DIV_U16:
			case EX_OP_DIV_I32: case EX_OP_DIV_U32: case EX_OP_DIV_I64: case EX_OP_DIV_U64:
			case EX_OP_MOD_I8: case EX_OP_MOD_U8: case EX_OP_MOD_I16: case EX_OP_MOD_U16:
			case EX_OP_MOD_I32: case EX_OP_MOD_U32: case EX_OP_MOD_I64: case EX_OP_MOD_U64:
			case EX_OP_BAND_32: case EX_OP_BAND_64:
			case EX_OP_BOR_32: case EX_OP_BOR_64:
			case EX_OP_BXOR_32: case EX_OP_BXOR_64:
			case EX_OP_SHL_8: case EX_OP_SHL_16: case EX_OP_SHL_32: case EX_OP_SHL_64:
			case EX_OP_SHR_I8: case EX_OP_SHR_U8: case EX_OP_SHR_I16: case EX_OP_SHR_U16:
			case EX_OP_SHR_I32: case EX_OP_SHR_U32: case EX_OP_SHR_I64: case EX_OP_SHR_U64:
				printf(" r%u, r%u, r%u", a, b, c);
				break;
			case EX_OP_EQ: case EX_OP_NE: case EX_OP_LT: case EX_OP_LE: case EX_OP_GT: case EX_OP_GE: {
				const u32 kind = evoxc_read_u32(fn->code, fn->code_size, &pc);
				printf(" r%u, r%u, r%u, type=%s", a, b, c, evoxc_type_name((ex_type_kind)kind));
				break;
			}
			case EX_OP_JE_I32: case EX_OP_JNE_I32: case EX_OP_JLT_I32: case EX_OP_JLE_I32: case EX_OP_JGT_I32: case EX_OP_JGE_I32:
			case EX_OP_JE_I64: case EX_OP_JNE_I64: case EX_OP_JLT_I64: case EX_OP_JLE_I64: case EX_OP_JGT_I64: case EX_OP_JGE_I64:
			case EX_OP_JLT_F64: case EX_OP_JLE_F64: case EX_OP_JGT_F64: case EX_OP_JGE_F64:
			case EX_OP_INC_JLT_I32:
			case EX_OP_INC_JLT_I64: {
				const i32 rel = evoxc_read_i32(fn->code, fn->code_size, &pc);
				printf(" r%u, r%u, target=%d", a, b, (i32)pc + rel);
				break;
			}
			case EX_OP_JE_I32_S8: case EX_OP_JNE_I32_S8: case EX_OP_JLT_I32_S8:
			case EX_OP_JLE_I32_S8: case EX_OP_JGT_I32_S8: case EX_OP_JGE_I32_S8: {
				const i32 rel = evoxc_read_i32(fn->code, fn->code_size, &pc);
				printf(" r%u, %d, target=%d", a, (int)(i8)b, (i32)pc + rel);
				break;
			}
			case EX_OP_JUMP: {
				const i32 rel = EX_DEC_S24(insn) * 4;
				printf(" target=%d", (i32)pc + rel);
				break;
			}
			case EX_OP_JZ:
			case EX_OP_JNZ: {
				const i32 rel = evoxc_read_i32(fn->code, fn->code_size, &pc);
				printf(" r%u, target=%d", a, (i32)pc + rel);
				break;
			}
			case EX_OP_CAST: {
				const u32 aux = evoxc_read_u32(fn->code, fn->code_size, &pc);
				printf(" r%u, r%u, %s -> %s", a, b, evoxc_type_name((ex_type_kind)(aux & 0xffu)), evoxc_type_name((ex_type_kind)((aux >> 8) & 0xffu)));
				break;
			}
			case EX_OP_CALL_DIRECT_S: {
				printf(" function=%u, arg_base=%u", (u32)EX_DEC_U16(insn), a * 8u);
				break;
			}
			case EX_OP_CALL_DIRECT:
			case EX_OP_CALL_NATIVE: {
				const u32 callee = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 arg_base = evoxc_read_u32(fn->code, fn->code_size, &pc);
				printf(" function=%u, arg_base=%u", callee, arg_base);
				break;
			}
			case EX_OP_CALL_INDIRECT: {
				const u32 dst = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 arg_size = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 ret_size = evoxc_read_u32(fn->code, fn->code_size, &pc);
				printf(" dst=%u, arg_size=%u, return_size=%u", dst, arg_size, ret_size);
				break;
			}
			case EX_OP_RETURN: {
				const u32 src = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 ret_size = evoxc_read_u32(fn->code, fn->code_size, &pc);
				printf(" src=%u, size=%u", src, ret_size);
				break;
			}
			case EX_OP_RETURN_BASE:
			case EX_OP_BREAK:
				break;
			case EX_OP_YIELD: {
				const u32 dst = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 type_idx = evoxc_read_u32(fn->code, fn->code_size, &pc);
				const u32 sz = evoxc_read_u32(fn->code, fn->code_size, &pc);
				printf(" dst=%u, type=%u, size=%u", dst, type_idx, sz);
				break;
			}
			case EX_OP_PANIC: {
				const u32 msg = evoxc_read_u32(fn->code, fn->code_size, &pc);
				printf(" message=%u", msg);
				break;
			}
			default:
				break;
			}
			if (source) {
				const size_t source_column = 120;
				while (line_size < source_column && line_size + 1 < sizeof(line)) line[line_size++] = ' ';
				// there may be no source line to append
				if (line_size < sizeof(line)) line[line_size] = '\0';
				if (source->location_index < bytecode->location_count) {
					evoxc_append_source_line(line, &line_size, sizeof(line), source_text, bytecode->locations[source->location_index].line);
				}
			}
			fputs(line, stdout);
			putchar('\n');
		}
	}
}

#undef printf

int main(int argc, char** argv) {
	if (argc >= 2 && strcmp(argv[1], "fmt") == 0) {
		if (argc != 3) { fputs("Usage: evoxc fmt <script.evox>\n", stderr); return 1; }
		FILE* input = fopen(argv[2], "rb");
		if (!input) { fprintf(stderr, "Error: Cannot read file '%s'\n", argv[2]); return 1; }
		fseek(input, 0, SEEK_END); long input_size = ftell(input); fseek(input, 0, SEEK_SET);
		char* input_source = input_size >= 0 ? (char*)malloc((size_t)input_size + 1) : NULL;
		if (!input_source) { fclose(input); return 1; }
		size_t input_read = fread(input_source, 1, (size_t)input_size, input); fclose(input);
		ex_arena format_arena;
		ex_default_arena_create(&format_arena);
		ex_string_view formatted = {0};
		ex_result format_result = evoxc_format_source((ex_string_view){input_source, (i64)input_read}, &format_arena, &formatted);
		if (format_result != EX_RESULT_OK) { free(input_source); return 1; }
		fwrite(formatted.begin, 1, (size_t)formatted.length, stdout);
		free(input_source);
		return 0;
	}
	if (argc < 2) {
		fputs("Usage: evoxc [--import-dir DIR] [--core-dir DIR] [--typecheck-only] [--dump-bytecode] [--no-jit] [--emit-obj FILE] [--emit-exe FILE] [--aot-dll FILE] <script.evox> [function_name] [args...]\n"
			"  --import-dir DIR  Root directory for ordinary Evox imports\n"
			"  --core-dir DIR    Root containing core/ and std/ import directories\n"
			"  --typecheck-only  Typecheck without generating bytecode or running the script\n"
			"  --dump-bytecode   Compile and print human-readable bytecode\n"
			"  --no-jit          Disable x64 JIT and run on the bytecode VM interpreter\n"
			"  --emit-obj FILE   Emit AOT x64 COFF .obj exporting ex_aot_image\n"
			"  --emit-exe FILE   Pack script + runtime into a standalone single .exe\n"
			"  --emit-c FILE     Emit freestanding C99 source from SSA IR\n"
			"  --export-macro M  Prefix export fn C definitions with macro M (e.g. EVOX_API)\n"
			"  --aot-dll FILE    Load AOT-compiled .dll and attach ex_aot_image\n"
			"  evoxc fmt FILE     Format source and write it to stdout\n"
			"  script.evox      - Path to Evox source file\n"
			"  function_name  - Function to call (default: main)\n"
			"  args           - Arguments passed to the function\n", stderr);
		return 1;
	}

	evoxc_context ctx;
#ifdef _WIN32
	evoxc_pool pool;
	int pool_initialized = 0;
#endif
	u8* call_args = NULL;
	u32 call_args_size = 0u;
	memset(&ctx, 0, sizeof(ctx));
	ctx.host = g_host_template;
	ex_default_arena_create(&ctx.host.arena);
	ctx.host.diagnostics_userdata = &ctx.host;
	ctx.host.print = &evoxc_diagnostics_print;

	int dump_bytecode = 0;
	int typecheck_only = 0;
	int enable_jit = 1;
	const char* emit_obj_path = NULL;
	const char* emit_exe_path = NULL;
	const char* emit_c_path = NULL;
	const char* export_macro = NULL;
	const char* aot_dll_path = NULL;
#ifdef _WIN32
	HMODULE aot_dll_handle = NULL;
#endif
	const char* import_directory = ".";
	const char* core_directory = NULL;
	const char* plugins_directory = NULL;
	int script_arg = 1;
	while (script_arg < argc) {
		if (strcmp(argv[script_arg], "--dump-bytecode") == 0) {
			dump_bytecode = 1;
			++script_arg;
		} else if (strcmp(argv[script_arg], "--typecheck-only") == 0) {
			typecheck_only = 1;
			++script_arg;
		} else if (strcmp(argv[script_arg], "--no-jit") == 0) {
			enable_jit = 0;
			++script_arg;
		} else if (strcmp(argv[script_arg], "--emit-obj") == 0) {
			if (script_arg + 1 >= argc) { fputs("Error: --emit-obj requires a file path\n", stderr); return 1; }
			emit_obj_path = argv[script_arg + 1];
			script_arg += 2;
		} else if (strcmp(argv[script_arg], "--emit-exe") == 0) {
			if (script_arg + 1 >= argc) { fputs("Error: --emit-exe requires a file path\n", stderr); return 1; }
			emit_exe_path = argv[script_arg + 1];
			script_arg += 2;
		} else if (strcmp(argv[script_arg], "--emit-c") == 0) {
			if (script_arg + 1 >= argc) { fputs("Error: --emit-c requires a file path\n", stderr); return 1; }
			emit_c_path = argv[script_arg + 1];
			script_arg += 2;
		} else if (strcmp(argv[script_arg], "--export-macro") == 0) {
			if (script_arg + 1 >= argc) { fputs("Error: --export-macro requires a macro name\n", stderr); return 1; }
			export_macro = argv[script_arg + 1];
			script_arg += 2;
		} else if (strcmp(argv[script_arg], "--aot-dll") == 0) {
			if (script_arg + 1 >= argc) { fputs("Error: --aot-dll requires a file path\n", stderr); return 1; }
			aot_dll_path = argv[script_arg + 1];
			script_arg += 2;
		} else if (strcmp(argv[script_arg], "--import-dir") == 0) {
			if (script_arg + 1 >= argc) { fputs("Error: --import-dir requires a directory\n", stderr); return 1; }
			import_directory = argv[script_arg + 1];
			script_arg += 2;
		} else if (strcmp(argv[script_arg], "--core-dir") == 0) {
			if (script_arg + 1 >= argc) { fputs("Error: --core-dir requires a directory\n", stderr); return 1; }
			core_directory = argv[script_arg + 1];
			script_arg += 2;
		} else if (strcmp(argv[script_arg], "--plugins-dir") == 0) {
			if (script_arg + 1 >= argc) { fputs("Error: --plugins-dir requires a directory\n", stderr); return 1; }
			plugins_directory = argv[script_arg + 1];
			script_arg += 2;
		} else {
			break;
		}
	}
	if (argc <= script_arg) {
		fputs("Error: Missing script path\n", stderr);
		return 1;
	}
	const char* script_path = argv[script_arg];
	const char* function_name = argc > script_arg + 1 ? argv[script_arg + 1] : "main";
	int rc = 1;

	FILE* f = fopen(script_path, "rb");
	if (!f) {
		ctx.source = NULL;
	} else {
		long size;
		if (fseek(f, 0, SEEK_END) != 0 || (size = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) {
			fclose(f);
			ctx.source = NULL;
		} else {
			ctx.source = (char*)malloc((size_t)size + 1);
			if (!ctx.source) {
				fclose(f);
			} else {
				size_t read = fread(ctx.source, 1, (size_t)size, f);
				fclose(f);
				ctx.source[read] = '\0';
			}
		}
	}
	if (!ctx.source) {
		fprintf(stderr, "Error: Cannot read file '%s'\n", script_path);
		goto cleanup;
	}

	if (emit_c_path) {
#ifdef _WIN32
		evoxc_pool_init(&pool);
		pool_initialized = 1;
		if (pool.num_workers > 1) {
			ctx.host.parallel_for = &evoxc_parallel_for;
			ctx.host.parallel_for_userdata = &pool;
			ctx.host.max_workers = pool.num_workers;
		}
#endif
	}

	ctx.module = ex_module_create(&ctx.host);
	if (!ctx.module) {
		fprintf(stderr, "Error: Failed to create Evox module\n");
		goto cleanup;
	}

	evoxc_import_context import_context = {import_directory, core_directory, plugins_directory};
	if (!ex_module_compile(
		ctx.module,
		ex_from_cstr(ctx.source),
		ex_from_cstr(script_path),
		&evoxc_import_resolver,
		&import_context
	)) {
		fprintf(stderr, "Compile error\n");
		goto cleanup;
	}

	if (emit_c_path) {
		FILE* out = fopen(emit_c_path, "wb");
		if (!out) {
			fprintf(stderr, "Error: Cannot open '%s' for writing\n", emit_c_path);
			goto cleanup;
		}
		ex_result emit_res = evoxc_emit_c(ctx.module, &ctx.host, true, export_macro, &evoxc_file_write_cb, out);
		int ferr = ferror(out);
		fclose(out);
		if (emit_res != EX_RESULT_OK || ferr) {
			fprintf(stderr, "Error: Failed to emit C to '%s'\n", emit_c_path);
			goto cleanup;
		}
		rc = 0;
		goto cleanup;
	}

	ex_bytecode_compile_options opts = {.optimize = true};
	ctx.bytecode = ex_bytecode_compile(ctx.module, &ctx.host, &opts);
	if (!ctx.bytecode) {
		fputs("Error: Failed to compile IR bytecode\n", stderr);
		goto cleanup;
	}
	if (typecheck_only) {
		rc = 0;
		goto cleanup;
	}
	if (dump_bytecode) {
		evoxc_dump_bytecode(ctx.bytecode, ctx.source);
		rc = 0;
		goto cleanup;
	}
	if (emit_obj_path) {
		if (!ex_jit_emit_coff_obj(ctx.bytecode, emit_obj_path, "ex_aot_image")) {
			fprintf(stderr, "Error: Failed to emit AOT object '%s'\n", emit_obj_path);
			goto cleanup;
		}
		rc = 0;
		goto cleanup;
	}
	if (emit_exe_path) {
#ifdef _WIN32
		char exe_dir[MAX_PATH];
		DWORD dir_len = GetModuleFileNameA(NULL, exe_dir, MAX_PATH);
		if (dir_len == 0 || dir_len >= MAX_PATH) {
			fputs("Error: Failed to locate evoxc.exe directory\n", stderr);
			goto cleanup;
		}
		char* last_sep = strrchr(exe_dir, '\\');
		if (!last_sep) last_sep = strrchr(exe_dir, '/');
		if (last_sep) last_sep[1] = '\0';
		else exe_dir[0] = '\0';

		char rt_lib[MAX_PATH + 32];
		int rt_len = snprintf(rt_lib, sizeof(rt_lib), "%sevox_rt.lib", exe_dir);
		if (rt_len <= 0 || (size_t)rt_len >= sizeof(rt_lib)) {
			fputs("Error: Runtime library path is too long\n", stderr);
			goto cleanup;
		}
		FILE* check_lib = fopen(rt_lib, "rb");
		if (!check_lib) {
			fprintf(stderr, "Error: Missing runtime library '%s' (rebuild evoxc via build.bat)\n", rt_lib);
			goto cleanup;
		}
		fclose(check_lib);

		if (strpbrk(emit_exe_path, "\"&|<>%^!\r\n") || strpbrk(rt_lib, "\"&|<>%^!\r\n")) {
			fputs("Error: Output or runtime path contains unsupported shell characters\n", stderr);
			goto cleanup;
		}

		char tmp_obj[MAX_PATH + 32];
		int obj_len = snprintf(tmp_obj, sizeof(tmp_obj), "%s.tmp.obj", emit_exe_path);
		if (obj_len <= 0 || (size_t)obj_len >= sizeof(tmp_obj)) {
			fputs("Error: Output path is too long\n", stderr);
			goto cleanup;
		}
		if (!ex_jit_emit_coff_obj(ctx.bytecode, tmp_obj, "ex_aot_image")) {
			fprintf(stderr, "Error: Failed to emit temporary AOT object '%s'\n", tmp_obj);
			goto cleanup;
		}

		// Invoke link.exe directly if on PATH, otherwise bootstrap via vswhere + vcvars64.bat
		char cmd[4096];
		int cmd_len = snprintf(cmd, sizeof(cmd),
			"where link.exe >nul 2>&1 && "
			"link /NOLOGO /OPT:REF /OPT:ICF /SUBSYSTEM:CONSOLE /INCLUDE:main \"%s\" \"%s\" /OUT:\"%s\" || "
			"(for /f \"usebackq delims=\" %%I in (`\"%%ProgramFiles(x86)%%\\Microsoft Visual Studio\\Installer\\vswhere.exe\" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do "
			"@call \"%%I\\VC\\Auxiliary\\Build\\vcvars64.bat\" >nul && "
			"link /NOLOGO /OPT:REF /OPT:ICF /SUBSYSTEM:CONSOLE /INCLUDE:main \"%s\" \"%s\" /OUT:\"%s\")",
			tmp_obj, rt_lib, emit_exe_path,
			tmp_obj, rt_lib, emit_exe_path);
		if (cmd_len <= 0 || (size_t)cmd_len >= sizeof(cmd)) {
			remove(tmp_obj);
			fputs("Error: Link command exceeds maximum length\n", stderr);
			goto cleanup;
		}
		int link_rc = system(cmd);
		remove(tmp_obj);
		if (link_rc != 0) {
			fprintf(stderr, "Error: Linking '%s' failed (exit code %d)\n", emit_exe_path, link_rc);
			goto cleanup;
		}
		rc = 0;
		goto cleanup;
#else
		fputs("Error: --emit-exe is currently supported on Windows only\n", stderr);
		goto cleanup;
#endif
	}

	ctx.host.native_resolver = &evoxc_native_resolver;
	if (aot_dll_path) {
#ifdef _WIN32
		aot_dll_handle = LoadLibraryA(aot_dll_path);
		if (!aot_dll_handle) {
			fprintf(stderr, "Error: Failed to load AOT DLL '%s'\n", aot_dll_path);
			goto cleanup;
		}
		const ex_aot_module* aot_mod = (const ex_aot_module*)GetProcAddress(aot_dll_handle, "ex_aot_image");
		if (!aot_mod) {
			fprintf(stderr, "Error: Missing symbol 'ex_aot_image' in AOT DLL '%s'\n", aot_dll_path);
			goto cleanup;
		}
		ctx.runtime = ex_runtime_create_aot(ctx.bytecode, &ctx.host, aot_mod);
		if (!ctx.runtime) {
			fprintf(stderr, "Error: Failed to initialize AOT runtime from '%s' (hash/ABI mismatch)\n", aot_dll_path);
			goto cleanup;
		}
#else
		fprintf(stderr, "Error: --aot-dll is currently supported on Windows only\n");
		goto cleanup;
#endif
	} else {
		ex_runtime_options rt_opts = { .enable_jit = enable_jit != 0 };
		ctx.runtime = ex_runtime_create(ctx.bytecode, &ctx.host, &rt_opts);
		if (!ctx.runtime) {
			fprintf(stderr, "Error: Failed to create bytecode runtime\n");
			goto cleanup;
		}
	}
	ctx.task = ex_task_create(ctx.runtime);
	if (!ctx.task) {
		fprintf(stderr, "Error: Failed to create bytecode task\n");
		goto cleanup;
	}


	const int first_call_arg = script_arg + 2;
	size_t call_arg_count = argc > first_call_arg ? (size_t)(argc - first_call_arg) : 0;
	{
		for (size_t i = 0; i < call_arg_count; ++i) {
			char* end = NULL;
			const char* arg = argv[i + first_call_arg];
			int ok = 1;
			double d = strtod(arg, &end);
			if (end != arg && *end == '\0') {
				if (strpbrk(arg, ".eE")) {
					ok = evoxc_append_arg(&call_args, &call_args_size, &d, sizeof(d));
				} else {
					i64 value = (i64)d;
					ok = evoxc_append_arg(&call_args, &call_args_size, &value, sizeof(value));
				}
			} else if (strcmp(arg, "true") == 0 || strcmp(arg, "false") == 0) {
				u8 value = (u8)(strcmp(arg, "true") == 0);
				ok = evoxc_append_arg(&call_args, &call_args_size, &value, sizeof(value));
			} else {
				ex_slice slice = {(u8*)arg, (i64)strlen(arg)};
				ok = evoxc_append_arg(&call_args, &call_args_size, &slice, sizeof(slice));
			}
			if (!ok) {
				fprintf(stderr, "Error: Failed to allocate call arguments\n");
				free(call_args);
				goto cleanup;
			}
		}

		// Bytecode compilation and runtime setup are intentionally outside the benchmark.
		double start = ex_platform_now_ms();
		ex_call_result call_result = ex_call(ctx.task, ex_from_cstr(function_name), call_args, call_args_size);
		if (call_result != EX_CALL_RESULT_OK) {
			fprintf(stderr, "Error: Failed to call '%s': %s\n", function_name, evoxc_result_name(call_result));
			goto cleanup;
		}
		double elapsed_ms = ex_platform_now_ms() - start;

		{
			ex_type_kind result_kind = ex_bytecode_runtime_result_kind(ctx.runtime, ex_from_cstr(function_name));
			if (result_kind != EX_TYPE_VOID) {
				evoxc_write_result(stdout, ctx.task, result_kind);
				putchar('\n');
			}
		}

		fprintf(stderr, "Time: %.2f ms\n", elapsed_ms);
	}

	rc = 0;

cleanup:
	free(call_args);
	if (ctx.task) ex_task_destroy(ctx.task);
	if (ctx.runtime) ex_runtime_destroy(ctx.runtime);
#ifdef _WIN32
	if (pool_initialized) evoxc_pool_destroy(&pool);
	if (aot_dll_handle) FreeLibrary(aot_dll_handle);
#endif
	if (ctx.bytecode) ex_bytecode_destroy(ctx.bytecode);
	if (ctx.module) ex_module_destroy(ctx.module);
	free(ctx.source);
	ex_default_arena_destroy(&ctx.host.arena);
	return rc;
}
