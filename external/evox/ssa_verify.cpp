#include "ssa_ir.h"

#include <stdio.h>
#include <string.h>

namespace {

struct VerifyContext {
	const SsaModule& mod;
	const SsaFunction& fn;
	ex_host* host;
	bool ok = true;

	// Track which instructions have been defined so far in the current lexical scope stack.
	// In Structured SSA, a value dominates a use iff it is defined earlier in the same block
	// or in an enclosing ancestor block before the nested region.
	ExpArray<u8> defined;

	struct RegionFrame {
		SsaOp kind; // IF, LOOP, or BLOCK
		SsaVal region_val;
		SsaBlockId body_block; // for LOOP (to check CONTINUE param types)
	};
	ExpArray<RegionFrame> region_stack;

	VerifyContext(const SsaModule& mod, const SsaFunction& fn, ex_host* host)
		: mod(mod)
		, fn(fn)
		, host(host)
		, defined(mod.arena)
		, region_stack(mod.arena) {
		for (i32 i = 0; i < fn.insts.size(); ++i) defined.push(0);
	}

	void fail(const char* msg, u32 id = 0) {
		ok = false;
		if (host && host->print) {
			char buf[256];
			int n = snprintf(buf, sizeof(buf), "[SSA verify] %.*s: %s (id=%u)\n",
				(int)fn.name.length, fn.name.begin ? fn.name.begin : "<anon>", msg, id);
			if (n > 0) host->print(host->diagnostics_userdata, {buf, (i64)n});
		}
	}

	bool checkType(SsaTypeId tid, u32 inst_id) {
		if (tid >= (SsaTypeId)mod.types.size()) {
			fail("invalid type id", inst_id);
			return false;
		}
		return true;
	}

	bool checkVal(SsaVal v, u32 user_id) {
		if (v == SSA_INVALID_VAL || v >= (SsaVal)fn.insts.size()) {
			fail("invalid operand value id", user_id);
			return false;
		}
		if (!defined[(i32)v]) {
			fail("use of value not dominating use site", user_id);
			return false;
		}
		if (fn.insts[(i32)v].op == SsaOp::NOP) {
			fail("use of NOP instruction as operand", user_id);
			return false;
		}
		return true;
	}

	bool typesStructurallyEqual(SsaTypeId a, SsaTypeId b) const {
		if (a == b) return true;
		if (a >= (SsaTypeId)mod.types.size() || b >= (SsaTypeId)mod.types.size()) return false;
		const SsaType& ta = mod.getType(a);
		const SsaType& tb = mod.getType(b);
		if (ta.kind != tb.kind || ta.byte_size != tb.byte_size || ta.alignment != tb.alignment) return false;
		if (ta.kind == SsaTypeKind::SLICE) {
			return typesStructurallyEqual(ta.element_type, tb.element_type);
		}
		if (ta.kind == SsaTypeKind::AGGREGATE) {
			if (ta.element_count != tb.element_count || ta.field_count != tb.field_count) return false;
			if (ta.element_count > 0 && !typesStructurallyEqual(ta.element_type, tb.element_type)) return false;
			for (u32 i = 0; i < ta.field_count; ++i) {
				const SsaFieldLayout& fa = mod.fields[(i32)(ta.field_start + i)];
				const SsaFieldLayout& fb = mod.fields[(i32)(tb.field_start + i)];
				if (fa.offset != fb.offset || !typesStructurallyEqual(fa.type, fb.type)) return false;
			}
			return true;
		}
		return true;
	}

	bool checkTypesEqual(SsaTypeId a, SsaTypeId b, const char* msg, u32 inst_id) {
		if (typesStructurallyEqual(a, b)) return true;
		const SsaType& ta = mod.getType(a);
		const SsaType& tb = mod.getType(b);
		char buf[128];
		snprintf(buf, sizeof(buf), "%s (a=t%u kind=%u sz=%u, b=t%u kind=%u sz=%u)",
			msg, a, (u32)ta.kind, ta.byte_size, b, (u32)tb.kind, tb.byte_size);
		fail(buf, inst_id);
		return false;
	}

