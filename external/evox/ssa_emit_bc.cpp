#include "ssa_ir.h"
#include "arena.h"
#include "bytecode.h"
#include <string.h>

namespace {

ex_type_kind ssaTypeToExKind(SsaTypeKind k) {
	switch (k) {
		case SsaTypeKind::VOID: return EX_TYPE_VOID;
		case SsaTypeKind::BOOL: return EX_TYPE_BOOL;
		case SsaTypeKind::I8: return EX_TYPE_I8;
		case SsaTypeKind::I16: return EX_TYPE_I16;
		case SsaTypeKind::I32: return EX_TYPE_I32;
		case SsaTypeKind::I64: return EX_TYPE_I64;
		case SsaTypeKind::U8: return EX_TYPE_U8;
		case SsaTypeKind::U16: return EX_TYPE_U16;
		case SsaTypeKind::U32: return EX_TYPE_U32;
		case SsaTypeKind::U64: return EX_TYPE_U64;
		case SsaTypeKind::F32: return EX_TYPE_F32;
		case SsaTypeKind::F64: return EX_TYPE_F64;
		case SsaTypeKind::PTR: return EX_TYPE_CPTR;
		case SsaTypeKind::SLICE: return EX_TYPE_SLICE;
		default: return EX_TYPE_INVALID;
	}
}

inline u32 alignUp(u32 v, u32 a) {
	return (v + a - 1u) & ~(a - 1u);
}

struct SsaWordArray {
	explicit SsaWordArray(ex_arena& arena)
		: arena(arena), source_map(arena) {}

	void pushU32(u32 v) {
		if (count + 4u > capacity) {
			u32 new_cap = capacity ? capacity * 2u : 256u;
			while (new_cap < count + 4u) new_cap *= 2u;
			u8* nd = (u8*)arena.allocate(arena.user_data, new_cap, 4);
			EX_ASSERT(nd);
			if (data) memcpy(nd, data, count);
			data = nd;
			capacity = new_cap;
		}
		memcpy(data + count, &v, 4u);
		count += 4u;
	}

	void pushI32(i32 v) { u32 u; memcpy(&u, &v, 4u); pushU32(u); }

	void pushU64(u64 v) {
		pushU32((u32)(v & 0xffffffffull));
		pushU32((u32)(v >> 32));
	}

	void recordSourceMap(SsaSourceLoc loc) {
		if (loc == SSA_INVALID_LOC) return;
		if (!source_map.empty() && source_map.back().code_offset == count) {
			source_map.back().location_index = loc;
			return;
		}
		ex_bytecode_source_map_entry e = {count, loc};
		source_map.push(e);
	}

	ex_arena& arena;
	u8* data = nullptr;
	u32 count = 0;
	u32 capacity = 0;
	ExpArray<ex_bytecode_source_map_entry> source_map;
};

struct BcEmitter {
	ex_host& host;
	ex_arena& scratch;
	const SsaModule& mod;
	ex_bytecode& bc;
	SsaWordArray code;

	const SsaFunction* fn = nullptr;
	ex_function_bc* fn_bc = nullptr;
	SsaSourceLoc cur_loc = SSA_INVALID_LOC;

	ExpArray<u32> val_slot;          // byte offset in frame (scalars always 4-byte aligned & < 1020)
	ExpArray<u32> alloca_slot;       // byte offset in frame
	ExpArray<u32> alloca_scope_begin;
	ExpArray<u8> alloca_needs_ptr;
	ExpArray<u8> skip_inst;
	struct IndexedFusion {
		SsaVal base_alloca = SSA_INVALID_VAL;
		SsaVal index_val = SSA_INVALID_VAL;
		u64 length = 0;
		u32 elem_size = 0;
	};
	ExpArray<IndexedFusion> indexed_fusion;
	ExpArray<u32> region_res_base;
	ExpArray<u32> region_res_slots;
	ExpArray<u32> call_arg_base;
	bool do_optimize = false;
	bool params_need_unpack = false;
	bool params_relocated = false;
	u32 params_raw_size = 0;
	u32 param_save_base = 0;
	ExpArray<u32> param_raw_offsets;

	u32 frame_cursor = 0;
	u32 scratch_base = 0xffffffffu;
	u32 call_window_base = 0;
	u32 max_frame_size = 0;

	struct JumpPatch {
		u32 offset;   // byte offset of the instruction word (for JUMP/JZ/JNZ) or i32 aux word (for J<cmp>)
		u8 kind;      // 0 = i32 rel byte offset at `offset`, 1 = EX_OP_JUMP s24 at `offset`, 2 = EX_OP_JZ/JNZ s16 at `offset`
	};

	struct ActiveRegion {
		SsaOp kind;
		SsaVal region_val;
		u32 loop_header_offset;
		SsaBlockId body_block;
		bool invert_loop = false;
		ExpArray<JumpPatch> break_patches;
		ExpArray<JumpPatch> continue_patches;
		ActiveRegion(ex_arena& a) : break_patches(a), continue_patches(a) {}
	};
	ExpArray<ActiveRegion*> active_regions;

	BcEmitter(ex_host& host, ex_arena& scratch, const SsaModule& mod, ex_bytecode& bc)
		: host(host)
		, scratch(scratch)
		, mod(mod)
		, bc(bc)
		, code(scratch)
		, val_slot(scratch)
		, alloca_slot(scratch)
		, alloca_scope_begin(scratch)
		, alloca_needs_ptr(scratch)
		, skip_inst(scratch)
		, indexed_fusion(scratch)
		, region_res_base(scratch)
		, region_res_slots(scratch)
		, call_arg_base(scratch)
		, param_raw_offsets(scratch)
		, active_regions(scratch) {}

	void emitWord(u32 w) {
		code.recordSourceMap(cur_loc);
		code.pushU32(w);
	}

	u8 regOf(SsaVal v) const {
		u32 off = val_slot[(i32)v];
		EX_ASSERT(off != 0xffffffffu && (off & 7u) == 0u && (off >> 3) < 256u);
		return (u8)(off >> 3);
	}

	u8 regOfOff(u32 off) const {
		EX_ASSERT((off & 7u) == 0u && (off >> 3) < 256u);
		return (u8)(off >> 3);
	}

	bool fitsInReg(u32 off) const {
		return off != 0xffffffffu && (off & 7u) == 0u && (off >> 3) < 256u;
	}

	u8 loadReg(SsaVal v, u32 scratch_idx) {
		u32 off = val_slot[(i32)v];
		if (fitsInReg(off)) return (u8)(off >> 3);
		u32 s = scratchSlot(scratch_idx * 8u);
		emitCopy(s, off, typeSize(fn->insts[(i32)v].type));
		return regOfOff(s);
	}

	u8 dstReg(u32 dst_off, u32 scratch_idx) const {
		if (fitsInReg(dst_off)) return (u8)(dst_off >> 3);
		return regOfOff(scratchSlot(scratch_idx * 8u));
	}

	void flushDst(u32 dst_off, u32 sz, u32 scratch_idx) {
		if (fitsInReg(dst_off)) return;
		emitCopy(dst_off, scratchSlot(scratch_idx * 8u), sz);
	}

	u32 typeSize(SsaTypeId tid) const {
		return mod.getType(tid).byte_size;
	}

	u32 slotAllocSize(SsaTypeId tid) const {
		u32 sz = typeSize(tid);
		if (sz == 0) return 0;
		return alignUp(sz, 8u);
	}

	bool usesAlignedDirectCallAbi(const SsaFunction& f) const {
		if (f.is_extern || !f.has_body) return false;
		u32 aligned = 0;
		for (i32 i = 0; i < f.param_types.size(); ++i) aligned += slotAllocSize(f.param_types[i]);
		return aligned <= 512u;
	}

	void emitParallelCopy(const u32* dsts, const u32* srcs, const u32* sizes, u32 count) {
		u32 pending_dst[64], pending_src[64], pending_sz[64];
		u32 n = 0;
		for (u32 i = 0; i < count; ++i) {
			if (dsts[i] == srcs[i] || sizes[i] == 0) continue;
			if (n < 64) {
				pending_dst[n] = dsts[i];
				pending_src[n] = srcs[i];
				pending_sz[n] = sizes[i];
				++n;
			} else {
				u32 stage = call_window_base;
				for (u32 k = 0; k < count; ++k) {
					emitCopy(stage, srcs[k], sizes[k]);
					stage += alignUp(sizes[k], 8u);
				}
				if (stage > max_frame_size) max_frame_size = stage;
				stage = call_window_base;
				for (u32 k = 0; k < count; ++k) {
					emitCopy(dsts[k], stage, sizes[k]);
					stage += alignUp(sizes[k], 8u);
				}
				return;
			}
		}
		auto overlaps = [](u32 a, u32 asz, u32 b, u32 bsz) -> bool {
			return a < b + bsz && b < a + asz;
		};
		while (n > 0) {
			i32 ready = -1;
			for (u32 i = 0; i < n; ++i) {
				bool blocked = false;
				for (u32 j = 0; j < n; ++j) {
					if (i != j && overlaps(pending_dst[i], pending_sz[i], pending_src[j], pending_sz[j])) {
						blocked = true;
						break;
					}
				}
				if (!blocked) { ready = (i32)i; break; }
			}
			if (ready >= 0) {
				emitCopy(pending_dst[ready], pending_src[ready], pending_sz[ready]);
				--n;
				pending_dst[ready] = pending_dst[n];
				pending_src[ready] = pending_src[n];
				pending_sz[ready] = pending_sz[n];
			} else {
				// Pure cycle: save pending_src[0] to call_window_base to break the cycle.
				u32 tmp = call_window_base;
				u32 tsz = pending_sz[0];
				emitCopy(tmp, pending_src[0], tsz);
				if (tmp + alignUp(tsz, 8u) > max_frame_size) max_frame_size = tmp + alignUp(tsz, 8u);
				u32 saved_src = pending_src[0];
				for (u32 j = 0; j < n; ++j) {
					if (pending_src[j] == saved_src && pending_sz[j] == tsz) {
						pending_src[j] = tmp;
					}
				}
			}
		}
	}

	u32 allocFrame(u32 size, u32 align = 8u) {
		if (size == 0) return frame_cursor;
		frame_cursor = alignUp(frame_cursor, align);
		u32 off = frame_cursor;
		frame_cursor += size;
		return off;
	}

	JumpPatch emitJumpPlaceholder() {
		u32 off = code.count;
		emitWord(EX_INSN_J(EX_OP_JUMP, 0));
		return {off, 1};
	}

	JumpPatch emitCondJumpPlaceholder(ex_op op, u8 reg) {
		emitWord(EX_INSN_ABC(op, reg, 0, 0));
		u32 aux_off = code.count;
		code.pushI32(0);
		return {aux_off, 0};
	}

	JumpPatch emitCmpJumpPlaceholder(ex_op op, u8 lhs_r, u8 rhs_r) {
		emitWord(EX_INSN_ABC(op, lhs_r, rhs_r, 0));
		u32 aux_off = code.count;
		code.pushI32(0);
		return {aux_off, 0};
	}

	void patchJump(JumpPatch jp, u32 target_off) {
		if (jp.kind == 0) {
			i32 rel = (i32)target_off - (i32)(jp.offset + 4u);
			memcpy(code.data + jp.offset, &rel, 4u);
		} else {
			i32 rel_words = ((i32)target_off - (i32)(jp.offset + 4u)) / 4;
			EX_ASSERT(rel_words >= -(1 << 23) && rel_words < (1 << 23));
			u32 w = EX_INSN_J(EX_OP_JUMP, rel_words);
			memcpy(code.data + jp.offset, &w, 4u);
		}
	}

	void emitCopy(u32 dst, u32 src, u32 size) {
		if (size == 0 || dst == src) return;
		if ((dst & 7u) == 0 && (src & 7u) == 0 && (dst >> 3) < 256u && (src >> 3) < 256u) {
			if (size == 4u) {
				emitWord(EX_INSN_ABC(EX_OP_MOV_32, dst >> 3, src >> 3, 0));
				return;
			}
			if (size == 8u) {
				emitWord(EX_INSN_ABC(EX_OP_MOV_64, dst >> 3, src >> 3, 0));
				return;
			}
		}
		if ((src & 7u) == 0 && (src >> 3) < 256u && dst <= 65535u) {
			if (size == 1u) {
				emitWord(EX_INSN_AD(EX_OP_STORE_F8, src >> 3, (u16)dst));
				return;
			}
			if (size == 2u) {
				emitWord(EX_INSN_AD(EX_OP_STORE_F16, src >> 3, (u16)dst));
				return;
			}
		}
		emitWord(EX_INSN_ABC(EX_OP_COPY, 0, 0, 0));
		code.pushU32(dst);
		code.pushU32(src);
		code.pushU32(size);
	}

	void emitLoadConstVal(u32 dst_off, SsaTypeId tid, u64 bits) {
		u32 sz = typeSize(tid);
		u8 r = dstReg(dst_off, 0);
		if (sz <= 4u) {
			i32 v = (i32)(u32)bits;
			if (sz == 1u) v = (i32)(u8)bits;
			else if (sz == 2u) v = (i32)(u16)bits;
			if (v >= -32768 && v <= 32767) {
				emitWord(EX_INSN_AD(EX_OP_LOAD_I16, r, (u16)(i16)v));
			} else {
				emitWord(EX_INSN_ABC(EX_OP_LOAD_CONST_32, r, 0, 0));
				code.pushU32((u32)v);
			}
		} else {
			i64 sv = (i64)bits;
			if (sv >= -32768 && sv <= 32767) {
				emitWord(EX_INSN_AD(EX_OP_LOAD_I16_64, r, (u16)(i16)sv));
			} else {
				emitWord(EX_INSN_ABC(EX_OP_LOAD_CONST_64, r, 0, 0));
				code.pushU64(bits);
			}
		}
		flushDst(dst_off, sz, 0);
	}

	void emitZeroFill(u32 dst, u32 size) {
		if (size == 0) return;
		if ((dst & 7u) == 0 && (dst >> 3) < 256u) {
			if (size == 4u) { emitWord(EX_INSN_AD(EX_OP_LOAD_I16, dst >> 3, 0)); return; }
			if (size == 8u) { emitWord(EX_INSN_AD(EX_OP_LOAD_I16_64, dst >> 3, 0)); return; }
		}
		emitWord(EX_INSN_ABC(EX_OP_MEMZERO, 0, 0, 0));
		code.pushU32(dst);
		code.pushU32(size);
	}

	bool matchFma(const SsaFunction& f, const SsaInst& inst, SsaVal& out_a, SsaVal& out_b, SsaVal& out_c, ex_op& out_op) const {
		if (!do_optimize) return false;
		if (inst.op != SsaOp::ADD && inst.op != SsaOp::SUB) return false;
		SsaTypeKind tk = mod.getType(inst.type).kind;
		if (tk != SsaTypeKind::F32 && tk != SsaTypeKind::F64) return false;

		auto matchMul = [&](SsaVal v, SsaVal& a, SsaVal& b, bool& neg) -> bool {
			neg = false;
			while (v != SSA_INVALID_VAL && f.insts[(i32)v].op == SsaOp::NEG) {
				neg = !neg;
				v = f.insts[(i32)v].op0;
			}
			if (v == SSA_INVALID_VAL || f.insts[(i32)v].op != SsaOp::MUL) return false;
			a = f.insts[(i32)v].op0;
			b = f.insts[(i32)v].op1;
			if (f.insts[(i32)a].op == SsaOp::NEG) { neg = !neg; a = f.insts[(i32)a].op0; }
			if (f.insts[(i32)b].op == SsaOp::NEG) { neg = !neg; b = f.insts[(i32)b].op0; }
			return true;
		};

		SsaVal ma = SSA_INVALID_VAL, mb = SSA_INVALID_VAL, addend = SSA_INVALID_VAL;
		bool prod_neg = false, add_neg = false, matched = false;
		if (inst.op == SsaOp::ADD) {
			if (inst.op0 == inst.op1) return false;
			if (matchMul(inst.op0, ma, mb, prod_neg)) { addend = inst.op1; matched = true; }
			else if (matchMul(inst.op1, ma, mb, prod_neg)) { addend = inst.op0; matched = true; }
		} else {
			if (matchMul(inst.op1, ma, mb, prod_neg)) {
				prod_neg = !prod_neg;
				addend = inst.op0;
				matched = true;
			} else if (matchMul(inst.op0, ma, mb, prod_neg)) {
				add_neg = true;
				addend = inst.op1;
				matched = true;
			}
		}
		if (!matched) return false;
		out_a = ma;
		out_b = mb;
		out_c = addend;
		if (!prod_neg && !add_neg) out_op = (tk == SsaTypeKind::F32) ? EX_OP_MADD_F32 : EX_OP_MADD_F64;
		else if (!prod_neg && add_neg) out_op = (tk == SsaTypeKind::F32) ? EX_OP_MSUB_F32 : EX_OP_MSUB_F64;
		else if (prod_neg && !add_neg) out_op = (tk == SsaTypeKind::F32) ? EX_OP_NMADD_F32 : EX_OP_NMADD_F64;
		else out_op = (tk == SsaTypeKind::F32) ? EX_OP_NMSUB_F32 : EX_OP_NMSUB_F64;
		return true;
	}

