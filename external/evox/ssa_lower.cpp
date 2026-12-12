#include "ssa_ir.h"
#include "bytecode.h"
#include "compiler.h"
#include <string.h>

namespace {

i32 unionMemberIndex(const UnionResolvedType& un, const ResolvedType* type) {
	for (i32 i = 0; i < un.members.size(); ++i) {
		if (typesEqual(un.members[i], type)) return i;
	}
	return -1;
}

u32 payloadOffset(const ResolvedType* storage, const ResolvedType* requested) {
	if (!storage || !requested) return 0;
	if (storage->kind == ResolvedTypeKind::UNION && requested->kind != ResolvedTypeKind::UNION) return sizeof(i32);
	if (storage->kind == ResolvedTypeKind::NULLABLE && requested->kind != ResolvedTypeKind::NULLABLE) return 1;
	return 0;
}

ex_string_view copyStringViewToArena(ex_arena& arena, ex_string_view src) {
	if (!src.begin || src.length <= 0) return {};
	char* dst = static_cast<char*>(arena.allocate(arena.user_data, (size_t)src.length, 1));
	EX_ASSERT(dst);
	copyMemory(dst, src.begin, (size_t)src.length);
	return {dst, src.length};
}

ex_string_view copyQualifiedTypeNameToArena(ex_arena& arena, ex_string_view unit_path, ex_string_view name) {
	if (!name.begin || name.length <= 0) return {};
	if (!unit_path.begin || unit_path.length <= 0) return copyStringViewToArena(arena, name);
	const size_t total = (size_t)unit_path.length + 1u + (size_t)name.length;
	char* dst = static_cast<char*>(arena.allocate(arena.user_data, total, 1));
	EX_ASSERT(dst);
	copyMemory(dst, unit_path.begin, (size_t)unit_path.length);
	dst[unit_path.length] = '.';
	copyMemory(dst + unit_path.length + 1, name.begin, (size_t)name.length);
	return {dst, (i64)total};
}

ResolvedType* structFieldTypeAt(const StructResolvedType& st, i32 index) {
	if (index >= 0 && index < st.fields.size() && st.fields[index].type) return st.fields[index].type;
	if (st.decl && index >= 0 && index < st.decl->fields.size() && st.decl->fields[index].type_expr) {
		return st.decl->fields[index].type_expr->resolved_type;
	}
	return nullptr;
}

struct SsaTypeInfoBuilder {
	SsaTypeInfoBuilder(ex_host& host, ex_arena& scratch, SsaModule& mod)
		: host(host)
		, scratch(scratch)
		, mod(mod)
		, sources(scratch)
		, types(scratch)
		, fields(scratch)
		, attributes(scratch)
		, member_indices(scratch)
		, enum_values(scratch) {}

	u32 internType(const ResolvedType& type) {
		for (i32 i = 0; i < sources.size(); ++i) {
			if (typesEqual(sources[i], &type)) return (u32)i;
		}
		const u32 first_field = (u32)fields.size();
		const u32 first_attribute = (u32)attributes.size();
		const u32 first_member = (u32)member_indices.size();
		const u32 first_value = (u32)enum_values.size();
		const u32 self = (u32)types.size();
		sources.push(&type);
		ex_type& entry = types.emplace_back();
		entry.bytecode = nullptr;
		entry.kind = toExTypeKind(type.kind);
		entry.byte_size = typeByteSize(type);
		entry.alignment = typeAlignment(type);
		entry.first_field_index = first_field;
		entry.first_attribute_index = first_attribute;
		entry.attribute_count = 0;
		entry.member_count = 0;
		entry.first_member_index = first_member;
		entry.first_value_index = first_value;
		entry.enum_backing_kind = EX_TYPE_INVALID;
		entry.element_type_index = EX_TYPE_INDEX_NONE;
		entry.array_length = EX_TYPE_INDEX_NONE;

		switch (type.kind) {
			case ResolvedTypeKind::STRUCT: {
				const StructResolvedType& st = static_cast<const StructResolvedType&>(type);
				if (st.decl) {
					entry.name = copyQualifiedTypeNameToArena(host.arena, st.decl->cached_owner ? st.decl->cached_owner->path : ex_string_view{}, st.decl->cached_name);
					// Pre-intern all attribute types before recording first_attribute / first_field so
					// recursive internType() calls on struct-typed attributes cannot interleave entries.
					ExpArray<u32> struct_attr_types(scratch);
					if (st.decl->attributes) {
						for (const Attribute& attr : *st.decl->attributes) {
							if (!attr.resolved_type || !attr.comptime_bytes) continue;
							struct_attr_types.push(internType(*attr.resolved_type));
						}
					}
					ExpArray<u32> field_attr_types(scratch);
					for (i32 i = 0; i < st.decl->fields.size(); ++i) {
						ResolvedType* field_type = structFieldTypeAt(st, i);
						if (!field_type || !st.decl->fields[i].attributes) continue;
						for (const Attribute& attr : *st.decl->fields[i].attributes) {
							if (!attr.resolved_type || !attr.comptime_bytes) continue;
							field_attr_types.push(internType(*attr.resolved_type));
						}
					}
					const u32 struct_first_attr = (u32)attributes.size();
					entry.first_attribute_index = struct_first_attr;
					if (st.decl->attributes) {
						i32 ai = 0;
						for (const Attribute& attr : *st.decl->attributes) {
							if (!attr.resolved_type || !attr.comptime_bytes) continue;
							ex_type_attribute_info& info = attributes.emplace_back();
							info.type_index = struct_attr_types[ai++];
							u32 size = typeByteSize(*attr.resolved_type);
							void* value = host.arena.allocate(host.arena.user_data, size, 1);
							copyMemory(value, attr.comptime_bytes, size);
							info.value = value;
						}
						entry.attribute_count = (u32)attributes.size() - struct_first_attr;
					}
					const u32 struct_first_field = (u32)fields.size();
					entry.first_field_index = struct_first_field;
					i32 fai = 0;
					for (i32 i = 0; i < st.decl->fields.size(); ++i) {
						ResolvedType* field_type = structFieldTypeAt(st, i);
						if (!field_type) continue;
						u32 field_index = (u32)fields.size();
						ex_type_field_info& field = fields.emplace_back();
						field.name = copyStringViewToArena(host.arena, st.decl->fields[i].name.value);
						field.type_index = EX_TYPE_INDEX_NONE;
						field.offset = structFieldOffset(st, i);
						field.first_attribute_index = (u32)attributes.size();
						field.attribute_count = 0;
						if (st.decl->fields[i].attributes) {
							for (const Attribute& attr : *st.decl->fields[i].attributes) {
								if (!attr.resolved_type || !attr.comptime_bytes) continue;
								ex_type_attribute_info& info = attributes.emplace_back();
								info.type_index = field_attr_types[fai++];
								u32 size = typeByteSize(*attr.resolved_type);
								void* value = host.arena.allocate(host.arena.user_data, size, 1);
								copyMemory(value, attr.comptime_bytes, size);
								info.value = value;
							}
							fields[field_index].attribute_count = (u32)attributes.size() - fields[field_index].first_attribute_index;
						}
					}
					entry.field_count = (u32)fields.size() - struct_first_field;
					i32 dst = (i32)struct_first_field;
					for (i32 i = 0; i < st.decl->fields.size(); ++i) {
						ResolvedType* field_type = structFieldTypeAt(st, i);
						if (!field_type) continue;
						fields[dst].type_index = internType(*field_type);
						++dst;
					}
				}
				break;
			}
			case ResolvedTypeKind::UNION: {
				const UnionResolvedType& un = static_cast<const UnionResolvedType&>(type);
				for (i32 i = 0; i < un.members.size(); ++i) member_indices.push(EX_TYPE_INDEX_NONE);
				entry.member_count = (u32)member_indices.size() - first_member;
				for (i32 i = 0; i < un.members.size(); ++i) {
					member_indices[(i32)first_member + i] = internType(*un.members[i]);
				}
				break;
			}
			case ResolvedTypeKind::ENUM: {
				const EnumResolvedType& en = static_cast<const EnumResolvedType&>(type);
				entry.enum_backing_kind = en.backing_type ? toExTypeKind(en.backing_type->kind) : EX_TYPE_I32;
				if (en.decl) {
					entry.name = copyQualifiedTypeNameToArena(host.arena, en.decl->cached_owner ? en.decl->cached_owner->path : ex_string_view{}, en.decl->cached_name);
					for (i32 i = 0; i < en.decl->members.size(); ++i) {
						ex_type_enum_value_info& value = enum_values.emplace_back();
						value.name = copyStringViewToArena(host.arena, en.decl->members[i].name.value);
						value.value_bits = enumMemberValue(en, i);
					}
					entry.value_count = (u32)enum_values.size() - first_value;
				}
				break;
			}
			case ResolvedTypeKind::ARRAY: {
				const ArrayResolvedType& arr = static_cast<const ArrayResolvedType&>(type);
				entry.element_type_index = internType(*arr.element_type);
				entry.array_length = (arr.size >= 0 && arr.size < (i64)EX_TYPE_INDEX_NONE) ? (u32)arr.size : 0u;
				break;
			}
			case ResolvedTypeKind::SLICE: {
				const SliceResolvedType& slice = static_cast<const SliceResolvedType&>(type);
				entry.element_type_index = internType(*slice.element_type);
				entry.is_const = slice.is_const;
				break;
			}
			case ResolvedTypeKind::NULLABLE: {
				const NullableResolvedType& nullable = static_cast<const NullableResolvedType&>(type);
				entry.element_type_index = internType(*nullable.inner);
				break;
			}
			case ResolvedTypeKind::POINTER: {
				const PointerResolvedType& pointer = static_cast<const PointerResolvedType&>(type);
				entry.element_type_index = internType(*pointer.inner);
				entry.is_const = pointer.is_const;
				break;
			}
			default: break;
		}
		return self;
	}

	void commit() {
		for (i32 i = 0; i < types.size(); ++i) mod.type_info.push(types[i]);
		for (i32 i = 0; i < attributes.size(); ++i) mod.type_attributes.push(attributes[i]);
		for (i32 i = 0; i < fields.size(); ++i) mod.type_fields.push(fields[i]);
		for (i32 i = 0; i < member_indices.size(); ++i) mod.type_member_indices.push(member_indices[i]);
		for (i32 i = 0; i < enum_values.size(); ++i) mod.type_enum_values.push(enum_values[i]);
	}

	ex_host& host;
	ex_arena& scratch;
	SsaModule& mod;
	ExpArray<const ResolvedType*> sources;
	ExpArray<ex_type> types;
	ExpArray<ex_type_field_info> fields;
	ExpArray<ex_type_attribute_info> attributes;
	ExpArray<u32> member_indices;
	ExpArray<ex_type_enum_value_info> enum_values;
};

struct SsaLowerer {
	ex_host& host;
	ex_arena& scratch;
	SsaModule& mod;
	SsaTypeInfoBuilder& type_info;
	SsaFunction* fn = nullptr;
	SsaBlockId cur_block = SSA_INVALID_BLOCK;
	SsaSourceLoc cur_loc = SSA_INVALID_LOC;
	ResolvedType* cur_return_ast_type = nullptr;
	bool block_terminated = false;

	struct LocalVar {
		ex_string_view name;
		SsaVal alloca_val;
		ResolvedType* ast_type;
		SsaTypeId ssa_type;
		bool is_ref = false;
	};
	ExpArray<LocalVar> locals;
	ExpArray<Statement*> defers;

	// Region nesting stack so BREAK/CONTINUE compute exact structured depth.
	struct RegionEntry {
		SsaOp kind; // LOOP or BLOCK
		ex_string_view label;
		u32 defer_watermark;
		// For `for` loops: optional increment/writeback emitted before CONTINUE!
		// Using a nested BLOCK inside LOOP for the loop body makes CONTINUE just `BREAK(0)` out of body BLOCK,
		// so the increment runs once in one place!
		bool is_loop_body_block = false;
		bool is_expanded_for = false;
		bool is_synthetic_block = false;
	};
	ExpArray<RegionEntry> regions;
	ex_string_view pending_label = {};

	struct {
		Expression* base = nullptr;
		SsaVal tuple_alloca = SSA_INVALID_VAL;
	} unpack_temp;

	struct SourceScope {
		SsaLowerer& l;
		SsaSourceLoc prev;
		SourceScope(SsaLowerer& l, const Token& tok)
			: l(l), prev(l.cur_loc) {
			if (tok.src_loc != SSA_INVALID_LOC) l.cur_loc = tok.src_loc;
		}
		~SourceScope() { l.cur_loc = prev; }
	};

	struct TypeCacheEntry {
		const ResolvedType* ast_type;
		SsaTypeId ssa_type;
	};
	ExpArray<TypeCacheEntry> type_cache;

	SsaLowerer(ex_host& host, ex_arena& scratch, SsaModule& mod, SsaTypeInfoBuilder& type_info)
		: host(host)
		, scratch(scratch)
		, mod(mod)
		, type_info(type_info)
		, locals(scratch)
		, defers(scratch)
		, regions(scratch)
		, type_cache(scratch) {}

	SsaTypeId findCachedType(const ResolvedType* rt) const {
		for (i32 i = 0; i < type_cache.size(); ++i) {
			if (type_cache[i].ast_type == rt) return type_cache[i].ssa_type;
		}
		return SSA_INVALID_TYPE;
	}

