#pragma once

#include "bytecode.h"
#include "capi.h"
#include "exparray.h"
#include "token.h"

struct ex_module;
struct ex_host;
struct ex_bytecode;
struct ex_bytecode_compile_options;

using SsaVal = u32;
using SsaBlockId = u32;
using SsaTypeId = u32;
using SsaFuncId = u32;
using SsaSourceLoc = u32;

static constexpr SsaVal SSA_INVALID_VAL = 0xffffffffu;
static constexpr SsaBlockId SSA_INVALID_BLOCK = 0xffffffffu;
static constexpr SsaTypeId SSA_INVALID_TYPE = 0xffffffffu;
static constexpr SsaFuncId SSA_INVALID_FUNC = 0xffffffffu;
static constexpr SsaSourceLoc SSA_INVALID_LOC = EX_INVALID_SOURCE_LOC;

// Canonical primitive type IDs (always registered first in SsaModule::types).
static constexpr SsaTypeId SSA_TYPE_VOID = 0;
static constexpr SsaTypeId SSA_TYPE_BOOL = 1;
static constexpr SsaTypeId SSA_TYPE_I8 = 2;
static constexpr SsaTypeId SSA_TYPE_I16 = 3;
static constexpr SsaTypeId SSA_TYPE_I32 = 4;
static constexpr SsaTypeId SSA_TYPE_I64 = 5;
static constexpr SsaTypeId SSA_TYPE_U8 = 6;
static constexpr SsaTypeId SSA_TYPE_U16 = 7;
static constexpr SsaTypeId SSA_TYPE_U32 = 8;
static constexpr SsaTypeId SSA_TYPE_U64 = 9;
static constexpr SsaTypeId SSA_TYPE_F32 = 10;
static constexpr SsaTypeId SSA_TYPE_F64 = 11;
static constexpr SsaTypeId SSA_TYPE_PTR = 12;
static constexpr SsaTypeId SSA_TYPE_FIRST_COMPOUND = 13;

enum class SsaTypeKind : u8 {
	VOID = 0,
	BOOL,
	I8,
	I16,
	I32,
	I64,
	U8,
	U16,
	U32,
	U64,
	F32,
	F64,
	PTR,
	SLICE,
	AGGREGATE,
};

struct SsaFieldLayout {
	u32 offset = 0;
	SsaTypeId type = SSA_INVALID_TYPE;
};

struct SsaType {
	SsaTypeKind kind = SsaTypeKind::VOID;
	u32 byte_size = 0;
	u32 alignment = 1;
	// For SLICE / fixed ARRAY aggregates:
	SsaTypeId element_type = SSA_INVALID_TYPE;
	u32 element_count = 0; // >0 for fixed arrays
	// For STRUCT / TUPLE aggregates (used by SRA):
	u32 field_start = 0;
	u32 field_count = 0;
};

inline bool ssaTypeIsInt(SsaTypeKind k) {
	return k >= SsaTypeKind::I8 && k <= SsaTypeKind::U64;
}

inline bool ssaTypeIsSignedInt(SsaTypeKind k) {
	return k >= SsaTypeKind::I8 && k <= SsaTypeKind::I64;
}

inline bool ssaTypeIsUnsignedInt(SsaTypeKind k) {
	return k >= SsaTypeKind::U8 && k <= SsaTypeKind::U64;
}

inline bool ssaTypeIsFloat(SsaTypeKind k) {
	return k == SsaTypeKind::F32 || k == SsaTypeKind::F64;
}

inline bool ssaTypeIsScalar(SsaTypeKind k) {
	return k >= SsaTypeKind::BOOL && k <= SsaTypeKind::PTR;
}

enum class SsaOp : u8 {
	NOP = 0,

	// Block / function parameters (placed at the start of a block)
	PARAM,

	// Constants
	CONST_INT,    // imm_u64 = integer bits
	CONST_FLOAT,  // imm_u64 = raw f32/f64 bits
	CONST_BOOL,   // imm_u64 = 0 or 1
	CONST_ZERO,   // zero-initialized value of inst.type (scalars, null, zeroed aggregates)
	CONST_BYTES,  // aux_u32 = offset into module.const_data, inst.type = aggregate/scalar
	CONST_STRING, // aux_u32 = string table index, imm_u64 = length; type = SLICE(u8)
	CONST_FUNC,   // aux_u32 = function index (u32); type = U32