	ex_op cmpJumpOp(SsaOp cmp, SsaTypeKind tk, bool jump_if_true) const {
		if (!jump_if_true) {
			switch (cmp) {
				case SsaOp::EQ: cmp = SsaOp::NE; break;
				case SsaOp::NE: cmp = SsaOp::EQ; break;
				case SsaOp::LT: cmp = SsaOp::GE; break;
				case SsaOp::LE: cmp = SsaOp::GT; break;
				case SsaOp::GT: cmp = SsaOp::LE; break;
				case SsaOp::GE: cmp = SsaOp::LT; break;
				default: return (ex_op)0;
			}
		}
		if (tk == SsaTypeKind::I32) {
			switch (cmp) {
				case SsaOp::EQ: return EX_OP_JE_I32;
				case SsaOp::NE: return EX_OP_JNE_I32;
				case SsaOp::LT: return EX_OP_JLT_I32;
				case SsaOp::LE: return EX_OP_JLE_I32;
				case SsaOp::GT: return EX_OP_JGT_I32;
				case SsaOp::GE: return EX_OP_JGE_I32;
				default: return (ex_op)0;
			}
		}
		if (tk == SsaTypeKind::I64) {
			switch (cmp) {
				case SsaOp::EQ: return EX_OP_JE_I64;
				case SsaOp::NE: return EX_OP_JNE_I64;
				case SsaOp::LT: return EX_OP_JLT_I64;
				case SsaOp::LE: return EX_OP_JLE_I64;
				case SsaOp::GT: return EX_OP_JGT_I64;
				case SsaOp::GE: return EX_OP_JGE_I64;
				default: return (ex_op)0;
			}
		}
		if (tk == SsaTypeKind::F64 && !jump_if_true) {
			// In runtime.c: JGE_F64 jumps if !(lhs < rhs) (exact negation of LT with NaN!),
			// JGT_F64 jumps if !(lhs <= rhs), JLE_F64 jumps if !(lhs > rhs), JLT_F64 jumps if !(lhs >= rhs).
			switch (cmp) {
				case SsaOp::GE: return EX_OP_JGE_F64;
				case SsaOp::GT: return EX_OP_JGT_F64;
				case SsaOp::LE: return EX_OP_JLE_F64;
				case SsaOp::LT: return EX_OP_JLT_F64;
				default: return (ex_op)0;
			}
		}
		return (ex_op)0;
	}

	static ex_op cmpJumpImmOp(SsaOp cmp, bool jump_if_true) {
		if (!jump_if_true) {
			switch (cmp) {
				case SsaOp::EQ: cmp = SsaOp::NE; break;
				case SsaOp::NE: cmp = SsaOp::EQ; break;
				case SsaOp::LT: cmp = SsaOp::GE; break;
				case SsaOp::LE: cmp = SsaOp::GT; break;
				case SsaOp::GT: cmp = SsaOp::LE; break;
				case SsaOp::GE: cmp = SsaOp::LT; break;
				default: return (ex_op)0;
			}
		}
		switch (cmp) {
			case SsaOp::EQ: return EX_OP_JE_I32_S8;
			case SsaOp::NE: return EX_OP_JNE_I32_S8;
			case SsaOp::LT: return EX_OP_JLT_I32_S8;
			case SsaOp::LE: return EX_OP_JLE_I32_S8;
			case SsaOp::GT: return EX_OP_JGT_I32_S8;
			case SsaOp::GE: return EX_OP_JGE_I32_S8;
			default: return (ex_op)0;
		}
	}

	static bool tryGetI32S8Imm(const SsaFunction& f, SsaVal v, i8& out_imm) {
		if (v == SSA_INVALID_VAL || v >= (SsaVal)f.insts.size()) return false;
		const SsaInst& ci = f.insts[(i32)v];
		if (ci.op == SsaOp::CONST_INT) {
			i32 sv = (i32)ci.imm_u64;
			if (sv >= -128 && sv <= 127) { out_imm = (i8)sv; return true; }
		} else if (ci.op == SsaOp::CONST_ZERO) {
			out_imm = 0;
			return true;
		}
		return false;
	}

	JumpPatch emitCmpJumpForInst(const SsaInst& ci, bool jump_if_true) {
		SsaTypeKind tk = mod.getType(fn->insts[(i32)ci.op0].type).kind;
		i8 imm = 0;
		if (tk == SsaTypeKind::I32 && tryGetI32S8Imm(*fn, ci.op1, imm)) {
			ex_op iop = cmpJumpImmOp(ci.op, jump_if_true);
			if ((int)iop != 0) {
				u8 lr = loadReg(ci.op0, 0);
				emitWord(EX_INSN_ABC(iop, lr, (u8)imm, 0));
				u32 aux_off = code.count;
				code.pushI32(0);
				return {aux_off, 0};
			}
		}
		ex_op jop = cmpJumpOp(ci.op, tk, jump_if_true);
		u8 lr = loadReg(ci.op0, 0);
		u8 rr = loadReg(ci.op1, 1);
		return emitCmpJumpPlaceholder(jop, lr, rr);
	}

	struct LayoutState {
		ExpArray<u32> def_pos;
		ExpArray<u32> last_use;
		ExpArray<u32> use_count;
		ExpArray<SsaVal> ordered;
		ExpArray<u32> raw_uses;
		ExpArray<u32> fused_uses;
		LayoutState(ex_arena& a)
			: def_pos(a), last_use(a), use_count(a), ordered(a), raw_uses(a), fused_uses(a) {}
	};

	void layoutFrame(const SsaFunction& f) {
		val_slot.clear();
		alloca_slot.clear();
		alloca_scope_begin.clear();
		alloca_needs_ptr.clear();
		skip_inst.clear();
		indexed_fusion.clear();
		region_res_base.clear();
		region_res_slots.clear();
		param_raw_offsets.clear();
		frame_cursor = 0;
		params_need_unpack = false;

		const i32 n = f.insts.size();
		LayoutState ls(scratch);
		for (i32 i = 0; i < n; ++i) {
			val_slot.push(0xffffffffu);
			alloca_slot.push(0xffffffffu);
			alloca_scope_begin.push(0xffffffffu);
			alloca_needs_ptr.push(0);
			skip_inst.push(0);
			indexed_fusion.push({});
			region_res_base.push(0xffffffffu);
			ls.def_pos.push(0xffffffffu);
			ls.last_use.push(0);
			ls.use_count.push(0);
		}

		selectAndFuse(f, ls);
		computeLiveness(f, ls);
		allocateSlots(f, ls);
	}

	// Phase 1: Instruction selection / fusion (indexed load/store, FMA, s8 imm) & alloca pointer analysis.
	void selectAndFuse(const SsaFunction& f, LayoutState& ls) {
		const i32 n = f.insts.size();
		ExpArray<u32>& raw_uses = ls.raw_uses;
		ExpArray<u32>& fused_uses = ls.fused_uses;
		if (do_optimize) {
			for (i32 i = 0; i < n; ++i) { raw_uses.push(0); fused_uses.push(0); }
			for (i32 i = 0; i < n; ++i) {
				const SsaInst& inst = f.insts[i];
				if (inst.op == SsaOp::NOP) continue;
				if (inst.op0 < (SsaVal)n) ++raw_uses[(i32)inst.op0];
				if (inst.op1 < (SsaVal)n) ++raw_uses[(i32)inst.op1];
				if (inst.op2 < (SsaVal)n) ++raw_uses[(i32)inst.op2];
				if (inst.op == SsaOp::CALL_DIRECT || inst.op == SsaOp::CALL_INDIRECT
					|| inst.op == SsaOp::YIELD_BLOCK || inst.op == SsaOp::BREAK
					|| inst.op == SsaOp::CONTINUE || inst.op == SsaOp::LOOP) {
					for (u32 k = 0; k < inst.extra_count; ++k) {
						SsaVal ev = f.extra_vals[(i32)(inst.extra_start + k)];
						if (ev < (SsaVal)n) ++raw_uses[(i32)ev];
					}
				}
			}

			// 1. Fuse INDEX_PTR(ALLOCA, idx) + BOUNDS_CHECK -> LOAD_INDEXED / STORE_INDEXED
			// Supports both single-use and multi-use INDEX_PTR (e.g. `arr[i] = arr[i+1]`, `count[r] -= 1`).
			for (i32 bi = 0; bi < f.blocks.size(); ++bi) {
				const SsaBlock& blk = f.blocks[bi];
				for (i32 k = 0; k < blk.insts.size(); ++k) {
					SsaVal ep = blk.insts[k];
					const SsaInst& ip = f.insts[(i32)ep];
					if (ip.op != SsaOp::INDEX_PTR || raw_uses[(i32)ep] == 0) continue;
					if (ip.op0 >= (SsaVal)n || f.insts[(i32)ip.op0].op != SsaOp::ALLOCA) continue;
					if (ip.aux_u32 == 0 || ip.aux_u32 > 255u) continue;

					SsaVal raw_idx = ip.op1;
					SsaVal cast_val = SSA_INVALID_VAL;
					if (raw_idx < (SsaVal)n && f.insts[(i32)raw_idx].op == SsaOp::CAST && f.insts[(i32)raw_idx].block == (SsaBlockId)bi) {
						cast_val = raw_idx;
						raw_idx = f.insts[(i32)raw_idx].op0;
					}
					if (raw_idx >= (SsaVal)n) continue;
					SsaTypeKind ik = mod.getType(f.insts[(i32)raw_idx].type).kind;
					if (ik != SsaTypeKind::I32 && ik != SsaTypeKind::U32 && ik != SsaTypeKind::I64 && ik != SsaTypeKind::U64) continue;

					// Search backwards from INDEX_PTR itself (BOUNDS_CHECK is right before INDEX_PTR!)
					SsaVal bc_val = SSA_INVALID_VAL;
					for (i32 b = k - 1; b >= 0 && b >= k - 6; --b) {
						SsaVal cand = blk.insts[b];
						if (f.insts[(i32)cand].op == SsaOp::BOUNDS_CHECK && f.insts[(i32)cand].op0 == raw_idx && !skip_inst[(i32)cand]) {
							bc_val = cand;
							break;
						}
					}
					if (bc_val != SSA_INVALID_VAL && f.insts[(i32)bc_val].imm_u64 > 65535u) continue;
					u64 fused_len = (bc_val != SSA_INVALID_VAL) ? f.insts[(i32)bc_val].imm_u64 : 0u;

					// Check that ALL uses of `ep` are scalar LOAD/STORE in `blk` with offset 0 and matching element size,
					// and that no side-effecting / trapping instruction sits between `bc_val` and the first fused use.
					u32 matched_uses = 0;
					bool all_ok = true;
					bool seen_side_effect = false;
					for (i32 u = k + 1; u < blk.insts.size(); ++u) {
						SsaVal uid = blk.insts[u];
						const SsaInst& ui = f.insts[(i32)uid];
						if (ui.op == SsaOp::LOAD && ui.op0 == ep) {
							if (bc_val != SSA_INVALID_VAL && matched_uses == 0 && seen_side_effect) { all_ok = false; break; }
							if (ui.aux_u32 != 0 || typeSize(ui.type) != ip.aux_u32 || !ssaTypeIsScalar(mod.getType(ui.type).kind)) { all_ok = false; break; }
							++matched_uses;
						} else if (ui.op == SsaOp::STORE && ui.op0 == ep) {
							if (bc_val != SSA_INVALID_VAL && matched_uses == 0 && seen_side_effect) { all_ok = false; break; }
							if (ui.op1 == ep || ui.aux_u32 != 0) { all_ok = false; break; }
							SsaTypeId vtid = f.insts[(i32)ui.op1].type;
							if (typeSize(vtid) != ip.aux_u32 || !ssaTypeIsScalar(mod.getType(vtid).kind)) { all_ok = false; break; }
							++matched_uses;
						} else if (matched_uses == 0 && ui.op != SsaOp::NOP && !skip_inst[(i32)uid]
							&& !ssaOpIsPure(ui.op) && ui.op != SsaOp::LOAD && ui.op != SsaOp::BOUNDS_CHECK) {
							seen_side_effect = true;
						}
					}
					if (!all_ok || matched_uses != raw_uses[(i32)ep]) continue;

					for (i32 u = k + 1; u < blk.insts.size(); ++u) {
						SsaVal uid = blk.insts[u];
						const SsaInst& ui = f.insts[(i32)uid];
						if ((ui.op == SsaOp::LOAD || ui.op == SsaOp::STORE) && ui.op0 == ep) {
							indexed_fusion[(i32)uid] = {ip.op0, raw_idx, fused_len, ip.aux_u32};
						}
					}
					if (bc_val != SSA_INVALID_VAL) skip_inst[(i32)bc_val] = 1;
					skip_inst[(i32)ep] = 1;
					if (cast_val != SSA_INVALID_VAL) ++fused_uses[(i32)cast_val];
				}
			}

			// 2. Skip dead FMA-consumed MUL/NEG and dead ADD_I32_S8/ADD_I64_S8-consumed CONST_INT
			// Only propagate fused_uses into a MUL/NEG's operands once that instruction itself is
			// proven dead (fused_uses == raw_uses), otherwise a shared MUL could leave its NEG operand skipped.
			for (i32 i = 0; i < n; ++i) {
				const SsaInst& inst = f.insts[i];
				if (inst.op == SsaOp::NOP || skip_inst[i]) continue;
				SsaVal fa, fb, fc;
				ex_op fop;
				if (matchFma(f, inst, fa, fb, fc, fop)) {
					SsaVal chain = (inst.op0 != fc) ? inst.op0 : inst.op1;
					if (chain != SSA_INVALID_VAL && chain < (SsaVal)n) ++fused_uses[(i32)chain];
				} else if ((inst.op == SsaOp::ADD || inst.op == SsaOp::SUB)) {
					SsaTypeKind tk = mod.getType(inst.type).kind;
					if ((tk == SsaTypeKind::I32 || tk == SsaTypeKind::U32 || tk == SsaTypeKind::I64 || tk == SsaTypeKind::U64)
						&& inst.op1 < (SsaVal)n && f.insts[(i32)inst.op1].op == SsaOp::CONST_INT) {
						i64 imm = (tk == SsaTypeKind::I32 || tk == SsaTypeKind::U32) ? (i64)(i32)f.insts[(i32)inst.op1].imm_u64 : (i64)f.insts[(i32)inst.op1].imm_u64;
						if (inst.op == SsaOp::SUB) imm = (i64)(0ull - (u64)imm);
						if (imm >= -128 && imm <= 127) ++fused_uses[(i32)inst.op1];
					}
				}
			}
			bool fma_changed = true;
			while (fma_changed) {
				fma_changed = false;
				for (i32 i = n - 1; i >= 0; --i) {
					if (skip_inst[i]) continue;
					if (raw_uses[i] == 0 || fused_uses[i] != raw_uses[i]) continue;
					const SsaInst& inst = f.insts[i];
					if (inst.op == SsaOp::CONST_INT || inst.op == SsaOp::CAST) {
						skip_inst[i] = 1;
						fma_changed = true;
					} else if (inst.op == SsaOp::NEG) {
						skip_inst[i] = 1;
						fma_changed = true;
						SsaVal a = inst.op0;
						if (a != SSA_INVALID_VAL && a < (SsaVal)n && (f.insts[(i32)a].op == SsaOp::NEG || f.insts[(i32)a].op == SsaOp::MUL)) {
							++fused_uses[(i32)a];
						}
					} else if (inst.op == SsaOp::MUL) {
						skip_inst[i] = 1;
						fma_changed = true;
						SsaVal a = inst.op0;
						SsaVal b = inst.op1;
						if (a != SSA_INVALID_VAL && a < (SsaVal)n && f.insts[(i32)a].op == SsaOp::NEG) ++fused_uses[(i32)a];
						if (b != SSA_INVALID_VAL && b < (SsaVal)n && f.insts[(i32)b].op == SsaOp::NEG) ++fused_uses[(i32)b];
					}
				}
			}
		}

		// Determine which allocas need a runtime pointer register
		auto markPtrUse = [&](SsaVal v) {
			if (v != SSA_INVALID_VAL && v < (SsaVal)n && f.insts[(i32)v].op == SsaOp::ALLOCA) alloca_needs_ptr[(i32)v] = 1;
		};
		for (i32 i = 0; i < n; ++i) {
			const SsaInst& inst = f.insts[i];
			if (inst.op == SsaOp::NOP || skip_inst[i]) continue;
			if (inst.op == SsaOp::LOAD || inst.op == SsaOp::MEMZERO) continue;
			if (inst.op == SsaOp::STORE) { markPtrUse(inst.op1); continue; }
			if (inst.op == SsaOp::SLICE_SUB && (inst.flags & (SSA_SLICE_SOURCE_IS_ARRAY | SSA_SLICE_SOURCE_IS_SCALAR))) {
				markPtrUse(inst.op1);
				markPtrUse(inst.op2);
				continue;
			}
			ssaForEachOperand(f, inst, markPtrUse);
		}
	}