	SsaTypeId lowerType(const ResolvedType* rt) {
		if (!rt) return SSA_TYPE_VOID;
		switch (rt->kind) {
			case ResolvedTypeKind::VOID: return SSA_TYPE_VOID;
			case ResolvedTypeKind::BOOL: return SSA_TYPE_BOOL;
			case ResolvedTypeKind::I8: return SSA_TYPE_I8;
			case ResolvedTypeKind::I16: return SSA_TYPE_I16;
			case ResolvedTypeKind::I32: return SSA_TYPE_I32;
			case ResolvedTypeKind::I64:
			case ResolvedTypeKind::ISIZE:
			case ResolvedTypeKind::UNTYPED_INT: return SSA_TYPE_I64;
			case ResolvedTypeKind::U8:
			case ResolvedTypeKind::BYTE: return SSA_TYPE_U8;
			case ResolvedTypeKind::U16: return SSA_TYPE_U16;
			case ResolvedTypeKind::U32: return SSA_TYPE_U32;
			case ResolvedTypeKind::U64: return SSA_TYPE_U64;
			case ResolvedTypeKind::F32: return SSA_TYPE_F32;
			case ResolvedTypeKind::F64:
			case ResolvedTypeKind::UNTYPED_FLOAT: return SSA_TYPE_F64;
			case ResolvedTypeKind::POINTER:
			case ResolvedTypeKind::CPTR:
			case ResolvedTypeKind::CSTR: return SSA_TYPE_PTR;
			case ResolvedTypeKind::FUNCTION: return SSA_TYPE_U32;
			case ResolvedTypeKind::META: return SSA_TYPE_U32; // runtime type id
			case ResolvedTypeKind::ENUM: {
				const auto& en = static_cast<const EnumResolvedType&>(*rt);
				return en.backing_type ? lowerType(en.backing_type) : SSA_TYPE_I32;
			}
			case ResolvedTypeKind::SLICE: {
				const auto& sl = static_cast<const SliceResolvedType&>(*rt);
				SsaTypeId elem = lowerType(sl.element_type);
				return mod.addSliceType(elem);
			}
			case ResolvedTypeKind::STRUCT: {
				SsaTypeId cached = findCachedType(rt);
				if (cached != SSA_INVALID_TYPE) return cached;
				const auto& st = static_cast<const StructResolvedType&>(*rt);
				SsaTypeId id = mod.addAggregateType(typeByteSize(*rt), typeAlignment(*rt));
				type_cache.push({rt, id});
				u32 field_start = (u32)mod.fields.size();
				for (i32 i = 0; i < st.fields.size(); ++i) {
					mod.fields.push({0, SSA_INVALID_TYPE});
				}
				mod.types[(i32)id].field_start = field_start;
				mod.types[(i32)id].field_count = (u32)st.fields.size();
				for (i32 i = 0; i < st.fields.size(); ++i) {
					ResolvedType* ft = structFieldTypeAt(st, i);
					mod.fields[(i32)(field_start + i)] = {structFieldOffset(st, i), lowerType(ft)};
				}
				return id;
			}
			case ResolvedTypeKind::TUPLE: {
				SsaTypeId cached = findCachedType(rt);
				if (cached != SSA_INVALID_TYPE) return cached;
				const auto& tup = static_cast<const TupleResolvedType&>(*rt);
				SsaTypeId id = mod.addAggregateType(typeByteSize(*rt), typeAlignment(*rt));
				type_cache.push({rt, id});
				u32 field_start = (u32)mod.fields.size();
				for (i32 i = 0; i < tup.elements.size(); ++i) {
					mod.fields.push({0, SSA_INVALID_TYPE});
				}
				mod.types[(i32)id].field_start = field_start;
				mod.types[(i32)id].field_count = (u32)tup.elements.size();
				for (i32 i = 0; i < tup.elements.size(); ++i) {
					mod.fields[(i32)(field_start + i)] = {tup.offsets[i], lowerType(tup.elements[i])};
				}
				return id;
			}
			case ResolvedTypeKind::ARRAY: {
				SsaTypeId cached = findCachedType(rt);
				if (cached != SSA_INVALID_TYPE) return cached;
				const auto& arr = static_cast<const ArrayResolvedType&>(*rt);
				SsaTypeId id = mod.addAggregateType(typeByteSize(*rt), typeAlignment(*rt));
				type_cache.push({rt, id});
				SsaTypeId elem = lowerType(arr.element_type);
				mod.types[(i32)id].element_type = elem;
				mod.types[(i32)id].element_count = (u32)arr.size;
				return id;
			}
			case ResolvedTypeKind::NULLABLE:
			case ResolvedTypeKind::UNION:
			case ResolvedTypeKind::ANY: {
				SsaTypeId cached = findCachedType(rt);
				if (cached != SSA_INVALID_TYPE) return cached;
				SsaTypeId id = mod.addAggregateType(typeByteSize(*rt), typeAlignment(*rt));
				type_cache.push({rt, id});
				return id;
			}
			default:
				EX_ASSERT(false);
				return SSA_TYPE_VOID;
		}
	}

	SsaVal emit(const SsaInst& inst) {
		if (block_terminated) return SSA_INVALID_VAL;
		SsaVal v = fn->addInst(cur_block, inst, cur_loc);
		if (ssaOpIsTerminator(inst.op)) block_terminated = true;
		return v;
	}

	SsaVal emitConstInt(SsaTypeId tid, u64 val) {
		SsaInst inst = {};
		inst.op = SsaOp::CONST_INT;
		inst.type = tid;
		inst.imm_u64 = val;
		return emit(inst);
	}

	SsaVal emitConstBool(bool val) {
		SsaInst inst = {};
		inst.op = SsaOp::CONST_BOOL;
		inst.type = SSA_TYPE_BOOL;
		inst.imm_u64 = val ? 1u : 0u;
		return emit(inst);
	}

	SsaVal emitConstFloat(SsaTypeId tid, u64 bits) {
		SsaInst inst = {};
		inst.op = SsaOp::CONST_FLOAT;
		inst.type = tid;
		inst.imm_u64 = bits;
		return emit(inst);
	}

	SsaVal emitConstZero(SsaTypeId tid) {
		SsaInst inst = {};
		inst.op = SsaOp::CONST_ZERO;
		inst.type = tid;
		return emit(inst);
	}

	SsaVal emitAlloca(SsaTypeId tid, ex_string_view name, const ResolvedType* ast_type, bool is_param = false) {
		SsaInst inst = {};
		inst.op = SsaOp::ALLOCA;
		inst.type = SSA_TYPE_PTR;
		inst.aux_u32 = tid;
		if (is_param) inst.flags |= SSA_ALLOCA_IS_PARAM;
		// Place all allocas in the entry block (or current block? Entry block guarantees dominance across regions,
		// while recording debug scope at current block!). Wait: placing ALLOCA in entry block is standard LLVM
		// and ensures `mem2reg` and `var x = ... else ...` always dominate subsequent uses!
		SsaVal v = fn->addInst(fn->entry_block, inst, cur_loc);
		// Move the new alloca before any non-alloca in entry_block so entry_block stays valid even if already has a terminator?
		// Actually, while lowering entry_block, entry_block isn't terminated yet. If we are inside a nested block,
		// entry_block's last inst is the enclosing region (not terminated yet either!).
		// To keep entry_block order clean, insert right after the last ALLOCA in entry_block:
		SsaBlock& entry = fn->blocks[(i32)fn->entry_block];
		i32 pos = entry.insts.size() - 1;
		while (pos > 0 && fn->insts[(i32)entry.insts[pos - 1]].op != SsaOp::ALLOCA) {
			entry.insts[pos] = entry.insts[pos - 1];
			--pos;
		}
		entry.insts[pos] = v;

		SsaAllocaMeta meta = {};
		meta.alloca_inst = v;
		meta.name = name.length > 0 ? copyStringViewToArena(host.arena, name) : ex_string_view{};
		meta.ex_type_index = ast_type ? type_info.internType(*ast_type) : EX_TYPE_INDEX_NONE;
		fn->allocas.push(meta);
		return v;
	}

	SsaVal emitLoad(SsaVal ptr, SsaTypeId tid, u32 offset = 0) {
		SsaInst inst = {};
		inst.op = SsaOp::LOAD;
		inst.type = tid;
		inst.op0 = ptr;
		inst.aux_u32 = offset;
		return emit(inst);
	}

	void emitStore(SsaVal ptr, SsaVal val, u32 offset = 0) {
		SsaInst inst = {};
		inst.op = SsaOp::STORE;
		inst.type = SSA_TYPE_VOID;
		inst.op0 = ptr;
		inst.op1 = val;
		inst.aux_u32 = offset;
		emit(inst);
	}

	SsaVal emitPtrOffset(SsaVal ptr, u32 offset) {
		if (offset == 0) return ptr;
		SsaInst inst = {};
		inst.op = SsaOp::PTR_OFFSET;
		inst.type = SSA_TYPE_PTR;
		inst.op0 = ptr;
		inst.aux_u32 = offset;
		return emit(inst);
	}

	SsaVal emitCast(SsaVal val, SsaTypeId dst_type) {
		if (val == SSA_INVALID_VAL) return val;
		if (fn->insts[(i32)val].type == dst_type) return val;
		SsaInst inst = {};
		inst.op = SsaOp::CAST;
		inst.type = dst_type;
		inst.op0 = val;
		return emit(inst);
	}

	SsaVal emitExtract(SsaVal agg, SsaTypeId field_type, u32 offset) {
		SsaInst inst = {};
		inst.op = SsaOp::EXTRACT;
		inst.type = field_type;
		inst.op0 = agg;
		inst.aux_u32 = offset;
		return emit(inst);
	}

	SsaVal emitBinary(SsaOp op, SsaTypeId res_type, SsaVal lhs, SsaVal rhs) {
		SsaInst inst = {};
		inst.op = op;
		inst.type = res_type;
		inst.op0 = lhs;
		inst.op1 = rhs;
		return emit(inst);
	}

	SsaVal emitUnary(SsaOp op, SsaTypeId res_type, SsaVal operand) {
		SsaInst inst = {};
		inst.op = op;
		inst.type = res_type;
		inst.op0 = operand;
		return emit(inst);
	}

	SsaVal materializeToPtr(SsaVal val, SsaTypeId tid) {
		SsaVal slot = emitAlloca(tid, {}, nullptr);
		emitStore(slot, val);
		return slot;
	}

	u32 internString(ex_string_view str) {
		for (i32 i = 0; i < mod.strings.size(); ++i) {
			if (equalStrings(mod.strings[i], str)) return (u32)i;
		}
		u32 idx = (u32)mod.strings.size();
		mod.strings.push(copyStringViewToArena(host.arena, str));
		return idx;
	}

	void relocateConstSlices(ResolvedType& type, u32 offset) {
		switch (type.kind) {
			case ResolvedTypeKind::SLICE: {
				ResolvedType& elem = *static_cast<SliceResolvedType&>(type).element_type;
				const u8* data = nullptr;
				i64 length = 0;
				u8 tmp_ptr[8], tmp_len[8];
				for (u32 i = 0; i < 8; ++i) tmp_ptr[i] = mod.const_data[(i32)(offset + i)];
				for (u32 i = 0; i < 8; ++i) tmp_len[i] = mod.const_data[(i32)(offset + 8 + i)];
				memcpy(&data, tmp_ptr, sizeof(data));
				memcpy(&length, tmp_len, sizeof(length));
				if (!data) return;
				u32 elem_size = typeByteSize(elem);
				u32 backing = mod.appendConstData(data, (u32)length * elem_size, 16);
				for (i64 i = 0; i < length; ++i) relocateConstSlices(elem, backing + (u32)i * elem_size);
				u64 rel = backing;
				u8 rel_bytes[8];
				memcpy(rel_bytes, &rel, 8);
				for (u32 i = 0; i < 8; ++i) mod.const_data[(i32)(offset + i)] = rel_bytes[i];
				mod.const_relocs.push(offset);
				return;
			}
			case ResolvedTypeKind::ARRAY: {
				auto& arr = static_cast<ArrayResolvedType&>(type);
				u32 elem_size = typeByteSize(*arr.element_type);
				for (i64 i = 0; i < arr.size; ++i) relocateConstSlices(*arr.element_type, offset + (u32)i * elem_size);
				return;
			}
			case ResolvedTypeKind::STRUCT: {
				auto& st = static_cast<StructResolvedType&>(type);
				for (i32 i = 0; i < st.fields.size(); ++i) relocateConstSlices(*st.fields[i].type, offset + structFieldOffset(st, i));
				return;
			}
			case ResolvedTypeKind::TUPLE: {
				auto& tup = static_cast<TupleResolvedType&>(type);
				for (i32 i = 0; i < tup.elements.size(); ++i) relocateConstSlices(*tup.elements[i], offset + tup.offsets[i]);
				return;
			}
			case ResolvedTypeKind::NULLABLE: {
				if (mod.const_data[(i32)offset] != 0) {
					relocateConstSlices(*static_cast<NullableResolvedType&>(type).inner, offset + 1);
				}
				return;
			}
			case ResolvedTypeKind::UNION: {
				auto& un = static_cast<UnionResolvedType&>(type);
				u8 tmp_tag[4];
				for (u32 i = 0; i < 4; ++i) tmp_tag[i] = mod.const_data[(i32)(offset + i)];
				i32 tag = 0;
				memcpy(&tag, tmp_tag, sizeof(tag));
				if (tag >= 0 && tag < un.members.size()) {
					relocateConstSlices(*un.members[tag], offset + 4);
				}
				return;
			}
			default: return;
		}
	}

	SsaVal emitComptimeBytes(const u8* bytes, u32 size, ResolvedType& rt, bool as_rvalue) {
		SsaTypeId tid = lowerType(&rt);
		const SsaType& st = mod.getType(tid);
		// Check if scalar primitive (no slices inside)
		if (as_rvalue && ssaTypeIsScalar(st.kind)) {
			u64 bits = 0;
			memcpy(&bits, bytes, size < 8 ? size : 8);
			if (st.kind == SsaTypeKind::BOOL) return emitConstBool(bits != 0);
			if (ssaTypeIsFloat(st.kind)) return emitConstFloat(tid, bits);
			return emitConstInt(tid, bits);
		}
		// Place in const_data and relocate any embedded slices
		u32 offset = mod.appendConstData(bytes, size, 16);
		relocateConstSlices(rt, offset);
		SsaInst ptr_inst = {};
		ptr_inst.op = SsaOp::CONST_PTR;
		ptr_inst.type = SSA_TYPE_PTR;
		ptr_inst.aux_u32 = offset;
		SsaVal ptr = emit(ptr_inst);
		if (!as_rvalue) return ptr;
		return emitLoad(ptr, tid, 0);
	}

	void emitYieldBlock(const SsaVal* vals, u32 count) {
		if (block_terminated) return;
		SsaInst inst = {};
		inst.op = SsaOp::YIELD_BLOCK;
		inst.type = SSA_TYPE_VOID;
		inst.extra_count = (u16)count;
		if (count > 0) inst.extra_start = fn->addExtraVals(vals, count);
		emit(inst);
	}

	void emitBreak(u32 depth, const SsaVal* vals = nullptr, u32 count = 0) {
		if (block_terminated) return;
		SsaInst inst = {};
		inst.op = SsaOp::BREAK;
		inst.type = SSA_TYPE_VOID;
		inst.aux_u32 = depth;
		inst.extra_count = (u16)count;
		if (count > 0) inst.extra_start = fn->addExtraVals(vals, count);
		emit(inst);
	}

	void emitContinue(u32 depth, const SsaVal* vals = nullptr, u32 count = 0) {
		if (block_terminated) return;
		SsaInst inst = {};
		inst.op = SsaOp::CONTINUE;
		inst.type = SSA_TYPE_VOID;
		inst.aux_u32 = depth;
		inst.extra_count = (u16)count;
		if (count > 0) inst.extra_start = fn->addExtraVals(vals, count);
		emit(inst);
	}

	void emitReturn(SsaVal val) {
		if (block_terminated) return;
		SsaInst inst = {};
		inst.op = SsaOp::RETURN;
		inst.type = SSA_TYPE_VOID;
		inst.op0 = val;
		emit(inst);
	}