	// Memory & addressing
	ALLOCA,      // aux_u32 = allocated SsaTypeId; result type = PTR
	GLOBAL_PTR,  // aux_u32 = byte offset in globals; result type = PTR
	CONST_PTR,   // aux_u32 = byte offset in module.const_data; result type = PTR
	PTR_OFFSET,  // op0 = ptr, aux_u32 = constant byte offset; result type = PTR
	INDEX_PTR,   // op0 = base ptr, op1 = index (int), aux_u32 = elem_size; result type = PTR
	LOAD,        // op0 = ptr, aux_u32 = byte offset; result type = loaded type
	STORE,       // op0 = ptr, op1 = val, aux_u32 = byte offset; result type = VOID
	MEMCPY,      // op0 = dst ptr, op1 = src ptr, aux_u32 = byte_size; result type = VOID
	MEMZERO,     // op0 = dst ptr, aux_u32 = byte_size; result type = VOID

	// Aggregate value ops (for SSA values after SRA / aggregate construction)
	EXTRACT,     // op0 = aggregate val, aux_u32 = byte offset; result type = field type
	INSERT,      // op0 = aggregate val, op1 = field val, aux_u32 = byte offset; result type = aggregate type

	// Arithmetic & bitwise
	ADD,
	SUB,
	MUL,
	DIV,
	MOD,
	NEG,
	SQRT,
	NOT,
	BIT_AND,
	BIT_OR,
	BIT_XOR,
	BIT_NOT,
	SHL,
	SHR,

	// Comparisons (result type = BOOL)
	EQ,
	NE,
	LT,
	LE,
	GT,
	GE,

	// Conversions & pure select
	CAST,        // op0 = src val; result type = dst type
	SELECT,      // op0 = cond (BOOL), op1 = true_val, op2 = false_val

	// Slices & bounds checking
	BOUNDS_CHECK, // op0 = index (int), imm_u64 = static length; result type = VOID
	SLICE_MAKE,   // op0 = base ptr, op1 = length (I64); result type = SLICE
	SLICE_SUB,    // op0 = source (PTR or SLICE), op1 = begin (I64 or INVALID), op2 = end (I64 or INVALID)
	              // imm_u64 = source_length (when source_is_array), aux_u32 = elem_size, flags = slice flags
	SLICE_PTR,    // op0 = slice, op1 = index (int), aux_u32 = elem_size; result type = PTR
	SLICE_LEN,    // op0 = slice; result type = I64
	SLICE_EQ,     // op0 = lhs slice, op1 = rhs slice, aux_u32 = elem_size, flags = ex_type_kind; result type = BOOL

	// Calls & runtime effects
	CALL_DIRECT,   // aux_u32 = target func_index, extra args in func.arg_pool[arg_start..arg_count]
	CALL_INDIRECT, // op0 = callee (U32 func index), extra args in func.arg_pool[arg_start..arg_count]
	YIELD,         // result type = yielded value type; aux_u32 = ex_type_index
	PANIC,         // op0 = message slice; result type = VOID

	// Structured control-flow regions
	IF,     // op0 = cond (BOOL), block0 = then_block, block1 = else_block (may be SSA_INVALID_BLOCK)
	        // result_count = number of yielded values (accessed via REGION_RESULT)
	LOOP,   // block0 = body_block; extra operands = initial values for body_block's PARAMs
	        // result_count = number of break values (accessed via REGION_RESULT)
	BLOCK,  // block0 = body_block; breakable structured scope
	        // result_count = number of yielded/break values (accessed via REGION_RESULT)
	REGION_RESULT, // op0 = enclosing IF/LOOP/BLOCK inst id, aux_u32 = result index; result type = value type

	// Block terminators (must be the last instruction of a block)
	YIELD_BLOCK, // ends IF arm or BLOCK body; extra operands = yielded values
	BREAK,       // aux_u32 = nesting depth (0 = innermost LOOP/BLOCK); extra operands = exit values
	CONTINUE,    // aux_u32 = nesting depth (0 = innermost LOOP); extra operands = next loop param values
	RETURN,      // op0 = return value (or SSA_INVALID_VAL for void)
	UNREACHABLE, // follows PANIC or statically dead path
};

inline bool ssaOpIsTerminator(SsaOp op) {
	return op >= SsaOp::YIELD_BLOCK && op <= SsaOp::UNREACHABLE;
}

inline bool ssaOpIsRegion(SsaOp op) {
	return op == SsaOp::IF || op == SsaOp::LOOP || op == SsaOp::BLOCK;
}

inline bool ssaOpHasExtraVals(SsaOp op) {
	return op == SsaOp::CALL_DIRECT || op == SsaOp::CALL_INDIRECT
		|| op == SsaOp::YIELD_BLOCK || op == SsaOp::BREAK
		|| op == SsaOp::CONTINUE || op == SsaOp::LOOP;
}

