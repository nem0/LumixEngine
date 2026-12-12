#include "compiler.h"
#include "utils.h"

struct TypeKindInfo {
	ResolvedTypeKind kind;
	const char* member_name;
	const char* primitive_name;
};

static constexpr TypeKindInfo TYPE_KIND_INFOS[] = {
	{ResolvedTypeKind::BOOL, "Bool", "bool"},
	{ResolvedTypeKind::I8, "I8", "i8"},
	{ResolvedTypeKind::I16, "I16", "i16"},
	{ResolvedTypeKind::I32, "I32", "i32"},
	{ResolvedTypeKind::I64, "I64", "i64"},
	{ResolvedTypeKind::ISIZE, "ISize", "isize"},
	{ResolvedTypeKind::U8, "U8", "u8"},
	{ResolvedTypeKind::U16, "U16", "u16"},
	{ResolvedTypeKind::U32, "U32", "u32"},
	{ResolvedTypeKind::U64, "U64", "u64"},
	{ResolvedTypeKind::BYTE, "Byte", "byte"},
	{ResolvedTypeKind::ANY, "Any", "any"},
	{ResolvedTypeKind::F32, "F32", "f32"},
	{ResolvedTypeKind::F64, "F64", "f64"},
	{ResolvedTypeKind::CSTR, "CStr", "cstr"},
	{ResolvedTypeKind::CPTR, "CPtr", "cptr"},
	{ResolvedTypeKind::VOID, "Void", "void"},
	{ResolvedTypeKind::META, "Type", "type"},
	{ResolvedTypeKind::NULLABLE, "Nullable", nullptr},
	{ResolvedTypeKind::SLICE, "Slice", nullptr},
	{ResolvedTypeKind::ARRAY, "Array", nullptr},
	{ResolvedTypeKind::ENUM, "Enum", nullptr},
	{ResolvedTypeKind::STRUCT, "Struct", nullptr},
	{ResolvedTypeKind::UNION, "Union", nullptr},
	{ResolvedTypeKind::TUPLE, "Tuple", nullptr},
	{ResolvedTypeKind::FUNCTION, "Fn", nullptr},
	{ResolvedTypeKind::POINTER, "Pointer", nullptr},
};

const char* primitiveTypeName(ResolvedTypeKind kind) {
	for (const TypeKindInfo& info : TYPE_KIND_INFOS) {
		if (info.kind == kind) {
			EX_ASSERT(info.primitive_name);
			return info.primitive_name;
		}
	}
	EX_ASSERT(false);
	return "<invalid>";
}

i64 typeKindIndex(ResolvedTypeKind kind) {
	for (u32 i = 0; i < sizeof(TYPE_KIND_INFOS) / sizeof(TYPE_KIND_INFOS[0]); ++i) {
		if (TYPE_KIND_INFOS[i].kind == kind) return (i64)i;
	}
	return -1;
}

Symbol* Unit::findSymbol(ex_string_view name) {
	syncSymbolIndex();
	if (!symbol_table) return nullptr;

	const u32 mask = symbol_table_capacity - 1;
	u32 slot = hashName(name) & mask;
	while (symbol_table[slot] >= 0) {
		Symbol& sym = symbols[symbol_table[slot]];
		if (equalStrings(sym.name, name)) return &sym;

		slot = (slot + 1) & mask;
	}
	return nullptr;
}

u32 Unit::hashName(ex_string_view name) {
	u32 h = 2166136261u;
	for (i64 i = 0; i < name.length; ++i) h = (h ^ (u8)name.begin[i]) * 16777619u;
	return h;
}

void Unit::syncSymbolIndex() {
	const i32 count = symbols.size();
	if (count == symbols_indexed) return;

	if ((u32)count * 2 >= symbol_table_capacity) {
		u32 capacity = symbol_table_capacity ? symbol_table_capacity : 64;
		while ((u32)count * 2 >= capacity) capacity *= 2;
		symbol_table = (i32*)arena.allocate(arena.user_data, sizeof(i32) * capacity, alignof(i32));
		for (u32 i = 0; i < capacity; ++i) symbol_table[i] = -1;
		symbol_table_capacity = capacity;
		symbols_indexed = 0;
	}

	const u32 mask = symbol_table_capacity - 1;
	for (i32 i = symbols_indexed; i < count; ++i) {
		u32 slot = hashName(symbols[i].name) & mask;
		bool duplicate = false;
		// a later symbol with the same name (operator overloads) never shadows the first one
		while (symbol_table[slot] >= 0) {
			if (equalStrings(symbols[symbol_table[slot]].name, symbols[i].name)) {
				duplicate = true;
				break;
			}
			slot = (slot + 1) & mask;
		}
		if (!duplicate) symbol_table[slot] = i;
	}
	symbols_indexed = count;
}