	void emitDefers(u32 mark) {
		for (i32 i = defers.size() - 1; i >= (i32)mark; --i) {
			if (block_terminated) break;
			lowerStatement(*defers[i]);
		}
	}

	// Implicit conversion lowering
	SsaVal lowerImplicitConversion(Expression& expr, ResolvedType& target_type) {
		if (expr.kind == Expression::ZERO) return emitConstZero(lowerType(&target_type));
		if (expr.kind == Expression::UNDEFINED) return emitConstZero(lowerType(&target_type));

		if (target_type.kind == ResolvedTypeKind::ANY && expr.resolved_type) {
			if (expr.resolved_type->kind == ResolvedTypeKind::ANY) return lowerExpr(expr, true);
			SsaVal ptr = lowerExpr(expr, false);
			SsaTypeId any_tid = lowerType(&target_type);
			SsaVal slot = emitAlloca(any_tid, {}, &target_type);
			emitStore(slot, ptr, 0);
			u32 tid = type_info.internType(*expr.resolved_type);
			emitStore(slot, emitConstInt(SSA_TYPE_I32, tid), 8);
			return emitLoad(slot, any_tid, 0);
		}
		if (target_type.kind == ResolvedTypeKind::UNION && expr.resolved_type) {
			SsaVal v = lowerExpr(expr, true);
			return convertValue(v, *expr.resolved_type, target_type);
		}
		if (target_type.kind == ResolvedTypeKind::NULLABLE) {
			ResolvedType* inner = static_cast<NullableResolvedType&>(target_type).inner;
			if (expr.resolved_type->kind == ResolvedTypeKind::NULLABLE || expr.kind == Expression::NULL_LITERAL) {
				SsaVal v = lowerExpr(expr, true);
		SsaTypeId target_tid = lowerType(&target_type);
		if (v != SSA_INVALID_VAL && fn->insts[(i32)v].type != target_tid) {
			const SsaType& vt = mod.getType(fn->insts[(i32)v].type);
			const SsaType& tt = mod.getType(target_tid);
			if (ssaTypeIsScalar(vt.kind) && ssaTypeIsScalar(tt.kind)) {
				return emitCast(v, target_tid);
			}
		}
		return v;
			}
			SsaTypeId null_tid = lowerType(&target_type);
			SsaVal slot = emitAlloca(null_tid, {}, &target_type);
			emitStore(slot, emitConstInt(SSA_TYPE_U8, 1), 0);
			SsaVal inner_val = lowerImplicitConversion(expr, *inner);
			emitStore(slot, inner_val, 1);
			return emitLoad(slot, null_tid, 0);
		}
		if (target_type.kind == ResolvedTypeKind::SLICE && expr.resolved_type && expr.resolved_type->kind == ResolvedTypeKind::ARRAY) {
			auto& arr = static_cast<ArrayResolvedType&>(*expr.resolved_type);
			SsaVal arr_ptr = lowerExpr(expr, false);
			SsaInst inst = {};
			inst.op = SsaOp::SLICE_MAKE;
			inst.type = lowerType(&target_type);
			inst.op0 = arr_ptr;
			inst.op1 = emitConstInt(SSA_TYPE_I64, (u64)arr.size);
			return emit(inst);
		}
		SsaVal v = lowerExpr(expr, true);
		SsaTypeId target_tid = lowerType(&target_type);
		if (v != SSA_INVALID_VAL && fn->insts[(i32)v].type != target_tid) {
			const SsaType& vt = mod.getType(fn->insts[(i32)v].type);
			const SsaType& tt = mod.getType(target_tid);
			if (ssaTypeIsScalar(vt.kind) && ssaTypeIsScalar(tt.kind)) {
				return emitCast(v, target_tid);
			}
		}
		return v;
	}

	SsaVal convertValue(SsaVal val, ResolvedType& source, ResolvedType& dest) {
		if (typesEqual(&source, &dest)) return val;
		SsaTypeId dest_tid = lowerType(&dest);
		if (dest.kind == ResolvedTypeKind::UNION) {
			auto& dest_union = static_cast<UnionResolvedType&>(dest);
			if (source.kind == ResolvedTypeKind::UNION) {
				auto& src_union = static_cast<UnionResolvedType&>(source);
				SsaTypeId src_tid = lowerType(&source);
				SsaVal src_slot = materializeToPtr(val, src_tid);
				SsaVal dst_slot = emitAlloca(dest_tid, {}, &dest);
				u32 src_size = typeByteSize(source);
				u32 dst_size = typeByteSize(dest);
				u32 src_payload = src_size > 4 ? src_size - 4 : 0;
				u32 dst_payload = dst_size > 4 ? dst_size - 4 : 0;
				u32 copy_size = src_payload < dst_payload ? src_payload : dst_payload;
				if (copy_size > 0) {
					SsaInst mc = {};
					mc.op = SsaOp::MEMCPY;
					mc.type = SSA_TYPE_VOID;
					mc.op0 = emitPtrOffset(dst_slot, 4);
					mc.op1 = emitPtrOffset(src_slot, 4);
					mc.aux_u32 = copy_size;
					emit(mc);
				}
				SsaVal src_tag = emitLoad(src_slot, SSA_TYPE_I32, 0);
				SsaVal dst_tag = src_tag;
				for (i32 i = 0; i < src_union.members.size(); ++i) {
					i32 mapped = unionMemberIndex(dest_union, src_union.members[i]);
					if (mapped >= 0 && mapped != i) {
						SsaVal is_i = emitBinary(SsaOp::EQ, SSA_TYPE_BOOL, src_tag, emitConstInt(SSA_TYPE_I32, (u64)(u32)i));
						SsaInst sel = {};
						sel.op = SsaOp::SELECT;
						sel.type = SSA_TYPE_I32;
						sel.op0 = is_i;
						sel.op1 = emitConstInt(SSA_TYPE_I32, (u64)(u32)mapped);
						sel.op2 = dst_tag;
						dst_tag = emit(sel);
					}
				}
				emitStore(dst_slot, dst_tag, 0);
				return emitLoad(dst_slot, dest_tid, 0);
			}
			i32 idx = unionMemberIndex(dest_union, &source);
			if (idx < 0) return val;
			SsaVal slot = emitAlloca(dest_tid, {}, &dest);
			emitStore(slot, emitConstInt(SSA_TYPE_I32, (u64)(u32)idx), 0);
			emitStore(slot, val, 4);
			return emitLoad(slot, dest_tid, 0);
		}
		if (source.kind == ResolvedTypeKind::UNION) {
			return emitExtract(val, dest_tid, 4);
		}
		return val;
	}

	ResolvedType* identifierStorageType(const IdentifierExpression& ie) {
		for (i32 i = locals.size() - 1; i >= 0; --i) {
			if (equalStrings(locals[i].name, ie.name)) return locals[i].ast_type;
		}
		if (ie.symbol && ie.symbol->slot.storage == StorageSlot::GLOBAL) return ie.symbol->slot.type;
		if (ie.slot && ie.slot->storage == StorageSlot::GLOBAL) return ie.slot->type;
		return ie.resolved_type;
	}

