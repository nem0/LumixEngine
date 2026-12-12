#pragma once

#include "capi.h"
#include "expressions.h"
#include "resolved_types.h"
#include "statements.h"
#include "utils.h"

struct Unit;

inline u32 alignTo(u32 offset, u32 alignment) {
	EX_ASSERT(alignment > 0);
	return (offset + alignment - 1) & ~(alignment - 1);
}

u32 typeByteSize(const ResolvedType& type);
bool isTypeFactory(const FunctionExpression& function);
u32 typeAlignment(const ResolvedType& type);
u32 structFieldOffset(const StructResolvedType& type, i32 field_index);
void cacheStructFieldOffsets(StructResolvedType& st);
ex_type_kind toExTypeKind(ResolvedTypeKind kind);
bool typesEqual(const ResolvedType* a, const ResolvedType* b);
const char* primitiveTypeName(ResolvedTypeKind kind);
i64 typeKindIndex(ResolvedTypeKind kind);

struct Symbol {
	enum CheckState {
		UNCHECKED,
		CHECKING, // re-entry here means a definition cycle
		FAILED,
		CHECKED,
	};

	ex_symbol_kind kind;
	CheckState check_state = UNCHECKED;
	ex_string_view name; // as written in unit
	Token token = {};
	// Syntax-level type annotation. This preserves aliases and unresolved names
	// exactly as written; semantic resolution converts to resolved_type later.
	Expression* type_expr = nullptr;
	// Canonical semantic type of the symbol.
	// For struct/enum/fn type declarations this is MetaType { inner = actual type }.
	// For value symbols this is the value's type directly.
	ResolvedType* resolved_type = nullptr;
	// Symbols bind names to expressions. Top-level `fn`, `struct`, and `enum`
	// syntax should eventually desugar to COMPTIME symbols with expression values.
	Expression* expression = nullptr; // expression used to initialize the symbol
	// Storage location in the global data segment. The checker points identifier
	// expressions at this slot (see symbolHasGlobalStorage); its values are filled
	// in by the IR compiler's global layout pass before function bodies compile.
	StorageSlot slot;
	// Folded compile-time value for COMPTIME value symbols, laid out exactly as the
	// runtime memory representation of `resolved_type` (see typeByteSize / struct
	// field ordering). Set by the checker when the initializer could be fully
	// evaluated at compile time; the bytecode compiler emits these bytes inline at
	// each use site so the symbol needs no runtime slot. Null when folding was not
	// possible, in which case uses fall back to compiling the initializer expression.
	u8* comptime_bytes = nullptr;
	u32 comptime_byte_size = 0;
	ComptimeValue comptime_value;
};

// True when the symbol occupies runtime storage in the global data segment.
// The checker uses this to decide whether an identifier gets a slot pointer;
// The IR compiler's global layout pass must lay out exactly these symbols.
//
// Comptime symbols are excluded: they are compile-time constants and are
// materialized inline at each use site (folded to a value), so they never
// occupy a runtime global slot nor need a global-init store.
inline bool symbolHasGlobalStorage(const Symbol& sym) {
	return sym.expression
		&& sym.kind != EX_SYM_KIND_COMPTIME
		&& (!sym.resolved_type || sym.resolved_type->kind != ResolvedTypeKind::META)
		&& sym.expression->kind != Expression::FUNCTION
		&& sym.expression->kind != Expression::STRUCT
		&& sym.expression->kind != Expression::ENUM;
}

struct Import {
	ex_string_view path = {};
	ex_string_view alias = {}; // empty when imported without `as`
	Unit* unit = nullptr; // cached resolved unit pointer, set during import resolution
};

// Returns the symbol name used to store an operator overload, e.g. Token::PLUS -> "+".
// Operator names are non-identifier strings, so they cannot collide with user symbols.
// Returns nullptr for non-overloadable tokens.
inline const char* operatorSymbolName(Token::Type op) {
	switch (op) {
		case Token::PLUS:         return "+";
		case Token::MINUS:        return "-";
		case Token::STAR:         return "*";
		case Token::SLASH:        return "/";
		case Token::PERCENT:      return "%";
		case Token::EQUAL_EQUAL:  return "==";
		case Token::BANG_EQUAL:   return "!=";
		case Token::LT:           return "<";
		case Token::LT_EQUAL:     return "<=";
		case Token::GT:           return ">";
		case Token::GT_EQUAL:     return ">=";
		case Token::AMPERSAND:    return "&";
		case Token::PIPE:         return "|";
		case Token::CARET:        return "^";
		case Token::TILDE:        return "~";
		case Token::SHIFT_LEFT:   return "<<";
		case Token::SHIFT_RIGHT:  return ">>";
		default:                  return nullptr;
	}
}