	// Phase 2: Linearize instruction order, compute liveness intervals, and extend loop/PARAM lifetimes.
	void computeLiveness(const SsaFunction& f, LayoutState& ls) {
		const i32 n = f.insts.size();
		ExpArray<u32>& def_pos = ls.def_pos;
		ExpArray<u32>& last_use = ls.last_use;
		ExpArray<u32>& use_count = ls.use_count;
		ExpArray<SsaVal>& ordered = ls.ordered;
		ExpArray<u32>& raw_uses = ls.raw_uses;
		ExpArray<u32>& fused_uses = ls.fused_uses;

		// Linearize instruction positions and record loop ranges
		struct LoopRange { u32 start; u32 end; SsaBlockId body; };
		ExpArray<LoopRange> loops(scratch);
		u32 cur_pos = 0;
		auto walkOrder = [&](auto&& self, SsaBlockId bid) -> void {
			const SsaBlock& blk = f.blocks[(i32)bid];
			for (i32 i = 0; i < blk.params.size(); ++i) {
				SsaVal pid = blk.params[i];
				def_pos[(i32)pid] = cur_pos;
				last_use[(i32)pid] = cur_pos;
				ordered.push(pid);
				++cur_pos;
			}
			for (i32 i = 0; i < blk.insts.size(); ++i) {
				SsaVal id = blk.insts[i];
				const SsaInst& inst = f.insts[(i32)id];
				if (inst.op == SsaOp::NOP) continue;
				u32 p = cur_pos++;
				def_pos[(i32)id] = p;
				last_use[(i32)id] = p;
				ordered.push(id);
				if (inst.op == SsaOp::IF) {
					self(self, inst.blocks.block0);
					if (inst.blocks.block1 != SSA_INVALID_BLOCK) self(self, inst.blocks.block1);
				} else if (inst.op == SsaOp::LOOP) {
					u32 loop_start = p;
					self(self, inst.blocks.block0);
					loops.push({loop_start, cur_pos, inst.blocks.block0});
				} else if (inst.op == SsaOp::BLOCK) {
					self(self, inst.blocks.block0);
				}
			}
		};
		if (f.entry_block != SSA_INVALID_BLOCK) walkOrder(walkOrder, f.entry_block);

		auto bumpUse = [&](SsaVal v, u32 use_pos) {
			if (v == SSA_INVALID_VAL || v >= (SsaVal)n) return;
			if (use_pos > last_use[(i32)v]) last_use[(i32)v] = use_pos;
			++use_count[(i32)v];
		};
		ExpArray<u32> cmp_fused_uses(scratch);
		cmp_fused_uses.resize(n);
		for (i32 i = 0; i < n; ++i) cmp_fused_uses[i] = 0u;
		for (i32 i = 0; i < ordered.size(); ++i) {
			SsaVal id = ordered[i];
			if (skip_inst[(i32)id]) continue;
			u32 p = def_pos[(i32)id];
			const SsaInst& inst = f.insts[(i32)id];
			bumpUse(inst.op0, p);
			bumpUse(inst.op1, p);
			bumpUse(inst.op2, p);
			SsaVal fa, fb, fc;
			ex_op fop;
			if (matchFma(f, inst, fa, fb, fc, fop)) {
				bumpUse(fa, p);
				bumpUse(fb, p);
				bumpUse(fc, p);
			}
			if (indexed_fusion[(i32)id].base_alloca != SSA_INVALID_VAL) {
				bumpUse(indexed_fusion[(i32)id].index_val, p);
			}
			if (do_optimize && inst.op == SsaOp::IF && inst.op0 != SSA_INVALID_VAL) {
				const SsaInst& ci = f.insts[(i32)inst.op0];
				if (ci.op >= SsaOp::EQ && ci.op <= SsaOp::GE && ci.block == inst.block) {
					SsaTypeKind tk = mod.getType(f.insts[(i32)ci.op0].type).kind;
					bool is_if_break = false;
					if (inst.result_count == 0 && inst.blocks.block1 == SSA_INVALID_BLOCK) {
						const SsaBlock& tb = f.blocks[(i32)inst.blocks.block0];
						u32 lc = 0; SsaVal oi = SSA_INVALID_VAL;
						for (i32 k = 0; k < tb.insts.size(); ++k) {
							if (f.insts[(i32)tb.insts[k]].op != SsaOp::NOP && !skip_inst[(i32)tb.insts[k]]) { oi = tb.insts[k]; ++lc; }
						}
						if (lc == 1 && f.insts[(i32)oi].op == SsaOp::BREAK && f.insts[(i32)oi].extra_count == 0) is_if_break = true;
					}
					if ((int)cmpJumpOp(ci.op, tk, is_if_break) != 0) {
						bumpUse(ci.op0, p);
						i8 imm = 0;
						if (!(tk == SsaTypeKind::I32 && tryGetI32S8Imm(f, ci.op1, imm))) {
							bumpUse(ci.op1, p);
						}
						++cmp_fused_uses[(i32)inst.op0];
					}
				}
			}
			if (inst.op == SsaOp::CALL_DIRECT || inst.op == SsaOp::CALL_INDIRECT
				|| inst.op == SsaOp::YIELD_BLOCK || inst.op == SsaOp::BREAK
				|| inst.op == SsaOp::CONTINUE || inst.op == SsaOp::LOOP) {
				for (u32 k = 0; k < inst.extra_count; ++k) bumpUse(f.extra_vals[(i32)(inst.extra_start + k)], p);
			}
		}
		for (i32 i = 0; i < n; ++i) {
			if (cmp_fused_uses[i] > 0u && cmp_fused_uses[i] == use_count[i]) {
				skip_inst[i] = 1;
				const SsaInst& ci = f.insts[i];
				if (ci.op >= SsaOp::EQ && ci.op <= SsaOp::GE && ci.op0 != SSA_INVALID_VAL && ci.op1 != SSA_INVALID_VAL) {
					SsaTypeKind tk = mod.getType(f.insts[(i32)ci.op0].type).kind;
					i8 imm = 0;
					if (tk == SsaTypeKind::I32 && ci.op0 != ci.op1 && tryGetI32S8Imm(f, ci.op1, imm)) {
						++fused_uses[(i32)ci.op1];
						if (raw_uses[(i32)ci.op1] > 0u && fused_uses[(i32)ci.op1] == raw_uses[(i32)ci.op1]) {
							skip_inst[(i32)ci.op1] = 1;
						}
					}
				}
			}
		}

		// Extend lifetimes of values defined before a loop and used inside it,
		// and keep LOOP params live across the entire loop body (written at LOOP entry and CONTINUE).
		for (i32 li = 0; li < loops.size(); ++li) {
			u32 ls_start = loops[li].start;
			u32 le = loops[li].end;
			const SsaBlock& lbody = f.blocks[(i32)loops[li].body];
			for (i32 pi = 0; pi < lbody.params.size(); ++pi) {
				SsaVal pid = lbody.params[pi];
				if (last_use[(i32)pid] < le) last_use[(i32)pid] = le;
			}
			for (i32 i = 0; i < n; ++i) {
				if (def_pos[i] != 0xffffffffu && def_pos[i] <= ls_start && last_use[i] > ls_start && last_use[i] < le) {
					last_use[i] = le;
				}
			}
		}
	}