	// Lower an expression; if as_rvalue == false, returns a PTR to its storage.
	SsaVal lowerExpr(Expression& expr, bool as_rvalue) {
		SourceScope scope(*this, expr.token);
		if (block_terminated) return SSA_INVALID_VAL;

		if (expr.comptime_value.kind == ComptimeValue::VALUE && expr.resolved_type) {
			return emitComptimeBytes(expr.comptime_value.value, typeByteSize(*expr.resolved_type), *expr.resolved_type, as_rvalue);
		}

		if (as_rvalue && expr.resolved_type && expr.resolved_type->kind == ResolvedTypeKind::META
			&& static_cast<MetaType*>(expr.resolved_type)->runtime) {
			ResolvedType* represented = static_cast<MetaType*>(expr.resolved_type)->inner;
			if (!represented && expr.comptime_value.kind == ComptimeValue::TYPE) represented = expr.comptime_value.type;
			if (!represented && expr.kind == Expression::IDENTIFIER) {
				auto& id = static_cast<IdentifierExpression&>(expr);
				if (id.symbol && id.symbol->comptime_value.kind == ComptimeValue::TYPE) represented = id.symbol->comptime_value.type;
			}
			if (represented) {
				u32 type_id = type_info.internType(*represented);
				return emitConstInt(SSA_TYPE_U32, type_id);
			}
		}

		switch (expr.kind) {
			case Expression::YIELD: {
				SsaInst inst = {};
				inst.op = SsaOp::YIELD;
				inst.type = lowerType(expr.resolved_type);
				inst.aux_u32 = expr.resolved_type ? type_info.internType(*expr.resolved_type) : EX_TYPE_INDEX_NONE;
				SsaVal v = emit(inst);
				return as_rvalue ? v : materializeToPtr(v, inst.type);
			}
			case Expression::UNDEFINED:
			case Expression::ZERO:
			case Expression::NULL_LITERAL: {
				SsaTypeId tid = lowerType(expr.resolved_type);
				SsaVal v = emitConstZero(tid);
				return as_rvalue ? v : materializeToPtr(v, tid);
			}
			case Expression::ADDRESSOF: {
				auto& addr = static_cast<AddressOfExpression&>(expr);
				SsaVal ptr = lowerExpr(*addr.subject, false);
				return as_rvalue ? ptr : materializeToPtr(ptr, SSA_TYPE_PTR);
			}
			case Expression::DEREFERENCE: {
				auto& deref = static_cast<DereferenceExpression&>(expr);
				SsaVal ptr = lowerExpr(*deref.subject, true);
				ResolvedType* storage = deref.subject->kind == Expression::IDENTIFIER
					? identifierStorageType(static_cast<IdentifierExpression&>(*deref.subject))
					: deref.subject->resolved_type;
				ResolvedType* pointee = storage && storage->kind == ResolvedTypeKind::POINTER
					? static_cast<PointerResolvedType*>(storage)->inner : nullptr;
				u32 off = payloadOffset(pointee, expr.resolved_type);
				SsaVal addr = emitPtrOffset(ptr, off);
				if (!as_rvalue) return addr;
				return emitLoad(addr, lowerType(expr.resolved_type), 0);
			}
			case Expression::SLICE: {
				auto& sl = static_cast<SliceExpression&>(expr);
				bool is_array = sl.base->resolved_type->kind == ResolvedTypeKind::ARRAY;
				bool is_scalar = sl.base->resolved_type->kind != ResolvedTypeKind::SLICE && !is_array;
				SsaVal src = lowerExpr(*sl.base, !is_array && !is_scalar);
				ResolvedType* elem_type = nullptr;
				u64 src_len = 0;
				if (is_array) {
					auto& arr = static_cast<ArrayResolvedType&>(*sl.base->resolved_type);
					elem_type = arr.element_type;
					src_len = (u64)arr.size;
				} else if (is_scalar) {
					elem_type = sl.base->resolved_type;
					src_len = 1;
				} else {
					elem_type = static_cast<SliceResolvedType*>(sl.base->resolved_type)->element_type;
				}
				SsaVal begin_v = sl.begin ? emitCast(lowerExpr(*sl.begin, true), SSA_TYPE_I64) : SSA_INVALID_VAL;
				SsaVal end_v = sl.end ? emitCast(lowerExpr(*sl.end, true), SSA_TYPE_I64) : SSA_INVALID_VAL;
				SsaInst inst = {};
				inst.op = SsaOp::SLICE_SUB;
				inst.type = lowerType(expr.resolved_type);
				inst.op0 = src;
				inst.op1 = begin_v;
				inst.op2 = end_v;
				inst.aux_u32 = typeByteSize(*elem_type);
				inst.imm_u64 = src_len;
				if (is_array) inst.flags |= SSA_SLICE_SOURCE_IS_ARRAY;
				if (is_scalar) inst.flags |= SSA_SLICE_SOURCE_IS_SCALAR;
				SsaVal res = emit(inst);
				return as_rvalue ? res : materializeToPtr(res, inst.type);
			}
			case Expression::BRACKET: {
				auto& be = static_cast<BracketExpression&>(expr);
				if (be.is_unpack_element) {
					if (be.tuple_index == 0 || unpack_temp.base != be.base) {
						SsaVal tup_val = lowerExpr(*be.base, true);
						SsaTypeId tup_tid = lowerType(be.base->resolved_type);
						SsaVal slot = materializeToPtr(tup_val, tup_tid);
						unpack_temp = {be.base, slot};
					}
					auto* tuple = static_cast<TupleResolvedType*>(be.base->resolved_type);
					SsaVal elem_ptr = emitPtrOffset(unpack_temp.tuple_alloca, tuple->offsets[(i32)be.tuple_index]);
					return as_rvalue ? emitLoad(elem_ptr, lowerType(be.resolved_type), 0) : elem_ptr;
				}
				if (be.struct_field_name.begin) {
					auto& st = static_cast<StructResolvedType&>(*be.base->resolved_type);
					for (i32 i = 0; i < st.decl->fields.size(); ++i) {
						if (!equalStrings(st.decl->fields[i].name.value, be.struct_field_name)) continue;
						u32 off = structFieldOffset(st, i);
						SsaVal base_ptr = lowerExpr(*be.base, false);
						SsaVal addr = emitPtrOffset(base_ptr, off);
						return as_rvalue ? emitLoad(addr, lowerType(be.resolved_type), 0) : addr;
					}
					EX_ASSERT(false);
					return SSA_INVALID_VAL;
				}
				if (be.base->resolved_type->kind == ResolvedTypeKind::TUPLE) {
					auto* tup = static_cast<TupleResolvedType*>(be.base->resolved_type);
					u32 off = tup->offsets[(i32)be.tuple_index];
					SsaVal base_ptr = lowerExpr(*be.base, false);
					SsaVal addr = emitPtrOffset(base_ptr, off);
					return as_rvalue ? emitLoad(addr, lowerType(be.resolved_type), 0) : addr;
				}
				if (be.base->resolved_type->kind == ResolvedTypeKind::SLICE) {
					SsaVal sl = lowerExpr(*be.base, true);
					SsaVal idx = lowerExpr(*be.args[0], true);
					SsaInst sp = {};
					sp.op = SsaOp::SLICE_PTR;
					sp.type = SSA_TYPE_PTR;
					sp.op0 = sl;
					sp.op1 = idx;
					sp.aux_u32 = typeByteSize(*be.resolved_type);
					SsaVal elem_ptr = emit(sp);
					return as_rvalue ? emitLoad(elem_ptr, lowerType(be.resolved_type), 0) : elem_ptr;
				}
				// Fixed array[index]
				EX_ASSERT(be.base->resolved_type->kind == ResolvedTypeKind::ARRAY);
				SsaVal base_ptr = lowerExpr(*be.base, false);
				SsaVal idx = lowerExpr(*be.args[0], true);
				auto& arr = static_cast<ArrayResolvedType&>(*be.base->resolved_type);
				SsaInst bc = {};
				bc.op = SsaOp::BOUNDS_CHECK;
				bc.type = SSA_TYPE_VOID;
				bc.op0 = idx;
				bc.imm_u64 = (u64)arr.size;
				emit(bc);
				SsaInst ip = {};
				ip.op = SsaOp::INDEX_PTR;
				ip.type = SSA_TYPE_PTR;
				ip.op0 = base_ptr;
				ip.op1 = emitCast(idx, SSA_TYPE_U64);
				ip.aux_u32 = typeByteSize(*be.resolved_type);
				SsaVal elem_ptr = emit(ip);
				return as_rvalue ? emitLoad(elem_ptr, lowerType(be.resolved_type), 0) : elem_ptr;
			}
			case Expression::MEMBER: {
				auto& me = static_cast<MemberExpression&>(expr);
				if (me.resolved_fn) {
					SsaInst inst = {};
					inst.op = SsaOp::CONST_FUNC;
					inst.type = SSA_TYPE_U32;
					inst.aux_u32 = me.resolved_fn->bytecode_index;
					SsaVal v = emit(inst);
					return as_rvalue ? v : materializeToPtr(v, SSA_TYPE_U32);
				}
				if (me.resolved_symbol && me.resolved_symbol->kind == EX_SYM_KIND_COMPTIME) {
					return emitComptimeBytes(me.resolved_symbol->comptime_value.value, typeByteSize(*expr.resolved_type), *expr.resolved_type, as_rvalue);
				}
				if (me.resolved_symbol && me.resolved_symbol->slot.storage == StorageSlot::GLOBAL) {
					SsaInst gp = {};
					gp.op = SsaOp::GLOBAL_PTR;
					gp.type = SSA_TYPE_PTR;
					gp.aux_u32 = me.resolved_symbol->slot.offset;
					SsaVal ptr = emit(gp);
					return as_rvalue ? emitLoad(ptr, lowerType(expr.resolved_type), 0) : ptr;
				}
				if (me.expression && me.expression->resolved_type && me.expression->resolved_type->kind == ResolvedTypeKind::SLICE) {
					SsaVal sl = lowerExpr(*me.expression, true);
					SsaInst len = {};
					len.op = SsaOp::SLICE_LEN;
					len.type = SSA_TYPE_I64;
					len.op0 = sl;
					SsaVal v = emit(len);
					return as_rvalue ? v : materializeToPtr(v, SSA_TYPE_I64);
				}
				EnumResolvedType* enum_type = nullptr;
				if (!me.expression) {
					enum_type = static_cast<EnumResolvedType*>(expr.resolved_type);
				} else if (me.expression->resolved_type && me.expression->resolved_type->kind == ResolvedTypeKind::META) {
					ResolvedType* inner = static_cast<MetaType*>(me.expression->resolved_type)->inner;
					if (inner && inner->kind == ResolvedTypeKind::ENUM) enum_type = static_cast<EnumResolvedType*>(inner);
				}
				if (enum_type) {
					SsaTypeId tid = lowerType(expr.resolved_type);
					SsaVal v = emitConstInt(tid, me.enum_member_value);
					return as_rvalue ? v : materializeToPtr(v, tid);
				}
				ResolvedType* base_type = me.expression->resolved_type;
				bool ptr_base = base_type->kind == ResolvedTypeKind::POINTER;
				if (ptr_base) base_type = static_cast<PointerResolvedType*>(base_type)->inner;
				auto* st = static_cast<StructResolvedType*>(base_type);
				u32 off = structFieldOffset(*st, me.struct_field_index);
				SsaVal base_ptr = lowerExpr(*me.expression, ptr_base);
				SsaVal field_ptr = emitPtrOffset(base_ptr, off);
				return as_rvalue ? emitLoad(field_ptr, lowerType(me.resolved_type), 0) : field_ptr;
			}
			case Expression::FUNCTION: {
				auto& f = static_cast<FunctionExpression&>(expr);
				SsaInst inst = {};
				inst.op = SsaOp::CONST_FUNC;
				inst.type = SSA_TYPE_U32;
				inst.aux_u32 = f.bytecode_index;
				SsaVal v = emit(inst);
				return as_rvalue ? v : materializeToPtr(v, SSA_TYPE_U32);
			}
			case Expression::IDENTIFIER: {
				auto& ie = static_cast<IdentifierExpression&>(expr);
				FunctionExpression* value_fn = ie.resolved_fn;
				if (!value_fn && ie.symbol && ie.symbol->expression && ie.symbol->expression->kind == Expression::FUNCTION) {
					value_fn = static_cast<FunctionExpression*>(ie.symbol->expression);
				}
				if (value_fn) {
					SsaInst inst = {};
					inst.op = SsaOp::CONST_FUNC;
					inst.type = SSA_TYPE_U32;
					inst.aux_u32 = value_fn->bytecode_index;
					SsaVal v = emit(inst);
					return as_rvalue ? v : materializeToPtr(v, SSA_TYPE_U32);
				}
				for (i32 i = locals.size() - 1; i >= 0; --i) {
					if (!equalStrings(locals[i].name, ie.name)) continue;
					SsaVal base_ptr = locals[i].is_ref ? emitLoad(locals[i].alloca_val, SSA_TYPE_PTR, 0) : locals[i].alloca_val;
					if (locals[i].ast_type->kind == ResolvedTypeKind::ANY && ie.resolved_type->kind != ResolvedTypeKind::ANY) {
						SsaVal ptr = emitLoad(base_ptr, SSA_TYPE_PTR, 0);
						return as_rvalue ? emitLoad(ptr, lowerType(ie.resolved_type), 0) : ptr;
					}
					u32 off = payloadOffset(locals[i].ast_type, ie.resolved_type);
					SsaVal addr = emitPtrOffset(base_ptr, off);
					return as_rvalue ? emitLoad(addr, lowerType(ie.resolved_type), 0) : addr;
				}
				if (ie.symbol && ie.symbol->kind == EX_SYM_KIND_COMPTIME && ie.symbol->comptime_bytes) {
					SsaVal v = emitComptimeBytes(ie.symbol->comptime_bytes, ie.symbol->comptime_byte_size, *ie.symbol->resolved_type, as_rvalue);
					if (!as_rvalue) return v;
					return emitCast(v, lowerType(ie.resolved_type));
				}
				StorageSlot* gslot = ie.symbol ? &ie.symbol->slot : ie.slot;
				if (gslot && gslot->storage == StorageSlot::GLOBAL) {
					SsaInst gp = {};
					gp.op = SsaOp::GLOBAL_PTR;
					gp.type = SSA_TYPE_PTR;
					gp.aux_u32 = gslot->offset;
					SsaVal addr = emitPtrOffset(emit(gp), payloadOffset(gslot->type, ie.resolved_type));
					return as_rvalue ? emitLoad(addr, lowerType(ie.resolved_type), 0) : addr;
				}
				EX_ASSERT(false);
				return SSA_INVALID_VAL;
			}
			case Expression::PANIC: {
				auto& p = static_cast<PanicExpression&>(expr);
				SsaVal msg = lowerImplicitConversion(*p.message, *p.message->resolved_type);
				SsaInst pi = {};
				pi.op = SsaOp::PANIC;
				pi.type = SSA_TYPE_VOID;
				pi.op0 = msg;
				emit(pi);
				SsaInst un = {};
				un.op = SsaOp::UNREACHABLE;
				un.type = SSA_TYPE_VOID;
				emit(un);
				return SSA_INVALID_VAL;
			}
			case Expression::CALL: {
				auto& call = static_cast<CallExpression&>(expr);
				FunctionExpression* target = call.resolved_fn;
				if (!target && call.callee->kind == Expression::IDENTIFIER) {
					auto& cid = static_cast<IdentifierExpression&>(*call.callee);
					if (cid.symbol && cid.symbol->expression && cid.symbol->expression->kind == Expression::FUNCTION) {
						target = static_cast<FunctionExpression*>(cid.symbol->expression);
					}
				}
				if (!target && call.callee->kind == Expression::MEMBER) {
					target = static_cast<MemberExpression&>(*call.callee).resolved_fn;
				}
				ExpArray<SsaVal> arg_vals(scratch);
				if (target && target->bytecode_index != ~0u) {
					MemberExpression* mc = call.callee->kind == Expression::MEMBER ? static_cast<MemberExpression*>(call.callee) : nullptr;
					ResolvedType* rtype = mc && mc->expression ? mc->expression->resolved_type : nullptr;
					bool is_ufcs = rtype && (rtype->kind == ResolvedTypeKind::STRUCT || rtype->kind == ResolvedTypeKind::ENUM || rtype->kind == ResolvedTypeKind::POINTER);
					u32 pi = 0;
					if (is_ufcs) {
						while (target->params[pi].is_comptime) ++pi;
						arg_vals.push(lowerImplicitConversion(*mc->expression, *target->params[pi++].resolved_type));
					}
					for (i32 i = 0; i < call.args.size(); ++i) {
						FunctionParam& param = target->params[pi++];
						if (param.is_comptime) continue;
						arg_vals.push(lowerImplicitConversion(*call.args[i], *param.resolved_type));
					}
					SsaInst ci = {};
					ci.op = SsaOp::CALL_DIRECT;
					ci.type = lowerType(call.resolved_type);
					ci.aux_u32 = target->bytecode_index;
					ci.extra_count = (u16)arg_vals.size();
					if (arg_vals.size() > 0) {
						u32 start = (u32)fn->extra_vals.size();
						for (i32 i = 0; i < arg_vals.size(); ++i) fn->extra_vals.push(arg_vals[i]);
						ci.extra_start = start;
					}
					SsaVal res = emit(ci);
					return (as_rvalue || ci.type == SSA_TYPE_VOID) ? res : materializeToPtr(res, ci.type);
				}
				auto& fn_type = static_cast<FunctionResolvedType&>(*call.callee->resolved_type);
				SsaVal callee_val = lowerExpr(*call.callee, true);
				u32 pi = 0;
				for (Expression* arg : call.args) {
					const FunctionResolvedParam& param = fn_type.params[pi++];
					if (param.is_comptime) continue;
					arg_vals.push(lowerImplicitConversion(*arg, *param.type));
				}
				SsaInst ci = {};
				ci.op = SsaOp::CALL_INDIRECT;
				ci.type = lowerType(call.resolved_type);
				ci.op0 = callee_val;
				// A compile-time function value, e.g. a `comptime fn` parameter, holds the
				// callee's bytecode index, so it is called directly.
				if (call.callee->comptime_value.kind == ComptimeValue::VALUE) {
					u32 index;
					memcpy(&index, call.callee->comptime_value.value, sizeof(index));
					if (index != 0) {
						ci.op = SsaOp::CALL_DIRECT;
						ci.aux_u32 = index;
						ci.op0 = SSA_INVALID_VAL;
					}
				}
				ci.extra_count = (u16)arg_vals.size();
				if (arg_vals.size() > 0) {
					u32 start = (u32)fn->extra_vals.size();
					for (i32 i = 0; i < arg_vals.size(); ++i) fn->extra_vals.push(arg_vals[i]);
					ci.extra_start = start;
				}
				SsaVal res = emit(ci);
				return (as_rvalue || ci.type == SSA_TYPE_VOID) ? res : materializeToPtr(res, ci.type);
			}
			case Expression::TUPLE_LITERAL: {
				auto& tl = static_cast<TupleLiteralExpression&>(expr);
				SsaTypeId tid = lowerType(tl.resolved_type);
				if (tl.values.empty()) {
					SsaVal z = emitConstZero(tid);
					return as_rvalue ? z : materializeToPtr(z, tid);
				}
				auto* tup = static_cast<TupleResolvedType*>(tl.resolved_type);
				SsaVal slot = emitAlloca(tid, {}, tl.resolved_type);
				for (i32 i = 0; i < tl.values.size(); ++i) {
					SsaVal v = lowerImplicitConversion(*tl.values[i], *tup->elements[i]);
					emitStore(slot, v, tup->offsets[i]);
				}
				return as_rvalue ? emitLoad(slot, tid, 0) : slot;
			}
			case Expression::ARRAY_LITERAL: {
				auto& al = static_cast<ArrayLiteralExpression&>(expr);
				SsaTypeId tid = lowerType(al.resolved_type);
				if (al.values.empty()) {
					SsaVal z = emitConstZero(tid);
					return as_rvalue ? z : materializeToPtr(z, tid);
				}
				ResolvedType* elem_type = al.resolved_type->kind == ResolvedTypeKind::ARRAY
					? static_cast<ArrayResolvedType*>(al.resolved_type)->element_type : nullptr;
				u32 elem_size = elem_type ? typeByteSize(*elem_type) : 0;
				SsaVal slot = emitAlloca(tid, {}, al.resolved_type);
				for (i32 i = 0; i < al.values.size(); ++i) {
					SsaVal v = elem_type ? lowerImplicitConversion(*al.values[i], *elem_type) : lowerExpr(*al.values[i], true);
					emitStore(slot, v, (u32)i * elem_size);
				}
				return as_rvalue ? emitLoad(slot, tid, 0) : slot;
			}
			case Expression::STRUCT_LITERAL: {
				auto& sl = static_cast<StructLiteralExpression&>(expr);
				SsaTypeId tid = lowerType(sl.resolved_type);
				SsaVal slot = emitAlloca(tid, {}, sl.resolved_type);
				// Zero-init first in case of padding or default fields
				SsaInst mz = {};
				mz.op = SsaOp::MEMZERO;
				mz.type = SSA_TYPE_VOID;
				mz.op0 = slot;
				mz.aux_u32 = typeByteSize(*sl.resolved_type);
				emit(mz);
				auto* st = static_cast<StructResolvedType*>(sl.resolved_type);
				for (i32 i = 0; i < sl.entries.size(); ++i) {
					i32 fi = sl.entries[i].resolved_field_index;
					u32 off = structFieldOffset(*st, fi);
					ResolvedType* ftype = structFieldTypeAt(*st, fi);
					SsaVal v = ftype ? lowerImplicitConversion(*sl.entries[i].value, *ftype) : lowerExpr(*sl.entries[i].value, true);
					emitStore(slot, v, off);
				}
				return as_rvalue ? emitLoad(slot, tid, 0) : slot;
			}
			case Expression::CAST: {
				auto& ce = static_cast<CastExpression&>(expr);
				SsaVal inner = lowerExpr(*ce.expression, true);
				SsaTypeId dst = lowerType(ce.resolved_type);
				if (ce.expression->resolved_type && ce.expression->resolved_type->kind == ResolvedTypeKind::SLICE
					&& ce.resolved_type && ce.resolved_type->kind == ResolvedTypeKind::SLICE) {
					auto& src_sl = static_cast<SliceResolvedType&>(*ce.expression->resolved_type);
					auto& dst_sl = static_cast<SliceResolvedType&>(*ce.resolved_type);
					SsaVal base_ptr = emitExtract(inner, SSA_TYPE_PTR, 0);
					SsaInst slen = {};
					slen.op = SsaOp::SLICE_LEN;
					slen.type = SSA_TYPE_I64;
					slen.op0 = inner;
					SsaVal len = emit(slen);
					u32 src_sz = typeByteSize(*src_sl.element_type);
					u32 dst_sz = typeByteSize(*dst_sl.element_type);
					if (src_sz != dst_sz) {
						if (dst_sz >= src_sz) {
							i64 factor = src_sz ? (i64)(dst_sz / src_sz) : 1;
							len = emitBinary(SsaOp::DIV, SSA_TYPE_I64, len, emitConstInt(SSA_TYPE_I64, (u64)factor));
						} else {
							i64 factor = dst_sz ? (i64)(src_sz / dst_sz) : 1;
							len = emitBinary(SsaOp::MUL, SSA_TYPE_I64, len, emitConstInt(SSA_TYPE_I64, (u64)factor));
						}
					}
					SsaInst sm = {};
					sm.op = SsaOp::SLICE_MAKE;
					sm.type = dst;
					sm.op0 = base_ptr;
					sm.op1 = len;
					SsaVal res = emit(sm);
					return as_rvalue ? res : materializeToPtr(res, dst);
				}
				SsaVal res = emitCast(inner, dst);
				return as_rvalue ? res : materializeToPtr(res, dst);
			}
			case Expression::SIZEOF: {
				auto& sz = static_cast<SizeofExpression&>(expr);
				SsaTypeId tid = expr.resolved_type->kind == ResolvedTypeKind::UNTYPED_INT ? SSA_TYPE_I32 : lowerType(expr.resolved_type);
				SsaVal v = emitConstInt(tid, sz.value);
				return as_rvalue ? v : materializeToPtr(v, tid);
			}
			case Expression::BOOL_LITERAL: {
				auto& bl = static_cast<BoolLiteralExpression&>(expr);
				SsaVal v = emitConstBool(bl.value);
				return as_rvalue ? v : materializeToPtr(v, SSA_TYPE_BOOL);
			}
			case Expression::STRING_LITERAL: {
				auto& sl = static_cast<StringLiteralExpression&>(expr);
				SsaInst inst = {};
				inst.op = SsaOp::CONST_STRING;
				inst.type = lowerType(expr.resolved_type);
				inst.aux_u32 = internString(sl.value);
				inst.imm_u64 = (u64)sl.value.length;
				SsaVal v = emit(inst);
				return as_rvalue ? v : materializeToPtr(v, inst.type);
			}
			case Expression::TYPE_MEMBER: {
				auto& member = static_cast<TypeMemberExpression&>(expr);
				if (member.kind == TypeMemberExpression::NAME) {
					SsaInst inst = {};
					inst.op = SsaOp::CONST_STRING;
					inst.type = lowerType(expr.resolved_type);
					inst.aux_u32 = internString(member.comptime_string);
					inst.imm_u64 = (u64)member.comptime_string.length;
					SsaVal v = emit(inst);
					return as_rvalue ? v : materializeToPtr(v, inst.type);
				}
				const bool is_min = member.kind == TypeMemberExpression::MIN;
				SsaTypeId tid = lowerType(expr.resolved_type);
				u64 bits = 0;
				switch (member.reflected_type->kind) {
					case ResolvedTypeKind::I8: { i8 v = is_min ? -128 : 127; memcpy(&bits, &v, 1); break; }
					case ResolvedTypeKind::I16: { i16 v = is_min ? -32768 : 32767; memcpy(&bits, &v, 2); break; }
					case ResolvedTypeKind::I32: { i32 v = is_min ? (i32)-2147483647 - 1 : 2147483647; memcpy(&bits, &v, 4); break; }
					case ResolvedTypeKind::I64:
					case ResolvedTypeKind::ISIZE: { i64 v = is_min ? (i64)-9223372036854775807LL - 1 : 9223372036854775807LL; memcpy(&bits, &v, 8); break; }
					case ResolvedTypeKind::U8:
					case ResolvedTypeKind::BYTE: { bits = is_min ? 0 : 255; break; }
					case ResolvedTypeKind::U16: { bits = is_min ? 0 : 65535; break; }
					case ResolvedTypeKind::U32: { bits = is_min ? 0 : 4294967295u; break; }
					case ResolvedTypeKind::U64: { bits = is_min ? 0 : 18446744073709551615ULL; break; }
					case ResolvedTypeKind::F32: { float v = is_min ? -3.402823466e+38f : 3.402823466e+38f; memcpy(&bits, &v, 4); SsaVal r = emitConstFloat(tid, bits); return as_rvalue ? r : materializeToPtr(r, tid); }
					case ResolvedTypeKind::F64: { double v = is_min ? -1.7976931348623157e+308 : 1.7976931348623157e+308; memcpy(&bits, &v, 8); SsaVal r = emitConstFloat(tid, bits); return as_rvalue ? r : materializeToPtr(r, tid); }
					default: EX_ASSERT(false); break;
				}
				SsaVal r = emitConstInt(tid, bits);
				return as_rvalue ? r : materializeToPtr(r, tid);
			}
			case Expression::INT_LITERAL: {
				auto& il = static_cast<IntLiteralExpression&>(expr);
				SsaTypeId tid = lowerType(il.resolved_type);
				SsaVal v;
				if (tid == SSA_TYPE_F32) {
					float fv = (float)il.value; u64 bits = 0; memcpy(&bits, &fv, 4);
					v = emitConstFloat(tid, bits);
				} else if (tid == SSA_TYPE_F64) {
					double dv = (double)il.value; u64 bits = 0; memcpy(&bits, &dv, 8);
					v = emitConstFloat(tid, bits);
				} else {
					v = emitConstInt(tid, il.value);
				}
				return as_rvalue ? v : materializeToPtr(v, tid);
			}
			case Expression::FLOAT_LITERAL: {
				auto& fl = static_cast<FloatLiteralExpression&>(expr);
				SsaTypeId tid = lowerType(fl.resolved_type);
				u64 bits = 0;
				if (tid == SSA_TYPE_F32) { float fv = (float)fl.value; memcpy(&bits, &fv, 4); }
				else { memcpy(&bits, &fl.value, 8); }
				SsaVal v = emitConstFloat(tid, bits);
				return as_rvalue ? v : materializeToPtr(v, tid);
			}
			case Expression::UNARY: {
				auto& u = static_cast<UnaryExpression&>(expr);
				SsaVal op = lowerExpr(*u.expression, true);
				if (u.operator_fn) {
					SsaInst ci = {};
					ci.op = SsaOp::CALL_DIRECT;
					ci.type = lowerType(u.resolved_type);
					ci.aux_u32 = u.operator_fn->bytecode_index;
					ci.extra_count = 1;
					ci.extra_start = fn->addExtraVals(&op, 1);
					SsaVal r = emit(ci);
					return as_rvalue ? r : materializeToPtr(r, ci.type);
				}
				SsaOp sop = u.op == Token::TILDE ? SsaOp::BIT_NOT : (u.op == Token::MINUS ? SsaOp::NEG : SsaOp::NOT);
				SsaTypeId tid = lowerType(u.resolved_type);
				SsaVal r = emitUnary(sop, tid, op);
				return as_rvalue ? r : materializeToPtr(r, tid);
			}
			case Expression::BINARY: {
				auto& be = static_cast<BinaryExpression&>(expr);
				// Short-circuit && and ||
				if (!be.operator_fn && (be.op == Token::AND || be.op == Token::OR)) {
					SsaVal lhs = lowerExpr(*be.lhs, true);
					SsaVal if_val = (SsaVal)fn->insts.size();
					SsaBlockId then_b = fn->createBlock(scratch, cur_block, if_val);
					SsaBlockId else_b = fn->createBlock(scratch, cur_block, if_val);
					SsaTypeId res_type = SSA_TYPE_BOOL;
					u32 rt_start = fn->addRegionResultTypes(&res_type, 1);
					SsaInst if_inst = {};
					if_inst.op = SsaOp::IF;
					if_inst.type = SSA_TYPE_VOID;
					if_inst.op0 = lhs;
					if_inst.result_count = 1;
					if_inst.result_start = rt_start;
					if_inst.blocks.block0 = then_b;
					if_inst.blocks.block1 = else_b;
					SsaVal actual_if = emit(if_inst);
					EX_ASSERT(actual_if == if_val);

					SsaBlockId saved_b = cur_block;
					bool saved_term = block_terminated;
					// then
					cur_block = then_b; block_terminated = false;
					SsaVal tv = be.op == Token::AND ? lowerExpr(*be.rhs, true) : emitConstBool(true);
					if (!block_terminated) emitYieldBlock(&tv, 1);
					// else
					cur_block = else_b; block_terminated = false;
					SsaVal fv = be.op == Token::AND ? emitConstBool(false) : lowerExpr(*be.rhs, true);
					if (!block_terminated) emitYieldBlock(&fv, 1);

					cur_block = saved_b; block_terminated = saved_term;
					SsaInst rr = {};
					rr.op = SsaOp::REGION_RESULT;
					rr.type = SSA_TYPE_BOOL;
					rr.op0 = actual_if;
					rr.aux_u32 = 0;
					SsaVal r = emit(rr);
					return as_rvalue ? r : materializeToPtr(r, SSA_TYPE_BOOL);
				}

				SsaVal lhs = lowerExpr(*be.lhs, true);
				if (be.op == Token::IS) {
					SsaVal tag = emitExtract(lhs, SSA_TYPE_I32, 0);
					SsaVal exp = emitConstInt(SSA_TYPE_I32, (u64)(u32)be.union_member_index);
					SsaVal r = emitBinary(SsaOp::EQ, SSA_TYPE_BOOL, tag, exp);
					return as_rvalue ? r : materializeToPtr(r, SSA_TYPE_BOOL);
				}
				SsaVal rhs = lowerExpr(*be.rhs, true);
				if (be.operator_fn) {
					SsaVal args[2] = {lhs, rhs};
					SsaInst ci = {};
					ci.op = SsaOp::CALL_DIRECT;
					ci.type = lowerType(be.resolved_type);
					ci.aux_u32 = be.operator_fn->bytecode_index;
					ci.extra_count = 2;
					ci.extra_start = fn->addExtraVals(args, 2);
					SsaVal r = emit(ci);
					return as_rvalue ? r : materializeToPtr(r, ci.type);
				}
				// Nullable == null / != null
				if ((be.op == Token::EQUAL_EQUAL || be.op == Token::BANG_EQUAL)
					&& ((be.lhs->resolved_type && be.lhs->resolved_type->kind == ResolvedTypeKind::NULLABLE)
						|| (be.rhs->resolved_type && be.rhs->resolved_type->kind == ResolvedTypeKind::NULLABLE))) {
					SsaVal nval = (be.lhs->resolved_type && be.lhs->resolved_type->kind == ResolvedTypeKind::NULLABLE) ? lhs : rhs;
					SsaVal tag = emitExtract(nval, SSA_TYPE_U8, 0);
					SsaOp cmp = be.op == Token::EQUAL_EQUAL ? SsaOp::EQ : SsaOp::NE;
					SsaVal r = emitBinary(cmp, SSA_TYPE_BOOL, tag, emitConstInt(SSA_TYPE_U8, 0));
					return as_rvalue ? r : materializeToPtr(r, SSA_TYPE_BOOL);
				}
				// Slice equality / inequality
				if ((be.op == Token::EQUAL_EQUAL || be.op == Token::BANG_EQUAL)
					&& be.lhs->resolved_type && be.lhs->resolved_type->kind == ResolvedTypeKind::SLICE) {
					auto* st = static_cast<SliceResolvedType*>(be.lhs->resolved_type);
					SsaInst eq = {};
					eq.op = SsaOp::SLICE_EQ;
					eq.type = SSA_TYPE_BOOL;
					eq.op0 = lhs;
					eq.op1 = rhs;
					eq.aux_u32 = typeByteSize(*st->element_type);
					eq.flags = (u8)toExTypeKind(st->element_type->kind);
					SsaVal r = emit(eq);
					if (be.op == Token::BANG_EQUAL) r = emitUnary(SsaOp::NOT, SSA_TYPE_BOOL, r);
					return as_rvalue ? r : materializeToPtr(r, SSA_TYPE_BOOL);
				}
				SsaOp sop = SsaOp::NOP;
				switch (be.op) {
					case Token::PLUS: sop = SsaOp::ADD; break;
					case Token::MINUS: sop = SsaOp::SUB; break;
					case Token::STAR: sop = SsaOp::MUL; break;
					case Token::SLASH: sop = SsaOp::DIV; break;
					case Token::PERCENT: sop = SsaOp::MOD; break;
					case Token::GT: sop = SsaOp::GT; break;
					case Token::LT: sop = SsaOp::LT; break;
					case Token::GT_EQUAL: sop = SsaOp::GE; break;
					case Token::LT_EQUAL: sop = SsaOp::LE; break;
					case Token::EQUAL_EQUAL: sop = SsaOp::EQ; break;
					case Token::BANG_EQUAL: sop = SsaOp::NE; break;
					case Token::AMPERSAND: sop = SsaOp::BIT_AND; break;
					case Token::PIPE: sop = SsaOp::BIT_OR; break;
					case Token::CARET: sop = SsaOp::BIT_XOR; break;
					case Token::SHIFT_LEFT: sop = SsaOp::SHL; break;
					case Token::SHIFT_RIGHT: sop = SsaOp::SHR; break;
					default: EX_ASSERT(false); break;
				}
				if (sop == SsaOp::SHL || sop == SsaOp::SHR) rhs = emitCast(rhs, SSA_TYPE_U64);
				SsaTypeId res_tid = (sop >= SsaOp::EQ && sop <= SsaOp::GE) ? SSA_TYPE_BOOL : lowerType(be.lhs->resolved_type);
				SsaVal r = emitBinary(sop, res_tid, lhs, rhs);
				return as_rvalue ? r : materializeToPtr(r, res_tid);
			}
			case Expression::TERNARY: {
				auto& ter = static_cast<TernaryExpression&>(expr);
				SsaVal cond = lowerExpr(*ter.condition, true);
				SsaTypeId res_tid = lowerType(expr.resolved_type);
				SsaVal if_val = (SsaVal)fn->insts.size();
				SsaBlockId then_b = fn->createBlock(scratch, cur_block, if_val);
				SsaBlockId else_b = fn->createBlock(scratch, cur_block, if_val);
				u32 rt_start = fn->addRegionResultTypes(&res_tid, 1);
				SsaInst if_inst = {};
				if_inst.op = SsaOp::IF;
				if_inst.type = SSA_TYPE_VOID;
				if_inst.op0 = cond;
				if_inst.result_count = 1;
				if_inst.result_start = rt_start;
				if_inst.blocks.block0 = then_b;
				if_inst.blocks.block1 = else_b;
				SsaVal actual_if = emit(if_inst);
				EX_ASSERT(actual_if == if_val);

				SsaBlockId saved_b = cur_block;
				bool saved_term = block_terminated;
				cur_block = then_b; block_terminated = false;
				SsaVal tv = lowerImplicitConversion(*ter.true_expr, *expr.resolved_type);
				if (!block_terminated) emitYieldBlock(&tv, 1);
				cur_block = else_b; block_terminated = false;
				SsaVal fv = lowerImplicitConversion(*ter.false_expr, *expr.resolved_type);
				if (!block_terminated) emitYieldBlock(&fv, 1);

				cur_block = saved_b; block_terminated = saved_term;
				SsaInst rr = {};
				rr.op = SsaOp::REGION_RESULT;
				rr.type = res_tid;
				rr.op0 = actual_if;
				rr.aux_u32 = 0;
				SsaVal r = emit(rr);
				return as_rvalue ? r : materializeToPtr(r, res_tid);
			}
			default:
				EX_ASSERT(false);
				return SSA_INVALID_VAL;
		}
	}