ex_module::ex_module(ex_host* host)
	: host(host)
	, arena(host->arena)
	, src_locs(arena)
	, units(arena)
	, union_types(arena)
	, type_kind_decl(arena)
{
	for (i32 i = 0; i < (i32)ResolvedTypeKind::META; ++i)
		primitives[i].kind = static_cast<ResolvedTypeKind>(i);
	type_kind_decl.cached_name = makeStringView("TypeKind");
	for (const TypeKindInfo& info : TYPE_KIND_INFOS) {
		EnumMember& member = type_kind_decl.members.emplace_back();
		member.name.value = makeStringView(info.member_name);
	}
	type_kind.kind = ResolvedTypeKind::ENUM;
	type_kind.decl = &type_kind_decl;
}

ex_type_kind toExTypeKind(ResolvedTypeKind kind) {
	switch (kind) {
		case ResolvedTypeKind::INVALID: return EX_TYPE_INVALID;
		case ResolvedTypeKind::VOID: return EX_TYPE_VOID;
		case ResolvedTypeKind::BOOL: return EX_TYPE_BOOL;
		case ResolvedTypeKind::I8: return EX_TYPE_I8;
		case ResolvedTypeKind::I16: return EX_TYPE_I16;
		case ResolvedTypeKind::I32: return EX_TYPE_I32;
		case ResolvedTypeKind::I64: return EX_TYPE_I64;
		case ResolvedTypeKind::U8: return EX_TYPE_U8;
		case ResolvedTypeKind::U16: return EX_TYPE_U16;
		case ResolvedTypeKind::U32: return EX_TYPE_U32;
		case ResolvedTypeKind::U64: return EX_TYPE_U64;
		case ResolvedTypeKind::ISIZE: return EX_TYPE_I64;
		case ResolvedTypeKind::F32: return EX_TYPE_F32;
		case ResolvedTypeKind::F64: return EX_TYPE_F64;
		case ResolvedTypeKind::CSTR:
		case ResolvedTypeKind::CPTR:
		case ResolvedTypeKind::POINTER: return EX_TYPE_CPTR;
		case ResolvedTypeKind::BYTE: return EX_TYPE_U8;
		case ResolvedTypeKind::ANY: return EX_TYPE_ANY;
		case ResolvedTypeKind::UNTYPED_INT: return EX_TYPE_UNTYPED_INT;
		case ResolvedTypeKind::UNTYPED_FLOAT: return EX_TYPE_UNTYPED_FLOAT;
		case ResolvedTypeKind::META: return EX_TYPE_INVALID;
		case ResolvedTypeKind::ENUM: return EX_TYPE_ENUM;
		case ResolvedTypeKind::STRUCT: return EX_TYPE_STRUCT;
		case ResolvedTypeKind::FUNCTION: return EX_TYPE_FUNCTION;
		case ResolvedTypeKind::ARRAY: return EX_TYPE_ARRAY;
		case ResolvedTypeKind::SLICE: return EX_TYPE_SLICE;
		case ResolvedTypeKind::NULLABLE: return EX_TYPE_NULLABLE;
		case ResolvedTypeKind::UNION: return EX_TYPE_TAGGED_UNION;
		case ResolvedTypeKind::TUPLE: return EX_TYPE_TUPLE;
	}
	EX_ASSERT(false);
	return EX_TYPE_INVALID;
}