	// Phase 3: Frame slot & linear-scan register allocation, scratch reservation, and call coalescing.
	void allocateSlots(const SsaFunction& f, LayoutState& ls) {
		const i32 n = f.insts.size();
		const ExpArray<u32>& def_pos = ls.def_pos;
		const ExpArray<u32>& last_use = ls.last_use;
		const ExpArray<u32>& use_count = ls.use_count;
		const ExpArray<SsaVal>& ordered = ls.ordered;

		// 1. Parameters: use 8-byte-aligned scalar slots (fast_entry_offset) when aligned params fit <= 512B;
		//    otherwise relocate large parameter blocks above the low 2KB register window.
		params_need_unpack = false;
		params_relocated = false;
		params_raw_size = 0;
		param_save_base = 0;
		scratch_base = 0xffffffffu;
		if (f.entry_block != SSA_INVALID_BLOCK) {
			const SsaBlock& entry = f.blocks[(i32)f.entry_block];
			u32 raw_off = 0;
			u32 aligned_off = 0;
			bool needs_unpack = false;
			for (i32 i = 0; i < entry.params.size(); ++i) {
				SsaVal pid = entry.params[i];
				u32 sz = typeSize(f.insts[(i32)pid].type);
				param_raw_offsets.push(raw_off);
				if (raw_off != aligned_off) needs_unpack = true;
				raw_off += sz;
				aligned_off += slotAllocSize(f.insts[(i32)pid].type);
			}
			if (aligned_off > 512u) {
				// Large parameter block: relocate raw params above the low 2KB scalar register window at entry
				// so scalar parameters, scalar temps, and scratch_base stay < 2048.
				params_relocated = true;
				params_raw_size = raw_off;
				frame_cursor = 0;
				// Reserve scratch_base at offset 0 so spill/reload registers are always < 2048
				// even when there are > 250 scalar parameters.
				scratch_base = allocFrame(32u, 8u);
				for (i32 i = 0; i < entry.params.size(); ++i) {
					SsaVal pid = entry.params[i];
					if (ssaTypeIsScalar(mod.getType(f.insts[(i32)pid].type).kind)) {
						val_slot[(i32)pid] = allocFrame(slotAllocSize(f.insts[(i32)pid].type), 8u);
					}
				}
			} else {
				u32 off = 0;
				for (i32 i = 0; i < entry.params.size(); ++i) {
					SsaVal pid = entry.params[i];
					val_slot[(i32)pid] = off;
					off += slotAllocSize(f.insts[(i32)pid].type);
				}
				frame_cursor = off;
				params_need_unpack = needs_unpack;
			}
		}

		// 2. Small scalar allocas (<= 8 bytes) live in the low 2KB register window!
		for (i32 i = 0; i < n; ++i) {
			const SsaInst& inst = f.insts[i];
			if (inst.op == SsaOp::ALLOCA) {
				SsaTypeId atid = inst.aux_u32;
				if (ssaTypeIsScalar(mod.getType(atid).kind) && frame_cursor < 1800u) {
					alloca_slot[i] = allocFrame(slotAllocSize(atid), 8u);
				}
			}
		}

		auto reserveScratchBefore = [&](u32 next_sz) {
			if (scratch_base == 0xffffffffu && frame_cursor + next_sz > 2016u && frame_cursor <= 2016u) {
				scratch_base = allocFrame(32u, 8u);
			}
		};

		// 3. Region result slots (scalars first)
		for (i32 i = 0; i < n; ++i) {
			const SsaInst& inst = f.insts[i];
			if (ssaOpIsRegion(inst.op) && inst.result_count > 0) {
				region_res_base[i] = (u32)region_res_slots.size();
				for (u32 r = 0; r < inst.result_count; ++r) {
					SsaTypeId rtid = f.region_result_types[(i32)(inst.result_start + r)];
					if (ssaTypeIsScalar(mod.getType(rtid).kind)) {
						u32 sz = slotAllocSize(rtid);
						reserveScratchBefore(sz);
						region_res_slots.push(allocFrame(sz, 8u));
					} else {
						region_res_slots.push(0xffffffffu); // allocated after scalars
					}
				}
			}
		}

		// 4. Liveness-based slot reuse for SSA scalar temporaries (always in low 2KB window!)
		// Keep separate recycled slot classes (i32 / i64 / f32 / f64) while frame_cursor < 1800
		// so the JIT can statically pin hot registers to XMM or GPR without type conflicts.
		struct LiveInterval { u32 offset; u32 size; u32 end_pos; u8 reg_class; };
		ExpArray<LiveInterval> scalar_pool(scratch);
		auto scalarRegClass = [&](SsaTypeId tid) -> u8 {
			SsaTypeKind k = mod.getType(tid).kind;
			if (k == SsaTypeKind::F32) return 2;
			if (k == SsaTypeKind::F64) return 3;
			if (k == SsaTypeKind::I64 || k == SsaTypeKind::U64 || k == SsaTypeKind::PTR) return 1;
			return 0;
		};

		auto isAllocaCleanUntil = [&](SsaVal a, u32 from_pos, u32 to_pos) -> bool {
			if (alloca_needs_ptr[(i32)a]) return false;
			for (i32 k = (i32)from_pos + 1; k < (i32)to_pos && k < ordered.size(); ++k) {
				const SsaInst& mid = f.insts[(i32)ordered[k]];
				if (mid.op == SsaOp::STORE && mid.op0 == a) return false;
				if (mid.op == SsaOp::MEMZERO && mid.op0 == a) return false;
				if (mid.op == SsaOp::IF || mid.op == SsaOp::LOOP || mid.op == SsaOp::BLOCK) return false;
			}
			return true;
		};

		for (i32 oi = 0; oi < ordered.size(); ++oi) {
			SsaVal id = ordered[oi];
			const SsaInst& inst = f.insts[(i32)id];
			if (inst.op == SsaOp::NOP || skip_inst[(i32)id]) continue;
			if (val_slot[(i32)id] != 0xffffffffu) continue;
			if (inst.op == SsaOp::PARAM && inst.block == f.entry_block) continue;
			if (inst.op == SsaOp::ALLOCA && !alloca_needs_ptr[(i32)id]) continue;
			if (inst.op == SsaOp::REGION_RESULT) {
				u32 base = region_res_base[(i32)inst.op0];
				if (region_res_slots[(i32)(base + inst.aux_u32)] != 0xffffffffu) {
					val_slot[(i32)id] = region_res_slots[(i32)(base + inst.aux_u32)];
				}
				continue;
			}
			if (inst.type == SSA_TYPE_VOID) continue;
			if (!ssaTypeIsScalar(mod.getType(inst.type).kind)) continue; // non-scalars allocated after scalars!

			// Zero-copy direct-alloca LOAD aliasing (only if alloca is in aligned scalar slot!)
			if (do_optimize && inst.op == SsaOp::LOAD && inst.op0 < (SsaVal)n
				&& f.insts[(i32)inst.op0].op == SsaOp::ALLOCA
				&& alloca_slot[(i32)inst.op0] != 0xffffffffu
				&& inst.aux_u32 == 0
				&& isAllocaCleanUntil(inst.op0, def_pos[(i32)id], last_use[(i32)id])) {
				val_slot[(i32)id] = alloca_slot[(i32)inst.op0];
				skip_inst[(i32)id] = 1;
				continue;
			}
			// Zero-copy in-place STORE coalescing
			if (do_optimize && use_count[(i32)id] == 1 && oi + 1 < ordered.size()
				&& inst.op != SsaOp::PARAM && inst.op != SsaOp::ALLOCA && inst.op != SsaOp::CALL_DIRECT && inst.op != SsaOp::CALL_INDIRECT) {
				const SsaInst& next = f.insts[(i32)ordered[oi + 1]];
				if (next.op == SsaOp::STORE && next.op1 == id && next.op0 < (SsaVal)n
					&& f.insts[(i32)next.op0].op == SsaOp::ALLOCA
					&& alloca_slot[(i32)next.op0] != 0xffffffffu && next.aux_u32 == 0
					&& next.block == inst.block) {
					val_slot[(i32)id] = alloca_slot[(i32)next.op0];
					continue;
				}
			}

			u32 sz = slotAllocSize(inst.type);
			u8 rcls = scalarRegClass(inst.type);
			u32 dpos = def_pos[(i32)id];
			u32 epos = last_use[(i32)id];
			i32 best = -1;
			for (i32 k = 0; k < scalar_pool.size(); ++k) {
				if (scalar_pool[k].end_pos < dpos && scalar_pool[k].size == sz && scalar_pool[k].reg_class == rcls) {
					best = k;
					break;
				}
			}
			if (best < 0 && frame_cursor >= 1800u) {
				for (i32 k = 0; k < scalar_pool.size(); ++k) {
					if (scalar_pool[k].end_pos < dpos && scalar_pool[k].size == sz) {
						best = k;
						break;
					}
				}
			}
			if (best >= 0) {
				val_slot[(i32)id] = scalar_pool[best].offset;
				scalar_pool[best].end_pos = epos;
			} else {
				reserveScratchBefore(sz);
				u32 off = allocFrame(sz, 8u);
				val_slot[(i32)id] = off;
				scalar_pool.push({off, sz, epos, rcls});
			}
		}

		// Scratch space (32 bytes) placed inside the low 8-bit register region (< 2048) before large aggregates,
		// allocated lazily only when needed (unless already reserved earlier).
		if (scratch_base == 0xffffffffu) {
			bool needs_scratch = frame_cursor >= 2048u;
			u64 est_agg_bytes = frame_cursor;
			for (i32 i = 0; i < n && !needs_scratch; ++i) {
				const SsaInst& inst = f.insts[i];
				if (inst.op == SsaOp::NOP || skip_inst[i]) continue;
				if (inst.op == SsaOp::CONST_BYTES || inst.op == SsaOp::SLICE_SUB || inst.op == SsaOp::INDEX_PTR
					|| (inst.op == SsaOp::PTR_OFFSET && inst.aux_u32 > 127u)
					|| (inst.op == SsaOp::CONST_STRING && typeSize(inst.type) < 16u)) {
					needs_scratch = true;
					break;
				}
				if (inst.op == SsaOp::ALLOCA && alloca_slot[i] == 0xffffffffu) {
					est_agg_bytes += typeSize(inst.aux_u32);
				}
				if (indexed_fusion[i].base_alloca != SSA_INVALID_VAL && est_agg_bytes > 60000u) {
					needs_scratch = true;
					break;
				}
			}
			if (est_agg_bytes > 60000u) needs_scratch = true;
			if (needs_scratch) scratch_base = allocFrame(32u, 8u);
		}

		// 5. Large/aggregate allocas, aggregate region results, and aggregate SSA temporaries (live after scalars!)
		for (i32 i = 0; i < n; ++i) {
			const SsaInst& inst = f.insts[i];
			if (inst.op == SsaOp::ALLOCA && alloca_slot[i] == 0xffffffffu) {
				alloca_slot[i] = allocFrame(typeSize(inst.aux_u32), 4u);
			}
		}
		for (i32 i = 0; i < n; ++i) {
			const SsaInst& inst = f.insts[i];
			if (ssaOpIsRegion(inst.op) && inst.result_count > 0) {
				u32 base = region_res_base[i];
				for (u32 r = 0; r < inst.result_count; ++r) {
					if (region_res_slots[(i32)(base + r)] == 0xffffffffu) {
						SsaTypeId rtid = f.region_result_types[(i32)(inst.result_start + r)];
						region_res_slots[(i32)(base + r)] = allocFrame(typeSize(rtid), 4u);
					}
				}
			}
		}

		ExpArray<LiveInterval> agg_pool(scratch);
		for (i32 oi = 0; oi < ordered.size(); ++oi) {
			SsaVal id = ordered[oi];
			const SsaInst& inst = f.insts[(i32)id];
			if (inst.op == SsaOp::NOP || skip_inst[(i32)id]) continue;
			if (val_slot[(i32)id] != 0xffffffffu) continue;
			if (inst.op == SsaOp::PARAM && inst.block == f.entry_block) continue;
			if (inst.op == SsaOp::ALLOCA && !alloca_needs_ptr[(i32)id]) continue;
			if (inst.op == SsaOp::REGION_RESULT) {
				u32 base = region_res_base[(i32)inst.op0];
				val_slot[(i32)id] = region_res_slots[(i32)(base + inst.aux_u32)];
				continue;
			}
			if (inst.type == SSA_TYPE_VOID) continue;
			u32 sz = typeSize(inst.type);
			u32 dpos = def_pos[(i32)id];
			u32 epos = last_use[(i32)id];
			i32 best = -1;
			for (i32 k = 0; k < agg_pool.size(); ++k) {
				if (agg_pool[k].end_pos < dpos && agg_pool[k].size == sz) {
					best = k;
					break;
				}
			}
			if (best >= 0) {
				val_slot[(i32)id] = agg_pool[best].offset;
				agg_pool[best].end_pos = epos;
			} else {
				u32 off = allocFrame(sz, 4u);
				val_slot[(i32)id] = off;
				agg_pool.push({off, sz, epos});
			}
		}

		// If params were relocated, reserve a non-overlapping copy of [0..params_raw_size) above frame_cursor
		if (params_relocated && f.entry_block != SSA_INVALID_BLOCK) {
			u32 min_base = frame_cursor > params_raw_size ? frame_cursor : params_raw_size;
			param_save_base = alignUp(min_base, 4u);
			frame_cursor = param_save_base + alignUp(params_raw_size, 4u);
			const SsaBlock& entry = f.blocks[(i32)f.entry_block];
			for (i32 i = 0; i < entry.params.size(); ++i) {
				SsaVal pid = entry.params[i];
				if (val_slot[(i32)pid] == 0xffffffffu) {
					val_slot[(i32)pid] = param_save_base + param_raw_offsets[i];
				}
			}
		}

		// 8-byte-aligned call window
		frame_cursor = alignUp(frame_cursor, 4u);
		call_window_base = alignUp(frame_cursor, 8u);
		max_frame_size = frame_cursor;

		// Per-call arg_base: default to call_window_base; for 0/1-arg CALL_DIRECT whose result slot
		// sits at or above all caller slots live across the call, place arg_base directly at val_slot[id]
		// so the callee writes its return value in-place with zero MOVs.
		call_arg_base.clear();
		call_arg_base.resize((u32)n);
		for (i32 i = 0; i < n; ++i) call_arg_base[i] = call_window_base;

		if (do_optimize) {
			u32 static_live_end = 0;
			for (i32 i = 0; i < n; ++i) {
				if (alloca_slot[i] != 0xffffffffu) {
					u32 end = alloca_slot[i] + typeSize(f.insts[i].aux_u32);
					if (end > static_live_end) static_live_end = end;
				}
			}
			for (i32 i = 0; i < n; ++i) {
				const SsaInst& ri = f.insts[i];
				if (ssaOpIsRegion(ri.op) && ri.result_count > 0) {
					u32 base = region_res_base[i];
					for (u32 r = 0; r < ri.result_count; ++r) {
						u32 s = region_res_slots[(i32)(base + r)];
						if (s != 0xffffffffu) {
							u32 end = s + typeSize(f.region_result_types[(i32)(ri.result_start + r)]);
							if (end > static_live_end) static_live_end = end;
						}
					}
				}
			}
			if (params_relocated) {
				u32 end = param_save_base + alignUp(params_raw_size, 4u);
				if (end > static_live_end) static_live_end = end;
			}

			for (i32 oi = 0; oi < ordered.size(); ++oi) {
				SsaVal id = ordered[oi];
				const SsaInst& inst = f.insts[(i32)id];
				if (inst.op != SsaOp::CALL_DIRECT || inst.extra_count > 1) continue;
				if (inst.type == SSA_TYPE_VOID || val_slot[(i32)id] == 0xffffffffu) continue;
				u32 p = def_pos[(i32)id];
				u32 live_end = static_live_end;
				for (i32 v = 0; v < n; ++v) {
					if ((SsaVal)v == id || skip_inst[v] || val_slot[v] == 0xffffffffu) continue;
					if (def_pos[v] < p && last_use[v] > p) {
						u32 end = val_slot[v] + slotAllocSize(f.insts[v].type);
						if (end > live_end) live_end = end;
					}
				}
				live_end = alignUp(live_end, 8u);
				if (val_slot[(i32)id] >= live_end && (val_slot[(i32)id] & 7u) == 0u) {
					call_arg_base[(i32)id] = val_slot[(i32)id];
				}
			}
		}

		// Post-layout zero-copy coalescing for CALL_DIRECT (1-arg & result) and RETURN
		if (do_optimize) {
			auto isCoalesceableScalarDef = [&](const SsaInst& inst) -> bool {
				switch (inst.op) {
					case SsaOp::CONST_INT: case SsaOp::CONST_FLOAT: case SsaOp::CONST_BOOL:
					case SsaOp::ADD: case SsaOp::SUB: case SsaOp::MUL: case SsaOp::DIV: case SsaOp::MOD:
					case SsaOp::NEG: case SsaOp::NOT: case SsaOp::BIT_NOT:
					case SsaOp::BIT_AND: case SsaOp::BIT_OR: case SsaOp::BIT_XOR: case SsaOp::SHL: case SsaOp::SHR:
					case SsaOp::CAST: case SsaOp::LOAD:
						return inst.type != SSA_TYPE_VOID && ssaTypeIsScalar(mod.getType(inst.type).kind);
					default:
						return false;
				}
			};
			for (i32 oi = 0; oi + 1 < ordered.size(); ++oi) {
				SsaVal id = ordered[oi];
				if (skip_inst[(i32)id]) continue;
				const SsaInst& inst = f.insts[(i32)id];
				// Find next non-skipped instruction in the same block
				i32 next_oi = oi + 1;
				while (next_oi < ordered.size() && (f.insts[(i32)ordered[next_oi]].op == SsaOp::NOP || skip_inst[(i32)ordered[next_oi]])) ++next_oi;
				if (next_oi >= ordered.size()) break;
				SsaVal nid = ordered[next_oi];
				const SsaInst& next = f.insts[(i32)nid];
				if (next.block != inst.block) continue;

				// 1. Single-arg CALL_DIRECT: write arg directly into the call's arg_base!
				if (next.op == SsaOp::CALL_DIRECT && next.extra_count == 1
					&& f.extra_vals[(i32)next.extra_start] == id
					&& call_arg_base[(i32)nid] < 2040u && use_count[(i32)id] == 1 && isCoalesceableScalarDef(inst)) {
					val_slot[(i32)id] = call_arg_base[(i32)nid];
				}
				// 2. CALL_DIRECT scalar result consumed immediately by next non-call/non-region inst: read directly from call's arg_base!
				else if (inst.op == SsaOp::CALL_DIRECT && call_arg_base[(i32)id] < 2040u && use_count[(i32)id] == 1
					&& inst.type != SSA_TYPE_VOID && ssaTypeIsScalar(mod.getType(inst.type).kind)
					&& next.op != SsaOp::CALL_DIRECT && next.op != SsaOp::CALL_INDIRECT
					&& next.op != SsaOp::MEMCPY && next.op != SsaOp::MEMZERO
					&& next.op != SsaOp::IF && next.op != SsaOp::LOOP && next.op != SsaOp::BLOCK
					&& next.op != SsaOp::CONTINUE && next.op != SsaOp::BREAK && next.op != SsaOp::YIELD_BLOCK
					&& (next.op0 == id || next.op1 == id || next.op2 == id)) {
					val_slot[(i32)id] = call_arg_base[(i32)id];
				}
				// 3. Scalar result returned immediately: write directly into r0 -> RETURN_BASE!
				else if (use_count[(i32)id] == 1 && isCoalesceableScalarDef(inst)
					&& next.op == SsaOp::RETURN && next.op0 == id
					&& inst.type == f.return_type && val_slot[(i32)id] != 0u) {
					val_slot[(i32)id] = 0u;
				}
			}
		}
	}

	u32 scratchSlot(u32 offset = 0) const {
		EX_ASSERT(scratch_base != 0xffffffffu);
		return scratch_base + offset;
	}

	u32 emitIndexedFallbackPtr(const IndexedFusion& idx_f) {
		u32 base_off = alloca_slot[(i32)idx_f.base_alloca];
		SsaTypeKind ik = mod.getType(fn->insts[(i32)idx_f.index_val].type).kind;
		if (idx_f.length != 0) {
			emitWord(EX_INSN_ABC(EX_OP_BOUNDS_CHECK, regOf(idx_f.index_val), (u8)ssaTypeToExKind(ik), 0));
			code.pushU64(idx_f.length);
		}
		u32 ptr_slot = scratchSlot(0);
		u32 stride_slot = scratchSlot(8);
		u32 idx64_slot = scratchSlot(16);
		emitWord(EX_INSN_ABC(EX_OP_FRAME_PTR, regOfOff(ptr_slot), 0, 0));
		code.pushU32(base_off);
		u8 idx_reg = regOf(idx_f.index_val);
		if (typeSize(fn->insts[(i32)idx_f.index_val].type) != 8u) {
			emitWord(EX_INSN_ABC(EX_OP_CAST, regOfOff(idx64_slot), idx_reg, 0));
			code.pushU32((u32)ssaTypeToExKind(ik) | ((u32)EX_TYPE_U64 << 8));
			idx_reg = regOfOff(idx64_slot);
		}
		emitLoadConstVal(stride_slot, SSA_TYPE_U64, idx_f.elem_size);
		emitWord(EX_INSN_ABC(EX_OP_MUL_I64, regOfOff(stride_slot), idx_reg, regOfOff(stride_slot)));
		emitWord(EX_INSN_ABC(EX_OP_ADD_I64, regOfOff(ptr_slot), regOfOff(ptr_slot), regOfOff(stride_slot)));
		return ptr_slot;
	}

	void emitBlock(SsaBlockId bid) {
		const SsaBlock& blk = fn->blocks[(i32)bid];
		for (i32 i = 0; i < blk.insts.size(); ++i) {
			SsaVal id = blk.insts[i];
			const SsaInst& inst = fn->insts[(i32)id];
			if (inst.op == SsaOp::NOP || skip_inst[(i32)id]) continue;
			cur_loc = fn->locs[(i32)id];
			emitInst(id, inst);
		}
	}