	// Helper to emit a structured IF statement (0 results)
	void emitIfStmt(SsaVal cond, auto&& emit_then, auto&& emit_else, bool has_else) {
		if (block_terminated) return;
		SsaVal if_val = (SsaVal)fn->insts.size();
		SsaBlockId then_b = fn->createBlock(scratch, cur_block, if_val);
		SsaBlockId else_b = has_else ? fn->createBlock(scratch, cur_block, if_val) : SSA_INVALID_BLOCK;
		SsaInst if_inst = {};
		if_inst.op = SsaOp::IF;
		if_inst.type = SSA_TYPE_VOID;
		if_inst.op0 = cond;
		if_inst.result_count = 0;
		if_inst.blocks.block0 = then_b;
		if_inst.blocks.block1 = else_b;
		SsaVal actual_if = emit(if_inst);
		EX_ASSERT(actual_if == if_val);

		SsaBlockId saved_b = cur_block;
		bool saved_term = block_terminated;

		cur_block = then_b; block_terminated = false;
		emit_then();
		if (!block_terminated) emitYieldBlock(nullptr, 0);

		if (has_else) {
			cur_block = else_b; block_terminated = false;
			emit_else();
			if (!block_terminated) emitYieldBlock(nullptr, 0);
		}

		cur_block = saved_b; block_terminated = saved_term;
	}

