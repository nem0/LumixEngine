/*
 * aot_main.c - Minimal entry point for single-EXE AOT-packed Evox programs.
 *
 * Linked with a COFF .obj produced by `evoxc --emit-obj` (which exports
 * `ex_aot_module` containing both the position-independent x64 machine code
 * and the serialized bytecode image) and `evox_rt.lib`.
 */

#ifdef EX_AOT_MAIN

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "arena.h"
#include "bytecode.h"
#include "capi.h"
#include "jit.h"
#include "platform.h"

extern const ex_aot_module ex_aot_image;

static ex_string_view aot_from_cstr(const char* s) {
	ex_string_view v = { s, s ? (i64)strlen(s) : 0 };
	return v;
}

static void aot_print_string(FILE* out, ex_string_view value) {
	if (!value.begin || value.length <= 0) return;
	fwrite(value.begin, 1, (size_t)value.length, out);
}

static void aot_diagnostics_print(void* userdata, ex_string_view msg) {
	(void)userdata;
	aot_print_string(stderr, msg);
}

static void aot_native_print(ex_runtime* runtime, ex_call_frame frame) {
	(void)runtime;
	EX_STRING_ARG(frame, val);
	aot_print_string(stdout, val);
	putchar('\n');
}

static ex_native_fn aot_native_resolver(ex_runtime* runtime, ex_native_function_desc function, void* userdata) {
	(void)runtime;
	(void)userdata;
	if (function.name.length == 5 && memcmp(function.name.begin, "print", 5) == 0) {
		return &aot_native_print;
	}
	return NULL;
}

static void aot_write_result(FILE* out, ex_task* task, ex_type_kind kind) {
	switch (kind) {
		case EX_TYPE_VOID: break;
		case EX_TYPE_BOOL: fputs(ex_task_to_bool(task, -1) ? "true" : "false", out); break;
		case EX_TYPE_I8:
			fprintf(out, "%d", (int)ex_task_to_i8(task, -1));
			break;
		case EX_TYPE_I16:
			fprintf(out, "%d", (int)ex_task_to_i16(task, -1));
			break;
		case EX_TYPE_I32:
		case EX_TYPE_ENUM:
		case EX_TYPE_UNTYPED_INT:
			fprintf(out, "%d", ex_task_to_i32(task, -1));
			break;
		case EX_TYPE_U8:
			fprintf(out, "%u", (unsigned)ex_task_to_u8(task, -1));
			break;
		case EX_TYPE_U16:
			fprintf(out, "%u", (unsigned)ex_task_to_u16(task, -1));
			break;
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

static int aot_append_arg(u8** data, u32* size, const void* value, u32 value_size) {
	u8* grown = (u8*)realloc(*data, (size_t)*size + value_size);
	if (!grown) return 0;
	memcpy(grown + *size, value, value_size);
	*data = grown;
	*size += value_size;
	return 1;
}

int main(int argc, char** argv) {
	if (!ex_aot_image.bytecode_data || ex_aot_image.bytecode_size == 0u) {
		fputs("Error: Embedded AOT module has no bytecode image\n", stderr);
		return 1;
	}

	const char* function_name = "main";
	int first_arg = 1;
	if (argc >= 3 && strcmp(argv[1], "--fn") == 0) {
		function_name = argv[2];
		first_arg = 3;
	}

	ex_host host;
	memset(&host, 0, sizeof(host));
	ex_default_arena_create(&host.arena);
	host.print = &aot_diagnostics_print;
	host.diagnostics_userdata = &host;
	host.native_resolver = &aot_native_resolver;

	int rc = 1;
	ex_bytecode* bytecode = NULL;
	ex_runtime* runtime = NULL;
	ex_task* task = NULL;
	u8* call_args = NULL;
	u32 call_args_size = 0u;

	bytecode = ex_bytecode_load(&host, ex_aot_image.bytecode_data, ex_aot_image.bytecode_size);
	if (!bytecode) {
		fputs("Error: Failed to load embedded Evox bytecode\n", stderr);
		goto cleanup;
	}

	runtime = ex_runtime_create_aot(bytecode, &host, &ex_aot_image);
	if (!runtime) {
		fputs("Error: Failed to initialize AOT runtime (ABI/hash mismatch)\n", stderr);
		goto cleanup;
	}

	task = ex_task_create(runtime);
	if (!task) {
		fputs("Error: Failed to create Evox task\n", stderr);
		goto cleanup;
	}

	for (int i = first_arg; i < argc; ++i) {
		char* end = NULL;
		const char* arg = argv[i];
		int ok = 1;
		double d = strtod(arg, &end);
		if (end != arg && *end == '\0') {
			if (strpbrk(arg, ".eE")) {
				ok = aot_append_arg(&call_args, &call_args_size, &d, sizeof(d));
			} else {
				i64 v = (i64)d;
				ok = aot_append_arg(&call_args, &call_args_size, &v, sizeof(v));
			}
		} else if (strcmp(arg, "true") == 0 || strcmp(arg, "false") == 0) {
			u8 v = (u8)(strcmp(arg, "true") == 0);
			ok = aot_append_arg(&call_args, &call_args_size, &v, sizeof(v));
		} else {
			ex_slice slice = { (u8*)arg, (i64)strlen(arg) };
			ok = aot_append_arg(&call_args, &call_args_size, &slice, sizeof(slice));
		}
		if (!ok) {
			fputs("Error: Out of memory parsing arguments\n", stderr);
			goto cleanup;
		}
	}

	double start = ex_platform_now_ms();
	ex_call_result res = ex_call(task, aot_from_cstr(function_name), call_args, call_args_size);
	double elapsed_ms = ex_platform_now_ms() - start;
	if (res != EX_CALL_RESULT_OK) {
		fprintf(stderr, "Error: '%s' failed with code %d\n", function_name, (int)res);
		goto cleanup;
	}

	ex_type_kind rk = ex_bytecode_runtime_result_kind(runtime, aot_from_cstr(function_name));
	if (rk != EX_TYPE_VOID) {
		aot_write_result(stdout, task, rk);
		putchar('\n');
	}
	if (getenv("EVOX_TIME")) {
		fprintf(stderr, "Time: %.2f ms\n", elapsed_ms);
	}
	rc = 0;

cleanup:
	free(call_args);
	if (task) ex_task_destroy(task);
	if (runtime) ex_runtime_destroy(runtime);
	if (bytecode) ex_bytecode_destroy(bytecode);
	ex_default_arena_destroy(&host.arena);
	return rc;
}

#endif