	void emitInst(SsaVal id, const SsaInst& inst) {
		u32 dst = val_slot[(i32)id];
		u32 sz = typeSize(inst.type);

		switch (inst.op) {
			case SsaOp::NOP:
			case SsaOp::PARAM:
			case SsaOp::REGION_RESULT:
			case SsaOp::UNREACHABLE:
				break;

			case SsaOp::CONST_INT:
			case SsaOp::CONST_FLOAT:
				emitLoadConstVal(dst, inst.type, inst.imm_u64);
				break;

			case SsaOp::CONST_BOOL: {
				u8 dr = dstReg(dst, 0);
				emitWord(EX_INSN_AD(EX_OP_LOAD_I16, dr, inst.imm_u64 ? 1u : 0u));
				flushDst(dst, sz, 0);
				break;
			}

			case SsaOp::CONST_ZERO:
				emitZeroFill(dst, sz);
				break;

			case SsaOp::CONST_FUNC:
				emitLoadConstVal(dst, SSA_TYPE_U32, inst.aux_u32);
				break;

			case SsaOp::CONST_STRING:
				if (sz < 16u) {
					// cstr literal: STRING_SLICE always writes a 16-byte slice, but dst is only pointer-sized,
					// so build the slice in scratch and keep just the pointer (the length would clobber the next slot)
					const u32 tmp = scratchSlot(0);
					emitWord(EX_INSN_ABC(EX_OP_STRING_SLICE, 0, 0, 0));
					code.pushU32(tmp);
					code.pushU32(inst.aux_u32);
					emitCopy(dst, tmp, sz);
					break;
				}
				emitWord(EX_INSN_ABC(EX_OP_STRING_SLICE, 0, 0, 0));
				code.pushU32(dst);
				code.pushU32(inst.aux_u32);
				break;

			case SsaOp::CONST_BYTES: {
				u32 ptr_slot = scratchSlot(0);
				emitWord(EX_INSN_ABC(EX_OP_CONST_PTR, regOfOff(ptr_slot), 0, 0));
				code.pushU32(inst.aux_u32);
				emitWord(EX_INSN_ABC(EX_OP_LOAD_PTR, 0, 0, 0));
				code.pushU32(dst);
				code.pushU32(ptr_slot);
				code.pushU32(0);
				code.pushU32(sz);
				break;
			}

			case SsaOp::ALLOCA:
				if (alloca_needs_ptr[(i32)id]) {
					u8 dr = dstReg(dst, 0);
					emitWord(EX_INSN_ABC(EX_OP_FRAME_PTR, dr, 0, 0));
					code.pushU32(alloca_slot[(i32)id]);
					flushDst(dst, 8u, 0);
				}
				break;

			case SsaOp::GLOBAL_PTR: {
				u8 dr = dstReg(dst, 0);
				emitWord(EX_INSN_ABC(EX_OP_GLOBAL_PTR, dr, 0, 0));
				code.pushU32(inst.aux_u32);
				flushDst(dst, 8u, 0);
				break;
			}

			case SsaOp::CONST_PTR: {
				u8 dr = dstReg(dst, 0);
				emitWord(EX_INSN_ABC(EX_OP_CONST_PTR, dr, 0, 0));
				code.pushU32(inst.aux_u32);
				flushDst(dst, 8u, 0);
				break;
			}

			case SsaOp::PTR_OFFSET: {
				u8 sr = loadReg(inst.op0, 0);
				u8 dr = dstReg(dst, 1);
				if (inst.aux_u32 == 0) {
					if (dr != sr) emitWord(EX_INSN_ABC(EX_OP_MOV_64, dr, sr, 0));
				} else if (inst.aux_u32 <= 127u) {
					emitWord(EX_INSN_ABC(EX_OP_ADD_I64_S8, dr, sr, (u8)inst.aux_u32));
				} else {
					u32 tmp = scratchSlot(16);
					emitLoadConstVal(tmp, SSA_TYPE_U64, inst.aux_u32);
					emitWord(EX_INSN_ABC(EX_OP_ADD_I64, dr, sr, regOfOff(tmp)));
				}
				flushDst(dst, 8u, 1);
				break;
			}

			case SsaOp::INDEX_PTR: {
				u8 br = loadReg(inst.op0, 0);
				u8 ir = loadReg(inst.op1, 1);
				u8 dr = dstReg(dst, 3);
				if (inst.aux_u32 == 1u) {
					emitWord(EX_INSN_ABC(EX_OP_ADD_I64, dr, br, ir));
				} else {
					u32 tmp = scratchSlot(16);
					u8 tr = regOfOff(tmp);
					emitLoadConstVal(tmp, SSA_TYPE_U64, inst.aux_u32);
					emitWord(EX_INSN_ABC(EX_OP_MUL_I64, tr, ir, tr));
					emitWord(EX_INSN_ABC(EX_OP_ADD_I64, dr, br, tr));
				}
				flushDst(dst, 8u, 3);
				break;
			}

			case SsaOp::LOAD: {
				const IndexedFusion& idx_f = indexed_fusion[(i32)id];
				if (idx_f.base_alloca != SSA_INVALID_VAL) {
					u32 base_off = alloca_slot[(i32)idx_f.base_alloca];
					if (base_off <= 65535u) {
						u32 isz = typeSize(fn->insts[(i32)idx_f.index_val].type);
						ex_op iop = (isz == 4u) ? EX_OP_LOAD_INDEXED_32 : EX_OP_LOAD_INDEXED_64;
						u8 ir = loadReg(idx_f.index_val, 0);
						u8 dr = dstReg(dst, 1);
						emitWord(EX_INSN_ABC(iop, dr, ir, (u8)idx_f.elem_size));
						u32 aux = (base_off & 0xffffu) | ((u32)(idx_f.length & 0xffffu) << 16);
						code.pushU32(aux);
						flushDst(dst, sz, 1);
					} else {
						u32 ptr_slot = emitIndexedFallbackPtr(idx_f);
						emitWord(EX_INSN_ABC(EX_OP_LOAD_PTR, 0, 0, 0));
						code.pushU32(dst);
						code.pushU32(ptr_slot);
						code.pushU32(0u);
						code.pushU32(sz);
					}
					break;
				}
				const SsaInst& base_inst = fn->insts[(i32)inst.op0];
				if (base_inst.op == SsaOp::ALLOCA) {
					u32 src_off = alloca_slot[(i32)inst.op0] + inst.aux_u32;
					if (fitsInReg(dst) && ssaTypeIsScalar(mod.getType(inst.type).kind) && src_off <= 65535u && ((src_off & 7u) != 0 || (src_off >> 3) >= 256u)) {
						ex_op lop = sz == 1 ? EX_OP_LOAD_F8 : sz == 2 ? EX_OP_LOAD_F16 : sz == 4 ? EX_OP_LOAD_F32 : EX_OP_LOAD_F64;
						emitWord(EX_INSN_AD(lop, regOfOff(dst), (u16)src_off));
					} else {
						emitCopy(dst, src_off, sz);
					}
				} else if (fitsInReg(dst) && fitsInReg(val_slot[(i32)inst.op0]) && ssaTypeIsScalar(mod.getType(inst.type).kind) && inst.aux_u32 <= 255u && (sz == 4u || sz == 8u)) {
					emitWord(EX_INSN_ABC(sz == 4u ? EX_OP_LOAD_PTR_32 : EX_OP_LOAD_PTR_64, regOfOff(dst), regOf(inst.op0), (u8)inst.aux_u32));
				} else {
					emitWord(EX_INSN_ABC(EX_OP_LOAD_PTR, 0, 0, 0));
					code.pushU32(dst);
					code.pushU32(val_slot[(i32)inst.op0]);
					code.pushU32(inst.aux_u32);
					code.pushU32(sz);
				}
				break;
			}

			case SsaOp::STORE: {
				SsaTypeId vtid = fn->insts[(i32)inst.op1].type;
				u32 vsz = typeSize(vtid);
				const IndexedFusion& idx_f = indexed_fusion[(i32)id];
				if (idx_f.base_alloca != SSA_INVALID_VAL) {
					u32 base_off = alloca_slot[(i32)idx_f.base_alloca];
					if (base_off <= 65535u) {
						u32 isz = typeSize(fn->insts[(i32)idx_f.index_val].type);
						ex_op iop = (isz == 4u) ? EX_OP_STORE_INDEXED_32 : EX_OP_STORE_INDEXED_64;
						u8 vr = loadReg(inst.op1, 0);
						u8 ir = loadReg(idx_f.index_val, 1);
						emitWord(EX_INSN_ABC(iop, vr, ir, (u8)idx_f.elem_size));
						u32 aux = (base_off & 0xffffu) | ((u32)(idx_f.length & 0xffffu) << 16);
						code.pushU32(aux);
					} else {
						u32 ptr_slot = emitIndexedFallbackPtr(idx_f);
						emitWord(EX_INSN_ABC(EX_OP_STORE_PTR, 0, 0, 0));
						code.pushU32(ptr_slot);
						code.pushU32(val_slot[(i32)inst.op1]);
						code.pushU32(0u);
						code.pushU32(vsz);
					}
					break;
				}
				const SsaInst& base_inst = fn->insts[(i32)inst.op0];
				if (base_inst.op == SsaOp::ALLOCA) {
					u32 dst_off = alloca_slot[(i32)inst.op0] + inst.aux_u32;
					if (fitsInReg(val_slot[(i32)inst.op1]) && ssaTypeIsScalar(mod.getType(vtid).kind) && dst_off <= 65535u && ((dst_off & 7u) != 0 || (dst_off >> 3) >= 256u)) {
						ex_op sop = vsz == 1 ? EX_OP_STORE_F8 : vsz == 2 ? EX_OP_STORE_F16 : vsz == 4 ? EX_OP_STORE_F32 : EX_OP_STORE_F64;
						emitWord(EX_INSN_AD(sop, regOf(inst.op1), (u16)dst_off));
					} else {
						emitCopy(dst_off, val_slot[(i32)inst.op1], vsz);
					}
					if ((base_inst.flags & SSA_ALLOCA_HAS_INIT) && alloca_scope_begin[(i32)inst.op0] == 0xffffffffu) {
						u32 fn_start = (u32)(u64)fn_bc->code;
						alloca_scope_begin[(i32)inst.op0] = code.count - fn_start;
					}
				} else if (fitsInReg(val_slot[(i32)inst.op0]) && fitsInReg(val_slot[(i32)inst.op1]) && ssaTypeIsScalar(mod.getType(vtid).kind) && inst.aux_u32 <= 255u && (vsz == 4u || vsz == 8u)) {
					emitWord(EX_INSN_ABC(vsz == 4u ? EX_OP_STORE_PTR_32 : EX_OP_STORE_PTR_64, regOf(inst.op0), regOf(inst.op1), (u8)inst.aux_u32));
				} else {
					emitWord(EX_INSN_ABC(EX_OP_STORE_PTR, 0, 0, 0));
					code.pushU32(val_slot[(i32)inst.op0]);
					code.pushU32(inst.aux_u32);
					code.pushU32(val_slot[(i32)inst.op1]);
					code.pushU32(vsz);
				}
				break;
			}

			case SsaOp::MEMCPY: {
				u32 tmp = call_window_base;
				if (tmp + inst.aux_u32 > max_frame_size) max_frame_size = tmp + inst.aux_u32;
				emitWord(EX_INSN_ABC(EX_OP_LOAD_PTR, 0, 0, 0));
				code.pushU32(tmp); code.pushU32(val_slot[(i32)inst.op1]); code.pushU32(0); code.pushU32(inst.aux_u32);
				emitWord(EX_INSN_ABC(EX_OP_STORE_PTR, 0, 0, 0));
				code.pushU32(val_slot[(i32)inst.op0]); code.pushU32(0); code.pushU32(tmp); code.pushU32(inst.aux_u32);
				break;
			}

			case SsaOp::MEMZERO: {
				const SsaInst& base_inst = fn->insts[(i32)inst.op0];
				if (base_inst.op == SsaOp::ALLOCA) {
					emitZeroFill(alloca_slot[(i32)inst.op0], inst.aux_u32);
				} else {
					u32 tmp = call_window_base;
					if (tmp + inst.aux_u32 > max_frame_size) max_frame_size = tmp + inst.aux_u32;
					emitZeroFill(tmp, inst.aux_u32);
					emitWord(EX_INSN_ABC(EX_OP_STORE_PTR, 0, 0, 0));
					code.pushU32(val_slot[(i32)inst.op0]); code.pushU32(0); code.pushU32(tmp); code.pushU32(inst.aux_u32);
				}
				break;
			}

			case SsaOp::EXTRACT: {
				u32 src_off = val_slot[(i32)inst.op0] + inst.aux_u32;
				if (sz == 8u && fitsInReg(dst) && src_off <= 65535u && ((src_off & 7u) != 0 || (src_off >> 3) >= 256u)) {
					emitWord(EX_INSN_AD(EX_OP_LOAD_F64, regOfOff(dst), (u16)src_off));
				} else {
					emitCopy(dst, src_off, sz);
				}
				break;
			}

			case SsaOp::INSERT: {
				u32 agg_sz = typeSize(inst.type);
				u32 fsz = typeSize(fn->insts[(i32)inst.op1].type);
				emitCopy(dst, val_slot[(i32)inst.op0], agg_sz);
				emitCopy(dst + inst.aux_u32, val_slot[(i32)inst.op1], fsz);
				break;
			}

			case SsaOp::ADD:
			case SsaOp::SUB:
			case SsaOp::MUL: {
				SsaTypeKind tk = mod.getType(inst.type).kind;
				SsaVal fa = SSA_INVALID_VAL, fb = SSA_INVALID_VAL, fc = SSA_INVALID_VAL;
				ex_op fma_op = EX_OP_MADD_F64;
				if (matchFma(*fn, inst, fa, fb, fc, fma_op)
					&& val_slot[(i32)fa] != 0xffffffffu && val_slot[(i32)fb] != 0xffffffffu && val_slot[(i32)fc] != 0xffffffffu) {
					u8 far = loadReg(fa, 0);
					u8 fbr = loadReg(fb, 1);
					u8 fcr = loadReg(fc, 2);
					u8 dr = dstReg(dst, 0);
					emitWord(EX_INSN_ABC(fma_op, dr, far, fbr));
					code.pushU32(fcr);
					flushDst(dst, sz, 0);
					break;
				}
				u8 lr = loadReg(inst.op0, 0);
				u8 dr = dstReg(dst, 0);
				// Fast 1-word small-immediate & INC/DEC for 32/64-bit ints
				if (do_optimize && (inst.op == SsaOp::ADD || inst.op == SsaOp::SUB)
					&& (tk == SsaTypeKind::I32 || tk == SsaTypeKind::U32 || tk == SsaTypeKind::I64 || tk == SsaTypeKind::U64)) {
					const SsaInst& ri = fn->insts[(i32)inst.op1];
					if (ri.op == SsaOp::CONST_INT) {
						i64 imm = (tk == SsaTypeKind::I32 || tk == SsaTypeKind::U32) ? (i64)(i32)ri.imm_u64 : (i64)ri.imm_u64;
						if (inst.op == SsaOp::SUB) imm = (i64)(0ull - (u64)imm);
						bool is64 = (tk == SsaTypeKind::I64 || tk == SsaTypeKind::U64);
						if (fitsInReg(dst) && dr == lr && imm == 1) { emitWord(EX_INSN_ABC(is64 ? EX_OP_INC_I64 : EX_OP_INC_I32, dr, 0, 0)); break; }
						if (fitsInReg(dst) && dr == lr && imm == -1) { emitWord(EX_INSN_ABC(is64 ? EX_OP_DEC_I64 : EX_OP_DEC_I32, dr, 0, 0)); break; }
						if (imm >= -128 && imm <= 127) {
							emitWord(EX_INSN_ABC(is64 ? EX_OP_ADD_I64_S8 : EX_OP_ADD_I32_S8, dr, lr, (u8)(i8)imm));
							flushDst(dst, sz, 0);
							break;
						}
					}
				}
				u8 rr = loadReg(inst.op1, 1);
				ex_op op;
				if (tk == SsaTypeKind::F32) op = inst.op == SsaOp::ADD ? EX_OP_ADD_F32 : inst.op == SsaOp::SUB ? EX_OP_SUB_F32 : EX_OP_MUL_F32;
				else if (tk == SsaTypeKind::F64) op = inst.op == SsaOp::ADD ? EX_OP_ADD_F64 : inst.op == SsaOp::SUB ? EX_OP_SUB_F64 : EX_OP_MUL_F64;
				else if (sz == 8u) op = inst.op == SsaOp::ADD ? EX_OP_ADD_I64 : inst.op == SsaOp::SUB ? EX_OP_SUB_I64 : EX_OP_MUL_I64;
				else op = inst.op == SsaOp::ADD ? EX_OP_ADD_I32 : inst.op == SsaOp::SUB ? EX_OP_SUB_I32 : EX_OP_MUL_I32;
				emitWord(EX_INSN_ABC(op, dr, lr, rr));
				flushDst(dst, sz, 0);
				break;
			}

			case SsaOp::DIV:
			case SsaOp::MOD: {
				SsaTypeKind tk = mod.getType(inst.type).kind;
				ex_op op = EX_OP_DIV_I32;
				if (inst.op == SsaOp::DIV) {
					switch (tk) {
						case SsaTypeKind::I8: op = EX_OP_DIV_I8; break;
						case SsaTypeKind::U8: op = EX_OP_DIV_U8; break;
						case SsaTypeKind::I16: op = EX_OP_DIV_I16; break;
						case SsaTypeKind::U16: op = EX_OP_DIV_U16; break;
						case SsaTypeKind::I32: op = EX_OP_DIV_I32; break;
						case SsaTypeKind::U32: op = EX_OP_DIV_U32; break;
						case SsaTypeKind::I64: op = EX_OP_DIV_I64; break;
						case SsaTypeKind::U64: op = EX_OP_DIV_U64; break;
						case SsaTypeKind::F32: op = EX_OP_DIV_F32; break;
						case SsaTypeKind::F64: op = EX_OP_DIV_F64; break;
						default: EX_ASSERT(false); break;
					}
				} else {
					switch (tk) {
						case SsaTypeKind::I8: op = EX_OP_MOD_I8; break;
						case SsaTypeKind::U8: op = EX_OP_MOD_U8; break;
						case SsaTypeKind::I16: op = EX_OP_MOD_I16; break;
						case SsaTypeKind::U16: op = EX_OP_MOD_U16; break;
						case SsaTypeKind::I32: op = EX_OP_MOD_I32; break;
						case SsaTypeKind::U32: op = EX_OP_MOD_U32; break;
						case SsaTypeKind::I64: op = EX_OP_MOD_I64; break;
						case SsaTypeKind::U64: op = EX_OP_MOD_U64; break;
						default: EX_ASSERT(false); break;
					}
				}
				u8 lr = loadReg(inst.op0, 0), rr = loadReg(inst.op1, 1), dr = dstReg(dst, 0);
				emitWord(EX_INSN_ABC(op, dr, lr, rr));
				flushDst(dst, sz, 0);
				break;
			}

			case SsaOp::BIT_AND:
			case SsaOp::BIT_OR:
			case SsaOp::BIT_XOR: {
				ex_op op = inst.op == SsaOp::BIT_AND ? (sz == 8u ? EX_OP_BAND_64 : EX_OP_BAND_32)
					: inst.op == SsaOp::BIT_OR ? (sz == 8u ? EX_OP_BOR_64 : EX_OP_BOR_32)
					: (sz == 8u ? EX_OP_BXOR_64 : EX_OP_BXOR_32);
				u8 lr = loadReg(inst.op0, 0), rr = loadReg(inst.op1, 1), dr = dstReg(dst, 0);
				emitWord(EX_INSN_ABC(op, dr, lr, rr));
				flushDst(dst, sz, 0);
				break;
			}

			case SsaOp::SHL: {
				ex_op op = sz == 1 ? EX_OP_SHL_8 : sz == 2 ? EX_OP_SHL_16 : sz == 4 ? EX_OP_SHL_32 : EX_OP_SHL_64;
				u8 lr = loadReg(inst.op0, 0), rr = loadReg(inst.op1, 1), dr = dstReg(dst, 0);
				emitWord(EX_INSN_ABC(op, dr, lr, rr));
				flushDst(dst, sz, 0);
				break;
			}

			case SsaOp::SHR: {
				SsaTypeKind tk = mod.getType(inst.type).kind;
				ex_op op = EX_OP_SHR_I32;
				switch (tk) {
					case SsaTypeKind::I8: op = EX_OP_SHR_I8; break;
					case SsaTypeKind::U8: op = EX_OP_SHR_U8; break;
					case SsaTypeKind::I16: op = EX_OP_SHR_I16; break;
					case SsaTypeKind::U16: op = EX_OP_SHR_U16; break;
					case SsaTypeKind::I32: op = EX_OP_SHR_I32; break;
					case SsaTypeKind::U32: op = EX_OP_SHR_U32; break;
					case SsaTypeKind::I64: op = EX_OP_SHR_I64; break;
					case SsaTypeKind::U64: op = EX_OP_SHR_U64; break;
					default: EX_ASSERT(false); break;
				}
				u8 lr = loadReg(inst.op0, 0), rr = loadReg(inst.op1, 1), dr = dstReg(dst, 0);
				emitWord(EX_INSN_ABC(op, dr, lr, rr));
				flushDst(dst, sz, 0);
				break;
			}

			case SsaOp::NEG: {
				SsaTypeKind tk = mod.getType(inst.type).kind;
				ex_op op = tk == SsaTypeKind::F32 ? EX_OP_NEG_F32 : tk == SsaTypeKind::F64 ? EX_OP_NEG_F64
					: sz == 8u ? EX_OP_NEG_I64 : EX_OP_NEG_I32;
				u8 lr = loadReg(inst.op0, 0), dr = dstReg(dst, 0);
				emitWord(EX_INSN_ABC(op, dr, lr, 0));
				flushDst(dst, sz, 0);
				break;
			}

			case SsaOp::SQRT: {
				SsaTypeKind tk = mod.getType(inst.type).kind;
				ex_op op = tk == SsaTypeKind::F32 ? EX_OP_SQRT_F32 : EX_OP_SQRT_F64;
				u8 lr = loadReg(inst.op0, 0), dr = dstReg(dst, 0);
				emitWord(EX_INSN_ABC(op, dr, lr, 0));
				flushDst(dst, sz, 0);
				break;
			}

			case SsaOp::NOT: {
				u8 lr = loadReg(inst.op0, 0), dr = dstReg(dst, 0);
				emitWord(EX_INSN_ABC(EX_OP_NOT, dr, lr, 0));
				flushDst(dst, sz, 0);
				break;
			}

			case SsaOp::BIT_NOT: {
				u8 lr = loadReg(inst.op0, 0), dr = dstReg(dst, 0);
				emitWord(EX_INSN_ABC(sz == 8u ? EX_OP_BNOT_64 : EX_OP_BNOT_32, dr, lr, 0));
				flushDst(dst, sz, 0);
				break;
			}

			case SsaOp::EQ:
			case SsaOp::NE:
			case SsaOp::LT:
			case SsaOp::LE:
			case SsaOp::GT:
			case SsaOp::GE: {
				ex_op op = inst.op == SsaOp::EQ ? EX_OP_EQ : inst.op == SsaOp::NE ? EX_OP_NE
					: inst.op == SsaOp::LT ? EX_OP_LT : inst.op == SsaOp::LE ? EX_OP_LE
					: inst.op == SsaOp::GT ? EX_OP_GT : EX_OP_GE;
				SsaTypeKind tk = mod.getType(fn->insts[(i32)inst.op0].type).kind;
				u8 lr = loadReg(inst.op0, 0), rr = loadReg(inst.op1, 1), dr = dstReg(dst, 0);
				emitWord(EX_INSN_ABC(op, dr, lr, rr));
				code.pushU32((u32)ssaTypeToExKind(tk));
				flushDst(dst, sz, 0);
				break;
			}

			case SsaOp::CAST: {
				SsaTypeKind sk = mod.getType(fn->insts[(i32)inst.op0].type).kind;
				SsaTypeKind dk = mod.getType(inst.type).kind;
				if ((sk == SsaTypeKind::PTR && (dk == SsaTypeKind::PTR || dk == SsaTypeKind::U64))
					|| (sk == SsaTypeKind::U64 && dk == SsaTypeKind::PTR)) {
					emitCopy(dst, val_slot[(i32)inst.op0], 8u);
				} else {
					ex_type_kind es = sk == SsaTypeKind::PTR ? EX_TYPE_U64 : ssaTypeToExKind(sk);
					ex_type_kind ed = dk == SsaTypeKind::PTR ? EX_TYPE_U64 : ssaTypeToExKind(dk);
					u8 sr = loadReg(inst.op0, 0), dr = dstReg(dst, 0);
					emitWord(EX_INSN_ABC(EX_OP_CAST, dr, sr, 0));
					code.pushU32((u32)es | ((u32)ed << 8));
					flushDst(dst, sz, 0);
				}
				break;
			}

			case SsaOp::SELECT: {
				JumpPatch jf = emitCondJumpPlaceholder(EX_OP_JZ, loadReg(inst.op0, 0));
				emitCopy(dst, val_slot[(i32)inst.op1], sz);
				JumpPatch je = emitJumpPlaceholder();
				patchJump(jf, code.count);
				emitCopy(dst, val_slot[(i32)inst.op2], sz);
				patchJump(je, code.count);
				break;
			}

			case SsaOp::BOUNDS_CHECK: {
				SsaTypeKind ik = mod.getType(fn->insts[(i32)inst.op0].type).kind;
				emitWord(EX_INSN_ABC(EX_OP_BOUNDS_CHECK, loadReg(inst.op0, 0), (u8)ssaTypeToExKind(ik), 0));
				code.pushU64(inst.imm_u64);
				break;
			}

			case SsaOp::SLICE_MAKE:
				emitCopy(dst, val_slot[(i32)inst.op0], 8u);
				emitCopy(dst + 8u, val_slot[(i32)inst.op1], 8u);
				break;

			case SsaOp::SLICE_SUB: {
				u32 src_slice = scratchSlot(0);
				if (inst.flags & (SSA_SLICE_SOURCE_IS_ARRAY | SSA_SLICE_SOURCE_IS_SCALAR)) {
					if (fn->insts[(i32)inst.op0].op == SsaOp::ALLOCA) {
						emitWord(EX_INSN_ABC(EX_OP_FRAME_PTR, regOfOff(src_slice), 0, 0));
						code.pushU32(alloca_slot[(i32)inst.op0]);
					} else {
						emitCopy(src_slice, val_slot[(i32)inst.op0], 8u);
					}
					emitLoadConstVal(src_slice + 8u, SSA_TYPE_I64, inst.imm_u64);
				} else {
					src_slice = val_slot[(i32)inst.op0];
				}
				u32 begin_slot = scratchSlot(16);
				u32 end_slot = scratchSlot(24);
				if (inst.op1 != SSA_INVALID_VAL) begin_slot = val_slot[(i32)inst.op1];
				else emitLoadConstVal(begin_slot, SSA_TYPE_I64, 0);
				if (inst.op2 != SSA_INVALID_VAL) end_slot = val_slot[(i32)inst.op2];
				else emitCopy(end_slot, src_slice + 8u, 8u);
				emitWord(EX_INSN_ABC(EX_OP_SLICE, 0, 0, 0));
				code.pushU32(dst);
				code.pushU32(src_slice);
				code.pushU32(begin_slot);
				code.pushU32(end_slot);
				code.pushU32(inst.aux_u32);
				break;
			}

			case SsaOp::SLICE_PTR: {
				SsaTypeKind ik = mod.getType(fn->insts[(i32)inst.op1].type).kind;
				u8 ir = loadReg(inst.op1, 0);
				u8 dr = dstReg(dst, 1);
				emitWord(EX_INSN_ABC(EX_OP_SLICE_REF, dr, ir, (u8)ssaTypeToExKind(ik)));
				code.pushU32(val_slot[(i32)inst.op0]);
				code.pushU32(inst.aux_u32);
				flushDst(dst, 8u, 1);
				break;
			}

			case SsaOp::SLICE_LEN: {
				u32 src_off = val_slot[(i32)inst.op0] + 8u;
				if (fitsInReg(dst) && src_off <= 65535u && ((src_off & 7u) != 0 || (src_off >> 3) >= 256u)) {
					emitWord(EX_INSN_AD(EX_OP_LOAD_F64, regOfOff(dst), (u16)src_off));
				} else {
					emitCopy(dst, src_off, 8u);
				}
				break;
			}

			case SsaOp::SLICE_EQ: {
				u8 dr = dstReg(dst, 0);
				emitWord(EX_INSN_ABC(EX_OP_SLICE_EQ, dr, inst.flags, 0));
				code.pushU32(val_slot[(i32)inst.op0]);
				code.pushU32(val_slot[(i32)inst.op1]);
				code.pushU32(inst.aux_u32);
				flushDst(dst, 1u, 0);
				break;
			}

			case SsaOp::CALL_DIRECT: {
				const SsaFunction* callee = mod.functions[(i32)inst.aux_u32];
				const bool aligned_abi = callee && usesAlignedDirectCallAbi(*callee);
				u32 cbase = call_arg_base[(i32)id];
				u32 arg_off = cbase;
				for (u32 i = 0; i < inst.extra_count; ++i) {
					SsaVal av = fn->extra_vals[(i32)(inst.extra_start + i)];
					SsaTypeId atid = fn->insts[(i32)av].type;
					u32 asz = typeSize(atid);
					emitCopy(arg_off, val_slot[(i32)av], asz);
					arg_off += aligned_abi ? slotAllocSize(atid) : asz;
				}
				u32 needed = arg_off > cbase + sz ? arg_off : cbase + sz;
				if (needed > max_frame_size) max_frame_size = needed;
				if (!(callee && callee->is_extern) && (cbase & 7u) == 0u && (cbase >> 3) < 256u && inst.aux_u32 < 65536u) {
					emitWord(EX_INSN_AD(EX_OP_CALL_DIRECT_S, (u8)(cbase >> 3), (u16)inst.aux_u32));
				} else {
					emitWord(EX_INSN_ABC(callee && callee->is_extern ? EX_OP_CALL_NATIVE : EX_OP_CALL_DIRECT, 0, 0, 0));
					code.pushU32(inst.aux_u32);
					code.pushU32(cbase);
				}
				if (sz > 0) emitCopy(dst, cbase, sz);
				break;
			}

			case SsaOp::CALL_INDIRECT: {
				emitCopy(call_window_base, val_slot[(i32)inst.op0], 4u);
				u32 arg_off = call_window_base + 4u;
				u32 total_arg_size = 0;
				for (u32 i = 0; i < inst.extra_count; ++i) {
					SsaVal av = fn->extra_vals[(i32)(inst.extra_start + i)];
					u32 asz = typeSize(fn->insts[(i32)av].type);
					emitCopy(arg_off, val_slot[(i32)av], asz);
					arg_off += asz;
					total_arg_size += asz;
				}
				u32 needed = arg_off > call_window_base + sz ? arg_off : call_window_base + sz;
				if (needed > max_frame_size) max_frame_size = needed;
				emitWord(EX_INSN_ABC(EX_OP_CALL_INDIRECT, 0, 0, 0));
				code.pushU32(call_window_base);
				code.pushU32(total_arg_size);
				code.pushU32(sz);
				if (sz > 0) emitCopy(dst, call_window_base, sz);
				break;
			}

			case SsaOp::YIELD:
				emitWord(EX_INSN_ABC(EX_OP_YIELD, 0, 0, 0));
				code.pushU32(sz > 0 ? dst : 0xffffffffu);
				code.pushU32(inst.aux_u32);
				code.pushU32(sz);
				break;

			case SsaOp::PANIC:
				emitWord(EX_INSN_ABC(EX_OP_PANIC, 0, 0, 0));
				code.pushU32(val_slot[(i32)inst.op0]);
				break;

			case SsaOp::IF: {
				// Fast path: `IF(cond) { BREAK(depth); }` -> single conditional jump!
				if (do_optimize && inst.result_count == 0 && inst.blocks.block1 == SSA_INVALID_BLOCK) {
					const SsaBlock& tb = fn->blocks[(i32)inst.blocks.block0];
					SsaVal only_inst = SSA_INVALID_VAL;
					u32 live_cnt = 0;
					for (i32 k = 0; k < tb.insts.size(); ++k) {
						if (fn->insts[(i32)tb.insts[k]].op != SsaOp::NOP && !skip_inst[(i32)tb.insts[k]]) {
							only_inst = tb.insts[k];
							++live_cnt;
						}
					}
					if (live_cnt == 1 && fn->insts[(i32)only_inst].op == SsaOp::BREAK && fn->insts[(i32)only_inst].extra_count == 0) {
						u32 depth = fn->insts[(i32)only_inst].aux_u32;
						ActiveRegion* target = nullptr;
						for (i32 k = active_regions.size() - 1; k >= 0; --k) {
							if (active_regions[k]->kind == SsaOp::LOOP || active_regions[k]->kind == SsaOp::BLOCK) {
								if (depth == 0) { target = active_regions[k]; break; }
								--depth;
							}
						}
						if (target) {
							bool emitted = false;
							if (inst.op0 != SSA_INVALID_VAL) {
								const SsaInst& ci = fn->insts[(i32)inst.op0];
								if (ci.op >= SsaOp::EQ && ci.op <= SsaOp::GE && ci.block == inst.block) {
									SsaTypeKind tk = mod.getType(fn->insts[(i32)ci.op0].type).kind;
									ex_op jop = cmpJumpOp(ci.op, tk, true);
									if ((int)jop != 0) {
										target->break_patches.push(emitCmpJumpForInst(ci, true));
										emitted = true;
									}
								}
							}
							if (!emitted) {
								target->break_patches.push(emitCondJumpPlaceholder(EX_OP_JNZ, loadReg(inst.op0, 0)));
							}
							break;
						}
					}
				}

				ActiveRegion reg(scratch);
				reg.kind = SsaOp::IF;
				reg.region_val = id;
				active_regions.push(&reg);

				JumpPatch j_else = {0, 0};
				bool emitted_cmp = false;
				if (do_optimize && inst.op0 != SSA_INVALID_VAL) {
					const SsaInst& ci = fn->insts[(i32)inst.op0];
					if (ci.op >= SsaOp::EQ && ci.op <= SsaOp::GE && ci.block == inst.block) {
						SsaTypeKind tk = mod.getType(fn->insts[(i32)ci.op0].type).kind;
						ex_op jop = cmpJumpOp(ci.op, tk, false);
						if ((int)jop != 0) {
							j_else = emitCmpJumpForInst(ci, false);
							emitted_cmp = true;
						}
					}
				}
				if (!emitted_cmp) {
					j_else = emitCondJumpPlaceholder(EX_OP_JZ, loadReg(inst.op0, 0));
				}

				emitBlock(inst.blocks.block0);
				if (inst.blocks.block1 != SSA_INVALID_BLOCK) {
					JumpPatch j_end = emitJumpPlaceholder();
					patchJump(j_else, code.count);
					emitBlock(inst.blocks.block1);
					patchJump(j_end, code.count);
				} else {
					patchJump(j_else, code.count);
				}
				for (i32 p = 0; p < reg.break_patches.size(); ++p) patchJump(reg.break_patches[p], code.count);
				active_regions.pop_back();
				break;
			}

			case SsaOp::LOOP: {
				const SsaBlock& body = fn->blocks[(i32)inst.blocks.block0];
				if (inst.extra_count > 0) {
					ExpArray<u32> dsts(scratch), srcs(scratch), szs(scratch);
					for (u32 i = 0; i < inst.extra_count; ++i) {
						SsaVal init_v = fn->extra_vals[(i32)(inst.extra_start + i)];
						SsaVal param_v = body.params[(i32)i];
						dsts.push(val_slot[(i32)param_v]);
						srcs.push(val_slot[(i32)init_v]);
						szs.push(typeSize(fn->insts[(i32)param_v].type));
					}
					u32 dst_arr[64], src_arr[64], sz_arr[64];
					if (inst.extra_count <= 64) {
						for (u32 i = 0; i < inst.extra_count; ++i) { dst_arr[i] = dsts[i]; src_arr[i] = srcs[i]; sz_arr[i] = szs[i]; }
						emitParallelCopy(dst_arr, src_arr, sz_arr, inst.extra_count);
					} else {
						u32 stage = call_window_base;
						for (u32 i = 0; i < inst.extra_count; ++i) { emitCopy(stage, srcs[i], szs[i]); stage += alignUp(szs[i], 8u); }
						if (stage > max_frame_size) max_frame_size = stage;
						stage = call_window_base;
						for (u32 i = 0; i < inst.extra_count; ++i) { emitCopy(dsts[i], stage, szs[i]); stage += alignUp(szs[i], 8u); }
					}
				}
				ActiveRegion reg(scratch);
				reg.kind = SsaOp::LOOP;
				reg.region_val = id;
				reg.body_block = inst.blocks.block0;
				reg.loop_header_offset = code.count;

				// Loop inversion: if the loop starts with a pure/alloca-load condition + `if (cond) break(0)`
				// and ends with `continue(0)`, emit the guard once at entry and rotate the inverted check
				// to the back-edge (1 branch per iteration instead of 2).
				i32 guard_idx = -1;
				i32 last_idx = -1;
				if (do_optimize && body.params.empty() && body.insts.size() >= 2) {
					for (i32 k = body.insts.size() - 1; k >= 0; --k) {
						SsaVal kid = body.insts[k];
						if (fn->insts[(i32)kid].op != SsaOp::NOP && !skip_inst[(i32)kid]) {
							if (fn->insts[(i32)kid].op == SsaOp::CONTINUE && fn->insts[(i32)kid].aux_u32 == 0) {
								last_idx = k;
							}
							break;
						}
					}
					if (last_idx > 0) {
						bool prefix_ok = true;
						for (i32 k = 0; k < last_idx; ++k) {
							SsaVal kid = body.insts[k];
							const SsaInst& ki = fn->insts[(i32)kid];
							if (ki.op == SsaOp::NOP || skip_inst[(i32)kid]) continue;
							if (ki.op == SsaOp::IF) {
								if (ki.result_count == 0 && ki.blocks.block1 == SSA_INVALID_BLOCK && ki.op0 != SSA_INVALID_VAL) {
									const SsaBlock& tb = fn->blocks[(i32)ki.blocks.block0];
									u32 lc = 0; SsaVal oi = SSA_INVALID_VAL;
									for (i32 j = 0; j < tb.insts.size(); ++j) {
										if (fn->insts[(i32)tb.insts[j]].op != SsaOp::NOP && !skip_inst[(i32)tb.insts[j]]) {
											oi = tb.insts[j];
											++lc;
										}
									}
									if (lc == 1 && fn->insts[(i32)oi].op == SsaOp::BREAK && fn->insts[(i32)oi].aux_u32 == 0 && fn->insts[(i32)oi].extra_count == 0) {
										guard_idx = k;
									}
								}
								break;
							}
							bool is_alloca_load = (ki.op == SsaOp::LOAD && ki.op0 != SSA_INVALID_VAL && fn->insts[(i32)ki.op0].op == SsaOp::ALLOCA);
							if (!ssaOpIsPure(ki.op) && !is_alloca_load) {
								prefix_ok = false;
								break;
							}
						}
						if (!prefix_ok) guard_idx = -1;
					}
				}

				if (guard_idx >= 0) {
					SsaVal guard_id = body.insts[guard_idx];
					const SsaInst& guard_inst = fn->insts[(i32)guard_id];
					SsaVal cond_v = guard_inst.op0;
					const SsaInst& ci = fn->insts[(i32)cond_v];
					bool use_fused_cmp = false;
					ex_op exit_jop = (ex_op)0;
					ex_op back_jop = (ex_op)0;
					if (ci.op >= SsaOp::EQ && ci.op <= SsaOp::GE && ci.block == inst.blocks.block0) {
						SsaTypeKind tk = mod.getType(fn->insts[(i32)ci.op0].type).kind;
						exit_jop = cmpJumpOp(ci.op, tk, true);
						back_jop = cmpJumpOp(ci.op, tk, false);
						if ((int)exit_jop != 0 && (int)back_jop != 0) use_fused_cmp = true;
					}

					auto emitPrefix = [&]() {
						for (i32 k = 0; k < guard_idx; ++k) {
							SsaVal kid = body.insts[k];
							const SsaInst& ki = fn->insts[(i32)kid];
							if (ki.op == SsaOp::NOP || skip_inst[(i32)kid]) continue;
							cur_loc = fn->locs[(i32)kid];
							emitInst(kid, ki);
						}
					};

					// 1. Entry guard: exit if condition is true
					emitPrefix();
					cur_loc = fn->locs[(i32)guard_id];
					if (use_fused_cmp) {
						reg.break_patches.push(emitCmpJumpForInst(ci, true));
					} else {
						reg.break_patches.push(emitCondJumpPlaceholder(EX_OP_JNZ, regOf(cond_v)));
					}

					// 2. Loop body (skipping leading guard and trailing CONTINUE(0))
					u32 body_start = code.count;
					reg.invert_loop = true;
					active_regions.push(&reg);
					for (i32 k = guard_idx + 1; k < last_idx; ++k) {
						SsaVal kid = body.insts[k];
						const SsaInst& ki = fn->insts[(i32)kid];
						if (ki.op == SsaOp::NOP || skip_inst[(i32)kid]) continue;
						cur_loc = fn->locs[(i32)kid];
						emitInst(kid, ki);
					}

					// 3. Back-edge condition check (inner CONTINUE(0) targets land here)
					for (i32 p = 0; p < reg.continue_patches.size(); ++p) patchJump(reg.continue_patches[p], code.count);
					u32 pre_prefix_count = code.count;
					emitPrefix();
					cur_loc = fn->locs[(i32)guard_id];
					JumpPatch back_jp;
					bool fused_inc_jlt = false;
					if (use_fused_cmp && (back_jop == EX_OP_JLT_I32 || back_jop == EX_OP_JLT_I64)
						&& reg.continue_patches.empty()
						&& code.count == pre_prefix_count && code.count >= body_start + 4u) {
						i8 dummy_imm = 0;
						const bool is_i64 = (back_jop == EX_OP_JLT_I64);
						// Only fuse into INC_JLT when rhs is a register (not a skipped s8 imm!)
						if (!skip_inst[(i32)ci.op1] && (is_i64 || !tryGetI32S8Imm(*fn, ci.op1, dummy_imm))) {
							u32 prev_w = 0;
							memcpy(&prev_w, code.data + code.count - 4u, 4u);
							const ex_op expected_inc = is_i64 ? EX_OP_INC_I64 : EX_OP_INC_I32;
							if (prev_w == EX_INSN_ABC(expected_inc, regOf(ci.op0), 0, 0)) {
								code.count -= 4u;
								back_jp = emitCmpJumpPlaceholder(is_i64 ? EX_OP_INC_JLT_I64 : EX_OP_INC_JLT_I32, regOf(ci.op0), regOf(ci.op1));
								fused_inc_jlt = true;
							}
						}
					}
					if (!fused_inc_jlt) {
						if (use_fused_cmp) {
							back_jp = emitCmpJumpForInst(ci, false);
						} else {
							back_jp = emitCondJumpPlaceholder(EX_OP_JZ, regOf(cond_v));
						}
					}
					patchJump(back_jp, body_start);

					for (i32 p = 0; p < reg.break_patches.size(); ++p) patchJump(reg.break_patches[p], code.count);
					active_regions.pop_back();
					break;
				}

				active_regions.push(&reg);

				emitBlock(inst.blocks.block0);

				for (i32 p = 0; p < reg.break_patches.size(); ++p) patchJump(reg.break_patches[p], code.count);
				active_regions.pop_back();
				break;
			}

			case SsaOp::BLOCK: {
				ActiveRegion reg(scratch);
				reg.kind = SsaOp::BLOCK;
				reg.region_val = id;
				active_regions.push(&reg);

				emitBlock(inst.blocks.block0);

				for (i32 p = 0; p < reg.break_patches.size(); ++p) patchJump(reg.break_patches[p], code.count);
				active_regions.pop_back();
				break;
			}

			case SsaOp::YIELD_BLOCK: {
				if (inst.extra_count > 0) {
					ActiveRegion* top = active_regions.back();
					u32 base = region_res_base[(i32)top->region_val];
					for (u32 i = 0; i < inst.extra_count; ++i) {
						SsaVal v = fn->extra_vals[(i32)(inst.extra_start + i)];
						emitCopy(region_res_slots[(i32)(base + i)], val_slot[(i32)v], typeSize(fn->insts[(i32)v].type));
					}
				}
				break;
			}

			case SsaOp::BREAK: {
				u32 depth = inst.aux_u32;
				ActiveRegion* target = nullptr;
				for (i32 k = active_regions.size() - 1; k >= 0; --k) {
					if (active_regions[k]->kind == SsaOp::LOOP || active_regions[k]->kind == SsaOp::BLOCK) {
						if (depth == 0) { target = active_regions[k]; break; }
						--depth;
					}
				}
				EX_ASSERT(target);
				if (inst.extra_count > 0) {
					u32 base = region_res_base[(i32)target->region_val];
					for (u32 i = 0; i < inst.extra_count; ++i) {
						SsaVal v = fn->extra_vals[(i32)(inst.extra_start + i)];
						emitCopy(region_res_slots[(i32)(base + i)], val_slot[(i32)v], typeSize(fn->insts[(i32)v].type));
					}
				}
				// Fallthrough optimization: if BREAK exits the immediately enclosing BLOCK and is its last inst, no JUMP needed!
				bool fallthrough = false;
				if (target == active_regions.back() && target->kind == SsaOp::BLOCK) {
					const SsaBlock& bblk = fn->blocks[(i32)inst.block];
					if (bblk.insts.size() > 0 && bblk.insts.back() == id && fn->insts[(i32)target->region_val].blocks.block0 == inst.block) {
						fallthrough = true;
					}
				}
				if (!fallthrough) target->break_patches.push(emitJumpPlaceholder());
				break;
			}

			case SsaOp::CONTINUE: {
				u32 depth = inst.aux_u32;
				ActiveRegion* target = nullptr;
				for (i32 k = active_regions.size() - 1; k >= 0; --k) {
					if (active_regions[k]->kind == SsaOp::LOOP) {
						if (depth == 0) { target = active_regions[k]; break; }
						--depth;
					}
				}
				EX_ASSERT(target);
				if (inst.extra_count > 0) {
					const SsaBlock& body = fn->blocks[(i32)target->body_block];
					if (inst.extra_count <= 64) {
						u32 dst_arr[64], src_arr[64], sz_arr[64];
						for (u32 i = 0; i < inst.extra_count; ++i) {
							SsaVal v = fn->extra_vals[(i32)(inst.extra_start + i)];
							SsaVal param_v = body.params[(i32)i];
							dst_arr[i] = val_slot[(i32)param_v];
							src_arr[i] = val_slot[(i32)v];
							sz_arr[i] = typeSize(fn->insts[(i32)param_v].type);
						}
						emitParallelCopy(dst_arr, src_arr, sz_arr, inst.extra_count);
					} else {
						u32 stage = call_window_base;
						for (u32 i = 0; i < inst.extra_count; ++i) {
							SsaVal v = fn->extra_vals[(i32)(inst.extra_start + i)];
							u32 vsz = typeSize(fn->insts[(i32)v].type);
							emitCopy(stage, val_slot[(i32)v], vsz);
							stage += alignUp(vsz, 8u);
						}
						if (stage > max_frame_size) max_frame_size = stage;
						stage = call_window_base;
						for (u32 i = 0; i < inst.extra_count; ++i) {
							SsaVal param_v = body.params[(i32)i];
							u32 psz = typeSize(fn->insts[(i32)param_v].type);
							emitCopy(val_slot[(i32)param_v], stage, psz);
							stage += alignUp(psz, 8u);
						}
					}
				}
				if (target->invert_loop) {
					target->continue_patches.push(emitJumpPlaceholder());
				} else {
					JumpPatch p = emitJumpPlaceholder();
					patchJump(p, target->loop_header_offset);
				}
				break;
			}

			case SsaOp::RETURN: {
				if (inst.op0 == SSA_INVALID_VAL) {
					emitWord(EX_INSN_ABC(EX_OP_RETURN_BASE, 0, 0, 0));
				} else {
					u32 rsz = typeSize(fn->return_type);
					if (val_slot[(i32)inst.op0] == 0u) {
						emitWord(EX_INSN_ABC(EX_OP_RETURN_BASE, 0, 0, 0));
					} else {
						emitWord(EX_INSN_ABC(EX_OP_RETURN, 0, 0, 0));
						code.pushU32(val_slot[(i32)inst.op0]);
						code.pushU32(rsz);
					}
				}
				break;
			}
		}
	}