	// Find nesting depth for BREAK or CONTINUE matching optional label.
	// In our lowering, each `for` loop wraps its body in a `BLOCK` (is_loop_body_block=true)
	// inside the `LOOP`, so:
	// - `break` targets the `LOOP` (or outer expanded `BLOCK`),
	// - `continue` targets the `is_loop_body_block` via `BREAK` (which falls through to the increment + `CONTINUE(0)`!),
	//   or for `while` loops directly emits `CONTINUE` to the `LOOP`.
	void lowerBreakOrContinue(bool is_break, ex_string_view label) {
		// Find target region index in `regions`
		i32 target_idx = -1;
		for (i32 i = regions.size() - 1; i >= 0; --i) {
			if (regions[i].is_loop_body_block || regions[i].is_synthetic_block) continue;
			if (label.length == 0 || equalStrings(label, regions[i].label)) {
				target_idx = i;
				break;
			}
		}
		EX_ASSERT(target_idx >= 0);
		emitDefers(regions[target_idx].defer_watermark);
		if (block_terminated) return;

		if (is_break || regions[target_idx].is_expanded_for) {
			// Count how many enclosing LOOP/BLOCK regions we cross to reach target_idx
			u32 break_depth = 0;
			if (!is_break && regions[target_idx].is_expanded_for) {
				// For expanded `unroll for`, the inner iteration block is right above target_idx!
				// target_idx is the outer break block, target_idx + 1 is the current iteration block.
				EX_ASSERT(target_idx + 1 < regions.size() && regions[target_idx + 1].is_loop_body_block);
				target_idx = target_idx + 1;
			}
			for (i32 i = regions.size() - 1; i > target_idx; --i) ++break_depth;
			emitBreak(break_depth);
			return;
		}

		// CONTINUE on a LOOP:
		// If there is a loop-body BLOCK immediately inside target_idx (used by `for` loops to hold increment),
		// BREAK out of that body BLOCK so execution falls through to the increment and then CONTINUE(0)!
		if (target_idx + 1 < regions.size() && regions[target_idx + 1].is_loop_body_block) {
			u32 break_depth = 0;
			for (i32 i = regions.size() - 1; i > target_idx + 1; --i) ++break_depth;
			emitBreak(break_depth);
			return;
		}

		// Plain WHILE loop: count enclosing LOOPs only!
		u32 cont_depth = 0;
		for (i32 i = regions.size() - 1; i > target_idx; --i) {
			if (regions[i].kind == SsaOp::LOOP) ++cont_depth;
		}
		emitContinue(cont_depth);
	}

	void lowerStatement(Statement& st) {
		if (block_terminated) return;
		SourceScope scope(*this, st.token);
		switch (st.kind) {
			case Statement::EXPRESSION: {
				auto& ex = static_cast<ExpressionStatement&>(st);
				lowerExpr(*ex.expression, true);
				break;
			}
			case Statement::LABEL: {
				auto& lb = static_cast<LabelStatement&>(st);
				ex_string_view prev = pending_label;
				pending_label = lb.name;
				lowerStatement(*lb.statement);
				pending_label = prev;
				break;
			}
			case Statement::BLOCK: {
				u32 lw = (u32)locals.size();
				u32 dw = (u32)defers.size();
				auto& bl = static_cast<BlockStatement&>(st);
				for (Statement* s : bl.statements) {
					if (block_terminated) break;
					lowerStatement(*s);
				}
				if (!block_terminated) emitDefers(dw);
				defers.resize(dw);
				locals.resize(lw);
				break;
			}
			case Statement::DEFER: {
				auto& d = static_cast<DeferStatement&>(st);
				if (d.statement) defers.push(d.statement);
				break;
			}
			case Statement::YIELD: {
				SsaInst inst = {};
				inst.op = SsaOp::YIELD;
				inst.type = SSA_TYPE_VOID;
				inst.aux_u32 = EX_TYPE_INDEX_NONE;
				emit(inst);
				break;
			}
			case Statement::RETURN: {
				auto& ret = static_cast<ReturnStatement&>(st);
				SsaVal val = SSA_INVALID_VAL;
				if (ret.expression) {
					val = lowerImplicitConversion(*ret.expression, *cur_return_ast_type);
				}
				if (defers.size() > 0 && val != SSA_INVALID_VAL) {
					// Evaluate return value before defers run
					SsaTypeId rtid = lowerType(cur_return_ast_type);
					SsaVal tmp = materializeToPtr(val, rtid);
					emitDefers(0);
					val = emitLoad(tmp, rtid, 0);
				} else {
					emitDefers(0);
				}
				emitReturn(val);
				break;
			}
			case Statement::BREAK:
				lowerBreakOrContinue(true, static_cast<BreakStatement&>(st).label);
				break;
			case Statement::CONTINUE:
				lowerBreakOrContinue(false, static_cast<ContinueStatement&>(st).label);
				break;
			case Statement::IF: {
				auto& ifs = static_cast<IfStatement&>(st);
				if (ifs.comptime_known) {
					if (ifs.comptime_value && ifs.nullable_binding) {
						auto& nullable = static_cast<NullableResolvedType&>(*ifs.condition->resolved_type);
						SsaVal nval = lowerExpr(*ifs.condition, true);
						u32 lw = (u32)locals.size();
						SsaTypeId itid = lowerType(nullable.inner);
						SsaVal slot = emitAlloca(itid, ifs.nullable_binding->name, nullable.inner);
						emitStore(slot, emitExtract(nval, itid, 1), 0);
						locals.push({ifs.nullable_binding->name, slot, nullable.inner, itid});
						lowerStatement(*ifs.body);
						locals.resize(lw);
						break;
					}
					Statement* branch = ifs.comptime_value ? static_cast<Statement*>(ifs.body) : ifs.else_branch;
					if (branch) lowerStatement(*branch);
					break;
				}
				if (ifs.nullable_binding) {
					auto& nullable = static_cast<NullableResolvedType&>(*ifs.condition->resolved_type);
					SsaVal nval = lowerExpr(*ifs.condition, true);
					SsaVal flag = emitExtract(nval, SSA_TYPE_U8, 0);
					SsaVal is_present = emitBinary(SsaOp::NE, SSA_TYPE_BOOL, flag, emitConstInt(SSA_TYPE_U8, 0));
					emitIfStmt(is_present, [&]() {
						u32 lw = (u32)locals.size();
						SsaTypeId itid = lowerType(nullable.inner);
						SsaVal slot = emitAlloca(itid, ifs.nullable_binding->name, nullable.inner);
						emitStore(slot, emitExtract(nval, itid, 1), 0);
						locals.push({ifs.nullable_binding->name, slot, nullable.inner, itid});
						lowerStatement(*ifs.body);
						locals.resize(lw);
					}, [&]() {
						if (ifs.else_branch) lowerStatement(*ifs.else_branch);
					}, ifs.else_branch != nullptr);
					break;
				}
				SsaVal cond = lowerExpr(*ifs.condition, true);
				emitIfStmt(cond, [&]() {
					lowerStatement(*ifs.body);
				}, [&]() {
					if (ifs.else_branch) lowerStatement(*ifs.else_branch);
				}, ifs.else_branch != nullptr);
				break;
			}
			case Statement::WHILE: {
				auto& ws = static_cast<WhileStatement&>(st);
				ex_string_view label = pending_label;
				pending_label = {};
				SsaVal loop_val = (SsaVal)fn->insts.size();
				SsaBlockId body_b = fn->createBlock(scratch, cur_block, loop_val);
				SsaInst loop_inst = {};
				loop_inst.op = SsaOp::LOOP;
				loop_inst.type = SSA_TYPE_VOID;
				loop_inst.blocks.block0 = body_b;
				SsaVal actual_loop = emit(loop_inst);
				EX_ASSERT(actual_loop == loop_val);

				SsaBlockId saved_b = cur_block;
				bool saved_term = block_terminated;
				cur_block = body_b; block_terminated = false;
				regions.push({SsaOp::LOOP, label, (u32)defers.size(), false, false});

				SsaVal cond = lowerExpr(*ws.condition, true);
				SsaVal not_cond = emitUnary(SsaOp::NOT, SSA_TYPE_BOOL, cond);
				emitIfStmt(not_cond, [&]() { emitBreak(0); }, []() {}, false);
				lowerStatement(*ws.body);
				if (!block_terminated) emitContinue(0);

				regions.pop_back();
				cur_block = saved_b; block_terminated = saved_term;
				break;
			}
			case Statement::FOR: {
				lowerFor(static_cast<ForStatement&>(st));
				break;
			}
			case Statement::MATCH: {
				lowerMatch(static_cast<MatchStatement&>(st));
				break;
			}
			case Statement::ASSIGN: {
				auto& as = static_cast<AssignStatement&>(st);
				if (as.discard) {
					lowerExpr(*as.rhs, true);
					break;
				}
				bool shift_assign = as.op == Token::SHIFT_LEFT_EQUAL || as.op == Token::SHIFT_RIGHT_EQUAL;
				// Evaluate target address BEFORE rhs (Evox evaluation order!)
				SsaVal dst_ptr = lowerExpr(*as.lhs, false);
				SsaVal rhs = shift_assign
					? lowerExpr(*as.rhs, true)
					: lowerImplicitConversion(*as.rhs, *as.lhs->resolved_type);
				if (as.op == Token::EQUAL) {
					emitStore(dst_ptr, rhs, 0);
					break;
				}
				SsaTypeId tid = lowerType(as.lhs->resolved_type);
				SsaVal lhs_val = emitLoad(dst_ptr, tid, 0);
				if (as.resolved_op_fn) {
					SsaVal args[2] = {lhs_val, rhs};
					SsaInst ci = {};
					ci.op = SsaOp::CALL_DIRECT;
					ci.type = tid;
					ci.aux_u32 = as.resolved_op_fn->bytecode_index;
					ci.extra_count = 2;
					ci.extra_start = fn->addExtraVals(args, 2);
					emitStore(dst_ptr, emit(ci), 0);
					break;
				}
				SsaOp sop = SsaOp::NOP;
				switch (as.op) {
					case Token::PLUS_EQUAL: sop = SsaOp::ADD; break;
					case Token::MINUS_EQUAL: sop = SsaOp::SUB; break;
					case Token::STAR_EQUAL: sop = SsaOp::MUL; break;
					case Token::SLASH_EQUAL: sop = SsaOp::DIV; break;
					case Token::AMPERSAND_EQUAL: sop = SsaOp::BIT_AND; break;
					case Token::PIPE_EQUAL: sop = SsaOp::BIT_OR; break;
					case Token::CARET_EQUAL: sop = SsaOp::BIT_XOR; break;
					case Token::SHIFT_LEFT_EQUAL: sop = SsaOp::SHL; break;
					case Token::SHIFT_RIGHT_EQUAL: sop = SsaOp::SHR; break;
					default: EX_ASSERT(false); break;
				}
				if (shift_assign) rhs = emitCast(rhs, SSA_TYPE_U64);
				emitStore(dst_ptr, emitBinary(sop, tid, lhs_val, rhs), 0);
				break;
			}
			case Statement::VAR_DECL: {
				auto& vd = static_cast<VarDeclStatement&>(st);
				if (vd.is_comptime) break;
				if (vd.else_guard) {
					lowerVarElseGuard(vd);
					break;
				}
				SsaTypeId tid = lowerType(vd.resolved_type);
				SsaVal slot = emitAlloca(tid, vd.name, vd.resolved_type);
				if (vd.expression && vd.expression->kind != Expression::UNDEFINED) {
					fn->insts[(i32)slot].flags |= SSA_ALLOCA_HAS_INIT;
					SsaVal init = lowerImplicitConversion(*vd.expression, *vd.resolved_type);
					emitStore(slot, init, 0);
				}
				locals.push({vd.name, slot, vd.resolved_type, tid});
				break;
			}
			default:
				EX_ASSERT(false);
				break;
		}
	}