	void verifyBlock(SsaBlockId bid, SsaVal owner_region) {
		if (bid == SSA_INVALID_BLOCK || bid >= (SsaBlockId)fn.blocks.size()) {
			fail("invalid block id", bid);
			return;
		}
		const SsaBlock& blk = fn.blocks[(i32)bid];
		if (blk.owner_region != owner_region) {
			fail("block owner_region mismatch", bid);
		}

		// Record values defined in this block so we can clear them on exit (lexical scoping).
		ExpArray<SsaVal> scope_defs(mod.arena);

		// Define block parameters first.
		for (i32 i = 0; i < blk.params.size(); ++i) {
			SsaVal pid = blk.params[i];
			if (pid >= (SsaVal)fn.insts.size()) {
				fail("invalid param id", pid);
				continue;
			}
			const SsaInst& pi = fn.insts[(i32)pid];
			if (pi.op != SsaOp::PARAM || pi.block != bid) {
				fail("non-PARAM in block params", pid);
			}
			checkType(pi.type, pid);
			defined[(i32)pid] = 1;
			scope_defs.push(pid);
		}

		bool saw_terminator = false;
		for (i32 i = 0; i < blk.insts.size(); ++i) {
			SsaVal id = blk.insts[i];
			if (id >= (SsaVal)fn.insts.size()) {
				fail("invalid inst id in block", id);
				continue;
			}
			const SsaInst& inst = fn.insts[(i32)id];
			if (inst.op == SsaOp::NOP) continue;

			if (saw_terminator) {
				fail("instruction after block terminator", id);
				break;
			}
			if (inst.block != bid) {
				fail("instruction block back-pointer mismatch", id);
			}
			checkType(inst.type, id);

			verifyInst(id, inst, bid);

			if (ssaOpIsTerminator(inst.op)) {
				saw_terminator = true;
			}

			defined[(i32)id] = 1;
			scope_defs.push(id);
		}

		if (!saw_terminator) {
			fail("block missing terminator", bid);
		}

		for (i32 i = 0; i < scope_defs.size(); ++i) {
			defined[(i32)scope_defs[i]] = 0;
		}
	}