	void emitFunction(const SsaFunction& f, ex_function_bc& out_fn) {
		fn = &f;
		fn_bc = &out_fn;
		memset(&out_fn, 0, sizeof(out_fn));
		out_fn.name = f.name;
		out_fn.unit_path = f.unit_path;
		out_fn.kind = f.is_extern ? EX_FUNCTION_NATIVE : EX_FUNCTION_SCRIPT;
		out_fn.is_builtin_native = f.is_builtin_native;
		out_fn.return_size = typeSize(f.return_type);
		out_fn.return_kind = f.return_ex_kind != EX_TYPE_INVALID ? f.return_ex_kind : ssaTypeToExKind(mod.getType(f.return_type).kind);
		out_fn.return_type_index = f.return_ex_type_index;
		for (i32 i = 0; i < f.param_types.size(); ++i) out_fn.param_size += typeSize(f.param_types[i]);

		u32 fn_code_start = code.count;
		out_fn.code = (u8*)(u64)fn_code_start;
		i32 sm_start = code.source_map.size();

		if (!f.has_body) {
			out_fn.frame_size = out_fn.param_size;
			return;
		}

		layoutFrame(f);

		// If large params were relocated, copy raw [0..params_raw_size) to param_save_base first,
		// then unpack scalar params into their low aligned slots.
		if (params_relocated && f.entry_block != SSA_INVALID_BLOCK) {
			cur_loc = SSA_INVALID_LOC;
			emitCopy(param_save_base, 0u, params_raw_size);
			const SsaBlock& entry = f.blocks[(i32)f.entry_block];
			for (i32 i = 0; i < entry.params.size(); ++i) {
				SsaVal pid = entry.params[i];
				if (!ssaTypeIsScalar(mod.getType(f.insts[(i32)pid].type).kind)) continue;
				u32 sz = typeSize(f.insts[(i32)pid].type);
				u32 src = param_save_base + param_raw_offsets[i];
				u32 dst = val_slot[(i32)pid];
				if (fitsInReg(dst) && src <= 65535u) {
					ex_op lop = sz == 1 ? EX_OP_LOAD_F8 : sz == 2 ? EX_OP_LOAD_F16 : sz == 4 ? EX_OP_LOAD_F32 : EX_OP_LOAD_F64;
					emitWord(EX_INSN_AD(lop, regOfOff(dst), (u16)src));
				} else {
					emitCopy(dst, src, sz);
				}
			}
		}
		// If packed params were unaligned (e.g. (i32, i32) or (u8, i32)), unpack them in reverse order
		// into 8-byte-aligned slots at offset 0 (used by ex_call / CALL_INDIRECT). Direct Evox calls
		// pass aligned args and enter directly at `fast_entry_offset` with zero prologue copies.
		else if (params_need_unpack && f.entry_block != SSA_INVALID_BLOCK) {
			cur_loc = SSA_INVALID_LOC;
			const SsaBlock& entry = f.blocks[(i32)f.entry_block];
			for (i32 i = entry.params.size() - 1; i >= 0; --i) {
				SsaVal pid = entry.params[i];
				u32 sz = typeSize(f.insts[(i32)pid].type);
				u32 raw = param_raw_offsets[i];
				u32 dst = val_slot[(i32)pid];
				if (dst == raw) continue;
				if (ssaTypeIsScalar(mod.getType(f.insts[(i32)pid].type).kind) && fitsInReg(dst) && raw <= 65535u) {
					ex_op lop = sz == 1 ? EX_OP_LOAD_F8 : sz == 2 ? EX_OP_LOAD_F16 : sz == 4 ? EX_OP_LOAD_F32 : EX_OP_LOAD_F64;
					emitWord(EX_INSN_AD(lop, regOfOff(dst), (u16)raw));
				} else {
					emitCopy(dst, raw, sz);
				}
			}
			out_fn.fast_entry_offset = code.count - fn_code_start;
		}

		emitBlock(f.entry_block);

		out_fn.code_size = code.count - fn_code_start;
		out_fn.frame_size = alignUp(max_frame_size > out_fn.return_size ? max_frame_size : out_fn.return_size, 8u);

		i32 sm_count = code.source_map.size() - sm_start;
		if (sm_count > 0) {
			out_fn.source_map = (ex_bytecode_source_map_entry*)host.arena.allocate(host.arena.user_data, sizeof(ex_bytecode_source_map_entry) * (u32)sm_count, alignof(ex_bytecode_source_map_entry));
			out_fn.source_map_count = (u32)sm_count;
			for (i32 i = 0; i < sm_count; ++i) {
				ex_bytecode_source_map_entry e = code.source_map[sm_start + i];
				e.code_offset -= fn_code_start;
				out_fn.source_map[i] = e;
			}
		}

		u32 named_count = 0;
		for (i32 i = 0; i < f.allocas.size(); ++i) {
			const SsaAllocaMeta& m = f.allocas[i];
			if (m.name.length > 0 && f.insts[(i32)m.alloca_inst].op == SsaOp::ALLOCA) ++named_count;
		}
		if (named_count > 0) {
			out_fn.locals = (ex_bytecode_local_debug_entry*)host.arena.allocate(host.arena.user_data, sizeof(ex_bytecode_local_debug_entry) * named_count, alignof(ex_bytecode_local_debug_entry));
			u32 li = 0;
			for (i32 i = 0; i < f.allocas.size(); ++i) {
				const SsaAllocaMeta& m = f.allocas[i];
				if (m.name.length == 0 || f.insts[(i32)m.alloca_inst].op != SsaOp::ALLOCA) continue;
				ex_bytecode_local_debug_entry& e = out_fn.locals[li++];
				e.name = m.name;
				e.offset = alloca_slot[(i32)m.alloca_inst];
				e.byte_size = typeSize(f.insts[(i32)m.alloca_inst].aux_u32);
				e.type_index = m.ex_type_index;
				u32 sb = alloca_scope_begin[(i32)m.alloca_inst];
				e.scope_begin_offset = (sb == 0xffffffffu) ? 0u : sb;
			}
			out_fn.local_count = named_count;
		}
	}
};

} // namespace