u32 typeAlignment(const ResolvedType& t) {
	switch (t.kind) {
		case ResolvedTypeKind::VOID: return 1;
		case ResolvedTypeKind::BOOL:
		case ResolvedTypeKind::I8:
		case ResolvedTypeKind::U8:
		case ResolvedTypeKind::BYTE: return 1;
		case ResolvedTypeKind::ANY: return 8;
		case ResolvedTypeKind::I16:
		case ResolvedTypeKind::U16: return 2;
		case ResolvedTypeKind::I32:
		case ResolvedTypeKind::U32:
		case ResolvedTypeKind::F32:
		case ResolvedTypeKind::FUNCTION: return 4;
		case ResolvedTypeKind::ENUM: {
			ResolvedType* backing = static_cast<const EnumResolvedType&>(t).backing_type;
			return backing ? typeAlignment(*backing) : 4;
		}
		case ResolvedTypeKind::I64:
		case ResolvedTypeKind::U64:
		case ResolvedTypeKind::ISIZE:
		case ResolvedTypeKind::F64:
		case ResolvedTypeKind::CSTR:
		case ResolvedTypeKind::CPTR:
		case ResolvedTypeKind::SLICE:
		case ResolvedTypeKind::POINTER: return 8;
		case ResolvedTypeKind::NULLABLE: return typeAlignment(*static_cast<const NullableResolvedType&>(t).inner);
		case ResolvedTypeKind::UNION: {
			const UnionResolvedType& un = static_cast<const UnionResolvedType&>(t);
			u32 alignment = 4;
			for (ResolvedType* member : un.members) {
				const u32 member_alignment = typeAlignment(*member);
				if (member_alignment > alignment) alignment = member_alignment;
			}
			return alignment;
		}
		case ResolvedTypeKind::ARRAY: return typeAlignment(*static_cast<const ArrayResolvedType&>(t).element_type);
		case ResolvedTypeKind::TUPLE: return static_cast<const TupleResolvedType&>(t).alignment;
		case ResolvedTypeKind::STRUCT: return static_cast<const StructResolvedType&>(t).alignment;
		case ResolvedTypeKind::UNTYPED_FLOAT:
		case ResolvedTypeKind::UNTYPED_INT: return 8;
		case ResolvedTypeKind::META: return static_cast<const MetaType&>(t).runtime ? 4 : alignof(ResolvedType*);
		default: EX_ASSERT(false); return 1;
	}
}

u32 structFieldOffset(const StructResolvedType& st, i32 field_index) {
	EX_ASSERT(field_index >= 0 && (u32)field_index < st.fields.size());
	return st.fields[(u32)field_index].offset;
}

void cacheStructFieldOffsets(StructResolvedType& st) {
	for (ResolvedStructField& field : st.fields) field.offset = 0;
	st.alignment = 1;
	u32 size = 0;
	for (i32 field_index = 0; field_index < st.fields.size(); ++field_index) {
		ResolvedType* field = st.fields[field_index].type;
		if (!field) {
			st.fields[field_index].offset = size;
			continue;
		}
		const u32 field_alignment = typeAlignment(*field);
		if (field_alignment > st.alignment) st.alignment = field_alignment;
		size = alignTo(size, field_alignment);
		st.fields[field_index].offset = size;
		size += typeByteSize(*field);
	}
	st.byte_size = size ? alignTo(size, st.alignment) : 1;
}

bool isTypeFactory(const FunctionExpression& function) {
	if (!function.resolved_type || function.resolved_type->kind != ResolvedTypeKind::FUNCTION) return false;
	const ResolvedType* return_type = static_cast<const FunctionResolvedType*>(function.resolved_type)->return_type;
	return return_type && return_type->kind == ResolvedTypeKind::META && !static_cast<const MetaType*>(return_type)->runtime;
}