	void lowerVarElseGuard(VarDeclStatement& vd) {
		bool residual_ret = isResidualReturnGuard(vd);
		SsaTypeId dest_tid = lowerType(vd.resolved_type);
		SsaVal dest = emitAlloca(dest_tid, vd.name, vd.resolved_type);
		if (vd.expression->resolved_type->kind == ResolvedTypeKind::NULLABLE) {
			SsaVal nval = lowerExpr(*vd.expression, true);
			SsaVal flag = emitExtract(nval, SSA_TYPE_U8, 0);
			SsaVal is_null = emitBinary(SsaOp::EQ, SSA_TYPE_BOOL, flag, emitConstInt(SSA_TYPE_U8, 0));
			emitIfStmt(is_null, [&]() {
				if (residual_ret) {
					emitDefers(0);
					emitReturn(SSA_INVALID_VAL);
				} else {
					lowerStatement(*vd.else_guard);
				}
			}, [&]() {
				emitStore(dest, emitExtract(nval, dest_tid, 1), 0);
			}, true);
			locals.push({vd.name, dest, vd.resolved_type, dest_tid});
			return;
		}
		auto& src_union = static_cast<UnionResolvedType&>(*vd.expression->resolved_type);
		SsaVal uval = lowerExpr(*vd.expression, true);
		SsaVal tag = emitExtract(uval, SSA_TYPE_I32, 0);
		SsaVal cond = SSA_INVALID_VAL;
		for (i32 i = 0; i < src_union.members.size(); ++i) {
			ResolvedType* member = src_union.members[i];
			bool selected = typesEqual(member, vd.resolved_type);
			if (!selected && vd.resolved_type->kind == ResolvedTypeKind::UNION) {
				selected = unionMemberIndex(static_cast<UnionResolvedType&>(*vd.resolved_type), member) >= 0;
			}
			if (!selected) continue;
			SsaVal eq = emitBinary(SsaOp::EQ, SSA_TYPE_BOOL, tag, emitConstInt(SSA_TYPE_I32, (u64)(u32)i));
			cond = cond == SSA_INVALID_VAL ? eq : emitBinary(SsaOp::BIT_OR, SSA_TYPE_BOOL, cond, eq);
		}
		emitIfStmt(cond, [&]() {
			emitStore(dest, convertValue(uval, *vd.expression->resolved_type, *vd.resolved_type), 0);
		}, [&]() {
			if (residual_ret) {
				SsaVal res = convertValue(uval, *vd.expression->resolved_type, *vd.guard_residual_type);
				if (cur_return_ast_type) res = convertValue(res, *vd.guard_residual_type, *cur_return_ast_type);
				if (res != SSA_INVALID_VAL && fn->return_type != SSA_TYPE_VOID && fn->insts[(i32)res].type != fn->return_type) {
					SsaVal tmp = materializeToPtr(res, fn->insts[(i32)res].type);
					res = emitLoad(tmp, fn->return_type, 0);
				}
				emitDefers(0);
				emitReturn(fn->return_type == SSA_TYPE_VOID ? SSA_INVALID_VAL : res);
			} else {
				lowerStatement(*vd.else_guard);
			}
		}, true);
		locals.push({vd.name, dest, vd.resolved_type, dest_tid});
	}

	void lowerMatch(MatchStatement& match) {
		if (match.comptime_known) {
			lowerStatement(*match.arms[match.comptime_arm].body);
			return;
		}
		SsaVal subj = lowerExpr(*match.subject, true);
		ResolvedType* subj_type = match.subject->resolved_type;
		SsaVal blk_val = (SsaVal)fn->insts.size();
		SsaBlockId blk_body = fn->createBlock(scratch, cur_block, blk_val);
		SsaInst blk_inst = {};
		blk_inst.op = SsaOp::BLOCK;
		blk_inst.type = SSA_TYPE_VOID;
		blk_inst.blocks.block0 = blk_body;
		SsaVal actual_blk = emit(blk_inst);
		EX_ASSERT(actual_blk == blk_val);

		SsaBlockId saved_b = cur_block;
		bool saved_term = block_terminated;
		cur_block = blk_body; block_terminated = false;
		// Push synthetic unnamed block region so inner break/continue depths account for it
		regions.push({SsaOp::BLOCK, {}, (u32)defers.size(), false, false, true});

		MatchArm* fallback = nullptr;
		for (MatchArm& arm : match.arms) {
			if (arm.is_fallback) { fallback = &arm; continue; }
			SsaVal cond = SSA_INVALID_VAL;
			for (i32 pi = 0; pi < arm.patterns.size(); ++pi) {
				MatchPattern& pat = arm.patterns[pi];
				SsaVal pc = SSA_INVALID_VAL;
				if (pat.end) {
					SsaVal lo = emitBinary(SsaOp::GE, SSA_TYPE_BOOL, subj, lowerExpr(*pat.begin, true));
					SsaVal hi = emitBinary(SsaOp::LE, SSA_TYPE_BOOL, subj, lowerExpr(*pat.end, true));
					pc = emitBinary(SsaOp::BIT_AND, SSA_TYPE_BOOL, lo, hi);
				} else if (subj_type->kind == ResolvedTypeKind::ANY) {
					SsaVal tid_val = emitExtract(subj, SSA_TYPE_I32, 8);
					ResolvedType* mt = pat.begin->resolved_type && pat.begin->resolved_type->kind == ResolvedTypeKind::META
						? static_cast<MetaType*>(pat.begin->resolved_type)->inner : pat.begin->resolved_type;
					pc = emitBinary(SsaOp::EQ, SSA_TYPE_BOOL, tid_val, emitConstInt(SSA_TYPE_I32, type_info.internType(*mt)));
				} else if (subj_type->kind == ResolvedTypeKind::UNION) {
					SsaVal tag = emitExtract(subj, SSA_TYPE_I32, 0);
					pc = emitBinary(SsaOp::EQ, SSA_TYPE_BOOL, tag, emitConstInt(SSA_TYPE_I32, (u64)(u32)pat.union_member_index));
				} else if (subj_type->kind == ResolvedTypeKind::SLICE) {
					auto* sl = static_cast<SliceResolvedType*>(subj_type);
					SsaInst eq = {};
					eq.op = SsaOp::SLICE_EQ;
					eq.type = SSA_TYPE_BOOL;
					eq.op0 = subj;
					eq.op1 = lowerExpr(*pat.begin, true);
					eq.aux_u32 = typeByteSize(*sl->element_type);
					eq.flags = (u8)toExTypeKind(sl->element_type->kind);
					pc = emit(eq);
				} else {
					pc = emitBinary(SsaOp::EQ, SSA_TYPE_BOOL, subj, lowerExpr(*pat.begin, true));
				}
				cond = cond == SSA_INVALID_VAL ? pc : emitBinary(SsaOp::BIT_OR, SSA_TYPE_BOOL, cond, pc);
			}
			emitIfStmt(cond, [&]() {
				lowerStatement(*arm.body);
				if (!block_terminated) emitBreak(0);
			}, []() {}, false);
		}
		if (fallback && !block_terminated) {
			lowerStatement(*fallback->body);
		}
		if (!block_terminated) emitYieldBlock(nullptr, 0);

		regions.pop_back();
		cur_block = saved_b; block_terminated = saved_term;
	}

	void lowerFor(ForStatement& fs) {
		ex_string_view label = pending_label;
		pending_label = {};
		u32 lw = (u32)locals.size();

		if (fs.is_expanded) {
			auto& expanded = static_cast<BlockStatement&>(*fs.body);
			SsaVal outer_val = (SsaVal)fn->insts.size();
			SsaBlockId outer_b = fn->createBlock(scratch, cur_block, outer_val);
			SsaInst outer_inst = {};
			outer_inst.op = SsaOp::BLOCK;
			outer_inst.type = SSA_TYPE_VOID;
			outer_inst.blocks.block0 = outer_b;
			emit(outer_inst);

			SsaBlockId saved_b = cur_block;
			bool saved_term = block_terminated;
			cur_block = outer_b; block_terminated = false;
			regions.push({SsaOp::BLOCK, label, (u32)defers.size(), false, true});

			for (i32 i = 0; i < expanded.statements.size(); ++i) {
				if (block_terminated) break;
				SsaVal iter_val = (SsaVal)fn->insts.size();
				SsaBlockId iter_b = fn->createBlock(scratch, cur_block, iter_val);
				SsaInst iter_inst = {};
				iter_inst.op = SsaOp::BLOCK;
				iter_inst.type = SSA_TYPE_VOID;
				iter_inst.blocks.block0 = iter_b;
				emit(iter_inst);

				SsaBlockId sb2 = cur_block;
				bool st2 = block_terminated;
				cur_block = iter_b; block_terminated = false;
				regions.push({SsaOp::BLOCK, {}, (u32)defers.size(), true, false});
				lowerStatement(*expanded.statements[i]);
				if (!block_terminated) emitYieldBlock(nullptr, 0);
				regions.pop_back();
				cur_block = sb2; block_terminated = st2;
			}
			if (!block_terminated) emitYieldBlock(nullptr, 0);
			regions.pop_back();
			cur_block = saved_b; block_terminated = saved_term;
			return;
		}

		auto emitForLoopStructure = [&](auto&& emit_cond, auto&& emit_pre_body, auto&& emit_post_body) {
			SsaVal loop_val = (SsaVal)fn->insts.size();
			SsaBlockId loop_b = fn->createBlock(scratch, cur_block, loop_val);
			SsaInst loop_inst = {};
			loop_inst.op = SsaOp::LOOP;
			loop_inst.type = SSA_TYPE_VOID;
			loop_inst.blocks.block0 = loop_b;
			emit(loop_inst);

			SsaBlockId saved_b = cur_block;
			bool saved_term = block_terminated;
			cur_block = loop_b; block_terminated = false;
			regions.push({SsaOp::LOOP, label, (u32)defers.size(), false, false});

			SsaVal cond = emit_cond();
			SsaVal not_cond = emitUnary(SsaOp::NOT, SSA_TYPE_BOOL, cond);
			emitIfStmt(not_cond, [&]() { emitBreak(0); }, []() {}, false);

			emit_pre_body();

			// Wrap body in a BLOCK so `continue` breaks out of body to run post_body (writeback + increment)!
			SsaVal body_blk_val = (SsaVal)fn->insts.size();
			SsaBlockId body_b = fn->createBlock(scratch, cur_block, body_blk_val);
			SsaInst body_blk = {};
			body_blk.op = SsaOp::BLOCK;
			body_blk.type = SSA_TYPE_VOID;
			body_blk.blocks.block0 = body_b;
			emit(body_blk);

			SsaBlockId sb2 = cur_block;
			bool st2 = block_terminated;
			cur_block = body_b; block_terminated = false;
			regions.push({SsaOp::BLOCK, {}, (u32)defers.size(), true, false});
			lowerStatement(*fs.body);
			if (!block_terminated) emitYieldBlock(nullptr, 0);
			regions.pop_back();
			cur_block = sb2; block_terminated = st2;

			emit_post_body();
			if (!block_terminated) emitContinue(0);

			regions.pop_back();
			cur_block = saved_b; block_terminated = saved_term;
		};

		if (fs.end != nullptr) {
			ResolvedType* vt = fs.begin->resolved_type;
			SsaTypeId vtid = lowerType(vt);
			SsaVal counter = emitAlloca(vtid, fs.value_var, vt);
			emitStore(counter, lowerExpr(*fs.begin, true), 0);
			SsaVal end_val = lowerExpr(*fs.end, true);
			locals.push({fs.value_var, counter, vt, vtid});
			emitForLoopStructure(
				[&]() { return emitBinary(SsaOp::LT, SSA_TYPE_BOOL, emitLoad(counter, vtid), end_val); },
				[]() {},
				[&]() {
					SsaVal cur = emitLoad(counter, vtid);
					emitStore(counter, emitBinary(SsaOp::ADD, vtid, cur, emitConstInt(vtid, 1)));
				});
			locals.resize(lw);
			return;
		}

		if (fs.is_custom_iterator) {
			ResolvedType* it_type = fs.begin->resolved_type;
			ResolvedType* elem_type = fs.iterator_element_type;
			SsaTypeId it_tid = lowerType(it_type);
			SsaTypeId elem_tid = lowerType(elem_type);
			SsaVal val_slot = emitAlloca(elem_tid, fs.value_var, elem_type);
			SsaVal it_slot = emitAlloca(it_tid, {}, it_type);
			emitStore(it_slot, lowerExpr(*fs.begin, true), 0);
			SsaVal idx_slot = SSA_INVALID_VAL;
			if (fs.is_key_value) {
				static ResolvedType isize_rt(ResolvedTypeKind::ISIZE);
				idx_slot = emitAlloca(SSA_TYPE_I64, fs.key_var, &isize_rt);
				emitStore(idx_slot, emitConstInt(SSA_TYPE_I64, 0));
				locals.push({fs.key_var, idx_slot, &isize_rt, SSA_TYPE_I64});
			}
			locals.push({fs.value_var, val_slot, elem_type, elem_tid});
			const auto& st = *static_cast<StructResolvedType*>(it_type);
			u32 next_off = st.fields[fs.iterator_next_field].offset;
			emitForLoopStructure(
				[&]() {
					SsaVal next_fn = emitLoad(it_slot, SSA_TYPE_U32, next_off);
					SsaVal args[2] = {it_slot, val_slot};
					SsaInst ci = {};
					ci.op = SsaOp::CALL_INDIRECT;
					ci.type = SSA_TYPE_BOOL;
					ci.op0 = next_fn;
					ci.extra_count = 2;
					ci.extra_start = fn->addExtraVals(args, 2);
					return emit(ci);
				},
				[]() {},
				[&]() {
					if (idx_slot != SSA_INVALID_VAL) {
						SsaVal c = emitLoad(idx_slot, SSA_TYPE_I64);
						emitStore(idx_slot, emitBinary(SsaOp::ADD, SSA_TYPE_I64, c, emitConstInt(SSA_TYPE_I64, 1)));
					}
				});
			locals.resize(lw);
			return;
		}

		// Array or slice iteration
		ResolvedType* cont_type = fs.begin->resolved_type;
		bool is_slice = cont_type->kind == ResolvedTypeKind::SLICE;
		ResolvedType* elem_type = is_slice
			? static_cast<SliceResolvedType*>(cont_type)->element_type
			: static_cast<ArrayResolvedType*>(cont_type)->element_type;
		SsaTypeId elem_tid = lowerType(elem_type);
		u32 elem_size = typeByteSize(*elem_type);
		static ResolvedType isize_rt(ResolvedTypeKind::ISIZE);
		static ResolvedType i32_rt(ResolvedTypeKind::I32);
		ResolvedType* idx_rt = is_slice ? &isize_rt : &i32_rt;
		SsaTypeId idx_tid = is_slice ? SSA_TYPE_I64 : SSA_TYPE_I32;

		SsaVal val_slot = fs.value_by_reference ? emitAlloca(SSA_TYPE_PTR, {}, nullptr) : emitAlloca(elem_tid, fs.value_var, elem_type);
		SsaVal cont_val = SSA_INVALID_VAL;
		SsaVal cont_ptr = SSA_INVALID_VAL;
		SsaVal bound_val = SSA_INVALID_VAL;
		if (is_slice) {
			cont_val = lowerExpr(*fs.begin, true);
			SsaInst slen = {};
			slen.op = SsaOp::SLICE_LEN;
			slen.type = SSA_TYPE_I64;
			slen.op0 = cont_val;
			bound_val = emit(slen);
		} else {
			cont_ptr = lowerExpr(*fs.begin, false);
			bound_val = emitConstInt(SSA_TYPE_I32, (u64)static_cast<ArrayResolvedType*>(cont_type)->size);
		}
		SsaVal counter = emitAlloca(idx_tid, fs.is_key_value ? fs.key_var : ex_string_view{}, idx_rt);
		emitStore(counter, emitConstInt(idx_tid, 0));
		if (fs.is_key_value) locals.push({fs.key_var, counter, idx_rt, idx_tid});
		locals.push({fs.value_var, val_slot, elem_type, elem_tid, fs.value_by_reference});

		emitForLoopStructure(
			[&]() { return emitBinary(SsaOp::LT, SSA_TYPE_BOOL, emitLoad(counter, idx_tid), bound_val); },
			[&]() {
				SsaVal idx = emitLoad(counter, idx_tid);
				SsaVal ep = SSA_INVALID_VAL;
				if (is_slice) {
					SsaInst sp = {};
					sp.op = SsaOp::SLICE_PTR;
					sp.type = SSA_TYPE_PTR;
					sp.op0 = cont_val;
					sp.op1 = idx;
					sp.aux_u32 = elem_size;
					ep = emit(sp);
				} else {
					SsaInst ip = {};
					ip.op = SsaOp::INDEX_PTR;
					ip.type = SSA_TYPE_PTR;
					ip.op0 = cont_ptr;
					ip.op1 = emitCast(idx, SSA_TYPE_U64);
					ip.aux_u32 = elem_size;
					ep = emit(ip);
				}
				if (fs.value_by_reference) {
					emitStore(val_slot, ep);
				} else {
					emitStore(val_slot, emitLoad(ep, elem_tid, 0));
				}
			},
			[&]() {
				SsaVal c = emitLoad(counter, idx_tid);
				emitStore(counter, emitBinary(SsaOp::ADD, idx_tid, c, emitConstInt(idx_tid, 1)));
			});
		locals.resize(lw);
	}