	void verifyInst(SsaVal id, const SsaInst& inst, SsaBlockId bid) {
		(void)bid;
		switch (inst.op) {
			case SsaOp::NOP:
			case SsaOp::PARAM:
				fail("unexpected PARAM in block body", id);
				break;

			case SsaOp::CONST_INT:
			case SsaOp::CONST_FLOAT:
			case SsaOp::CONST_BOOL:
			case SsaOp::CONST_ZERO:
			case SsaOp::CONST_BYTES:
			case SsaOp::CONST_STRING:
			case SsaOp::CONST_FUNC:
			case SsaOp::GLOBAL_PTR:
			case SsaOp::CONST_PTR:
			case SsaOp::YIELD:
			case SsaOp::UNREACHABLE:
				break;

			case SsaOp::ALLOCA:
				checkType(inst.aux_u32, id);
				if (inst.type != SSA_TYPE_PTR) fail("ALLOCA must return PTR", id);
				break;

			case SsaOp::PTR_OFFSET:
				if (checkVal(inst.op0, id) && fn.insts[(i32)inst.op0].type != SSA_TYPE_PTR) {
					fail("PTR_OFFSET op0 must be PTR", id);
				}
				if (inst.type != SSA_TYPE_PTR) fail("PTR_OFFSET must return PTR", id);
				break;

			case SsaOp::INDEX_PTR:
				if (checkVal(inst.op0, id) && fn.insts[(i32)inst.op0].type != SSA_TYPE_PTR) {
					fail("INDEX_PTR op0 must be PTR", id);
				}
				if (checkVal(inst.op1, id) && !ssaTypeIsInt(mod.getType(fn.insts[(i32)inst.op1].type).kind)) {
					fail("INDEX_PTR op1 must be integer", id);
				}
				if (inst.type != SSA_TYPE_PTR) fail("INDEX_PTR must return PTR", id);
				break;

			case SsaOp::LOAD:
				if (checkVal(inst.op0, id) && fn.insts[(i32)inst.op0].type != SSA_TYPE_PTR) {
					fail("LOAD op0 must be PTR", id);
				}
				break;

			case SsaOp::STORE:
				if (checkVal(inst.op0, id) && fn.insts[(i32)inst.op0].type != SSA_TYPE_PTR) {
					fail("STORE op0 must be PTR", id);
				}
				checkVal(inst.op1, id);
				break;

			case SsaOp::MEMCPY:
				if (checkVal(inst.op0, id) && fn.insts[(i32)inst.op0].type != SSA_TYPE_PTR) {
					fail("MEMCPY dst must be PTR", id);
				}
				if (checkVal(inst.op1, id) && fn.insts[(i32)inst.op1].type != SSA_TYPE_PTR) {
					fail("MEMCPY src must be PTR", id);
				}
				break;

			case SsaOp::MEMZERO:
				if (checkVal(inst.op0, id) && fn.insts[(i32)inst.op0].type != SSA_TYPE_PTR) {
					fail("MEMZERO dst must be PTR", id);
				}
				break;

			case SsaOp::EXTRACT:
				checkVal(inst.op0, id);
				break;

			case SsaOp::INSERT:
				checkVal(inst.op0, id);
				checkVal(inst.op1, id);
				break;

			case SsaOp::ADD:
			case SsaOp::SUB:
			case SsaOp::MUL:
			case SsaOp::DIV:
			case SsaOp::MOD:
			case SsaOp::BIT_AND:
			case SsaOp::BIT_OR:
			case SsaOp::BIT_XOR:
				if (checkVal(inst.op0, id) && checkVal(inst.op1, id)) {
					checkTypesEqual(fn.insts[(i32)inst.op0].type, fn.insts[(i32)inst.op1].type, "binary operand type mismatch", id);
					checkTypesEqual(inst.type, fn.insts[(i32)inst.op0].type, "binary result type mismatch", id);
				}
				break;

			case SsaOp::SHL:
			case SsaOp::SHR:
				if (checkVal(inst.op0, id) && checkVal(inst.op1, id)) {
					checkTypesEqual(inst.type, fn.insts[(i32)inst.op0].type, "shift result type mismatch", id);
					if (!ssaTypeIsInt(mod.getType(fn.insts[(i32)inst.op1].type).kind)) {
						fail("shift count must be integer", id);
					}
				}
				break;

			case SsaOp::NEG:
			case SsaOp::SQRT:
			case SsaOp::NOT:
			case SsaOp::BIT_NOT:
				if (checkVal(inst.op0, id)) {
					checkTypesEqual(inst.type, fn.insts[(i32)inst.op0].type, "unary result type mismatch", id);
				}
				break;

			case SsaOp::EQ:
			case SsaOp::NE:
			case SsaOp::LT:
			case SsaOp::LE:
			case SsaOp::GT:
			case SsaOp::GE:
				if (checkVal(inst.op0, id) && checkVal(inst.op1, id)) {
					checkTypesEqual(fn.insts[(i32)inst.op0].type, fn.insts[(i32)inst.op1].type, "compare operand type mismatch", id);
				}
				if (inst.type != SSA_TYPE_BOOL) fail("comparison must return BOOL", id);
				break;

			case SsaOp::CAST:
				checkVal(inst.op0, id);
				break;

			case SsaOp::SELECT:
				if (checkVal(inst.op0, id) && fn.insts[(i32)inst.op0].type != SSA_TYPE_BOOL) {
					fail("SELECT condition must be BOOL", id);
				}
				if (checkVal(inst.op1, id) && checkVal(inst.op2, id)) {
					checkTypesEqual(fn.insts[(i32)inst.op1].type, fn.insts[(i32)inst.op2].type, "SELECT arms type mismatch", id);
					checkTypesEqual(inst.type, fn.insts[(i32)inst.op1].type, "SELECT result type mismatch", id);
				}
				break;

			case SsaOp::BOUNDS_CHECK:
				if (checkVal(inst.op0, id) && !ssaTypeIsInt(mod.getType(fn.insts[(i32)inst.op0].type).kind)) {
					fail("BOUNDS_CHECK index must be integer", id);
				}
				break;

			case SsaOp::SLICE_MAKE:
				if (checkVal(inst.op0, id) && fn.insts[(i32)inst.op0].type != SSA_TYPE_PTR) {
					fail("SLICE_MAKE base must be PTR", id);
				}
				if (checkVal(inst.op1, id) && fn.insts[(i32)inst.op1].type != SSA_TYPE_I64) {
					fail("SLICE_MAKE len must be I64", id);
				}
				break;

			case SsaOp::SLICE_SUB:
				checkVal(inst.op0, id);
				if (inst.op1 != SSA_INVALID_VAL) checkVal(inst.op1, id);
				if (inst.op2 != SSA_INVALID_VAL) checkVal(inst.op2, id);
				break;

			case SsaOp::SLICE_PTR:
				if (checkVal(inst.op0, id) && mod.getType(fn.insts[(i32)inst.op0].type).kind != SsaTypeKind::SLICE) {
					fail("SLICE_PTR op0 must be SLICE", id);
				}
				if (checkVal(inst.op1, id) && !ssaTypeIsInt(mod.getType(fn.insts[(i32)inst.op1].type).kind)) {
					fail("SLICE_PTR index must be integer", id);
				}
				if (inst.type != SSA_TYPE_PTR) fail("SLICE_PTR must return PTR", id);
				break;

			case SsaOp::SLICE_LEN:
				if (checkVal(inst.op0, id) && mod.getType(fn.insts[(i32)inst.op0].type).kind != SsaTypeKind::SLICE) {
					fail("SLICE_LEN op0 must be SLICE", id);
				}
				if (inst.type != SSA_TYPE_I64) fail("SLICE_LEN must return I64", id);
				break;

			case SsaOp::SLICE_EQ:
				checkVal(inst.op0, id);
				checkVal(inst.op1, id);
				if (inst.type != SSA_TYPE_BOOL) fail("SLICE_EQ must return BOOL", id);
				break;

			case SsaOp::CALL_DIRECT: {
				if (inst.aux_u32 >= (u32)mod.functions.size() || !mod.functions[(i32)inst.aux_u32]) {
					fail("CALL_DIRECT target function index out of range", id);
				} else {
					const SsaFunction& callee = *mod.functions[(i32)inst.aux_u32];
					if (inst.extra_count != (u32)callee.param_types.size()) {
						fail("CALL_DIRECT argument count mismatch", id);
					} else {
						for (u32 i = 0; i < inst.extra_count; ++i) {
							SsaVal arg = fn.extra_vals[(i32)(inst.extra_start + i)];
							if (checkVal(arg, id)) {
								checkTypesEqual(fn.insts[(i32)arg].type, callee.param_types[(i32)i], "CALL_DIRECT argument type mismatch", id);
							}
						}
					}
					checkTypesEqual(inst.type, callee.return_type, "CALL_DIRECT return type mismatch", id);
				}
				break;
			}

			case SsaOp::CALL_INDIRECT:
				checkVal(inst.op0, id);
				for (u32 i = 0; i < inst.extra_count; ++i) {
					checkVal(fn.extra_vals[(i32)(inst.extra_start + i)], id);
				}
				break;

			case SsaOp::PANIC:
				checkVal(inst.op0, id);
				break;

			case SsaOp::IF: {
				if (checkVal(inst.op0, id) && fn.insts[(i32)inst.op0].type != SSA_TYPE_BOOL) {
					fail("IF condition must be BOOL", id);
				}
				if (inst.result_count > 0 && inst.blocks.block1 == SSA_INVALID_BLOCK) {
					fail("IF with results must have else_block", id);
				}
				if ((u64)inst.result_start + inst.result_count > (u64)fn.region_result_types.size()) {
					fail("IF region_result_types out of range", id);
				}
				region_stack.push({SsaOp::IF, id, SSA_INVALID_BLOCK});
				verifyBlock(inst.blocks.block0, id);
				if (inst.blocks.block1 != SSA_INVALID_BLOCK) {
					verifyBlock(inst.blocks.block1, id);
				}
				region_stack.pop_back();
				break;
			}

			case SsaOp::LOOP: {
				SsaBlockId body_id = inst.blocks.block0;
				if (body_id == SSA_INVALID_BLOCK || body_id >= (SsaBlockId)fn.blocks.size()) {
					fail("LOOP missing body block", id);
					break;
				}
				if ((u64)inst.result_start + inst.result_count > (u64)fn.region_result_types.size()) {
					fail("LOOP region_result_types out of range", id);
				}
				const SsaBlock& body = fn.blocks[(i32)body_id];
				if ((u32)body.params.size() != inst.extra_count) {
					fail("LOOP init count != body param count", id);
				} else {
					for (u32 i = 0; i < inst.extra_count; ++i) {
						SsaVal init_v = fn.extra_vals[(i32)(inst.extra_start + i)];
						if (checkVal(init_v, id)) {
							checkTypesEqual(fn.insts[(i32)init_v].type, fn.insts[(i32)body.params[(i32)i]].type, "LOOP init/param type mismatch", id);
						}
					}
				}
				region_stack.push({SsaOp::LOOP, id, body_id});
				verifyBlock(body_id, id);
				region_stack.pop_back();
				break;
			}

			case SsaOp::BLOCK: {
				if ((u64)inst.result_start + inst.result_count > (u64)fn.region_result_types.size()) {
					fail("BLOCK region_result_types out of range", id);
				}
				region_stack.push({SsaOp::BLOCK, id, inst.blocks.block0});
				verifyBlock(inst.blocks.block0, id);
				region_stack.pop_back();
				break;
			}

			case SsaOp::REGION_RESULT: {
				if (checkVal(inst.op0, id)) {
					const SsaInst& reg = fn.insts[(i32)inst.op0];
					if (!ssaOpIsRegion(reg.op)) {
						fail("REGION_RESULT op0 must be IF/LOOP/BLOCK", id);
					} else if (inst.aux_u32 >= reg.result_count) {
						fail("REGION_RESULT index out of range", id);
					} else {
						SsaTypeId expected = fn.region_result_types[(i32)(reg.result_start + inst.aux_u32)];
						checkTypesEqual(inst.type, expected, "REGION_RESULT type mismatch", id);
					}
				}
				break;
			}

			case SsaOp::YIELD_BLOCK: {
				if (region_stack.empty()) {
					fail("YIELD_BLOCK outside region", id);
					break;
				}
				const RegionFrame& top = region_stack.back();
				if (top.kind == SsaOp::LOOP) {
					fail("LOOP body must terminate with CONTINUE/BREAK/RETURN/UNREACHABLE, not YIELD_BLOCK", id);
					break;
				}
				const SsaInst& reg = fn.insts[(i32)top.region_val];
				if (inst.extra_count != reg.result_count) {
					fail("YIELD_BLOCK arity mismatch", id);
				} else {
					for (u32 i = 0; i < inst.extra_count; ++i) {
						SsaVal v = fn.extra_vals[(i32)(inst.extra_start + i)];
						if (checkVal(v, id)) {
							SsaTypeId expected = fn.region_result_types[(i32)(reg.result_start + i)];
							checkTypesEqual(fn.insts[(i32)v].type, expected, "YIELD_BLOCK result type mismatch", id);
						}
					}
				}
				break;
			}

			case SsaOp::BREAK: {
				// Find the `depth`-th enclosing LOOP or BLOCK.
				u32 depth = inst.aux_u32;
				i32 found = -1;
				for (i32 k = region_stack.size() - 1; k >= 0; --k) {
					if (region_stack[k].kind == SsaOp::LOOP || region_stack[k].kind == SsaOp::BLOCK) {
						if (depth == 0) { found = k; break; }
						--depth;
					}
				}
				if (found < 0) {
					fail("BREAK depth out of range", id);
					break;
				}
				const SsaInst& target_reg = fn.insts[(i32)region_stack[found].region_val];
				if (inst.extra_count != target_reg.result_count) {
					fail("BREAK arity mismatch with target region results", id);
				} else {
					for (u32 i = 0; i < inst.extra_count; ++i) {
						SsaVal v = fn.extra_vals[(i32)(inst.extra_start + i)];
						if (checkVal(v, id)) {
							SsaTypeId expected = fn.region_result_types[(i32)(target_reg.result_start + i)];
							checkTypesEqual(fn.insts[(i32)v].type, expected, "BREAK result type mismatch", id);
						}
					}
				}
				break;
			}

			case SsaOp::CONTINUE: {
				u32 depth = inst.aux_u32;
				i32 found = -1;
				for (i32 k = region_stack.size() - 1; k >= 0; --k) {
					if (region_stack[k].kind == SsaOp::LOOP) {
						if (depth == 0) { found = k; break; }
						--depth;
					}
				}
				if (found < 0) {
					fail("CONTINUE depth out of range", id);
					break;
				}
				const SsaBlock& body = fn.blocks[(i32)region_stack[found].body_block];
				if (inst.extra_count != (u32)body.params.size()) {
					fail("CONTINUE arity != LOOP param count", id);
				} else {
					for (u32 i = 0; i < inst.extra_count; ++i) {
						SsaVal v = fn.extra_vals[(i32)(inst.extra_start + i)];
						if (checkVal(v, id)) {
							checkTypesEqual(fn.insts[(i32)v].type, fn.insts[(i32)body.params[(i32)i]].type, "CONTINUE param type mismatch", id);
						}
					}
				}
				break;
			}

			case SsaOp::RETURN: {
				if (fn.return_type == SSA_TYPE_VOID) {
					if (inst.op0 != SSA_INVALID_VAL) fail("void function RETURN has value", id);
				} else {
					if (checkVal(inst.op0, id)) {
						checkTypesEqual(fn.insts[(i32)inst.op0].type, fn.return_type, "RETURN type mismatch", id);
					}
				}
				break;
			}
		}
	}
};

const char* ssaOpName(SsaOp op) {
	switch (op) {
		case SsaOp::NOP: return "nop";
		case SsaOp::PARAM: return "param";
		case SsaOp::CONST_INT: return "const_int";
		case SsaOp::CONST_FLOAT: return "const_float";
		case SsaOp::CONST_BOOL: return "const_bool";
		case SsaOp::CONST_ZERO: return "const_zero";
		case SsaOp::CONST_BYTES: return "const_bytes";
		case SsaOp::CONST_STRING: return "const_string";
		case SsaOp::CONST_FUNC: return "const_func";
		case SsaOp::ALLOCA: return "alloca";
		case SsaOp::GLOBAL_PTR: return "global_ptr";
		case SsaOp::CONST_PTR: return "const_ptr";
		case SsaOp::PTR_OFFSET: return "ptr_offset";
		case SsaOp::INDEX_PTR: return "index_ptr";
		case SsaOp::LOAD: return "load";
		case SsaOp::STORE: return "store";
		case SsaOp::MEMCPY: return "memcpy";
		case SsaOp::MEMZERO: return "memzero";
		case SsaOp::EXTRACT: return "extract";
		case SsaOp::INSERT: return "insert";
		case SsaOp::ADD: return "add";
		case SsaOp::SUB: return "sub";
		case SsaOp::MUL: return "mul";
		case SsaOp::DIV: return "div";
		case SsaOp::MOD: return "mod";
		case SsaOp::NEG: return "neg";
		case SsaOp::SQRT: return "sqrt";
		case SsaOp::NOT: return "not";
		case SsaOp::BIT_AND: return "bit_and";
		case SsaOp::BIT_OR: return "bit_or";
		case SsaOp::BIT_XOR: return "bit_xor";
		case SsaOp::BIT_NOT: return "bit_not";
		case SsaOp::SHL: return "shl";
		case SsaOp::SHR: return "shr";
		case SsaOp::EQ: return "eq";
		case SsaOp::NE: return "ne";
		case SsaOp::LT: return "lt";
		case SsaOp::LE: return "le";
		case SsaOp::GT: return "gt";
		case SsaOp::GE: return "ge";
		case SsaOp::CAST: return "cast";
		case SsaOp::SELECT: return "select";
		case SsaOp::BOUNDS_CHECK: return "bounds_check";
		case SsaOp::SLICE_MAKE: return "slice_make";
		case SsaOp::SLICE_SUB: return "slice_sub";
		case SsaOp::SLICE_PTR: return "slice_ptr";
		case SsaOp::SLICE_LEN: return "slice_len";
		case SsaOp::SLICE_EQ: return "slice_eq";
		case SsaOp::CALL_DIRECT: return "call";
		case SsaOp::CALL_INDIRECT: return "call_indirect";
		case SsaOp::YIELD: return "yield";
		case SsaOp::PANIC: return "panic";
		case SsaOp::IF: return "if";
		case SsaOp::LOOP: return "loop";
		case SsaOp::BLOCK: return "block";
		case SsaOp::REGION_RESULT: return "region_result";
		case SsaOp::YIELD_BLOCK: return "yield_block";
		case SsaOp::BREAK: return "break";
		case SsaOp::CONTINUE: return "continue";
		case SsaOp::RETURN: return "return";
		case SsaOp::UNREACHABLE: return "unreachable";
	}
	return "?";
}

void dumpBlock(const SsaModule& mod, const SsaFunction& fn, SsaBlockId bid, int indent, ex_print_fn print_fn, void* userdata) {
	auto emit = [&](const char* s) {
		print_fn(userdata, {s, (i64)strlen(s)});
	};
	auto emitIndent = [&](int n) {
		for (int i = 0; i < n; ++i) emit("  ");
	};
	const SsaBlock& blk = fn.blocks[(i32)bid];
	char buf[256];
	for (i32 i = 0; i < blk.params.size(); ++i) {
		SsaVal pid = blk.params[i];
		emitIndent(indent);
		snprintf(buf, sizeof(buf), "%%v%u = param #%u (t%u)\n", pid, fn.insts[(i32)pid].aux_u32, fn.insts[(i32)pid].type);
		emit(buf);
	}
	for (i32 i = 0; i < blk.insts.size(); ++i) {
		SsaVal id = blk.insts[i];
		const SsaInst& inst = fn.insts[(i32)id];
		if (inst.op == SsaOp::NOP) continue;
		emitIndent(indent);
		if (inst.type != SSA_TYPE_VOID) {
			snprintf(buf, sizeof(buf), "%%v%u:t%u = %s", id, inst.type, ssaOpName(inst.op));
		} else {
			snprintf(buf, sizeof(buf), "%s", ssaOpName(inst.op));
		}
		emit(buf);
		if (inst.op0 != SSA_INVALID_VAL) { snprintf(buf, sizeof(buf), " %%v%u", inst.op0); emit(buf); }
		if (inst.op1 != SSA_INVALID_VAL) { snprintf(buf, sizeof(buf), ", %%v%u", inst.op1); emit(buf); }
		if (inst.op2 != SSA_INVALID_VAL) { snprintf(buf, sizeof(buf), ", %%v%u", inst.op2); emit(buf); }
		if (inst.op == SsaOp::CONST_INT) { snprintf(buf, sizeof(buf), " %llu", (unsigned long long)inst.imm_u64); emit(buf); }
		if (inst.op == SsaOp::IF) {
			emit(" {\n");
			dumpBlock(mod, fn, inst.blocks.block0, indent + 1, print_fn, userdata);
			if (inst.blocks.block1 != SSA_INVALID_BLOCK) {
				emitIndent(indent); emit("} else {\n");
				dumpBlock(mod, fn, inst.blocks.block1, indent + 1, print_fn, userdata);
			}
			emitIndent(indent); emit("}\n");
		} else if (inst.op == SsaOp::LOOP || inst.op == SsaOp::BLOCK) {
			emit(" {\n");
			dumpBlock(mod, fn, inst.blocks.block0, indent + 1, print_fn, userdata);
			emitIndent(indent); emit("}\n");
		} else {
			emit("\n");
		}
	}
}

} // namespace

bool ssaVerifyFunction(const SsaModule& mod, const SsaFunction& fn, ex_host* host) {
	if (!fn.has_body) return true;
	VerifyContext ctx(mod, fn, host);
	ctx.verifyBlock(fn.entry_block, SSA_INVALID_VAL);
	return ctx.ok;
}

bool ssaVerifyModule(const SsaModule& mod, ex_host* host) {
	bool ok = true;
	for (i32 i = 0; i < mod.functions.size(); ++i) {
		if (mod.functions[i] && !ssaVerifyFunction(mod, *mod.functions[i], host)) {
			ok = false;
		}
	}
	return ok;
}

void ssaDumpFunction(const SsaModule& mod, const SsaFunction& fn, ex_print_fn print_fn, void* userdata) {
	if (!print_fn || !fn.has_body) return;
	char buf[256];
	snprintf(buf, sizeof(buf), "fn %.*s() -> t%u {\n",
		(int)fn.name.length, fn.name.begin ? fn.name.begin : "<anon>", fn.return_type);
	print_fn(userdata, {buf, (i64)strlen(buf)});
	dumpBlock(mod, fn, fn.entry_block, 1, print_fn, userdata);
	print_fn(userdata, {"}\n", 2});
}