u32 typeByteSize(const ResolvedType& t) {
	switch (t.kind) {
		case ResolvedTypeKind::VOID: return 0;
		case ResolvedTypeKind::BOOL:
		case ResolvedTypeKind::I8:
		case ResolvedTypeKind::U8:
		case ResolvedTypeKind::BYTE:
			return 1;
		case ResolvedTypeKind::ANY:
			return 16;
		case ResolvedTypeKind::I16:
		case ResolvedTypeKind::U16:
			return 2;
		case ResolvedTypeKind::I32:
		case ResolvedTypeKind::U32:
		case ResolvedTypeKind::F32:
		case ResolvedTypeKind::FUNCTION:
			return 4;
		case ResolvedTypeKind::ENUM: {
			ResolvedType* backing = static_cast<const EnumResolvedType&>(t).backing_type;
			return backing ? typeByteSize(*backing) : 4;
		}
		case ResolvedTypeKind::I64:
		case ResolvedTypeKind::U64:
		case ResolvedTypeKind::ISIZE:
		case ResolvedTypeKind::F64:
		case ResolvedTypeKind::CSTR:
		case ResolvedTypeKind::CPTR:
			return 8;
		case ResolvedTypeKind::NULLABLE: return 1 + typeByteSize(*static_cast<const NullableResolvedType&>(t).inner);
		case ResolvedTypeKind::UNION: {
			const UnionResolvedType& un = static_cast<const UnionResolvedType&>(t);
			u32 max_size = 0;
			for (ResolvedType* member : un.members) max_size = max_size > typeByteSize(*member) ? max_size : typeByteSize(*member);
			return 4 + max_size; // i32 tag followed by the largest member payload
		}
		case ResolvedTypeKind::SLICE: return 16;
		case ResolvedTypeKind::TUPLE: return static_cast<const TupleResolvedType&>(t).byte_size;
		case ResolvedTypeKind::ARRAY: {
			const ArrayResolvedType& arr = static_cast<const ArrayResolvedType&>(t);
			EX_ASSERT(arr.size > 0);
			const u32 element_size = typeByteSize(*arr.element_type);
			if (arr.size > static_cast<i64>(0xffffffffu / element_size)) return 0xffffffffu;
			return (u32)arr.size * element_size;
		}
		case ResolvedTypeKind::STRUCT:
			return static_cast<const StructResolvedType&>(t).byte_size;
		case ResolvedTypeKind::UNTYPED_FLOAT:
		case ResolvedTypeKind::UNTYPED_INT:
			return 8;
		case ResolvedTypeKind::META:
			return static_cast<const MetaType&>(t).runtime ? sizeof(u32) : sizeof(ResolvedType*);
		case ResolvedTypeKind::POINTER: return 8;
		default:
			EX_ASSERT(false);
			return 1;
	}
}

u64 enumMemberValue(const EnumResolvedType& en, i32 index) {
	if (en.decl && index >= 0 && index < en.decl->cached_values.size()) {
		return en.decl->cached_values[index];
	}
	return (u64)index;
}

bool typesEqual(const ResolvedType* a, const ResolvedType* b) {
	if (a == b) return true;
	if (!a || !b) return false;
	if (a->kind != b->kind) return false;
	if (a->kind < ResolvedTypeKind::META) return true;
	switch (a->kind) {
		case ResolvedTypeKind::META: return true;
		case ResolvedTypeKind::FUNCTION: {
			const auto* fa = static_cast<const FunctionResolvedType*>(a);
			const auto* fb = static_cast<const FunctionResolvedType*>(b);
			if (fa->params.size() != fb->params.size()) return false;
			if (!typesEqual(fa->return_type, fb->return_type)) return false;
			for (i32 i = 0; i < fa->params.size(); ++i) {
				if (fa->params[i].is_comptime != fb->params[i].is_comptime) return false;
				if (!typesEqual(fa->params[i].type, fb->params[i].type)) return false;
			}
			return true;
		}
		case ResolvedTypeKind::TUPLE: {
			const auto* ta = static_cast<const TupleResolvedType*>(a);
			const auto* tb = static_cast<const TupleResolvedType*>(b);
			if (ta->elements.size() != tb->elements.size()) return false;
			for (i32 i = 0; i < ta->elements.size(); ++i) {
				if (!typesEqual(ta->elements[i], tb->elements[i])) return false;
			}
			return true;
		}
		case ResolvedTypeKind::ARRAY: {
			const auto* aa = static_cast<const ArrayResolvedType*>(a);
			const auto* ab = static_cast<const ArrayResolvedType*>(b);
			return aa->size == ab->size && typesEqual(aa->element_type, ab->element_type);
		}
		case ResolvedTypeKind::POINTER: {
			const auto* pa = static_cast<const PointerResolvedType*>(a);
			const auto* pb = static_cast<const PointerResolvedType*>(b);
			return pa->is_const == pb->is_const && typesEqual(pa->inner, pb->inner);
		}
		case ResolvedTypeKind::SLICE: {
			const auto* sa = static_cast<const SliceResolvedType*>(a);
			const auto* sb = static_cast<const SliceResolvedType*>(b);
			return sa->is_const == sb->is_const && typesEqual(sa->element_type, sb->element_type);
		}
		case ResolvedTypeKind::NULLABLE: {
			const auto* na = static_cast<const NullableResolvedType*>(a);
			const auto* nb = static_cast<const NullableResolvedType*>(b);
			return typesEqual(na->inner, nb->inner);
		}
		// STRUCT/ENUM/UNION: canonical instances make a == b definitive.
		default: return false;
	}
}