ex_bytecode* ssaEmitBytecode(const SsaModule& ssa_mod, ex_host* host, ex_arena& scratch, bool do_optimize) {
	if (!host) return nullptr;

	ex_bytecode* bc = (ex_bytecode*)host->arena.allocate(host->arena.user_data, sizeof(ex_bytecode), alignof(ex_bytecode));
	memset(bc, 0, sizeof(*bc));
	bc->host = host;
	bc->arena = &host->arena;

	// Copy module metadata from self-contained SsaModule into ex_bytecode
	if (ssa_mod.units.size() > 0) {
		bc->unit_count = (u32)ssa_mod.units.size();
		bc->units = (ex_bytecode_unit*)host->arena.allocate(host->arena.user_data, sizeof(ex_bytecode_unit) * bc->unit_count, alignof(ex_bytecode_unit));
		for (u32 i = 0; i < bc->unit_count; ++i) bc->units[i] = ssa_mod.units[(i32)i];
	}
	if (ssa_mod.unit_imports.size() > 0) {
		bc->unit_import_count = (u32)ssa_mod.unit_imports.size();
		bc->unit_imports = (u32*)host->arena.allocate(host->arena.user_data, sizeof(u32) * bc->unit_import_count, alignof(u32));
		for (u32 i = 0; i < bc->unit_import_count; ++i) bc->unit_imports[i] = ssa_mod.unit_imports[(i32)i];
	}
	bc->global_size = ssa_mod.global_size;
	if (ssa_mod.global_debug.size() > 0) {
		bc->global_debug_count = (u32)ssa_mod.global_debug.size();
		bc->global_debug = (ex_bytecode_global_debug_entry*)host->arena.allocate(host->arena.user_data, sizeof(ex_bytecode_global_debug_entry) * bc->global_debug_count, alignof(ex_bytecode_global_debug_entry));
		for (u32 i = 0; i < bc->global_debug_count; ++i) bc->global_debug[i] = ssa_mod.global_debug[(i32)i];
	}
	if (ssa_mod.locations.size() > 0) {
		bc->location_count = (u32)ssa_mod.locations.size();
		bc->locations = (ex_bytecode_location*)host->arena.allocate(host->arena.user_data, sizeof(ex_bytecode_location) * bc->location_count, alignof(ex_bytecode_location));
		for (u32 i = 0; i < bc->location_count; ++i) bc->locations[i] = ssa_mod.locations[(i32)i];
	}
	if (ssa_mod.type_info.size() > 0) {
		bc->type_info_count = (u32)ssa_mod.type_info.size();
		bc->type_info_capacity = bc->type_info_count;
		bc->type_info = (ex_type*)host->arena.allocate(host->arena.user_data, sizeof(ex_type) * bc->type_info_count, alignof(ex_type));
		for (u32 i = 0; i < bc->type_info_count; ++i) {
			bc->type_info[i] = ssa_mod.type_info[(i32)i];
			bc->type_info[i].bytecode = bc;
		}
	}
	if (ssa_mod.type_attributes.size() > 0) {
		bc->type_attribute_count = (u32)ssa_mod.type_attributes.size();
		bc->type_attribute_capacity = bc->type_attribute_count;
		bc->type_attributes = (ex_type_attribute_info*)host->arena.allocate(host->arena.user_data, sizeof(ex_type_attribute_info) * bc->type_attribute_count, alignof(ex_type_attribute_info));
		for (u32 i = 0; i < bc->type_attribute_count; ++i) bc->type_attributes[i] = ssa_mod.type_attributes[(i32)i];
	}
	if (ssa_mod.type_fields.size() > 0) {
		bc->type_field_count = (u32)ssa_mod.type_fields.size();
		bc->type_field_capacity = bc->type_field_count;
		bc->type_fields = (ex_type_field_info*)host->arena.allocate(host->arena.user_data, sizeof(ex_type_field_info) * bc->type_field_count, alignof(ex_type_field_info));
		for (u32 i = 0; i < bc->type_field_count; ++i) bc->type_fields[i] = ssa_mod.type_fields[(i32)i];
	}
	if (ssa_mod.type_member_indices.size() > 0) {
		bc->type_member_count = (u32)ssa_mod.type_member_indices.size();
		bc->type_member_capacity = bc->type_member_count;
		bc->type_member_indices = (u32*)host->arena.allocate(host->arena.user_data, sizeof(u32) * bc->type_member_count, alignof(u32));
		for (u32 i = 0; i < bc->type_member_count; ++i) bc->type_member_indices[i] = ssa_mod.type_member_indices[(i32)i];
	}
	if (ssa_mod.type_enum_values.size() > 0) {
		bc->type_enum_value_count = (u32)ssa_mod.type_enum_values.size();
		bc->type_enum_value_capacity = bc->type_enum_value_count;
		bc->type_enum_values = (ex_type_enum_value_info*)host->arena.allocate(host->arena.user_data, sizeof(ex_type_enum_value_info) * bc->type_enum_value_count, alignof(ex_type_enum_value_info));
		for (u32 i = 0; i < bc->type_enum_value_count; ++i) bc->type_enum_values[i] = ssa_mod.type_enum_values[(i32)i];
	}

	bc->function_count = (u32)ssa_mod.functions.size();
	bc->function_capacity = bc->function_count;
	bc->has_global_init = ssa_mod.has_global_init;
	if (bc->function_count > 0) {
		bc->functions = (ex_function_bc*)host->arena.allocate(host->arena.user_data, sizeof(ex_function_bc) * bc->function_count, alignof(ex_function_bc));
	}

	BcEmitter emitter(*host, scratch, ssa_mod, *bc);
	emitter.do_optimize = do_optimize;
	for (u32 i = 0; i < bc->function_count; ++i) {
		emitter.emitFunction(*ssa_mod.functions[(i32)i], bc->functions[i]);
	}

	u8* final_code = nullptr;
	if (emitter.code.count > 0) {
		final_code = (u8*)host->arena.allocate(host->arena.user_data, emitter.code.count, 4);
		memcpy(final_code, emitter.code.data, emitter.code.count);
	}
	for (u32 i = 0; i < bc->function_count; ++i) {
		bc->functions[i].code = bc->functions[i].code_size ? (final_code + (u64)bc->functions[i].code) : nullptr;
	}

	if (ssa_mod.strings.size() > 0) {
		bc->string_count = (u32)ssa_mod.strings.size();
		bc->strings = (ex_string_view*)host->arena.allocate(host->arena.user_data, sizeof(ex_string_view) * bc->string_count, alignof(ex_string_view));
		for (u32 i = 0; i < bc->string_count; ++i) bc->strings[i] = ssa_mod.strings[(i32)i];
	}

	if (ssa_mod.const_data.size() > 0) {
		bc->const_data_size = (u32)ssa_mod.const_data.size();
		bc->const_data = (u8*)host->arena.allocate(host->arena.user_data, bc->const_data_size, 16);
		for (u32 i = 0; i < bc->const_data_size; ++i) bc->const_data[i] = ssa_mod.const_data[(i32)i];
	}
	if (ssa_mod.const_relocs.size() > 0) {
		bc->const_reloc_count = (u32)ssa_mod.const_relocs.size();
		bc->const_relocs = (u32*)host->arena.allocate(host->arena.user_data, sizeof(u32) * bc->const_reloc_count, alignof(u32));
		for (u32 i = 0; i < bc->const_reloc_count; ++i) bc->const_relocs[i] = ssa_mod.const_relocs[(i32)i];
		ex_bytecode_relocate_const_data(bc, bc->const_data, true);
	}

	return bc;
}