inline bool ssaOpIsPure(SsaOp op) {
	switch (op) {
		case SsaOp::CONST_INT:
		case SsaOp::CONST_FLOAT:
		case SsaOp::CONST_BOOL:
		case SsaOp::CONST_ZERO:
		case SsaOp::CONST_BYTES:
		case SsaOp::CONST_STRING:
		case SsaOp::CONST_FUNC:
		case SsaOp::GLOBAL_PTR:
		case SsaOp::CONST_PTR:
		case SsaOp::PTR_OFFSET:
		case SsaOp::INDEX_PTR:
		case SsaOp::EXTRACT:
		case SsaOp::INSERT:
		case SsaOp::ADD:
		case SsaOp::SUB:
		case SsaOp::MUL:
		case SsaOp::NEG:
		case SsaOp::SQRT:
		case SsaOp::NOT:
		case SsaOp::BIT_AND:
		case SsaOp::BIT_OR:
		case SsaOp::BIT_XOR:
		case SsaOp::BIT_NOT:
		case SsaOp::SHL:
		case SsaOp::SHR:
		case SsaOp::EQ:
		case SsaOp::NE:
		case SsaOp::LT:
		case SsaOp::LE:
		case SsaOp::GT:
		case SsaOp::GE:
		case SsaOp::CAST:
		case SsaOp::SELECT:
		case SsaOp::SLICE_MAKE:
		case SsaOp::SLICE_LEN:
		case SsaOp::SLICE_EQ:
			return true;
		default:
			return false;
	}
}

// Flags for SSA_OP_SLICE_SUB
static constexpr u8 SSA_SLICE_SOURCE_IS_ARRAY = 1u << 0;
static constexpr u8 SSA_SLICE_SOURCE_IS_SCALAR = 1u << 1;

// Flags for SSA_OP_ALLOCA
static constexpr u8 SSA_ALLOCA_IS_PARAM = 1u << 0;
static constexpr u8 SSA_ALLOCA_ESCAPES = 1u << 1;
static constexpr u8 SSA_ALLOCA_HAS_INIT = 1u << 2;

struct SsaInst {
	SsaOp op = SsaOp::NOP;
	u8 flags = 0;
	u16 extra_count = 0;  // operand count in SsaFunction::extra_vals
	u16 result_count = 0; // result count in SsaFunction::region_result_types (IF/LOOP/BLOCK)
	u16 reserved = 0;
	SsaTypeId type = SSA_TYPE_VOID;
	SsaBlockId block = SSA_INVALID_BLOCK;

	SsaVal op0 = SSA_INVALID_VAL;
	SsaVal op1 = SSA_INVALID_VAL;
	SsaVal op2 = SSA_INVALID_VAL;

	u32 aux_u32 = 0;      // offset, elem_size, func_index, depth, alloca type_id, param_index, etc.
	u32 extra_start = 0;  // start index in SsaFunction::extra_vals
	u32 result_start = 0; // start index in SsaFunction::region_result_types (IF/LOOP/BLOCK)

	union {
		u64 imm_u64 = 0;
		struct {
			SsaBlockId block0;
			SsaBlockId block1;
		} blocks;
	};
};

struct SsaAllocaMeta {
	SsaVal alloca_inst = SSA_INVALID_VAL;
	ex_string_view name = {};
	u32 ex_type_index = 0xffffffffu;
};

struct SsaBlock {
	SsaBlock(ex_arena& arena)
		: params(arena)
		, insts(arena) {}

	SsaBlockId parent = SSA_INVALID_BLOCK;
	SsaVal owner_region = SSA_INVALID_VAL; // IF / LOOP / BLOCK inst that owns this block, or INVALID for entry
	ExpArray<SsaVal> params;
	ExpArray<SsaVal> insts;
};

struct SsaFunction {
	SsaFunction(ex_arena& arena)
		: insts(arena)
		, locs(arena)
		, blocks(arena)
		, extra_vals(arena)
		, region_result_types(arena)
		, param_types(arena)
		, param_names(arena)
		, allocas(arena) {}

	ex_string_view name = {};
	ex_string_view unit_path = {};
	u32 func_index = 0;
	bool is_extern = false;
	bool is_builtin_native = false;
	bool has_body = false;

	SsaTypeId return_type = SSA_TYPE_VOID;
	ex_type_kind return_ex_kind = EX_TYPE_VOID;
	u32 return_ex_type_index = 0xffffffffu;

	SsaBlockId entry_block = SSA_INVALID_BLOCK;