// Returns the operator token for a symbol named by operatorSymbolName, or
// Token::ERROR if the name does not match any operator overload.
inline Token::Type tokenFromOperatorName(ex_string_view name) {
	struct Entry { const char* name; Token::Type token; };
	static constexpr Entry table[] = {
		{ "+",  Token::PLUS },
		{ "-",  Token::MINUS },
		{ "*",  Token::STAR },
		{ "/",  Token::SLASH },
		{ "%",  Token::PERCENT },
		{ "==", Token::EQUAL_EQUAL },
		{ "!=", Token::BANG_EQUAL },
		{ "<",  Token::LT },
		{ "<=", Token::LT_EQUAL },
		{ ">",  Token::GT },
		{ ">=", Token::GT_EQUAL },
		{ "&",  Token::AMPERSAND },
		{ "|",  Token::PIPE },
		{ "^",  Token::CARET },
		{ "~",  Token::TILDE },
		{ "<<", Token::SHIFT_LEFT },
		{ ">>", Token::SHIFT_RIGHT },
	};
	for (const Entry& e : table) {
		const char* p = name.begin;
		const char* q = e.name;
		const char* end = p + name.length;
		while (p != end && *q && *p == *q) { ++p; ++q; }
		if (p == end && *q == '\0') return e.token;
	}
	return Token::ERROR;
}

inline bool isOperatorSymbol(ex_string_view name) {
	return tokenFromOperatorName(name) != Token::ERROR;
}

struct Unit {
	Unit(ex_string_view path, ex_arena& module_arena, ex_module* owner)
		: module(owner)
		, arena(module_arena)
		, symbols(module_arena)
		, imports(module_arena)
		, native_symbols(module_arena)
		, anonymous_functions(module_arena)
		, path(path) {}

	enum ImportState { IMPORT_PENDING, IMPORT_RESOLVING, IMPORT_DONE };
	ImportState import_state = IMPORT_PENDING;

	ex_module* module;
	ex_string_view path;
	ex_arena& arena;

	ExpArray<Symbol> symbols;

	// Returns the first symbol named `name`, or nullptr. Symbols are only ever appended, so a hash index
	// over them (open addressing, indices into `symbols`) is brought up to date lazily on each lookup.
	Symbol* findSymbol(ex_string_view name);
	static u32 hashName(ex_string_view name);
	void syncSymbolIndex();

	i32* symbol_table = nullptr;
	u32 symbol_table_capacity = 0;
	i32 symbols_indexed = 0;

	ExpArray<Import> imports;
	ExpArray<Symbol*> native_symbols;
	// Function literals not owned by a top-level symbol. They still need
	// bytecode slots so function values can refer to them at runtime.
	ExpArray<FunctionExpression*> anonymous_functions;
};

struct ex_module {
	ex_module(ex_host* host);

	ex_host* host;
	ex_arena& arena;
	SourceLocTable src_locs;
	ExpArray<Unit> units;
	ExpArray<UnionResolvedType*> union_types;
	// Bytecode function indices handed out so far; 0 is the null-function trap. The checker
	// numbers a function when it becomes a compile-time value, lowering numbers the rest.
	u32 function_count = 1;
	// One canonical instance per primitive kind, indexed by ResolvedTypeKind::Kind.
	// Pointer equality suffices for primitives; use typesEqual() for compound types.
	ResolvedType primitives[(i32)ResolvedTypeKind::META];
	EnumExpression type_kind_decl;
	EnumResolvedType type_kind;
};

// Returns the integer discriminant of enum member `index`, matching runtime
// semantics: implicit members use their index, explicit members their evaluated
// constant. Values are cached on the enum expression by the checker after
// typechecking; falls back to `index` when the cache is unavailable.
u64 enumMemberValue(const EnumResolvedType& en, i32 index);