ex_bytecode* ssaCompileToBytecode(ex_module* module, ex_host* host, ex_bytecode_compile_options* options) {
	if (!module || !host) return nullptr;

	ex_arena scratch = {};
	ex_default_arena_create(&scratch);
	struct ScratchArenaGuard {
		ex_arena* arena;
		~ScratchArenaGuard() { ex_default_arena_destroy(arena); }
	} scratch_guard{&scratch};

	SsaModule* ssa_mod = ssaLowerAstModule(module, host, scratch);
	if (!ssa_mod) return nullptr;

#ifndef NDEBUG
	if (!ssaVerifyModule(*ssa_mod, host)) {
		if (host->print) {
			for (i32 i = 0; i < ssa_mod->functions.size(); ++i) {
				if (ssa_mod->functions[i] && !ssaVerifyFunction(*ssa_mod, *ssa_mod->functions[i], nullptr)) {
					ssaDumpFunction(*ssa_mod, *ssa_mod->functions[i], host->print, host->diagnostics_userdata);
				}
			}
		}
		EX_ASSERT(false);
	}
#endif

	const bool do_optimize = options && options->optimize;
	if (do_optimize) {
		ssaOptimizeModule(*ssa_mod, host);
#ifndef NDEBUG
		EX_ASSERT(ssaVerifyModule(*ssa_mod, host));
#endif
	}

	return ssaEmitBytecode(*ssa_mod, host, scratch, do_optimize);
}