	ExpArray<SsaInst> insts;
	ExpArray<SsaSourceLoc> locs; // parallel to insts
	ExpArray<SsaBlock> blocks;
	ExpArray<SsaVal> extra_vals;           // variable-length operand lists (calls, yield/break/continue, loop init)
	ExpArray<SsaTypeId> region_result_types; // result types for IF/LOOP/BLOCK regions
	ExpArray<SsaTypeId> param_types;
	ExpArray<ex_string_view> param_names;
	ExpArray<SsaAllocaMeta> allocas;

	SsaBlockId createBlock(ex_arena& arena, SsaBlockId parent, SsaVal owner_region) {
		SsaBlockId id = (SsaBlockId)blocks.size();
		blocks.emplace_back(arena);
		blocks[(i32)id].parent = parent;
		blocks[(i32)id].owner_region = owner_region;
		return id;
	}

	SsaVal addInst(SsaBlockId block_id, const SsaInst& inst, SsaSourceLoc loc) {
		SsaVal id = (SsaVal)insts.size();
		SsaInst copy = inst;
		copy.block = block_id;
		insts.push(copy);
		locs.push(loc);
		if (block_id != SSA_INVALID_BLOCK) {
			if (copy.op == SsaOp::PARAM) {
				blocks[(i32)block_id].params.push(id);
			} else {
				blocks[(i32)block_id].insts.push(id);
			}
		}
		return id;
	}

	SsaVal insertAfterAllocas(SsaBlockId block_id, const SsaInst& inst, SsaSourceLoc loc) {
		SsaVal id = addInst(SSA_INVALID_BLOCK, inst, loc);
		insts[(i32)id].block = block_id;
		SsaBlock& blk = blocks[(i32)block_id];
		i32 pos = 0;
		while (pos < blk.insts.size() && insts[(i32)blk.insts[pos]].op == SsaOp::ALLOCA) ++pos;
		blk.insts.push(id);
		for (i32 k = blk.insts.size() - 1; k > pos; --k) blk.insts[k] = blk.insts[k - 1];
		blk.insts[pos] = id;
		return id;
	}

	u32 addExtraVals(const SsaVal* vals, u32 count) {
		u32 start = (u32)extra_vals.size();
		for (u32 i = 0; i < count; ++i) extra_vals.push(vals[i]);
		return start;
	}

	u32 addRegionResultTypes(const SsaTypeId* types, u32 count) {
		u32 start = (u32)region_result_types.size();
		for (u32 i = 0; i < count; ++i) region_result_types.push(types[i]);
		return start;
	}
};

template <typename Fn>
inline void ssaForEachOperand(const SsaFunction& fn, const SsaInst& inst, Fn&& callback) {
	if (inst.op0 != SSA_INVALID_VAL) callback(inst.op0);
	if (inst.op1 != SSA_INVALID_VAL) callback(inst.op1);
	if (inst.op2 != SSA_INVALID_VAL) callback(inst.op2);
	if (ssaOpHasExtraVals(inst.op)) {
		for (u32 k = 0; k < inst.extra_count; ++k) {
			SsaVal v = fn.extra_vals[(i32)(inst.extra_start + k)];
			if (v != SSA_INVALID_VAL) callback(v);
		}
	}
}

template <typename Fn>
inline void ssaForEachOperandMut(SsaFunction& fn, SsaInst& inst, Fn&& callback) {
	if (inst.op0 != SSA_INVALID_VAL) callback(inst.op0);
	if (inst.op1 != SSA_INVALID_VAL) callback(inst.op1);
	if (inst.op2 != SSA_INVALID_VAL) callback(inst.op2);
	if (ssaOpHasExtraVals(inst.op)) {
		for (u32 k = 0; k < inst.extra_count; ++k) {
			SsaVal& v = fn.extra_vals[(i32)(inst.extra_start + k)];
			if (v != SSA_INVALID_VAL) callback(v);
		}
	}
}

struct SsaModule {
	SsaModule(ex_arena& arena)
		: arena(arena)
		, types(arena)
		, fields(arena)
		, functions(arena)
		, strings(arena)
		, const_data(arena)
		, const_relocs(arena)
		, units(arena)
		, unit_imports(arena)
		, global_debug(arena)
		, locations(arena)
		, type_info(arena)
		, type_fields(arena)
		, type_attributes(arena)
		, type_member_indices(arena)
		, type_enum_values(arena) {
		initPrimitiveTypes();
	}