	void lowerFunction(SsaFunction& out_fn, FunctionExpression& fn_expr) {
		fn = &out_fn;
		locals.clear();
		defers.clear();
		regions.clear();
		pending_label = {};
		unpack_temp = {nullptr, SSA_INVALID_VAL};
		cur_loc = fn_expr.token.src_loc;

		auto* ft = static_cast<FunctionResolvedType*>(fn_expr.resolved_type);
		cur_return_ast_type = ft->return_type;
		out_fn.return_type = lowerType(ft->return_type);
		out_fn.return_ex_kind = ft->return_type ? toExTypeKind(ft->return_type->kind) : EX_TYPE_VOID;
		out_fn.return_ex_type_index = ft->return_type ? type_info.internType(*ft->return_type) : EX_TYPE_INDEX_NONE;
		out_fn.is_extern = fn_expr.is_extern;
		out_fn.has_body = fn_expr.body != nullptr;

		for (FunctionParam& p : fn_expr.params) {
			if (p.is_comptime) continue;
			out_fn.param_types.push(lowerType(p.resolved_type));
			out_fn.param_names.push(p.name.value);
		}

		if (!fn_expr.body) return;

		out_fn.entry_block = out_fn.createBlock(scratch, SSA_INVALID_BLOCK, SSA_INVALID_VAL);
		cur_block = out_fn.entry_block;
		block_terminated = false;

		// Emit PARAM instructions and shadow ALLOCA for each parameter (mem2reg promotes non-escaping params!)
		u32 pidx = 0;
		for (FunctionParam& p : fn_expr.params) {
			if (p.is_comptime) continue;
			SsaTypeId ptid = lowerType(p.resolved_type);
			SsaInst pi = {};
			pi.op = SsaOp::PARAM;
			pi.type = ptid;
			pi.aux_u32 = pidx++;
			SsaVal pval = out_fn.addInst(out_fn.entry_block, pi, p.name.src_loc);
			SsaVal slot = emitAlloca(ptid, p.name.value, p.resolved_type, true);
			emitStore(slot, pval, 0);
			locals.push({p.name.value, slot, p.resolved_type, ptid});
		}

		lowerStatement(*fn_expr.body);
		if (!block_terminated) {
			if (out_fn.return_type == SSA_TYPE_VOID) {
				emitDefers(0);
				emitReturn(SSA_INVALID_VAL);
			} else {
				SsaInst un = {};
				un.op = SsaOp::UNREACHABLE;
				un.type = SSA_TYPE_VOID;
				emit(un);
			}
		}
	}
};

} // namespace

// Declared in ssa_ir.h (internal)
SsaModule* ssaLowerAstModule(ex_module* module, ex_host* host, ex_arena& ssa_arena) {
	if (!module || !host) return nullptr;

	SsaModule* ssa_mod = (SsaModule*)ssa_arena.allocate(ssa_arena.user_data, sizeof(SsaModule), alignof(SsaModule));
	new (NewPlaceholder(), ssa_mod) SsaModule(ssa_arena);

	const u32 unit_count = (u32)module->units.size();
	u32 import_idx = 0;
	for (u32 i = 0; i < unit_count; ++i) {
		const Unit& u = module->units[i];
		ssa_mod->units.push({copyStringViewToArena(host->arena, u.path), import_idx, (u32)u.imports.size()});
		for (const Import& imp : u.imports) {
			u32 target = EX_DEBUG_UNIT_NONE;
			for (u32 j = 0; j < unit_count; ++j) {
				if (imp.unit == &module->units[j]) { target = j; break; }
			}
			EX_ASSERT(target != EX_DEBUG_UNIT_NONE);
			ssa_mod->unit_imports.push(target);
			++import_idx;
		}
	}

	SsaTypeInfoBuilder type_info(*host, ssa_arena, *ssa_mod);
	SsaLowerer lowerer(*host, ssa_arena, *ssa_mod, type_info);

	struct GlobalSliceBacking {
		Symbol* symbol;
		u32 offset;
		ArrayResolvedType* array_type;
	};
	ExpArray<GlobalSliceBacking> global_slice_backings(ssa_arena);

	ssa_mod->global_size = 0;
	for (u32 ui = 0; ui < unit_count; ++ui) {
		Unit& u = module->units[ui];
		for (Symbol& s : u.symbols) {
			if (!symbolHasGlobalStorage(s)) continue;
			s.slot.storage = StorageSlot::GLOBAL;
			s.slot.offset = ssa_mod->global_size;
			s.slot.type = s.resolved_type;
			u32 bsize = typeByteSize(*s.resolved_type);
			ssa_mod->global_size += bsize;
			if (s.resolved_type->kind == ResolvedTypeKind::SLICE
				&& s.expression && s.expression->resolved_type
				&& s.expression->resolved_type->kind == ResolvedTypeKind::ARRAY) {
				auto* at = static_cast<ArrayResolvedType*>(s.expression->resolved_type);
				global_slice_backings.push({&s, ssa_mod->global_size, at});
				ssa_mod->global_size += typeByteSize(*at);
			}
			ex_bytecode_global_debug_entry e = {};
			e.name = copyStringViewToArena(host->arena, s.name);
			e.unit_index = ui;
			e.offset = s.slot.offset;
			e.byte_size = bsize;
			e.type_index = type_info.internType(*s.resolved_type);
			ssa_mod->global_debug.push(e);
		}
	}

	// Intern named struct declarations for host/editor reflection
	for (Unit& u : module->units) {
		for (Symbol& s : u.symbols) {
			if (!s.expression || s.expression->kind != Expression::STRUCT) continue;
			if (!s.resolved_type || s.resolved_type->kind != ResolvedTypeKind::META) continue;
			ResolvedType* t = static_cast<MetaType*>(s.resolved_type)->inner;
			if (t) type_info.internType(*t);
		}
	}

	// Assign function indices (0 = reserved null-function trap). Functions used as
	// compile-time values were numbered by the checker; see ex_module::function_count.
	for (Unit& u : module->units) {
		for (Symbol& s : u.symbols) {
			if (!s.expression || s.expression->kind != Expression::FUNCTION) continue;
			auto& fe = static_cast<FunctionExpression&>(*s.expression);
			if (isTypeFactory(fe) || fe.is_template) continue;
			if (fe.bytecode_index == ~0u) fe.bytecode_index = module->function_count++;
		}
	}
	for (Unit& u : module->units) {
		for (FunctionExpression* fe : u.anonymous_functions) {
			if (!fe || fe->is_template || isTypeFactory(*fe)) continue;
			if (fe->bytecode_index == ~0u) fe->bytecode_index = module->function_count++;
		}
	}
	u32 fn_count = module->function_count;
	bool has_ginit = ssa_mod->global_size > 0;
	if (has_ginit) ++fn_count;
	ssa_mod->has_global_init = has_ginit;

	auto allocSsaFunc = [&]() -> SsaFunction* {
		SsaFunction* f = (SsaFunction*)ssa_arena.allocate(ssa_arena.user_data, sizeof(SsaFunction), alignof(SsaFunction));
		new (NewPlaceholder(), f) SsaFunction(ssa_arena);
		return f;
	};

	// Function 0: null function trap
	{
		SsaFunction* trap = allocSsaFunc();
		trap->func_index = 0;
		trap->has_body = true;
		trap->return_type = SSA_TYPE_VOID;
		trap->entry_block = trap->createBlock(ssa_arena, SSA_INVALID_BLOCK, SSA_INVALID_VAL);
		lowerer.fn = trap;
		lowerer.cur_block = trap->entry_block;
		lowerer.block_terminated = false;
		lowerer.cur_loc = SSA_INVALID_LOC;
		SsaInst s = {};
		s.op = SsaOp::CONST_STRING;
		s.type = ssa_mod->addSliceType(SSA_TYPE_U8);
		ex_string_view msg = makeStringView("called a null function value");
		s.aux_u32 = lowerer.internString(msg);
		s.imm_u64 = (u64)msg.length;
		SsaVal mv = lowerer.emit(s);
		SsaInst p = {};
		p.op = SsaOp::PANIC;
		p.type = SSA_TYPE_VOID;
		p.op0 = mv;
		lowerer.emit(p);
		SsaInst un = {};
		un.op = SsaOp::UNREACHABLE;
		un.type = SSA_TYPE_VOID;
		lowerer.emit(un);
		ssa_mod->functions.push(trap);
	}
	// Functions numbered by the checker come out of declaration order, so each one is
	// stored at its index rather than appended.
	ssa_mod->functions.resize((i32)module->function_count, nullptr);

	// Lower named functions
	for (Unit& u : module->units) {
		for (Symbol& s : u.symbols) {
			if (!s.expression || s.expression->kind != Expression::FUNCTION) continue;
			auto& fe = static_cast<FunctionExpression&>(*s.expression);
			if (isTypeFactory(fe) || fe.is_template) continue;
			SsaFunction* f = allocSsaFunc();
			f->func_index = fe.bytecode_index;
			f->name = copyStringViewToArena(host->arena, s.name);
			f->unit_path = copyStringViewToArena(host->arena, u.path);
			f->is_builtin_native = fe.is_extern && (equalStrings(u.path, makeStringView("std:math")) || equalStrings(u.path, makeStringView("std:mem")) || equalStrings(u.path, makeStringView("std:random")));
			lowerer.lowerFunction(*f, fe);
			ssa_mod->functions[(i32)f->func_index] = f;
		}
	}

	// Lower anonymous functions
	for (Unit& u : module->units) {
		for (FunctionExpression* fe : u.anonymous_functions) {
			if (!fe || fe->is_template || isTypeFactory(*fe)) continue;
			SsaFunction* f = allocSsaFunc();
			f->func_index = fe->bytecode_index;
			lowerer.lowerFunction(*f, *fe);
			ssa_mod->functions[(i32)f->func_index] = f;
		}
	}

#ifndef NDEBUG
	for (SsaFunction* f : ssa_mod->functions) EX_ASSERT(f);
#endif

	// Synthetic global-initializer function
	if (has_ginit) {
		SsaFunction* ginit = allocSsaFunc();
		ginit->func_index = (u32)ssa_mod->functions.size();
		ginit->has_body = true;
		ginit->return_type = SSA_TYPE_VOID;
		ginit->entry_block = ginit->createBlock(ssa_arena, SSA_INVALID_BLOCK, SSA_INVALID_VAL);
		lowerer.fn = ginit;
		lowerer.cur_block = ginit->entry_block;
		lowerer.block_terminated = false;
		lowerer.cur_loc = SSA_INVALID_LOC;
		lowerer.locals.clear();
		lowerer.defers.clear();
		lowerer.regions.clear();
		for (Unit& u : module->units) {
			for (Symbol& s : u.symbols) {
				if (!symbolHasGlobalStorage(s) || s.expression->kind == Expression::UNDEFINED) continue;
				GlobalSliceBacking* sb = nullptr;
				for (GlobalSliceBacking& c : global_slice_backings) {
					if (c.symbol == &s) { sb = &c; break; }
				}
				SsaVal val = SSA_INVALID_VAL;
				if (sb) {
					SsaVal arr_v = lowerer.lowerExpr(*s.expression, true);
					SsaInst bp = {};
					bp.op = SsaOp::GLOBAL_PTR;
					bp.type = SSA_TYPE_PTR;
					bp.aux_u32 = sb->offset;
					SsaVal bptr = lowerer.emit(bp);
					lowerer.emitStore(bptr, arr_v, 0);
					SsaInst sm = {};
					sm.op = SsaOp::SLICE_MAKE;
					sm.type = lowerer.lowerType(s.resolved_type);
					sm.op0 = bptr;
					sm.op1 = lowerer.emitConstInt(SSA_TYPE_I64, (u64)sb->array_type->size);
					val = lowerer.emit(sm);
				} else {
					val = lowerer.lowerImplicitConversion(*s.expression, *s.resolved_type);
				}
				SsaInst gp = {};
				gp.op = SsaOp::GLOBAL_PTR;
				gp.type = SSA_TYPE_PTR;
				gp.aux_u32 = s.slot.offset;
				lowerer.emitStore(lowerer.emit(gp), val, 0);
			}
		}
		lowerer.emitReturn(SSA_INVALID_VAL);
		ssa_mod->functions.push(ginit);
	}

	// Copy SourceLocTable to SsaModule
	const u32 loc_count = (u32)module->src_locs.entries.size();
	for (u32 i = 0; i < loc_count; ++i) {
		const SourceLocTable::Entry& src = module->src_locs.entries[(i32)i];
		ssa_mod->locations.push({src.unit_index, src.line, src.column});
	}

	type_info.commit();
	return ssa_mod;
}
