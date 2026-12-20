#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdbool.h>

#include "evox.h"

#ifdef __cplusplus
extern "C" {
#endif

// Word-Encoded Register Bytecode:
// - Every instruction is a sequence of 32-bit little-endian words (multiple of 4 bytes).
// - Word 0 packs: op:8 (bits 0..7) | a:8 (bits 8..15) | b:8 (bits 16..23) | c:8 (bits 24..31)
//   (or op:8 | a:8 | d:16, or op:8 | s24:24 for JUMP).
// - Because `op` lives in byte 0 of Word 0, `EX_OP_BREAK` patching by debugger.c works unchanged.
// - Scalar registers `a, b, c` (0..255) index 8-byte `union ex_reg` slots in `frame`
//   (`ex_reg* regs = (ex_reg*)frame`, byte offset = `reg << 3`), covering a 2048-byte
//   aligned scalar register window with zero `memcpy` on scalar ops.
// - Large aggregates, arrays, and >2KB frame data use byte offsets (`u16`/`u32`) into `frame`.
// - Call contract: callee frame overlaps caller frame at `arg_base`. Direct Evox calls
//   (`EX_OP_CALL_DIRECT` / `EX_OP_CALL_DIRECT_S`) pass 8-byte-aligned scalar args and
//   enter at `callee->code + callee->fast_entry_offset` with zero prologue unpack copies.
//   Host calls (`ex_call`) and indirect calls (`EX_OP_CALL_INDIRECT`) enter at `callee->code`
//   (offset 0), which unpacks packed arguments into aligned slots before falling into `fast_entry_offset`.

#define EX_INSN_ABC(op, a, b, c) \
	((u32)(u8)(op) | ((u32)(u8)(a) << 8) | ((u32)(u8)(b) << 16) | ((u32)(u8)(c) << 24))
#define EX_INSN_AD(op, a, d) \
	((u32)(u8)(op) | ((u32)(u8)(a) << 8) | ((u32)(u16)(d) << 16))
#define EX_INSN_J(op, s24) \
	((u32)(u8)(op) | (((u32)(i32)(s24) & 0x00ffffffu) << 8))

#define EX_DEC_OP(insn)  ((ex_op)((insn) & 0xffu))
#define EX_DEC_A(insn)   (((insn) >> 8) & 0xffu)
#define EX_DEC_B(insn)   (((insn) >> 16) & 0xffu)
#define EX_DEC_C(insn)   (((insn) >> 24) & 0xffu)
#define EX_DEC_U16(insn) (((insn) >> 16) & 0xffffu)
#define EX_DEC_S16(insn) ((i16)((insn) >> 16))
#define EX_DEC_S8C(insn) ((i8)((insn) >> 24))
#define EX_DEC_S24(insn) ((i32)(insn) >> 8)

// Single source of truth for all opcodes: X(ENUM_NAME, "NAME", extra_u32_words)
// Total instruction size in bytes is (1 + extra_u32_words) * 4.
#define EX_OP_LIST(X) \
	/* Constants & moves */ \
	X(EX_OP_LOAD_I16,          "LOAD_I16",          0) \
	X(EX_OP_LOAD_I16_64,       "LOAD_I16_64",       0) \
	X(EX_OP_LOAD_CONST_32,     "LOAD_CONST_32",     1) \
	X(EX_OP_LOAD_CONST_64,     "LOAD_CONST_64",     2) \
	X(EX_OP_MOV_32,            "MOV_32",            0) \
	X(EX_OP_MOV_64,            "MOV_64",            0) \
	X(EX_OP_STRING_SLICE,      "STRING_SLICE",      2) \
	X(EX_OP_COPY,              "COPY",              3) \
	X(EX_OP_MEMZERO,           "MEMZERO",           2) \
	/* Frame & pointer memory */ \
	X(EX_OP_LOAD_F8,           "LOAD_F8",           0) \
	X(EX_OP_LOAD_F16,          "LOAD_F16",          0) \
	X(EX_OP_LOAD_F32,          "LOAD_F32",          0) \
	X(EX_OP_LOAD_F64,          "LOAD_F64",          0) \
	X(EX_OP_STORE_F8,          "STORE_F8",          0) \
	X(EX_OP_STORE_F16,         "STORE_F16",         0) \
	X(EX_OP_STORE_F32,         "STORE_F32",         0) \
	X(EX_OP_STORE_F64,         "STORE_F64",         0) \
	X(EX_OP_FRAME_PTR,         "FRAME_PTR",         1) \
	X(EX_OP_GLOBAL_PTR,        "GLOBAL_PTR",        1) \
	X(EX_OP_CONST_PTR,         "CONST_PTR",         1) \
	X(EX_OP_LOAD_PTR_32,       "LOAD_PTR_32",       0) \
	X(EX_OP_LOAD_PTR_64,       "LOAD_PTR_64",       0) \
	X(EX_OP_STORE_PTR_32,      "STORE_PTR_32",      0) \
	X(EX_OP_STORE_PTR_64,      "STORE_PTR_64",      0) \
	X(EX_OP_LOAD_PTR,          "LOAD_PTR",          4) \
	X(EX_OP_STORE_PTR,         "STORE_PTR",         4) \
	/* Fast indexed local array access & bounds check */ \
	X(EX_OP_LOAD_INDEXED_32,   "LOAD_INDEXED_32",   1) \
	X(EX_OP_LOAD_INDEXED_64,   "LOAD_INDEXED_64",   1) \
	X(EX_OP_STORE_INDEXED_32,  "STORE_INDEXED_32",  1) \
	X(EX_OP_STORE_INDEXED_64,  "STORE_INDEXED_64",  1) \
	X(EX_OP_BOUNDS_CHECK,      "BOUNDS_CHECK",      2) \
	/* Slices */ \
	X(EX_OP_SLICE,             "SLICE",             5) \
	X(EX_OP_SLICE_REF,         "SLICE_REF",         2) \
	X(EX_OP_SLICE_EQ,          "SLICE_EQ",          3) \
	/* Integer & float arithmetic */ \
	X(EX_OP_ADD_I32,           "ADD_I32",           0) \
	X(EX_OP_SUB_I32,           "SUB_I32",           0) \
	X(EX_OP_MUL_I32,           "MUL_I32",           0) \
	X(EX_OP_ADD_I64,           "ADD_I64",           0) \
	X(EX_OP_SUB_I64,           "SUB_I64",           0) \
	X(EX_OP_MUL_I64,           "MUL_I64",           0) \
	X(EX_OP_ADD_F32,           "ADD_F32",           0) \
	X(EX_OP_SUB_F32,           "SUB_F32",           0) \
	X(EX_OP_MUL_F32,           "MUL_F32",           0) \
	X(EX_OP_DIV_F32,           "DIV_F32",           0) \
	X(EX_OP_ADD_F64,           "ADD_F64",           0) \
	X(EX_OP_SUB_F64,           "SUB_F64",           0) \
	X(EX_OP_MUL_F64,           "MUL_F64",           0) \
	X(EX_OP_DIV_F64,           "DIV_F64",           0) \
	/* Fast 1-word small-immediate & inc/dec ops */ \
	X(EX_OP_ADD_I32_S8,        "ADD_I32_S8",        0) \
	X(EX_OP_ADD_I64_S8,        "ADD_I64_S8",        0) \
	X(EX_OP_INC_I32,           "INC_I32",           0) \
	X(EX_OP_DEC_I32,           "DEC_I32",           0) \
	X(EX_OP_INC_I64,           "INC_I64",           0) \
	X(EX_OP_DEC_I64,           "DEC_I64",           0) \
	/* Fused multiply-add */ \
	X(EX_OP_MADD_F32,          "MADD_F32",          1) \
	X(EX_OP_MADD_F64,          "MADD_F64",          1) \
	X(EX_OP_MSUB_F32,          "MSUB_F32",          1) \
	X(EX_OP_MSUB_F64,          "MSUB_F64",          1) \
	X(EX_OP_NMADD_F32,         "NMADD_F32",         1) \
	X(EX_OP_NMADD_F64,         "NMADD_F64",         1) \
	X(EX_OP_NMSUB_F32,         "NMSUB_F32",         1) \
	X(EX_OP_NMSUB_F64,         "NMSUB_F64",         1) \
	/* Signed/unsigned div & mod */ \
	X(EX_OP_DIV_I8,            "DIV_I8",            0) \
	X(EX_OP_DIV_U8,            "DIV_U8",            0) \
	X(EX_OP_DIV_I16,           "DIV_I16",           0) \
	X(EX_OP_DIV_U16,           "DIV_U16",           0) \
	X(EX_OP_DIV_I32,           "DIV_I32",           0) \
	X(EX_OP_DIV_U32,           "DIV_U32",           0) \
	X(EX_OP_DIV_I64,           "DIV_I64",           0) \
	X(EX_OP_DIV_U64,           "DIV_U64",           0) \
	X(EX_OP_MOD_I8,            "MOD_I8",            0) \
	X(EX_OP_MOD_U8,            "MOD_U8",            0) \
	X(EX_OP_MOD_I16,           "MOD_I16",           0) \
	X(EX_OP_MOD_U16,           "MOD_U16",           0) \
	X(EX_OP_MOD_I32,           "MOD_I32",           0) \
	X(EX_OP_MOD_U32,           "MOD_U32",           0) \
	X(EX_OP_MOD_I64,           "MOD_I64",           0) \
	X(EX_OP_MOD_U64,           "MOD_U64",           0) \
	/* Unary & bitwise */ \
	X(EX_OP_NEG_I32,           "NEG_I32",           0) \
	X(EX_OP_NEG_I64,           "NEG_I64",           0) \
	X(EX_OP_NEG_F32,           "NEG_F32",           0) \
	X(EX_OP_NEG_F64,           "NEG_F64",           0) \
	X(EX_OP_SQRT_F32,          "SQRT_F32",          0) \
	X(EX_OP_SQRT_F64,          "SQRT_F64",          0) \
	X(EX_OP_NOT,               "NOT",               0) \
	X(EX_OP_BNOT_32,           "BNOT_32",           0) \
	X(EX_OP_BNOT_64,           "BNOT_64",           0) \
	X(EX_OP_BAND_32,           "BAND_32",           0) \
	X(EX_OP_BAND_64,           "BAND_64",           0) \
	X(EX_OP_BOR_32,            "BOR_32",            0) \
	X(EX_OP_BOR_64,            "BOR_64",            0) \
	X(EX_OP_BXOR_32,           "BXOR_32",           0) \
	X(EX_OP_BXOR_64,           "BXOR_64",           0) \
	X(EX_OP_SHL_8,             "SHL_8",             0) \
	X(EX_OP_SHL_16,            "SHL_16",            0) \
	X(EX_OP_SHL_32,            "SHL_32",            0) \
	X(EX_OP_SHL_64,            "SHL_64",            0) \
	X(EX_OP_SHR_I8,            "SHR_I8",            0) \
	X(EX_OP_SHR_U8,            "SHR_U8",            0) \
	X(EX_OP_SHR_I16,           "SHR_I16",           0) \
	X(EX_OP_SHR_U16,           "SHR_U16",           0) \
	X(EX_OP_SHR_I32,           "SHR_I32",           0) \
	X(EX_OP_SHR_U32,           "SHR_U32",           0) \
	X(EX_OP_SHR_I64,           "SHR_I64",           0) \
	X(EX_OP_SHR_U64,           "SHR_U64",           0) \
	/* Comparisons */ \
	X(EX_OP_EQ,                "EQ",                1) \
	X(EX_OP_NE,                "NE",                1) \
	X(EX_OP_LT,                "LT",                1) \
	X(EX_OP_LE,                "LE",                1) \
	X(EX_OP_GT,                "GT",                1) \
	X(EX_OP_GE,                "GE",                1) \
	/* Fast compare-and-branch */ \
	X(EX_OP_JE_I32,            "JE_I32",            1) \
	X(EX_OP_JNE_I32,           "JNE_I32",           1) \
	X(EX_OP_JLT_I32,           "JLT_I32",           1) \
	X(EX_OP_JLE_I32,           "JLE_I32",           1) \
	X(EX_OP_JGT_I32,           "JGT_I32",           1) \
	X(EX_OP_JGE_I32,           "JGE_I32",           1) \
	X(EX_OP_JE_I64,            "JE_I64",            1) \
	X(EX_OP_JNE_I64,           "JNE_I64",           1) \
	X(EX_OP_JLT_I64,           "JLT_I64",           1) \
	X(EX_OP_JLE_I64,           "JLE_I64",           1) \
	X(EX_OP_JGT_I64,           "JGT_I64",           1) \
	X(EX_OP_JGE_I64,           "JGE_I64",           1) \
	X(EX_OP_JLT_F64,           "JLT_F64",           1) \
	X(EX_OP_JLE_F64,           "JLE_F64",           1) \
	X(EX_OP_JGT_F64,           "JGT_F64",           1) \
	X(EX_OP_JGE_F64,           "JGE_F64",           1) \
	/* Fast compare-against-s8-imm and branch */ \
	X(EX_OP_JE_I32_S8,         "JE_I32_S8",         1) \
	X(EX_OP_JNE_I32_S8,        "JNE_I32_S8",        1) \
	X(EX_OP_JLT_I32_S8,        "JLT_I32_S8",        1) \
	X(EX_OP_JLE_I32_S8,        "JLE_I32_S8",        1) \
	X(EX_OP_JGT_I32_S8,        "JGT_I32_S8",        1) \
	X(EX_OP_JGE_I32_S8,        "JGE_I32_S8",        1) \
	/* Fused loop increment + compare-and-branch */ \
	X(EX_OP_INC_JLT_I32,       "INC_JLT_I32",       1) \
	X(EX_OP_INC_JLT_I64,       "INC_JLT_I64",       1) \
	/* Unconditional & boolean branches */ \
	X(EX_OP_JUMP,              "JUMP",              0) \
	X(EX_OP_JZ,                "JZ",                1) \
	X(EX_OP_JNZ,               "JNZ",               1) \
	/* Cast, calls, control */ \
	X(EX_OP_CAST,              "CAST",              1) \
	X(EX_OP_CALL_DIRECT,       "CALL_DIRECT",       2) \
	X(EX_OP_CALL_DIRECT_S,     "CALL_DIRECT_S",     0) /* AD: A = arg_slot (byte_off >> 3), D = func_idx */ \
	X(EX_OP_CALL_NATIVE,       "CALL_NATIVE",       2) \
	X(EX_OP_CALL_INDIRECT,     "CALL_INDIRECT",     3) \
	X(EX_OP_RETURN,            "RETURN",            2) \
	X(EX_OP_RETURN_BASE,       "RETURN_BASE",       0) \
	X(EX_OP_YIELD,             "YIELD",             3) \
	X(EX_OP_BREAK,             "BREAK",             0) \
	X(EX_OP_PANIC,             "PANIC",             1)

typedef enum ex_op {
	EX_OP_INVALID = 0,
#define EX_OP_ENUM_ENTRY(name, str, extra) name,
	EX_OP_LIST(EX_OP_ENUM_ENTRY)
#undef EX_OP_ENUM_ENTRY
	EX_OP_COUNT
} ex_op;

static inline const char* ex_op_name(ex_op op) {
	switch (op) {
#define EX_OP_NAME_CASE(name, str, extra) case name: return str;
		EX_OP_LIST(EX_OP_NAME_CASE)
#undef EX_OP_NAME_CASE
		default: return "UNKNOWN";
	}
}

static inline u32 ex_op_extra_words(ex_op op) {
	switch (op) {
#define EX_OP_EXTRA_CASE(name, str, extra) case name: return (u32)(extra);
		EX_OP_LIST(EX_OP_EXTRA_CASE)
#undef EX_OP_EXTRA_CASE
		default: return 0u;
	}
}

// Opcodes are emitted as single bytes.
typedef char ex_op_fits_in_a_byte[(EX_OP_COUNT <= 256) ? 1 : -1];

typedef enum ex_function_kind {
	EX_FUNCTION_SCRIPT = 0,
	EX_FUNCTION_NATIVE,
} ex_function_kind;

// Source paths are owned by units; locations reference the same unit table
// as globals and imports. Synthetic operations have no source location.
typedef struct ex_bytecode_location {
	u32 unit_index;
	u32 line;
	u32 column;
} ex_bytecode_location;

typedef struct ex_bytecode_source_map_entry {
	// Byte offset of the first instruction associated with this source location.
	u32 code_offset;
	// Index into ex_bytecode::locations[] (0-based; never EX_INVALID_SOURCE_LOC
	// since recordSourceMap skips locations tied to no source position).
	u32 location_index;
} ex_bytecode_source_map_entry;

// Index into ex_bytecode::type_info, or this sentinel when no type metadata
// is available (e.g. compiler temporaries).
#define EX_TYPE_INDEX_NONE 0xffffffffu

// Describes one field of a struct type. Used at debug time to enumerate
// struct members and compute their byte offsets.
typedef struct ex_type_field_info {
	ex_string_view name;
	u32 type_index;   // index into the owning bytecode's type_info[]
	u32 offset;       // byte offset from the start of the struct value
	u32 first_attribute_index;
	u32 attribute_count;
} ex_type_field_info;

typedef struct ex_type_attribute_info {
	u32 type_index;
	const void* value;
} ex_type_attribute_info;

// Describes one value of an enum type. Used at debug time to enumerate
// enum value names and their integer values.
typedef struct ex_type_enum_value_info {
	ex_string_view name;
	u64 value_bits; // Raw bits in the enum's backing representation.
} ex_type_enum_value_info;

// The `const ex_type*` handle returned by the C API (evox.h) points directly
// into the bytecode's type_info[] array.  The struct is fully defined here
// (not opaque) so that debugger.c and runtime.c can access the members.
// Host code only ever sees `const ex_type*` through the public API.
typedef struct ex_type {
	const struct ex_bytecode* bytecode;  // owning bytecode (for field/type lookups)
	ex_type_kind kind;
	u32 byte_size;               // same as typeByteSize for this type
	u32 alignment;               // required alignment of values of this type
	u32 field_count;             // 0 when kind != EX_TYPE_STRUCT
	u32 first_field_index;       // index into bytecode->type_fields[]; unused when field_count == 0
	u32 attribute_count;
	u32 first_attribute_index;
	u32 member_count;            // 0 when kind != EX_TYPE_TAGGED_UNION
	u32 first_member_index;      // index into bytecode->type_member_indices[]; unused when member_count == 0
	u32 value_count;             // 0 when kind != EX_TYPE_ENUM
	u32 first_value_index;       // index into bytecode->type_enum_values[]; unused when value_count == 0
	ex_type_kind enum_backing_kind; // EX_TYPE_INVALID when kind != EX_TYPE_ENUM
	u32 element_type_index;      // EX_TYPE_INDEX_NONE when kind is not ARRAY, SLICE, NULLABLE or POINTER
	u32 array_length;            // EX_TYPE_INDEX_NONE when not ARRAY or SLICE; 0 for SLICE (dynamic length)
	bool is_const;                // true for const slices
	ex_string_view name;         // type name (struct name, enum name, etc.), empty if anonymous or unnamed
} ex_type;

// Debug-only description of one parameter or local's storage, used by
// `ex_debug_frame_local_*`. Frame offsets are never reused within a
// function's local allocation state,
// so a local's live range is approximated as [scope_begin_offset, end of
// function) rather than tracking true block-scope exit: it may be reported
// as "in scope" past the end of the if/while/for block that actually
// declared it, but the frame byte offset always holds a value of the right
// type and size for that slot, so this is imprecise, never unsafe.
typedef struct ex_bytecode_local_debug_entry {
	ex_string_view name;
	// Byte offset into the callee's frame (same space as instruction register
	// operands, i.e. relative to `ex_runtime::frame`).
	u32 offset;
	u32 byte_size;
	// Index into ex_bytecode::type_info[], or EX_TYPE_INDEX_NONE.
	// Lets the debugger resolve full type metadata (struct fields, array
	// element types, etc.).
	u32 type_index;
	// Bytecode offset (in the owning function's `code`) of the first
	// instruction at which this local is live. Parameters are live from 0.
	u32 scope_begin_offset;
} ex_bytecode_local_debug_entry;

typedef struct ex_function_bc {
	ex_string_view name;
	ex_string_view unit_path;
	ex_function_kind kind;
	bool is_builtin_native;

	// Parameter/result/frame sizes are measured in raw bytes.
	u32 param_size;
	u32 return_size;
	u32 frame_size;

	ex_type_kind return_kind;
	u32 return_type_index;
	u8* code;
	u32 code_size;
	// Byte offset into `code` for direct Evox calls passing 8-byte-aligned scalar args,
	// skipping the packed-to-aligned unpack prologue used by ex_call / CALL_INDIRECT.
	u32 fast_entry_offset;

	// Sorted by code_offset. Entries describe the source location for the
	// instruction at code_offset until the next entry.
	ex_bytecode_source_map_entry* source_map;
	u32 source_map_count;

	// Named parameters and locals, declaration order. Compiler temporaries
	// (addLocal calls with no slot out-param) have no entry here.
	ex_bytecode_local_debug_entry* locals;
	u32 local_count;
} ex_function_bc;

// Debug-only description of one global's storage, used by `ex_debug_global_*`.
typedef struct ex_bytecode_global_debug_entry {
	ex_string_view name;
	u32 unit_index;
	// Byte offset into the runtime-global memory region, bytes
	// [0, ex_bytecode::global_size).
	u32 offset;
	u32 byte_size;
	u32 type_index;  // EX_TYPE_INDEX_NONE when no type metadata
} ex_bytecode_global_debug_entry;

// One active breakpoint entry. `code` points directly into the immutable
// bytecode stream; breakpoints are checked without patching `fn->code`.
typedef struct ex_bytecode_breakpoint {
	const u8* code;
} ex_bytecode_breakpoint;

typedef struct ex_bytecode_unit {
	ex_string_view source_name;
	u32 first_import;
	u32 import_count;
} ex_bytecode_unit;

typedef struct ex_bytecode {
	// One owned path per unit, shared by globals and source locations.
	ex_bytecode_unit* units;
	u32 unit_count;
	// Direct imports, stored as indices into units (not transitive).
	u32* unit_imports;
	u32 unit_import_count;
	ex_host* host;
	ex_arena* arena;

	ex_function_bc* functions;
	u32 function_count;
	u32 function_capacity;

	u32 global_size;
	bool has_global_init;

	ex_string_view* strings;
	u32 string_count;

	// Read-only data referenced by EX_OP_CONST_PTR, e.g. the backing store of
	// slices inside comptime constants. Slices stored inside it are listed in
	// `const_relocs` (byte offsets of their pointer slots), see
	// ex_bytecode_relocate_const_data.
	u8* const_data;
	u32 const_data_size;
	u32* const_relocs;
	u32 const_reloc_count;

	// Deduplicated source locations referenced by the functions' source maps.
	// `ex_bytecode_source_map_entry::location_index` indexes here.
	ex_bytecode_location* locations;
	u32 location_count;

	// One entry per named global in declaration order. Compiler temporaries
	// and the synthetic global-initializer function are not globals and have
	// no entry here.
	ex_bytecode_global_debug_entry* global_debug;
	u32 global_debug_count;

	// Type metadata for debugger introspection. Each entry describes one
	// unique type (primitives, structs, arrays, slices). Entries are stable
	// by pointer for the bytecode's lifetime - the `const ex_type*` returned
	// by public API functions points directly into these arrays.
	// `type_fields` is a flat array of struct field descriptors, indexed by
	// `ex_type::first_field_index` + field offset.
	ex_type* type_info;
	u32 type_info_count;
	u32 type_info_capacity;
	ex_type_field_info* type_fields;
	u32 type_field_count;
	u32 type_field_capacity;
	ex_type_attribute_info* type_attributes;
	u32 type_attribute_count;
	u32 type_attribute_capacity;

	// Flat array of type indices for tagged union members, indexed by
	// `ex_type::first_member_index` + member offset.
	u32* type_member_indices;
	u32 type_member_count;
	u32 type_member_capacity;

	// Flat array of enum value descriptors, indexed by
	// `ex_type::first_value_index` + value index.
	ex_type_enum_value_info* type_enum_values;
	u32 type_enum_value_count;
	u32 type_enum_value_capacity;

	// Active breakpoint patches, set by `ex_debug_set_breakpoint`. Directly
	// malloc'd/realloc'd and freed in `ex_bytecode_destroy`, same as this
	// struct itself and runtime-owned native callback storage: the arena's
	// `restore` only rewinds to an earlier watermark (LIFO), which doesn't fit
	// entries added/removed in arbitrary order across a debug session, so
	// object-owned mutable collections like this one bypass the arena.
	// Shared by every `ex_runtime` bound to this bytecode, since the patch
	// lives in `ex_function_bc::code` itself.
	ex_bytecode_breakpoint* breakpoints;
	u32 breakpoint_count;
	u32 breakpoint_capacity;
} ex_bytecode;

// Pointer slots inside `data` (a copy of, or the bytecode's own, const_data) hold
// offsets into const_data in the stored form and real pointers in the runtime form.
static inline void ex_bytecode_relocate_const_data(const ex_bytecode* bc, u8* data, bool to_pointers) {
	for (u32 i = 0; i < bc->const_reloc_count; ++i) {
		uintptr_t slot;
		memcpy(&slot, data + bc->const_relocs[i], sizeof(slot));
		slot = to_pointers ? slot + (uintptr_t)bc->const_data : slot - (uintptr_t)bc->const_data;
		memcpy(data + bc->const_relocs[i], &slot, sizeof(slot));
	}
}

#define EX_MAX_CALL_DEPTH 4096u

typedef struct runtime_call_frame {
	const ex_function_bc* function;
	const u8* ip;
	u8* frame;
	u8* stack_top;
} runtime_call_frame;

typedef struct runtime_restore_point {
	u8* frame;
	u8* stack_top;
	u32 result_size;
	u32 call_depth;
} runtime_restore_point;

typedef struct ex_runtime {
	ex_host* host;
	const ex_bytecode* bytecode;
	ex_arena* arena;

	// Runtime-global storage and VM-wide native bindings.
	u8* globals;
	u32 global_size;
	ex_native_fn* native_callbacks;
	u32 native_callback_count;
	ex_native_resolver_fn native_resolver;
	void* native_resolver_userdata;

	// Reusable ring buffer for native string returns (`ex_result_string`) so
	// repeated native string calls never exhaust `runtime->arena`.
	u8* string_ring;
	u32 string_ring_size;
	u32 string_ring_cursor;

	struct ex_jit_state* jit;
} ex_runtime;

// Public task handle. Execution state is stored directly on the task; the
// runtime pointer and copied metadata fields provide access to shared VM data.
typedef struct ex_task {
	ex_runtime* runtime;
	ex_host* host;
	const ex_bytecode* bytecode;
	u8* globals;

	u8* stack_top;
	u8* frame;
	u8* stack;
	u8* stack_end;
	u32 result_size;

	// Dynamically grown up to EX_MAX_CALL_DEPTH + 1 (a native call pushes its caller too).
	runtime_call_frame* call_stack;
	u32 call_depth;
	u32 call_stack_capacity;

	bool is_suspended;
	runtime_call_frame suspended_frame;
	u32 suspended_yield_type;
	u32 suspended_yield_destination;
	u32 suspended_yield_size;
	runtime_restore_point call_start;
	bool has_call_start;
	ex_debug_event pause_event;

	ex_debug_action step_action;
	u32 step_start_line;
	u32 step_start_call_depth;

	ex_task_state state;
	bool executing;
	u32 jit_trap_depth;
	bool jit_trap_from_vm;
} ex_task;

// Re-enters the interpreter at the task's suspended frame. Internal entry
// point used by `ex_debug_resume` (debugger.c); not part of the public C ABI.
// Fails immediately when the task is not suspended.
ex_call_result ex_task_resume_suspended(ex_task* task);

//////////////////////////
// JIT & AOT.
//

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

bool ex_runtime_attach_aot(ex_runtime* runtime, const ex_aot_module* mod);
ex_runtime* ex_runtime_create_aot(ex_bytecode* bytecode, ex_host* host, const ex_aot_module* mod);

ex_call_result ex_jit_call_native(ex_task* task, u8* caller_frame, u64 callee_and_arg_off, u64 caller_and_bc_off, u32 jit_depth);
ex_call_result ex_jit_call_indirect_fallback(ex_task* task, u8* caller_frame, u64 callee_and_arg_off, u64 caller_and_bc_off, u32 jit_depth);
u32 ex_jit_slice_equal(const u8* lhs, const u8* rhs, u32 element_size, u32 element_kind);

#ifdef __cplusplus
}
#endif