	void initPrimitiveTypes() {
		auto addPrim = [&](SsaTypeKind kind, u32 size, u32 align) {
			SsaType t = {};
			t.kind = kind;
			t.byte_size = size;
			t.alignment = align;
			types.push(t);
		};
		addPrim(SsaTypeKind::VOID, 0, 1);
		addPrim(SsaTypeKind::BOOL, 1, 1);
		addPrim(SsaTypeKind::I8, 1, 1);
		addPrim(SsaTypeKind::I16, 2, 2);
		addPrim(SsaTypeKind::I32, 4, 4);
		addPrim(SsaTypeKind::I64, 8, 8);
		addPrim(SsaTypeKind::U8, 1, 1);
		addPrim(SsaTypeKind::U16, 2, 2);
		addPrim(SsaTypeKind::U32, 4, 4);
		addPrim(SsaTypeKind::U64, 8, 8);
		addPrim(SsaTypeKind::F32, 4, 4);
		addPrim(SsaTypeKind::F64, 8, 8);
		addPrim(SsaTypeKind::PTR, 8, 8);
	}

	const SsaType& getType(SsaTypeId id) const {
		EX_ASSERT(id < (SsaTypeId)types.size());
		return types[(i32)id];
	}

	SsaTypeId addSliceType(SsaTypeId elem_type) {
		for (u32 i = SSA_TYPE_FIRST_COMPOUND; i < (u32)types.size(); ++i) {
			const SsaType& t = types[(i32)i];
			if (t.kind == SsaTypeKind::SLICE && t.element_type == elem_type) return i;
		}
		SsaType t = {};
		t.kind = SsaTypeKind::SLICE;
		t.byte_size = 16;
		t.alignment = 8;
		t.element_type = elem_type;
		SsaTypeId id = (SsaTypeId)types.size();
		types.push(t);
		return id;
	}

	SsaTypeId addAggregateType(u32 byte_size, u32 alignment) {
		SsaType t = {};
		t.kind = SsaTypeKind::AGGREGATE;
		t.byte_size = byte_size;
		t.alignment = alignment ? alignment : 1;
		SsaTypeId id = (SsaTypeId)types.size();
		types.push(t);
		return id;
	}

	u32 appendConstData(const void* data, u32 size, u32 align = 1) {
		if (align > 1) {
			u32 rem = (u32)const_data.size() % align;
			if (rem) {
				u32 pad = align - rem;
				for (u32 i = 0; i < pad; ++i) const_data.push(0);
			}
		}
		u32 offset = (u32)const_data.size();
		const u8* bytes = static_cast<const u8*>(data);
		for (u32 i = 0; i < size; ++i) const_data.push(bytes[i]);
		return offset;
	}

	ex_arena& arena;
	ExpArray<SsaType> types;
	ExpArray<SsaFieldLayout> fields;
	ExpArray<SsaFunction*> functions;
	ExpArray<ex_string_view> strings;
	ExpArray<u8> const_data;
	ExpArray<u32> const_relocs;
	ExpArray<ex_bytecode_unit> units;
	ExpArray<u32> unit_imports;
	ExpArray<ex_bytecode_global_debug_entry> global_debug;
	ExpArray<ex_bytecode_location> locations;
	ExpArray<ex_type> type_info;
	ExpArray<ex_type_field_info> type_fields;
	ExpArray<ex_type_attribute_info> type_attributes;
	ExpArray<u32> type_member_indices;
	ExpArray<ex_type_enum_value_info> type_enum_values;
	u32 global_size = 0;
	bool has_global_init = false;
};

// Standalone verifier (ssa_verify.cpp)
bool ssaVerifyFunction(const SsaModule& mod, const SsaFunction& fn, ex_host* host = nullptr);
bool ssaVerifyModule(const SsaModule& mod, ex_host* host = nullptr);

// Optimization pipeline (ssa_opt.cpp)
void ssaOptimizeModule(SsaModule& mod, ex_host* host = nullptr);
void ssaOptimizeFunction(SsaModule& mod, SsaFunction& fn, ex_host* host = nullptr);

// Textual IR dumper (ssa_verify.cpp)
void ssaDumpFunction(const SsaModule& mod, const SsaFunction& fn, ex_print_fn print_fn, void* userdata);

// Lowering (ssa_lower.cpp) — produces a self-contained SsaModule independent of ex_bytecode
SsaModule* ssaLowerAstModule(ex_module* module, ex_host* host, ex_arena& ssa_arena);

// Bytecode emission from a self-contained SsaModule (ssa_emit_bc.cpp)
ex_bytecode* ssaEmitBytecode(const SsaModule& ssa_mod, ex_host* host, ex_arena& scratch, bool do_optimize);

// Compile entry point using Structured SSA pipeline (ssa_emit_bc.cpp)
ex_bytecode* ssaCompileToBytecode(ex_module* module, ex_host* host, ex_bytecode_compile_options* options);
