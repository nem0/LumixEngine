#include "ssa_ir.h"
#include <math.h>
#include <string.h>

namespace {

void applyReplacements(SsaFunction& fn, const ExpArray<SsaVal>& repl) {
	auto resolve = [&](SsaVal v) -> SsaVal {
		if (v == SSA_INVALID_VAL) return v;
		while (v < (SsaVal)repl.size() && repl[(i32)v] != v && repl[(i32)v] != SSA_INVALID_VAL) {
			v = repl[(i32)v];
		}
		return v;
	};
	for (i32 i = 0; i < fn.insts.size(); ++i) {
		SsaInst& inst = fn.insts[i];
		if (inst.op == SsaOp::NOP) continue;
		ssaForEachOperandMut(fn, inst, [&](SsaVal& v) { v = resolve(v); });
	}
}

void computeUseCounts(const SsaFunction& fn, ExpArray<u32>& uses) {
	uses.clear();
	for (i32 i = 0; i < fn.insts.size(); ++i) uses.push(0);
	auto bump = [&](SsaVal v) {
		if (v != SSA_INVALID_VAL && v < (SsaVal)uses.size()) ++uses[(i32)v];
	};
	for (i32 i = 0; i < fn.insts.size(); ++i) {
		const SsaInst& inst = fn.insts[i];
		if (inst.op == SsaOp::NOP) continue;
		ssaForEachOperand(fn, inst, bump);
	}
}

// Pass 1: Hoist constants out of nested blocks/loops into entry_block so they are
// materialized once per function (or folded directly as immediates) and deduplicated by GVN.
bool passHoistConstants(const SsaModule& mod, SsaFunction& fn) {
	if (fn.entry_block == SSA_INVALID_BLOCK) return false;
	bool changed = false;

	auto isHoistableConst = [](SsaOp op) {
		return op == SsaOp::CONST_INT || op == SsaOp::CONST_FLOAT
			|| op == SsaOp::CONST_BOOL || op == SsaOp::CONST_FUNC
			|| op == SsaOp::GLOBAL_PTR || op == SsaOp::CONST_PTR;
	};

	// Insert hoisted constants right after entry_block's allocas.
	SsaBlock& entry = fn.blocks[(i32)fn.entry_block];
	i32 insert_pos = 0;
	while (insert_pos < entry.insts.size() && fn.insts[(i32)entry.insts[insert_pos]].op == SsaOp::ALLOCA) {
		++insert_pos;
	}

	ExpArray<SsaVal> to_hoist(mod.arena);
	for (i32 bi = 0; bi < fn.blocks.size(); ++bi) {
		if ((SsaBlockId)bi == fn.entry_block) continue;
		SsaBlock& blk = fn.blocks[bi];
		i32 write = 0;
		for (i32 i = 0; i < blk.insts.size(); ++i) {
			SsaVal id = blk.insts[i];
			SsaInst& inst = fn.insts[(i32)id];
			if (isHoistableConst(inst.op)) {
				inst.block = fn.entry_block;
				to_hoist.push(id);
				changed = true;
			} else {
				blk.insts[write++] = id;
			}
		}
		blk.insts.resize((u32)write);
	}

	if (to_hoist.size() > 0) {
		ExpArray<SsaVal> rebuilt(mod.arena);
		for (i32 i = 0; i < insert_pos; ++i) rebuilt.push(entry.insts[i]);
		for (i32 i = 0; i < to_hoist.size(); ++i) rebuilt.push(to_hoist[i]);
		for (i32 i = insert_pos; i < entry.insts.size(); ++i) rebuilt.push(entry.insts[i]);
		entry.insts.clear();
		for (i32 i = 0; i < rebuilt.size(); ++i) entry.insts.push(rebuilt[i]);
	}
	return changed;
}

// Pass 2: Structured Mem2Reg (promote non-escaping scalar allocas across IF, BLOCK, and LOOP
// into REGION_RESULTs and LOOP PARAMs/CONTINUE args, using a compact per-alloca table).
bool passMem2Reg(const SsaModule& mod, SsaFunction& fn) {
	if (fn.entry_block == SSA_INVALID_BLOCK) return false;
	const i32 n = fn.insts.size();
	if (n == 0) return false;

	ExpArray<u8> escapes(mod.arena);
	ExpArray<u32> store_count(mod.arena);
	ExpArray<u32> load_count(mod.arena);
	ExpArray<SsaVal> single_store_val(mod.arena);
	ExpArray<SsaBlockId> single_store_block(mod.arena);
	for (i32 i = 0; i < n; ++i) {
		escapes.push(0);
		store_count.push(0);
		load_count.push(0);
		single_store_val.push(SSA_INVALID_VAL);
		single_store_block.push(SSA_INVALID_BLOCK);
	}

	auto markEscapes = [&](SsaVal v) {
		if (v != SSA_INVALID_VAL && v < (SsaVal)n && fn.insts[(i32)v].op == SsaOp::ALLOCA) {
			escapes[(i32)v] = 1;
		}
	};

	for (i32 i = 0; i < n; ++i) {
		const SsaInst& inst = fn.insts[i];
		if (inst.op == SsaOp::NOP) continue;
		if (inst.op == SsaOp::LOAD && inst.op0 < (SsaVal)n && fn.insts[(i32)inst.op0].op == SsaOp::ALLOCA) {
			if (inst.aux_u32 != 0 || inst.type != fn.insts[(i32)inst.op0].aux_u32) {
				escapes[(i32)inst.op0] = 1;
			} else {
				load_count[(i32)inst.op0]++;
			}
			continue;
		}
		if (inst.op == SsaOp::STORE && inst.op0 < (SsaVal)n && fn.insts[(i32)inst.op0].op == SsaOp::ALLOCA) {
			if (inst.aux_u32 != 0 || fn.insts[(i32)inst.op1].type != fn.insts[(i32)inst.op0].aux_u32) {
				escapes[(i32)inst.op0] = 1;
			} else {
				store_count[(i32)inst.op0]++;
				single_store_val[(i32)inst.op0] = inst.op1;
				single_store_block[(i32)inst.op0] = inst.block;
			}
			markEscapes(inst.op1);
			continue;
		}
		ssaForEachOperand(fn, inst, markEscapes);
	}

	// Collect up to 64 promotable non-escaping scalar allocas in entry_block,
	// and separately collect non-escaping non-scalar allocas for intra-block forwarding.
	ExpArray<SsaVal> promo_allocas(mod.arena);
	ExpArray<SsaTypeId> promo_types(mod.arena);
	ExpArray<i32> val_to_slot(mod.arena);
	ExpArray<SsaVal> agg_allocas(mod.arena);
	ExpArray<i32> val_to_agg(mod.arena);
	for (i32 i = 0; i < n; ++i) {
		val_to_slot.push(-1);
		val_to_agg.push(-1);
	}

	const SsaBlock& entry_blk = fn.blocks[(i32)fn.entry_block];
	for (i32 i = 0; i < entry_blk.insts.size(); ++i) {
		SsaVal id = entry_blk.insts[i];
		const SsaInst& inst = fn.insts[(i32)id];
		if (inst.op != SsaOp::ALLOCA || escapes[(i32)id]) continue;
		if (load_count[(i32)id] == 0 && store_count[(i32)id] == 0) continue;
		SsaTypeId tid = inst.aux_u32;
		if (ssaTypeIsScalar(mod.getType(tid).kind) && promo_allocas.size() < 64) {
			val_to_slot[(i32)id] = promo_allocas.size();
			promo_allocas.push(id);
			promo_types.push(tid);
		} else if (!ssaTypeIsScalar(mod.getType(tid).kind)) {
			val_to_agg[(i32)id] = agg_allocas.size();
			agg_allocas.push(id);
		}
	}

	const i32 P = promo_allocas.size();
	const i32 A = agg_allocas.size();
	if (P == 0 && A == 0) return false;

	bool changed = false;
	ExpArray<SsaVal> repl(mod.arena);
	for (i32 i = 0; i < n; ++i) repl.push((SsaVal)i);

	auto resolveRepl = [&](SsaVal v) -> SsaVal {
		while (v != SSA_INVALID_VAL && v < (SsaVal)repl.size() && repl[(i32)v] != v && repl[(i32)v] != SSA_INVALID_VAL) {
			v = repl[(i32)v];
		}
		return v;
	};

	// Precompute per-region bitmask of written promotable scalar slots, and whether blocks end in YIELD_BLOCK.
	ExpArray<u64> region_writes(mod.arena);
	for (i32 i = 0; i < n; ++i) region_writes.push(0ull);

	auto blockEndsWithYield = [&](SsaBlockId bid) -> bool {
		if (bid == SSA_INVALID_BLOCK) return false;
		const SsaBlock& b = fn.blocks[(i32)bid];
		for (i32 i = b.insts.size() - 1; i >= 0; --i) {
			SsaOp op = fn.insts[(i32)b.insts[i]].op;
			if (op == SsaOp::NOP) continue;
			return op == SsaOp::YIELD_BLOCK;
		}
		return false;
	};

	auto collectWrites = [&](auto&& self, SsaBlockId bid) -> u64 {
		u64 mask = 0ull;
		const SsaBlock& blk = fn.blocks[(i32)bid];
		for (i32 i = 0; i < blk.insts.size(); ++i) {
			SsaVal id = blk.insts[i];
			const SsaInst& inst = fn.insts[(i32)id];
			if (inst.op == SsaOp::NOP) continue;
			if (inst.op == SsaOp::STORE && inst.op0 < (SsaVal)n) {
				i32 s = val_to_slot[(i32)inst.op0];
				if (s >= 0) mask |= (1ull << (u32)s);
			} else if (inst.op == SsaOp::IF) {
				u64 m = self(self, inst.blocks.block0);
				if (inst.blocks.block1 != SSA_INVALID_BLOCK) m |= self(self, inst.blocks.block1);
				region_writes[(i32)id] = m;
				mask |= m;
			} else if (inst.op == SsaOp::LOOP || inst.op == SsaOp::BLOCK) {
				u64 m = self(self, inst.blocks.block0);
				region_writes[(i32)id] = m;
				mask |= m;
			}
		}
		return mask;
	};
	if (P > 0) collectWrites(collectWrites, fn.entry_block);

	// Initialize entry values for promotable scalar slots (lazy CONST_ZERO only if needed before first store).
	ExpArray<SsaVal> init_zero(mod.arena);
	for (i32 s = 0; s < P; ++s) init_zero.push(SSA_INVALID_VAL);
	auto getZeroVal = [&](i32 s) -> SsaVal {
		if (init_zero[s] == SSA_INVALID_VAL) {
			SsaInst z = {};
			z.op = SsaOp::CONST_ZERO;
			z.type = promo_types[s];
			init_zero[s] = fn.insertAfterAllocas(fn.entry_block, z, fn.locs[(i32)promo_allocas[s]]);
		}
		return init_zero[s];
	};

	auto appendExtraVals = [&](SsaVal inst_id, const SsaVal* extra, u32 add_count) {
		if (add_count == 0) return;
		u32 old_start = fn.insts[(i32)inst_id].extra_start;
		u32 old_count = fn.insts[(i32)inst_id].extra_count;
		u32 new_start = (u32)fn.extra_vals.size();
		for (u32 k = 0; k < old_count; ++k) {
			fn.extra_vals.push(resolveRepl(fn.extra_vals[(i32)(old_start + k)]));
		}
		for (u32 k = 0; k < add_count; ++k) {
			fn.extra_vals.push(extra[k]);
		}
		fn.insts[(i32)inst_id].extra_start = new_start;
		fn.insts[(i32)inst_id].extra_count = (u16)(old_count + add_count);
	};

	auto appendRegionResultTypes = [&](SsaVal reg_id, const SsaTypeId* types, u32 add_count) -> u32 {
		u32 old_start = fn.insts[(i32)reg_id].result_start;
		u32 old_count = fn.insts[(i32)reg_id].result_count;
		if (add_count == 0) return old_count;
		u32 new_start = (u32)fn.region_result_types.size();
		for (u32 k = 0; k < old_count; ++k) {
			fn.region_result_types.push(fn.region_result_types[(i32)(old_start + k)]);
		}
		for (u32 k = 0; k < add_count; ++k) {
			fn.region_result_types.push(types[k]);
		}
		fn.insts[(i32)reg_id].result_start = new_start;
		fn.insts[(i32)reg_id].result_count = (u16)(old_count + add_count);
		return old_count;
	};

	struct ActivePromoRegion {
		SsaOp kind;
		SsaVal region_id;
		u64 param_mask;
		u64 result_mask;
	};
	ExpArray<ActivePromoRegion> active_regions(mod.arena);
	ExpArray<u8> agg_entry_store_seen(mod.arena);
	for (i32 a = 0; a < A; ++a) agg_entry_store_seen.push(0);

	// Compact recursive rewrite: per-block state is O(P + A) instead of O(N).
	auto walkBlock = [&](auto&& self, SsaBlockId bid, const ExpArray<SsaVal>* inherited_promo, const ExpArray<SsaVal>* inherited_agg) -> void {
		ExpArray<SsaVal> cur_promo(mod.arena);
		for (i32 s = 0; s < P; ++s) {
			cur_promo.push(inherited_promo ? (*inherited_promo)[s] : SSA_INVALID_VAL);
		}
		ExpArray<SsaVal> cur_agg(mod.arena);
		for (i32 a = 0; a < A; ++a) {
			SsaVal aid = agg_allocas[a];
			SsaVal v = inherited_agg ? (*inherited_agg)[a] : SSA_INVALID_VAL;
			if (v == SSA_INVALID_VAL && store_count[(i32)aid] == 1 && single_store_block[(i32)aid] == fn.entry_block && agg_entry_store_seen[a]) {
				v = resolveRepl(single_store_val[(i32)aid]);
			}
			cur_agg.push(v);
		}

		// Copy instruction list because we may insert REGION_RESULTs or CONST_ZERO into entry_block.
		ExpArray<SsaVal> orig_insts(mod.arena);
		{
			const SsaBlock& blk = fn.blocks[(i32)bid];
			for (i32 i = 0; i < blk.insts.size(); ++i) orig_insts.push(blk.insts[i]);
		}
		ExpArray<SsaVal> rebuilt(mod.arena);
		bool blk_rebuilt = false;

		for (i32 i = 0; i < orig_insts.size(); ++i) {
			SsaVal id = orig_insts[i];
			SsaOp op = fn.insts[(i32)id].op;
			if (op == SsaOp::NOP) {
				rebuilt.push(id);
				continue;
			}

			if (op == SsaOp::STORE && fn.insts[(i32)id].op0 < (SsaVal)n) {
				SsaVal dst = fn.insts[(i32)id].op0;
				i32 s = val_to_slot[(i32)dst];
				if (s >= 0) {
					cur_promo[s] = resolveRepl(fn.insts[(i32)id].op1);
					fn.insts[(i32)id].op = SsaOp::NOP;
					changed = true;
					rebuilt.push(id);
					continue;
				}
				i32 a = val_to_agg[(i32)dst];
				if (a >= 0) {
					cur_agg[a] = resolveRepl(fn.insts[(i32)id].op1);
					if (bid == fn.entry_block && store_count[(i32)dst] == 1) agg_entry_store_seen[a] = 1;
				}
				rebuilt.push(id);
				continue;
			}

			if (op == SsaOp::LOAD && fn.insts[(i32)id].op0 < (SsaVal)n) {
				SsaVal src = fn.insts[(i32)id].op0;
				i32 s = val_to_slot[(i32)src];
				if (s >= 0) {
					SsaVal val = cur_promo[s];
					if (val == SSA_INVALID_VAL) {
						val = getZeroVal(s);
						cur_promo[s] = val;
					}
					repl[(i32)id] = val;
					fn.insts[(i32)id].op = SsaOp::NOP;
					changed = true;
					rebuilt.push(id);
					continue;
				}
				i32 a = val_to_agg[(i32)src];
				if (a >= 0) {
					SsaVal known = cur_agg[a];
					if (known != SSA_INVALID_VAL) {
						repl[(i32)id] = known;
						fn.insts[(i32)id].op = SsaOp::NOP;
						changed = true;
					} else {
						cur_agg[a] = id;
					}
				}
				rebuilt.push(id);
				continue;
			}

			if (op == SsaOp::IF) {
				SsaBlockId b0 = fn.insts[(i32)id].blocks.block0;
				SsaBlockId b1 = fn.insts[(i32)id].blocks.block1;
				u64 wmask = id < (SsaVal)n ? region_writes[(i32)id] : 0ull;
				bool then_yields = blockEndsWithYield(b0);
				bool has_else = b1 != SSA_INVALID_BLOCK;
				bool else_yields = has_else ? blockEndsWithYield(b1) : true;

				// Only thread results when at least one arm can fall through AND can have written values.
				u64 rmask = 0ull;
				if (wmask != 0ull) {
					if (then_yields || (has_else && else_yields)) {
						rmask = wmask;
					}
				}

				u32 base_res_idx = 0;
				if (rmask != 0ull) {
					SsaTypeId rtypes[64];
					u32 rcnt = 0;
					for (i32 s = 0; s < P; ++s) {
						if (rmask & (1ull << (u32)s)) {
							if (cur_promo[s] == SSA_INVALID_VAL) cur_promo[s] = getZeroVal(s);
							rtypes[rcnt++] = promo_types[s];
						}
					}
					base_res_idx = appendRegionResultTypes(id, rtypes, rcnt);
					if (!has_else) {
						// Create synthetic else_block yielding pre-IF values.
						b1 = fn.createBlock(mod.arena, bid, id);
						fn.insts[(i32)id].blocks.block1 = b1;
						SsaInst yb = {};
						yb.op = SsaOp::YIELD_BLOCK;
						yb.type = SSA_TYPE_VOID;
						fn.addInst(b1, yb, fn.locs[(i32)id]);
						has_else = true;
					}
					changed = true;
				}

				active_regions.push({SsaOp::IF, id, 0ull, rmask});
				self(self, b0, &cur_promo, &cur_agg);
				if (has_else) self(self, b1, &cur_promo, &cur_agg);
				active_regions.pop_back();

				rebuilt.push(id);
				if (rmask != 0ull) {
					u32 ridx = base_res_idx;
					for (i32 s = 0; s < P; ++s) {
						if (rmask & (1ull << (u32)s)) {
							SsaInst rr = {};
							rr.op = SsaOp::REGION_RESULT;
							rr.type = promo_types[s];
							rr.op0 = id;
							rr.aux_u32 = ridx++;
							SsaVal rr_id = fn.addInst(SSA_INVALID_BLOCK, rr, fn.locs[(i32)id]);
							fn.insts[(i32)rr_id].block = bid;
							rebuilt.push(rr_id);
							cur_promo[s] = rr_id;
							blk_rebuilt = true;
						}
					}
				}
				for (i32 a = 0; a < A; ++a) {
					SsaVal aid = agg_allocas[a];
					if (!(store_count[(i32)aid] == 1 && single_store_block[(i32)aid] == fn.entry_block && agg_entry_store_seen[a])) cur_agg[a] = SSA_INVALID_VAL;
				}
				continue;
			}

			if (op == SsaOp::BLOCK) {
				SsaBlockId b0 = fn.insts[(i32)id].blocks.block0;
				u64 rmask = id < (SsaVal)n ? region_writes[(i32)id] : 0ull;
				u32 base_res_idx = 0;
				if (rmask != 0ull) {
					SsaTypeId rtypes[64];
					u32 rcnt = 0;
					for (i32 s = 0; s < P; ++s) {
						if (rmask & (1ull << (u32)s)) {
							if (cur_promo[s] == SSA_INVALID_VAL) cur_promo[s] = getZeroVal(s);
							rtypes[rcnt++] = promo_types[s];
						}
					}
					base_res_idx = appendRegionResultTypes(id, rtypes, rcnt);
					changed = true;
				}

				active_regions.push({SsaOp::BLOCK, id, 0ull, rmask});
				self(self, b0, &cur_promo, &cur_agg);
				active_regions.pop_back();

				rebuilt.push(id);
				if (rmask != 0ull) {
					u32 ridx = base_res_idx;
					for (i32 s = 0; s < P; ++s) {
						if (rmask & (1ull << (u32)s)) {
							SsaInst rr = {};
							rr.op = SsaOp::REGION_RESULT;
							rr.type = promo_types[s];
							rr.op0 = id;
							rr.aux_u32 = ridx++;
							SsaVal rr_id = fn.addInst(SSA_INVALID_BLOCK, rr, fn.locs[(i32)id]);
							fn.insts[(i32)rr_id].block = bid;
							rebuilt.push(rr_id);
							cur_promo[s] = rr_id;
							blk_rebuilt = true;
						}
					}
				}
				for (i32 a = 0; a < A; ++a) {
					SsaVal aid = agg_allocas[a];
					if (!(store_count[(i32)aid] == 1 && single_store_block[(i32)aid] == fn.entry_block && agg_entry_store_seen[a])) cur_agg[a] = SSA_INVALID_VAL;
				}
				continue;
			}

			if (op == SsaOp::LOOP) {
				SsaBlockId b0 = fn.insts[(i32)id].blocks.block0;
				u64 wmask = id < (SsaVal)n ? region_writes[(i32)id] : 0ull;
				ExpArray<SsaVal> loop_promo(mod.arena);
				for (i32 s = 0; s < P; ++s) loop_promo.push(cur_promo[s]);

				u32 base_res_idx = 0;
				if (wmask != 0ull) {
					SsaVal init_vals[64];
					SsaTypeId rtypes[64];
					u32 cnt = 0;
					for (i32 s = 0; s < P; ++s) {
						if (wmask & (1ull << (u32)s)) {
							if (cur_promo[s] == SSA_INVALID_VAL) cur_promo[s] = getZeroVal(s);
							init_vals[cnt] = cur_promo[s];
							rtypes[cnt] = promo_types[s];
							SsaInst pinst = {};
							pinst.op = SsaOp::PARAM;
							pinst.type = promo_types[s];
							pinst.aux_u32 = (u32)fn.blocks[(i32)b0].params.size();
							SsaVal pval = fn.addInst(b0, pinst, fn.locs[(i32)id]);
							loop_promo[s] = pval;
							++cnt;
						}
					}
					appendExtraVals(id, init_vals, cnt);
					base_res_idx = appendRegionResultTypes(id, rtypes, cnt);
					changed = true;
				}

				active_regions.push({SsaOp::LOOP, id, wmask, wmask});
				self(self, b0, &loop_promo, nullptr);
				active_regions.pop_back();

				rebuilt.push(id);
				if (wmask != 0ull) {
					u32 ridx = base_res_idx;
					for (i32 s = 0; s < P; ++s) {
						if (wmask & (1ull << (u32)s)) {
							SsaInst rr = {};
							rr.op = SsaOp::REGION_RESULT;
							rr.type = promo_types[s];
							rr.op0 = id;
							rr.aux_u32 = ridx++;
							SsaVal rr_id = fn.addInst(SSA_INVALID_BLOCK, rr, fn.locs[(i32)id]);
							fn.insts[(i32)rr_id].block = bid;
							rebuilt.push(rr_id);
							cur_promo[s] = rr_id;
							blk_rebuilt = true;
						}
					}
				}
				for (i32 a = 0; a < A; ++a) {
					SsaVal aid = agg_allocas[a];
					if (!(store_count[(i32)aid] == 1 && single_store_block[(i32)aid] == fn.entry_block && agg_entry_store_seen[a])) cur_agg[a] = SSA_INVALID_VAL;
				}
				continue;
			}

			if (op == SsaOp::YIELD_BLOCK && !active_regions.empty()) {
				u64 rmask = active_regions.back().result_mask;
				if (rmask != 0ull) {
					SsaVal vals[64];
					u32 cnt = 0;
					for (i32 s = 0; s < P; ++s) {
						if (rmask & (1ull << (u32)s)) {
							if (cur_promo[s] == SSA_INVALID_VAL) cur_promo[s] = getZeroVal(s);
							vals[cnt++] = cur_promo[s];
						}
					}
					appendExtraVals(id, vals, cnt);
				}
				rebuilt.push(id);
				continue;
			}

			if (op == SsaOp::BREAK) {
				u32 depth = fn.insts[(i32)id].aux_u32;
				i32 found = -1;
				for (i32 k = active_regions.size() - 1; k >= 0; --k) {
					if (active_regions[k].kind == SsaOp::LOOP || active_regions[k].kind == SsaOp::BLOCK) {
						if (depth == 0) { found = k; break; }
						--depth;
					}
				}
				if (found >= 0 && active_regions[found].result_mask != 0ull) {
					u64 rmask = active_regions[found].result_mask;
					SsaVal vals[64];
					u32 cnt = 0;
					for (i32 s = 0; s < P; ++s) {
						if (rmask & (1ull << (u32)s)) {
							if (cur_promo[s] == SSA_INVALID_VAL) cur_promo[s] = getZeroVal(s);
							vals[cnt++] = cur_promo[s];
						}
					}
					appendExtraVals(id, vals, cnt);
				}
				rebuilt.push(id);
				continue;
			}

			if (op == SsaOp::CONTINUE) {
				u32 depth = fn.insts[(i32)id].aux_u32;
				i32 found = -1;
				for (i32 k = active_regions.size() - 1; k >= 0; --k) {
					if (active_regions[k].kind == SsaOp::LOOP) {
						if (depth == 0) { found = k; break; }
						--depth;
					}
				}
				if (found >= 0 && active_regions[found].param_mask != 0ull) {
					u64 pmask = active_regions[found].param_mask;
					SsaVal vals[64];
					u32 cnt = 0;
					for (i32 s = 0; s < P; ++s) {
						if (pmask & (1ull << (u32)s)) {
							if (cur_promo[s] == SSA_INVALID_VAL) cur_promo[s] = getZeroVal(s);
							vals[cnt++] = cur_promo[s];
						}
					}
					appendExtraVals(id, vals, cnt);
				}
				rebuilt.push(id);
				continue;
			}

			rebuilt.push(id);
		}

		if (blk_rebuilt) {
			SsaBlock& blk = fn.blocks[(i32)bid];
			// Preserve any CONST_ZERO instructions that were inserted at the start of entry_block after allocas.
			if (bid == fn.entry_block) {
				ExpArray<SsaVal> inserted_zeros(mod.arena);
				for (i32 s = 0; s < P; ++s) {
					if (init_zero[s] != SSA_INVALID_VAL) inserted_zeros.push(init_zero[s]);
				}
				blk.insts.clear();
				i32 pos = 0;
				while (pos < rebuilt.size() && fn.insts[(i32)rebuilt[pos]].op == SsaOp::ALLOCA) {
					blk.insts.push(rebuilt[pos++]);
				}
				for (i32 k = 0; k < inserted_zeros.size(); ++k) blk.insts.push(inserted_zeros[k]);
				while (pos < rebuilt.size()) blk.insts.push(rebuilt[pos++]);
			} else {
				blk.insts.clear();
				for (i32 k = 0; k < rebuilt.size(); ++k) blk.insts.push(rebuilt[k]);
			}
		}
	};

	walkBlock(walkBlock, fn.entry_block, nullptr, nullptr);
	if (changed) applyReplacements(fn, repl);
	return changed;
}

// Pass 3: Scoped GVN / CSE (deduplicate identical pure instructions in the same or ancestor block).
bool passGVN(const SsaModule& mod, SsaFunction& fn) {
	if (fn.entry_block == SSA_INVALID_BLOCK) return false;
	bool changed = false;
	const i32 n = fn.insts.size();
	ExpArray<SsaVal> repl(mod.arena);
	for (i32 i = 0; i < n; ++i) repl.push((SsaVal)i);

	struct GvnEntry {
		SsaVal val;
		u64 hash;
		i32 next_in_bucket;
		u32 bucket;
	};
	ExpArray<GvnEntry> stack(mod.arena);
	u32 bucket_cap = 16u;
	while (bucket_cap < (u32)n * 2u) bucket_cap <<= 1;
	const u32 bucket_mask = bucket_cap - 1u;
	i32* buckets = (i32*)mod.arena.allocate(mod.arena.user_data, sizeof(i32) * bucket_cap, alignof(i32));
	for (u32 b = 0; b < bucket_cap; ++b) buckets[b] = -1;
	struct BcEntry {
		SsaVal idx;
		u64 len;
	};
	ExpArray<BcEntry> bc_stack(mod.arena);

	auto canGVN = [](SsaOp op) {
		switch (op) {
			case SsaOp::CONST_INT:
			case SsaOp::CONST_FLOAT:
			case SsaOp::CONST_BOOL:
			case SsaOp::CONST_FUNC:
			case SsaOp::GLOBAL_PTR:
			case SsaOp::CONST_PTR:
			case SsaOp::PTR_OFFSET:
			case SsaOp::INDEX_PTR:
			case SsaOp::ADD:
			case SsaOp::SUB:
			case SsaOp::MUL:
			case SsaOp::BIT_AND:
			case SsaOp::BIT_OR:
			case SsaOp::BIT_XOR:
			case SsaOp::SHL:
			case SsaOp::SHR:
			case SsaOp::NEG:
			case SsaOp::SQRT:
			case SsaOp::NOT:
			case SsaOp::BIT_NOT:
			case SsaOp::EQ:
			case SsaOp::NE:
			case SsaOp::LT:
			case SsaOp::LE:
			case SsaOp::GT:
			case SsaOp::GE:
			case SsaOp::CAST:
			case SsaOp::EXTRACT:
			case SsaOp::SLICE_PTR:
			case SsaOp::SLICE_LEN:
				return true;
			default:
				return false;
		}
	};

	auto sameInst = [](const SsaInst& a, const SsaInst& b) -> bool {
		if (a.op != b.op || a.type != b.type || a.aux_u32 != b.aux_u32 || a.flags != b.flags) return false;
		if (a.op == SsaOp::CONST_INT || a.op == SsaOp::CONST_FLOAT || a.op == SsaOp::CONST_BOOL) {
			return a.imm_u64 == b.imm_u64;
		}
		if (a.op0 == b.op0 && a.op1 == b.op1 && a.op2 == b.op2) return true;
		// Commutative ops
		if ((a.op == SsaOp::ADD || a.op == SsaOp::MUL || a.op == SsaOp::BIT_AND || a.op == SsaOp::BIT_OR
			|| a.op == SsaOp::BIT_XOR || a.op == SsaOp::EQ || a.op == SsaOp::NE)
			&& a.op0 == b.op1 && a.op1 == b.op0) {
			return true;
		}
		return false;
	};

	auto hashInst = [](const SsaInst& a) -> u64 {
		u64 h = ((u64)a.op << 48) ^ ((u64)a.type << 32) ^ (u64)a.aux_u32;
		if (a.op == SsaOp::CONST_INT || a.op == SsaOp::CONST_FLOAT || a.op == SsaOp::CONST_BOOL) {
			h ^= a.imm_u64 * 0x9e3779b97f4a7c15ull;
		} else {
			u64 o0 = a.op0, o1 = a.op1;
			if (a.op == SsaOp::ADD || a.op == SsaOp::MUL || a.op == SsaOp::BIT_AND || a.op == SsaOp::BIT_OR
				|| a.op == SsaOp::BIT_XOR || a.op == SsaOp::EQ || a.op == SsaOp::NE) {
				if (o0 > o1) { u64 t = o0; o0 = o1; o1 = t; }
			}
			h ^= (o0 * 0xbf58476d1ce4e5b9ull) ^ (o1 * 0x94d049bb133111ebull) ^ ((u64)a.op2 * 0x517cc1b727220a95ull);
		}
		return h;
	};

	auto walkBlock = [&](auto&& self, SsaBlockId bid) -> void {
		i32 mark = stack.size();
		u32 bc_mark = (u32)bc_stack.size();
		const SsaBlock& blk = fn.blocks[(i32)bid];
		for (i32 i = 0; i < blk.insts.size(); ++i) {
			SsaVal id = blk.insts[i];
			SsaInst& inst = fn.insts[(i32)id];
			if (inst.op == SsaOp::NOP) continue;
			if (inst.op == SsaOp::BOUNDS_CHECK) {
				bool covered = false;
				for (i32 k = bc_stack.size() - 1; k >= 0; --k) {
					if (bc_stack[k].idx == inst.op0 && bc_stack[k].len <= inst.imm_u64) {
						inst.op = SsaOp::NOP;
						inst.op0 = SSA_INVALID_VAL;
						changed = true;
						covered = true;
						break;
					}
				}
				if (!covered) bc_stack.push({inst.op0, inst.imm_u64});
			} else if (canGVN(inst.op)) {
				u64 h = hashInst(inst);
				u32 b = (u32)h & bucket_mask;
				bool found = false;
				for (i32 k = buckets[b]; k >= 0; k = stack[k].next_in_bucket) {
					if (stack[k].hash == h && sameInst(inst, fn.insts[(i32)stack[k].val])) {
						repl[(i32)id] = stack[k].val;
						inst.op = SsaOp::NOP;
						changed = true;
						found = true;
						break;
					}
				}
				if (!found) {
					i32 idx = stack.size();
					stack.push({id, h, buckets[b], b});
					buckets[b] = idx;
				}
			} else if (inst.op == SsaOp::IF) {
				self(self, inst.blocks.block0);
				if (inst.blocks.block1 != SSA_INVALID_BLOCK) self(self, inst.blocks.block1);
			} else if (inst.op == SsaOp::LOOP || inst.op == SsaOp::BLOCK) {
				self(self, inst.blocks.block0);
			}
		}
		while (stack.size() > mark) {
			const GvnEntry& top = stack.back();
			buckets[top.bucket] = top.next_in_bucket;
			stack.pop_back();
		}
		bc_stack.resize(bc_mark);
	};

	walkBlock(walkBlock, fn.entry_block);
	if (changed) applyReplacements(fn, repl);
	return changed;
}

u64 maskIntBits(u64 v, SsaTypeKind k) {
	switch (k) {
		case SsaTypeKind::I8:
		case SsaTypeKind::U8: return v & 0xffull;
		case SsaTypeKind::I16:
		case SsaTypeKind::U16: return v & 0xffffull;
		case SsaTypeKind::I32:
		case SsaTypeKind::U32: return v & 0xffffffffull;
		default: return v;
	}
}

i64 signExtendInt(u64 v, SsaTypeKind k) {
	switch (k) {
		case SsaTypeKind::I8: return (i8)v;
		case SsaTypeKind::I16: return (i16)v;
		case SsaTypeKind::I32: return (i32)v;
		default: return (i64)v;
	}
}

u32 intBitWidth(SsaTypeKind k) {
	switch (k) {
		case SsaTypeKind::I8:
		case SsaTypeKind::U8: return 8;
		case SsaTypeKind::I16:
		case SsaTypeKind::U16: return 16;
		case SsaTypeKind::I32:
		case SsaTypeKind::U32: return 32;
		default: return 64;
	}
}

bool isPowerOfTwoU64(u64 v, u32& shift_out) {
	if (v == 0 || (v & (v - 1)) != 0) return false;
	u32 s = 0;
	while ((v >> s) > 1) ++s;
	shift_out = s;
	return true;
}

bool ssaOpIsCommutative(SsaOp op) {
	switch (op) {
		case SsaOp::ADD:
		case SsaOp::MUL:
		case SsaOp::BIT_AND:
		case SsaOp::BIT_OR:
		case SsaOp::BIT_XOR:
		case SsaOp::EQ:
		case SsaOp::NE:
			return true;
		default:
			return false;
	}
}

SsaOp invertComparison(SsaOp op) {
	switch (op) {
		case SsaOp::EQ: return SsaOp::NE;
		case SsaOp::NE: return SsaOp::EQ;
		case SsaOp::LT: return SsaOp::GE;
		case SsaOp::LE: return SsaOp::GT;
		case SsaOp::GT: return SsaOp::LE;
		case SsaOp::GE: return SsaOp::LT;
		default: return SsaOp::NOP;
	}
}

SsaVal resolveRepl(const ExpArray<SsaVal>& repl, SsaVal v) {
	if (v == SSA_INVALID_VAL) return v;
	while (v < (SsaVal)repl.size() && repl[(i32)v] != v && repl[(i32)v] != SSA_INVALID_VAL) {
		v = repl[(i32)v];
	}
	return v;
}

bool ssaIsConstOp(SsaOp op) {
	return op == SsaOp::CONST_INT || op == SsaOp::CONST_FLOAT
		|| op == SsaOp::CONST_BOOL || op == SsaOp::CONST_ZERO;
}

bool ssaIsConstIntVal(const SsaModule& mod, const SsaFunction& fn, SsaVal v, u64& out) {
	if (v == SSA_INVALID_VAL) return false;
	const SsaInst& ci = fn.insts[(i32)v];
	if (ci.op == SsaOp::CONST_INT) { out = maskIntBits(ci.imm_u64, mod.getType(ci.type).kind); return true; }
	if (ci.op == SsaOp::CONST_ZERO && ssaTypeIsInt(mod.getType(ci.type).kind)) { out = 0; return true; }
	return false;
}

bool ssaIsConstFloatVal(const SsaModule& mod, const SsaFunction& fn, SsaVal v, u64& out) {
	if (v == SSA_INVALID_VAL) return false;
	const SsaInst& ci = fn.insts[(i32)v];
	if (ci.op == SsaOp::CONST_FLOAT) { out = ci.imm_u64; return true; }
	if (ci.op == SsaOp::CONST_ZERO && ssaTypeIsFloat(mod.getType(ci.type).kind)) { out = 0; return true; }
	return false;
}

bool ssaIsConstFloatEqual(const SsaModule& mod, const SsaFunction& fn, SsaVal v, double expected_val) {
	u64 imm = 0;
	if (!ssaIsConstFloatVal(mod, fn, v, imm)) return false;
	SsaTypeKind tk = mod.getType(fn.insts[(i32)v].type).kind;
	if (tk == SsaTypeKind::F32) {
		float f = (float)expected_val;
		u32 bits = 0;
		memcpy(&bits, &f, 4);
		return (u32)imm == bits;
	}
	u64 bits = 0;
	memcpy(&bits, &expected_val, 8);
	return imm == bits;
}

bool ssaIsConstBoolVal(const SsaFunction& fn, SsaVal v, bool& out) {
	if (v == SSA_INVALID_VAL) return false;
	const SsaInst& ci = fn.insts[(i32)v];
	if (ci.op == SsaOp::CONST_BOOL) { out = ci.imm_u64 != 0; return true; }
	if (ci.op == SsaOp::CONST_ZERO && ci.type == SSA_TYPE_BOOL) { out = false; return true; }
	return false;
}

// Put constants (and NEG on ADD) on op1 for commutative ops so algebraic rules only check one order.
void canonicalizeCommutative(const SsaFunction& fn, const ExpArray<SsaVal>& repl, SsaInst& inst) {
	if (!ssaOpIsCommutative(inst.op) || inst.op0 == SSA_INVALID_VAL || inst.op1 == SSA_INVALID_VAL) return;
	SsaVal v0 = resolveRepl(repl, inst.op0);
	SsaVal v1 = resolveRepl(repl, inst.op1);
	SsaOp op0 = fn.insts[(i32)v0].op;
	SsaOp op1 = fn.insts[(i32)v1].op;
	bool swap = (ssaIsConstOp(op0) && !ssaIsConstOp(op1))
		|| (inst.op == SsaOp::ADD && op0 == SsaOp::NEG && op1 != SsaOp::NEG);
	if (swap) {
		SsaVal tmp = inst.op0;
		inst.op0 = inst.op1;
		inst.op1 = tmp;
	}
}

bool trySimplifyAlgebra(const SsaModule& mod, SsaFunction& fn, ExpArray<SsaVal>& repl, i32 i) {
	SsaInst& inst = fn.insts[i];
	SsaTypeKind tk = mod.getType(inst.type).kind;
	SsaVal v0 = resolveRepl(repl, inst.op0);
	SsaVal v1 = resolveRepl(repl, inst.op1);
	SsaVal v2 = resolveRepl(repl, inst.op2);
	u64 a = 0, b = 0;
	bool ba = false, bb = false;

	auto replaceWith = [&](SsaVal target) -> bool {
		repl[i] = target;
		inst.op = SsaOp::NOP;
		inst.op0 = inst.op1 = inst.op2 = SSA_INVALID_VAL;
		return true;
	};
	auto replaceWithInt = [&](u64 val) -> bool {
		inst.op = SsaOp::CONST_INT;
		inst.op0 = inst.op1 = inst.op2 = SSA_INVALID_VAL;
		inst.imm_u64 = maskIntBits(val, tk);
		return true;
	};
	auto replaceWithBool = [&](bool val) -> bool {
		inst.op = SsaOp::CONST_BOOL;
		inst.op0 = inst.op1 = inst.op2 = SSA_INVALID_VAL;
		inst.imm_u64 = val ? 1u : 0u;
		return true;
	};

	switch (inst.op) {
		case SsaOp::ADD:
			if (ssaTypeIsInt(tk) && ssaIsConstIntVal(mod, fn, v1, b) && b == 0) {
				return replaceWith(v0);
			}
			if ((ssaTypeIsInt(tk) || ssaTypeIsFloat(tk)) && v1 != SSA_INVALID_VAL && fn.insts[(i32)v1].op == SsaOp::NEG) {
				inst.op = SsaOp::SUB;
				inst.op0 = v0;
				inst.op1 = resolveRepl(repl, fn.insts[(i32)v1].op0);
				return true;
			}
			return false;

		case SsaOp::SUB:
			if (ssaTypeIsInt(tk)) {
				if (ssaIsConstIntVal(mod, fn, v1, b) && b == 0) return replaceWith(v0);
				if (v0 == v1) return replaceWithInt(0);
				if (ssaIsConstIntVal(mod, fn, v0, a) && a == 0) {
					inst.op = SsaOp::NEG; inst.op0 = v1; inst.op1 = SSA_INVALID_VAL; return true;
				}
			}
			if ((ssaTypeIsInt(tk) || ssaTypeIsFloat(tk)) && v1 != SSA_INVALID_VAL && fn.insts[(i32)v1].op == SsaOp::NEG) {
				inst.op = SsaOp::ADD;
				inst.op0 = v0;
				inst.op1 = resolveRepl(repl, fn.insts[(i32)v1].op0);
				return true;
			}
			return false;

		case SsaOp::MUL:
			if (ssaTypeIsInt(tk) && ssaIsConstIntVal(mod, fn, v1, b)) {
				if (b == 0) return replaceWithInt(0);
				if (b == 1) return replaceWith(v0);
				if (b == maskIntBits(~0ull, tk)) {
					inst.op = SsaOp::NEG; inst.op0 = v0; inst.op1 = SSA_INVALID_VAL; return true;
				}
			}
			if (ssaTypeIsFloat(tk)) {
				if (ssaIsConstFloatEqual(mod, fn, v1, 1.0)) return replaceWith(v0);
				if (ssaIsConstFloatEqual(mod, fn, v1, -1.0)) {
					inst.op = SsaOp::NEG; inst.op0 = v0; inst.op1 = SSA_INVALID_VAL; return true;
				}
			}
			if ((ssaTypeIsInt(tk) || ssaTypeIsFloat(tk)) && v0 != SSA_INVALID_VAL && v1 != SSA_INVALID_VAL
				&& fn.insts[(i32)v0].op == SsaOp::NEG && fn.insts[(i32)v1].op == SsaOp::NEG) {
				inst.op0 = resolveRepl(repl, fn.insts[(i32)v0].op0);
				inst.op1 = resolveRepl(repl, fn.insts[(i32)v1].op0);
				return true;
			}
			return false;

		case SsaOp::DIV:
			if (ssaTypeIsInt(tk) && ssaIsConstIntVal(mod, fn, v1, b) && b == 1) {
				return replaceWith(v0);
			}
			if (ssaTypeIsFloat(tk)) {
				if (ssaIsConstFloatEqual(mod, fn, v1, 1.0)) return replaceWith(v0);
				if (ssaIsConstFloatEqual(mod, fn, v1, -1.0)) {
					inst.op = SsaOp::NEG; inst.op0 = v0; inst.op1 = SSA_INVALID_VAL; return true;
				}
				if (v0 != SSA_INVALID_VAL && v1 != SSA_INVALID_VAL
					&& fn.insts[(i32)v0].op == SsaOp::NEG && fn.insts[(i32)v1].op == SsaOp::NEG) {
					inst.op0 = resolveRepl(repl, fn.insts[(i32)v0].op0);
					inst.op1 = resolveRepl(repl, fn.insts[(i32)v1].op0);
					return true;
				}
			}
			return false;

		case SsaOp::MOD:
			if (ssaTypeIsInt(tk) && ssaIsConstIntVal(mod, fn, v1, b) && b == 1) {
				return replaceWithInt(0);
			}
			return false;

		case SsaOp::NEG:
			if ((ssaTypeIsInt(tk) || ssaTypeIsFloat(tk)) && v0 != SSA_INVALID_VAL && fn.insts[(i32)v0].op == SsaOp::NEG) {
				return replaceWith(resolveRepl(repl, fn.insts[(i32)v0].op0));
			}
			return false;

		case SsaOp::BIT_AND:
			if (ssaTypeIsInt(tk)) {
				if (ssaIsConstIntVal(mod, fn, v1, b)) {
					if (b == 0) return replaceWithInt(0);
					if (b == maskIntBits(~0ull, tk)) return replaceWith(v0);
				}
				if (v0 == v1) return replaceWith(v0);
			}
			return false;

		case SsaOp::BIT_OR:
			if (ssaTypeIsInt(tk)) {
				if (ssaIsConstIntVal(mod, fn, v1, b)) {
					if (b == 0) return replaceWith(v0);
					if (b == maskIntBits(~0ull, tk)) return replaceWithInt(~0ull);
				}
				if (v0 == v1) return replaceWith(v0);
			}
			return false;

		case SsaOp::BIT_XOR:
			if (ssaTypeIsInt(tk)) {
				if (ssaIsConstIntVal(mod, fn, v1, b)) {
					if (b == 0) return replaceWith(v0);
					if (b == maskIntBits(~0ull, tk)) {
						inst.op = SsaOp::BIT_NOT; inst.op0 = v0; inst.op1 = SSA_INVALID_VAL; return true;
					}
				}
				if (v0 == v1) return replaceWithInt(0);
			}
			return false;

		case SsaOp::BIT_NOT:
			if (ssaTypeIsInt(tk) && v0 != SSA_INVALID_VAL && fn.insts[(i32)v0].op == SsaOp::BIT_NOT) {
				return replaceWith(resolveRepl(repl, fn.insts[(i32)v0].op0));
			}
			return false;

		case SsaOp::SHL:
		case SsaOp::SHR:
			if (ssaTypeIsInt(tk)) {
				if (ssaIsConstIntVal(mod, fn, v1, b) && b == 0) return replaceWith(v0);
				if (ssaIsConstIntVal(mod, fn, v0, a) && a == 0) return replaceWithInt(0);
			}
			return false;

		case SsaOp::NOT:
			if (v0 != SSA_INVALID_VAL) {
				const SsaInst& src = fn.insts[(i32)v0];
				if (src.op == SsaOp::NOT) return replaceWith(resolveRepl(repl, src.op0));
				SsaOp inv = invertComparison(src.op);
				if (inv != SsaOp::NOP) {
					SsaVal cmp_a = resolveRepl(repl, src.op0);
					if (cmp_a != SSA_INVALID_VAL && !ssaTypeIsFloat(mod.getType(fn.insts[(i32)cmp_a].type).kind)) {
						inst.op = inv;
						inst.op0 = cmp_a;
						inst.op1 = resolveRepl(repl, src.op1);
						return true;
					}
				}
			}
			return false;

		case SsaOp::EQ:
		case SsaOp::NE:
		case SsaOp::LT:
		case SsaOp::LE:
		case SsaOp::GT:
		case SsaOp::GE:
			if (v0 != SSA_INVALID_VAL && v1 != SSA_INVALID_VAL) {
				SsaTypeKind otk = mod.getType(fn.insts[(i32)v0].type).kind;
				if (ssaTypeIsInt(otk) && v0 == v1) {
					return replaceWithBool(inst.op == SsaOp::EQ || inst.op == SsaOp::LE || inst.op == SsaOp::GE);
				}
				if (otk == SsaTypeKind::BOOL && (inst.op == SsaOp::EQ || inst.op == SsaOp::NE)
					&& ssaIsConstBoolVal(fn, v1, bb)) {
					if ((inst.op == SsaOp::EQ && bb) || (inst.op == SsaOp::NE && !bb)) {
						return replaceWith(v0);
					}
					inst.op = SsaOp::NOT; inst.op0 = v0; inst.op1 = SSA_INVALID_VAL; return true;
				}
			}
			return false;

		case SsaOp::SELECT:
			if (ssaIsConstBoolVal(fn, v0, ba)) return replaceWith(ba ? v1 : v2);
			if (v1 == v2) return replaceWith(v1);
			if (v0 != SSA_INVALID_VAL && fn.insts[(i32)v0].op == SsaOp::NOT) {
				inst.op0 = resolveRepl(repl, fn.insts[(i32)v0].op0);
				inst.op1 = v2;
				inst.op2 = v1;
				return true;
			}
			if (tk == SsaTypeKind::BOOL && ssaIsConstBoolVal(fn, v1, ba) && ssaIsConstBoolVal(fn, v2, bb)) {
				if (ba && !bb) return replaceWith(v0);
				if (!ba && bb) {
					inst.op = SsaOp::NOT; inst.op0 = v0; inst.op1 = inst.op2 = SSA_INVALID_VAL; return true;
				}
			}
			return false;

		default:
			return false;
	}
}

bool tryFoldConstants(const SsaModule& mod, SsaFunction& fn, const ExpArray<SsaVal>& repl, i32 i) {
	SsaInst& inst = fn.insts[i];
	SsaTypeKind tk = mod.getType(inst.type).kind;
	SsaVal v0 = resolveRepl(repl, inst.op0);
	SsaVal v1 = resolveRepl(repl, inst.op1);
	u64 a = 0, b = 0;
	bool ba = false;

	switch (inst.op) {
		case SsaOp::ADD:
		case SsaOp::SUB:
		case SsaOp::MUL:
			if (ssaTypeIsInt(tk) && ssaIsConstIntVal(mod, fn, v0, a) && ssaIsConstIntVal(mod, fn, v1, b)) {
				u64 res = (inst.op == SsaOp::ADD) ? (a + b) : (inst.op == SsaOp::SUB) ? (a - b) : (a * b);
				inst.op = SsaOp::CONST_INT; inst.op0 = inst.op1 = SSA_INVALID_VAL; inst.imm_u64 = maskIntBits(res, tk);
				return true;
			}
			if (ssaTypeIsFloat(tk) && ssaIsConstFloatVal(mod, fn, v0, a) && ssaIsConstFloatVal(mod, fn, v1, b)) {
				if (tk == SsaTypeKind::F32) {
					float fa = 0.0f, fb = 0.0f, fr = 0.0f;
					u32 ua = (u32)a, ub = (u32)b, ur = 0;
					memcpy(&fa, &ua, 4); memcpy(&fb, &ub, 4);
					fr = (inst.op == SsaOp::ADD) ? (fa + fb) : (inst.op == SsaOp::SUB) ? (fa - fb) : (fa * fb);
					memcpy(&ur, &fr, 4);
					inst.op = SsaOp::CONST_FLOAT; inst.op0 = inst.op1 = SSA_INVALID_VAL; inst.imm_u64 = ur;
				} else {
					double fa = 0.0, fb = 0.0, fr = 0.0;
					u64 ur = 0;
					memcpy(&fa, &a, 8); memcpy(&fb, &b, 8);
					fr = (inst.op == SsaOp::ADD) ? (fa + fb) : (inst.op == SsaOp::SUB) ? (fa - fb) : (fa * fb);
					memcpy(&ur, &fr, 8);
					inst.op = SsaOp::CONST_FLOAT; inst.op0 = inst.op1 = SSA_INVALID_VAL; inst.imm_u64 = ur;
				}
				return true;
			}
			return false;

		case SsaOp::NEG:
			if (ssaTypeIsInt(tk) && ssaIsConstIntVal(mod, fn, v0, a)) {
				inst.op = SsaOp::CONST_INT; inst.op0 = SSA_INVALID_VAL; inst.imm_u64 = maskIntBits(0ull - a, tk);
				return true;
			}
			if (ssaTypeIsFloat(tk) && ssaIsConstFloatVal(mod, fn, v0, a)) {
				u64 sign = (tk == SsaTypeKind::F32) ? 0x80000000ull : 0x8000000000000000ull;
				inst.op = SsaOp::CONST_FLOAT; inst.op0 = SSA_INVALID_VAL; inst.imm_u64 = a ^ sign;
				return true;
			}
			return false;

		case SsaOp::SQRT:
			if (ssaTypeIsFloat(tk) && ssaIsConstFloatVal(mod, fn, v0, a)) {
				if (tk == SsaTypeKind::F32) {
					float fa = 0.0f;
					u32 ua = (u32)a, ur = 0;
					memcpy(&fa, &ua, 4);
					float fr = sqrtf(fa);
					memcpy(&ur, &fr, 4);
					inst.op = SsaOp::CONST_FLOAT; inst.op0 = SSA_INVALID_VAL; inst.imm_u64 = ur;
				} else {
					double fa = 0.0;
					u64 ur = 0;
					memcpy(&fa, &a, 8);
					double fr = sqrt(fa);
					memcpy(&ur, &fr, 8);
					inst.op = SsaOp::CONST_FLOAT; inst.op0 = SSA_INVALID_VAL; inst.imm_u64 = ur;
				}
				return true;
			}
			return false;

		case SsaOp::BIT_AND:
		case SsaOp::BIT_OR:
		case SsaOp::BIT_XOR:
			if (ssaTypeIsInt(tk) && ssaIsConstIntVal(mod, fn, v0, a) && ssaIsConstIntVal(mod, fn, v1, b)) {
				u64 res = (inst.op == SsaOp::BIT_AND) ? (a & b) : (inst.op == SsaOp::BIT_OR) ? (a | b) : (a ^ b);
				inst.op = SsaOp::CONST_INT; inst.op0 = inst.op1 = SSA_INVALID_VAL; inst.imm_u64 = maskIntBits(res, tk);
				return true;
			}
			return false;

		case SsaOp::BIT_NOT:
			if (ssaTypeIsInt(tk) && ssaIsConstIntVal(mod, fn, v0, a)) {
				inst.op = SsaOp::CONST_INT; inst.op0 = SSA_INVALID_VAL; inst.imm_u64 = maskIntBits(~a, tk);
				return true;
			}
			return false;

		case SsaOp::SHL:
		case SsaOp::SHR:
			if (ssaTypeIsInt(tk) && ssaIsConstIntVal(mod, fn, v0, a) && ssaIsConstIntVal(mod, fn, v1, b)) {
				u32 w = intBitWidth(tk);
				u64 res = 0;
				if (inst.op == SsaOp::SHL) {
					res = (b >= w) ? 0ull : maskIntBits(a << b, tk);
				} else if (ssaTypeIsSignedInt(tk)) {
					i64 sv = signExtendInt(a, tk);
					res = (b >= w) ? (sv < 0 ? maskIntBits(~0ull, tk) : 0ull) : maskIntBits((u64)(sv >> b), tk);
				} else {
					res = (b >= w) ? 0ull : maskIntBits(a >> b, tk);
				}
				inst.op = SsaOp::CONST_INT; inst.op0 = inst.op1 = SSA_INVALID_VAL; inst.imm_u64 = res;
				return true;
			}
			return false;

		case SsaOp::NOT:
			if (ssaIsConstBoolVal(fn, v0, ba)) {
				inst.op = SsaOp::CONST_BOOL; inst.op0 = SSA_INVALID_VAL; inst.imm_u64 = ba ? 0 : 1;
				return true;
			}
			return false;

		case SsaOp::EQ:
		case SsaOp::NE:
		case SsaOp::LT:
		case SsaOp::LE:
		case SsaOp::GT:
		case SsaOp::GE:
			if (v0 != SSA_INVALID_VAL && v1 != SSA_INVALID_VAL) {
				SsaTypeKind otk = mod.getType(fn.insts[(i32)v0].type).kind;
				if (ssaTypeIsInt(otk) && ssaIsConstIntVal(mod, fn, v0, a) && ssaIsConstIntVal(mod, fn, v1, b)) {
					bool r = false;
					if (ssaTypeIsSignedInt(otk)) {
						i64 sa = signExtendInt(a, otk), sb = signExtendInt(b, otk);
						switch (inst.op) {
							case SsaOp::EQ: r = sa == sb; break;
							case SsaOp::NE: r = sa != sb; break;
							case SsaOp::LT: r = sa < sb; break;
							case SsaOp::LE: r = sa <= sb; break;
							case SsaOp::GT: r = sa > sb; break;
							case SsaOp::GE: r = sa >= sb; break;
							default: break;
						}
					} else {
						switch (inst.op) {
							case SsaOp::EQ: r = a == b; break;
							case SsaOp::NE: r = a != b; break;
							case SsaOp::LT: r = a < b; break;
							case SsaOp::LE: r = a <= b; break;
							case SsaOp::GT: r = a > b; break;
							case SsaOp::GE: r = a >= b; break;
							default: break;
						}
					}
					inst.op = SsaOp::CONST_BOOL; inst.op0 = inst.op1 = SSA_INVALID_VAL; inst.imm_u64 = r ? 1u : 0u;
					return true;
				}
			}
			return false;

		case SsaOp::CAST:
			if (v0 != SSA_INVALID_VAL) {
				const SsaInst& src = fn.insts[(i32)v0];
				if (src.op == SsaOp::CONST_INT && ssaTypeIsInt(mod.getType(src.type).kind) && ssaTypeIsInt(tk)) {
					SsaTypeKind sk = mod.getType(src.type).kind;
					u64 v = src.imm_u64;
					i64 sv = 0;
					u64 uv = 0;
					switch (sk) {
						case SsaTypeKind::I8: sv = (i8)v; uv = (u64)sv; break;
						case SsaTypeKind::I16: sv = (i16)v; uv = (u64)sv; break;
						case SsaTypeKind::I32: sv = (i32)v; uv = (u64)sv; break;
						case SsaTypeKind::I64: sv = (i64)v; uv = (u64)sv; break;
						case SsaTypeKind::U8: uv = (u8)v; sv = (i64)uv; break;
						case SsaTypeKind::U16: uv = (u16)v; sv = (i64)uv; break;
						case SsaTypeKind::U32: uv = (u32)v; sv = (i64)uv; break;
						case SsaTypeKind::U64: uv = v; sv = (i64)uv; break;
						default: break;
					}
					u64 out = 0;
					switch (tk) {
						case SsaTypeKind::I8: { i8 r = (i8)sv; memcpy(&out, &r, 1); break; }
						case SsaTypeKind::I16: { i16 r = (i16)sv; memcpy(&out, &r, 2); break; }
						case SsaTypeKind::I32: { i32 r = (i32)sv; memcpy(&out, &r, 4); break; }
						case SsaTypeKind::I64: { i64 r = sv; memcpy(&out, &r, 8); break; }
						case SsaTypeKind::U8: out = (u8)uv; break;
						case SsaTypeKind::U16: out = (u16)uv; break;
						case SsaTypeKind::U32: out = (u32)uv; break;
						case SsaTypeKind::U64: out = uv; break;
						default: break;
					}
					inst.op = SsaOp::CONST_INT;
					inst.imm_u64 = out;
					inst.op0 = SSA_INVALID_VAL;
					return true;
				}
			}
			return false;

		default:
			return false;
	}
}

bool trySimplifySpecial(const SsaModule& mod, SsaFunction& fn, ExpArray<SsaVal>& repl, i32 i) {
	SsaInst& inst = fn.insts[i];
	SsaTypeKind tk = mod.getType(inst.type).kind;
	SsaVal v0 = resolveRepl(repl, inst.op0);
	SsaVal v1 = resolveRepl(repl, inst.op1);
	u64 a = 0, b = 0;
	bool ba = false;

	switch (inst.op) {
		case SsaOp::DIV:
			if (ssaTypeIsUnsignedInt(tk) && ssaIsConstIntVal(mod, fn, v1, b)) {
				u32 sh = 0;
				if (isPowerOfTwoU64(b, sh)) {
					SsaInst c = {};
					c.op = SsaOp::CONST_INT;
					c.type = SSA_TYPE_U64;
					c.imm_u64 = sh;
					SsaVal cv = fn.insertAfterAllocas(fn.entry_block, c, fn.locs[i]);
					fn.insts[i].op = SsaOp::SHR;
					fn.insts[i].op1 = cv;
					return true;
				}
			}
			return false;

		case SsaOp::MOD:
			if ((tk == SsaTypeKind::U32 || tk == SsaTypeKind::U64) && ssaIsConstIntVal(mod, fn, v1, b)) {
				u32 sh = 0;
				if (isPowerOfTwoU64(b, sh)) {
					SsaInst c = {};
					c.op = SsaOp::CONST_INT;
					c.type = inst.type;
					c.imm_u64 = b - 1;
					SsaVal cv = fn.insertAfterAllocas(fn.entry_block, c, fn.locs[i]);
					fn.insts[i].op = SsaOp::BIT_AND;
					fn.insts[i].op1 = cv;
					return true;
				}
			}
			return false;

		case SsaOp::EXTRACT:
			if (v0 != SSA_INVALID_VAL) {
				const SsaInst& src = fn.insts[(i32)v0];
				if (src.op == SsaOp::INSERT && src.aux_u32 == inst.aux_u32 && src.op1 != SSA_INVALID_VAL) {
					SsaVal inserted = resolveRepl(repl, src.op1);
					if (fn.insts[(i32)inserted].type == inst.type) {
						repl[i] = inserted; inst.op = SsaOp::NOP; return true;
					}
				}
			}
			return false;

		case SsaOp::CAST:
			if (v0 != SSA_INVALID_VAL && fn.insts[(i32)v0].type == inst.type) {
				repl[i] = v0; inst.op = SsaOp::NOP; return true;
			}
			return false;

		case SsaOp::PTR_OFFSET:
			if (inst.aux_u32 == 0) {
				repl[i] = v0; inst.op = SsaOp::NOP; return true;
			}
			return false;

		case SsaOp::BOUNDS_CHECK:
			if (ssaIsConstIntVal(mod, fn, v0, a)) {
				SsaTypeKind ik = mod.getType(fn.insts[(i32)v0].type).kind;
				bool in_bounds = false;
				if (ssaTypeIsSignedInt(ik)) {
					i64 sv = signExtendInt(a, ik);
					in_bounds = sv >= 0 && (u64)sv < inst.imm_u64;
				} else {
					in_bounds = maskIntBits(a, ik) < inst.imm_u64;
				}
				if (in_bounds) {
					inst.op = SsaOp::NOP; inst.op0 = SSA_INVALID_VAL; return true;
				}
			}
			return false;

		case SsaOp::INDEX_PTR:
			if (ssaIsConstIntVal(mod, fn, v1, b)) {
				u64 byte_off = b * (u64)inst.aux_u32;
				if (inst.aux_u32 == 0 || (byte_off / (u64)inst.aux_u32 == b && byte_off <= 0xffffffffull)) {
					inst.op = SsaOp::PTR_OFFSET;
					inst.op1 = SSA_INVALID_VAL;
					inst.aux_u32 = (u32)byte_off;
					if (inst.aux_u32 == 0) {
						repl[i] = v0;
						inst.op = SsaOp::NOP;
					}
					return true;
				}
			}
			return false;

		case SsaOp::LOAD:
		case SsaOp::STORE:
			if (v0 != SSA_INVALID_VAL) {
				const SsaInst& base = fn.insts[(i32)v0];
				if (base.op == SsaOp::PTR_OFFSET) {
					u64 sum = (u64)base.aux_u32 + (u64)inst.aux_u32;
					if (sum <= 0xffffffffull) {
						inst.op0 = resolveRepl(repl, base.op0);
						inst.aux_u32 = (u32)sum;
						return true;
					}
				}
			}
			return false;

		case SsaOp::IF:
			if (inst.result_count == 0 && inst.blocks.block1 == SSA_INVALID_BLOCK
				&& ssaIsConstBoolVal(fn, v0, ba) && !ba) {
				inst.op = SsaOp::NOP; inst.op0 = SSA_INVALID_VAL; return true;
			}
			return false;

		case SsaOp::CALL_DIRECT:
			if (inst.extra_count == 1 && inst.aux_u32 < (u32)mod.functions.size() && mod.functions[(i32)inst.aux_u32]) {
				const SsaFunction* callee = mod.functions[(i32)inst.aux_u32];
				if (callee->is_builtin_native && callee->param_types.size() == 1 && callee->name.begin) {
					const bool is_sqrt_f32 = callee->name.length == 4 && memcmp(callee->name.begin, "sqrt", 4) == 0
						&& inst.type == SSA_TYPE_F32 && callee->param_types[0] == SSA_TYPE_F32;
					const bool is_sqrt_f64 = callee->name.length == 8 && memcmp(callee->name.begin, "sqrt_f64", 8) == 0
						&& inst.type == SSA_TYPE_F64 && callee->param_types[0] == SSA_TYPE_F64;
					if (is_sqrt_f32 || is_sqrt_f64) {
						inst.op = SsaOp::SQRT;
						inst.op0 = fn.extra_vals[(i32)inst.extra_start];
						inst.op1 = inst.op2 = SSA_INVALID_VAL;
						inst.aux_u32 = 0;
						inst.extra_start = 0;
						inst.extra_count = 0;
						return true;
					}
				}
			}
			return false;

		default:
			return false;
	}
}

// Pass 4: Constant folding, algebraic identities, strength reduction, and structural cleanup
bool passSimplify(const SsaModule& mod, SsaFunction& fn) {
	bool changed = false;
	const i32 orig_n = fn.insts.size();
	ExpArray<SsaVal> repl(mod.arena);
	for (i32 i = 0; i < orig_n; ++i) repl.push((SsaVal)i);

	for (i32 i = 0; i < orig_n; ++i) {
		if (fn.insts[i].op == SsaOp::NOP) continue;

		canonicalizeCommutative(fn, repl, fn.insts[i]);

		if (tryFoldConstants(mod, fn, repl, i)) {
			changed = true;
			continue;
		}
		if (trySimplifyAlgebra(mod, fn, repl, i)) {
			changed = true;
			continue;
		}
		if (trySimplifySpecial(mod, fn, repl, i)) {
			changed = true;
		}
	}

	if (changed) applyReplacements(fn, repl);
	return changed;
}

// Pass 5: Dead Code Elimination (pure insts with 0 uses + dead stores to unread non-escaping allocas)
bool passDCE(const SsaModule& mod, SsaFunction& fn) {
	const i32 n = fn.insts.size();
	ExpArray<u32> uses(mod.arena);
	computeUseCounts(fn, uses);

	// Find non-escaping allocas that have 0 LOADs (only STOREs -> all stores to them are dead!)
	ExpArray<u8> alloca_read_or_esc(mod.arena);
	for (i32 i = 0; i < n; ++i) alloca_read_or_esc.push(0);
	auto markRef = [&](SsaVal v) {
		if (v != SSA_INVALID_VAL && v < (SsaVal)n && fn.insts[(i32)v].op == SsaOp::ALLOCA) {
			alloca_read_or_esc[(i32)v] = 1;
		}
	};
	for (i32 i = 0; i < n; ++i) {
		const SsaInst& inst = fn.insts[i];
		if (inst.op == SsaOp::NOP) continue;
		if (inst.op == SsaOp::STORE && inst.op0 < (SsaVal)n && fn.insts[(i32)inst.op0].op == SsaOp::ALLOCA) {
			markRef(inst.op1);
			continue;
		}
		if (inst.op == SsaOp::MEMZERO && inst.op0 < (SsaVal)n && fn.insts[(i32)inst.op0].op == SsaOp::ALLOCA) {
			continue;
		}
		markRef(inst.op0);
		markRef(inst.op1);
		markRef(inst.op2);
		if (inst.op == SsaOp::CALL_DIRECT || inst.op == SsaOp::CALL_INDIRECT
			|| inst.op == SsaOp::YIELD_BLOCK || inst.op == SsaOp::BREAK
			|| inst.op == SsaOp::CONTINUE || inst.op == SsaOp::LOOP) {
			for (u32 k = 0; k < inst.extra_count; ++k) markRef(fn.extra_vals[(i32)(inst.extra_start + k)]);
		}
	}

	bool changed = false;
	for (i32 i = n - 1; i >= 0; --i) {
		SsaInst& inst = fn.insts[i];
		if (inst.op == SsaOp::NOP) continue;
		if ((inst.op == SsaOp::STORE || inst.op == SsaOp::MEMZERO)
			&& inst.op0 < (SsaVal)n && fn.insts[(i32)inst.op0].op == SsaOp::ALLOCA
			&& !alloca_read_or_esc[(i32)inst.op0]) {
			inst.op = SsaOp::NOP;
			inst.op0 = inst.op1 = inst.op2 = SSA_INVALID_VAL;
			changed = true;
			continue;
		}
		if (inst.op == SsaOp::ALLOCA && !alloca_read_or_esc[i] && uses[i] == 0) {
			inst.op = SsaOp::NOP;
			changed = true;
			continue;
		}
		if (uses[i] == 0 && ssaOpIsPure(inst.op)) {
			inst.op = SsaOp::NOP;
			inst.op0 = inst.op1 = inst.op2 = SSA_INVALID_VAL;
			changed = true;
		}
	}
	return changed;
}

// Pass 6: SSA Function Inlining (inline small non-recursive callees into a structured BLOCK)
bool passInline(SsaModule& mod, SsaFunction& fn) {
	if (!fn.has_body || fn.entry_block == SSA_INVALID_BLOCK) return false;

	auto isInlineable = [&](const SsaFunction* callee) -> bool {
		if (!callee || !callee->has_body || callee->is_extern || callee == &fn) return false;
		if (callee->func_index == 0) return false;
		u32 live_insts = 0;
		for (i32 i = 0; i < callee->insts.size(); ++i) {
			const SsaInst& ci = callee->insts[i];
			if (ci.op == SsaOp::NOP) continue;
			if (ci.op == SsaOp::YIELD) return false;
			if (ci.op == SsaOp::CALL_DIRECT && ci.aux_u32 == callee->func_index) return false; // direct recursion
			++live_insts;
		}
		return live_insts <= 48;
	};

	bool any_changed = false;
	u32 inline_budget = 16;

	// Helper to clone a callee block into caller, remapping values/blocks and turning RETURN into BREAK.
	auto inlineCallInBlock = [&](auto&& self, SsaBlockId bid) -> bool {
		SsaBlock& blk = fn.blocks[(i32)bid];
		for (i32 pos = 0; pos < blk.insts.size(); ++pos) {
			if (inline_budget == 0) return false;
			SsaVal call_id = blk.insts[pos];
			SsaInst call_inst = fn.insts[(i32)call_id];
			if (call_inst.op == SsaOp::IF) {
				if (self(self, call_inst.blocks.block0)) return true;
				if (call_inst.blocks.block1 != SSA_INVALID_BLOCK && self(self, call_inst.blocks.block1)) return true;
				continue;
			}
			if (call_inst.op == SsaOp::LOOP || call_inst.op == SsaOp::BLOCK) {
				if (self(self, call_inst.blocks.block0)) return true;
				continue;
			}
			if (call_inst.op != SsaOp::CALL_DIRECT) continue;
			if (call_inst.aux_u32 >= (u32)mod.functions.size()) continue;
			const SsaFunction* callee = mod.functions[(i32)call_inst.aux_u32];
			if (!isInlineable(callee)) continue;

			--inline_budget;
			const bool has_ret = callee->return_type != SSA_TYPE_VOID;

			// Create a BLOCK region in place of call_id (or replace call_id with REGION_RESULT if has_ret)
			SsaVal blk_inst_id = (SsaVal)fn.insts.size();
			SsaBlockId inl_body = fn.createBlock(mod.arena, bid, blk_inst_id);

			SsaInst blk_reg = {};
			blk_reg.op = SsaOp::BLOCK;
			blk_reg.type = SSA_TYPE_VOID;
			blk_reg.block = bid;
			blk_reg.blocks.block0 = inl_body;
			if (has_ret) {
				SsaTypeId rt = callee->return_type;
				blk_reg.result_count = 1;
				blk_reg.result_start = fn.addRegionResultTypes(&rt, 1);
			}
			fn.insts.push(blk_reg);
			fn.locs.push(fn.locs[(i32)call_id]);

			// Value remap table from callee SsaVal -> caller SsaVal
			ExpArray<SsaVal> vmap(mod.arena);
			for (i32 i = 0; i < callee->insts.size(); ++i) vmap.push(SSA_INVALID_VAL);

			// Map callee entry params directly to caller's call arguments!
			const SsaBlock& c_entry = callee->blocks[(i32)callee->entry_block];
			for (i32 pi = 0; pi < c_entry.params.size(); ++pi) {
				vmap[(i32)c_entry.params[pi]] = fn.extra_vals[(i32)(call_inst.extra_start + (u32)pi)];
			}

			auto mapVal = [&](SsaVal v) -> SsaVal {
				if (v == SSA_INVALID_VAL) return SSA_INVALID_VAL;
				return vmap[(i32)v];
			};

			// Clone callee blocks recursively, tracking region depth from `inl_body` so RETURN -> BREAK(depth, val).
			auto cloneBlock = [&](auto&& cself, SsaBlockId src_bid, SsaBlockId dst_bid, u32 break_depth) -> void {
				const SsaBlock& sblk = callee->blocks[(i32)src_bid];
				// Non-entry block params (LOOP params)
				if (src_bid != callee->entry_block) {
					for (i32 pi = 0; pi < sblk.params.size(); ++pi) {
						SsaVal sp = sblk.params[pi];
						SsaInst np = callee->insts[(i32)sp];
						vmap[(i32)sp] = fn.addInst(dst_bid, np, callee->locs[(i32)sp]);
					}
				}
				for (i32 i = 0; i < sblk.insts.size(); ++i) {
					SsaVal sid = sblk.insts[i];
					SsaInst si = callee->insts[(i32)sid];
					if (si.op == SsaOp::NOP) continue;
					SsaSourceLoc loc = callee->locs[(i32)sid];

					if (si.op == SsaOp::ALLOCA) {
						// Hoist callee allocas to caller's entry_block!
						si.flags &= ~(SSA_ALLOCA_IS_PARAM | SSA_ALLOCA_HAS_INIT);
						vmap[(i32)sid] = fn.insertAfterAllocas(fn.entry_block, si, loc);
						continue;
					}

					if (si.op == SsaOp::RETURN) {
						SsaInst br = {};
						br.op = SsaOp::BREAK;
						br.type = SSA_TYPE_VOID;
						br.aux_u32 = break_depth;
						if (has_ret && si.op0 != SSA_INVALID_VAL) {
							SsaVal rv = mapVal(si.op0);
							br.extra_count = 1;
							br.extra_start = fn.addExtraVals(&rv, 1);
						}
						vmap[(i32)sid] = fn.addInst(dst_bid, br, loc);
						continue;
					}

					si.op0 = mapVal(si.op0);
					si.op1 = mapVal(si.op1);
					si.op2 = mapVal(si.op2);

					if (ssaOpHasExtraVals(si.op) && si.extra_count > 0) {
						ExpArray<SsaVal> tmp(mod.arena);
						for (u32 k = 0; k < si.extra_count; ++k) {
							tmp.push(mapVal(callee->extra_vals[(i32)(si.extra_start + k)]));
						}
						u32 start = (u32)fn.extra_vals.size();
						for (i32 k = 0; k < tmp.size(); ++k) fn.extra_vals.push(tmp[k]);
						si.extra_start = start;
					}
					if (ssaOpIsRegion(si.op) && si.result_count > 0) {
						u32 start = (u32)fn.region_result_types.size();
						for (u32 k = 0; k < si.result_count; ++k) {
							fn.region_result_types.push(callee->region_result_types[(i32)(si.result_start + k)]);
						}
						si.result_start = start;
					}

					if (si.op == SsaOp::IF) {
						SsaVal new_if = (SsaVal)fn.insts.size();
						SsaBlockId nt = fn.createBlock(mod.arena, dst_bid, new_if);
						SsaBlockId ne = si.blocks.block1 != SSA_INVALID_BLOCK ? fn.createBlock(mod.arena, dst_bid, new_if) : SSA_INVALID_BLOCK;
						SsaBlockId orig_t = si.blocks.block0;
						SsaBlockId orig_e = si.blocks.block1;
						si.blocks.block0 = nt;
						si.blocks.block1 = ne;
						vmap[(i32)sid] = fn.addInst(dst_bid, si, loc);
						cself(cself, orig_t, nt, break_depth);
						if (ne != SSA_INVALID_BLOCK) cself(cself, orig_e, ne, break_depth);
					} else if (si.op == SsaOp::LOOP || si.op == SsaOp::BLOCK) {
						SsaVal new_r = (SsaVal)fn.insts.size();
						SsaBlockId nb = fn.createBlock(mod.arena, dst_bid, new_r);
						SsaBlockId orig_b = si.blocks.block0;
						si.blocks.block0 = nb;
						vmap[(i32)sid] = fn.addInst(dst_bid, si, loc);
						cself(cself, orig_b, nb, break_depth + 1);
					} else {
						vmap[(i32)sid] = fn.addInst(dst_bid, si, loc);
					}
				}
			};

			cloneBlock(cloneBlock, callee->entry_block, inl_body, 0);

			// Re-fetch block & call_id position (cloneBlock may have added blocks or hoisted allocas into entry_block).
			SsaBlock& cur_blk = fn.blocks[(i32)bid];
			i32 call_pos = -1;
			for (i32 k = 0; k < cur_blk.insts.size(); ++k) {
				if (cur_blk.insts[k] == call_id) { call_pos = k; break; }
			}
			EX_ASSERT(call_pos >= 0);

			// Replace call_id in cur_blk.insts with [blk_inst_id, (call_id rewritten as REGION_RESULT if has_ret)]
			if (has_ret) {
				SsaInst& rr = fn.insts[(i32)call_id];
				rr.op = SsaOp::REGION_RESULT;
				rr.type = callee->return_type;
				rr.op0 = blk_inst_id;
				rr.op1 = rr.op2 = SSA_INVALID_VAL;
				rr.aux_u32 = 0;
				rr.extra_count = 0;
				cur_blk.insts.push(SSA_INVALID_VAL);
				for (i32 k = cur_blk.insts.size() - 1; k > call_pos; --k) cur_blk.insts[k] = cur_blk.insts[k - 1];
				cur_blk.insts[call_pos] = blk_inst_id;
			} else {
				fn.insts[(i32)call_id].op = SsaOp::NOP;
				cur_blk.insts[call_pos] = blk_inst_id;
			}
			any_changed = true;
			return true; // restart scan since blk.insts grew
		}
		return false;
	};

	while (inlineCallInBlock(inlineCallInBlock, fn.entry_block)) {}
	return any_changed;
}

// Pass 7: Scalar Replacement of Aggregates (SROA)
// Splits non-escaping struct/tuple allocas whose uses are exclusively field-level LOAD/STORE/MEMZERO
// into per-field scalar allocas so mem2reg, GVN, and the 8-bit register window can optimize them.
bool passSROA(const SsaModule& mod, SsaFunction& fn) {
	if (fn.entry_block == SSA_INVALID_BLOCK) return false;
	const i32 n = fn.insts.size();
	ExpArray<u8> eligible(mod.arena);
	for (i32 i = 0; i < n; ++i) {
		const SsaInst& inst = fn.insts[i];
		u8 ok = 0;
		if (inst.op == SsaOp::ALLOCA) {
			const SsaType& t = mod.getType(inst.aux_u32);
			if (t.kind == SsaTypeKind::AGGREGATE && t.field_count > 0 && t.field_count <= 16) {
				ok = 1;
				for (u32 fi = 0; fi < t.field_count; ++fi) {
					const SsaFieldLayout& fl = mod.fields[(i32)(t.field_start + fi)];
					if (fl.type == SSA_INVALID_TYPE || !ssaTypeIsScalar(mod.getType(fl.type).kind)) {
						ok = 0;
						break;
					}
				}
			}
		}
		eligible.push(ok);
	}

	auto findField = [&](const SsaType& t, u32 off, SsaTypeId tid) -> i32 {
		for (u32 fi = 0; fi < t.field_count; ++fi) {
			const SsaFieldLayout& fl = mod.fields[(i32)(t.field_start + fi)];
			if (fl.offset == off && fl.type == tid) return (i32)fi;
		}
		return -1;
	};

	auto reject = [&](SsaVal v) {
		if (v != SSA_INVALID_VAL && v < (SsaVal)n) eligible[(i32)v] = 0;
	};

	for (i32 i = 0; i < n; ++i) {
		const SsaInst& inst = fn.insts[i];
		if (inst.op == SsaOp::NOP) continue;
		if (inst.op == SsaOp::LOAD && inst.op0 < (SsaVal)n && eligible[(i32)inst.op0]) {
			const SsaType& t = mod.getType(fn.insts[(i32)inst.op0].aux_u32);
			if (findField(t, inst.aux_u32, inst.type) < 0) eligible[(i32)inst.op0] = 0;
			continue;
		}
		if (inst.op == SsaOp::STORE && inst.op0 < (SsaVal)n && eligible[(i32)inst.op0]) {
			const SsaType& t = mod.getType(fn.insts[(i32)inst.op0].aux_u32);
			reject(inst.op1);
			if (inst.op1 == inst.op0) { eligible[(i32)inst.op0] = 0; continue; }
			const SsaInst& val = fn.insts[(i32)inst.op1];
			if (inst.aux_u32 == 0 && val.op == SsaOp::CONST_ZERO && val.type == fn.insts[(i32)inst.op0].aux_u32) {
				continue;
			}
			if (findField(t, inst.aux_u32, val.type) < 0) eligible[(i32)inst.op0] = 0;
			continue;
		}
		if (inst.op == SsaOp::MEMZERO && inst.op0 < (SsaVal)n && eligible[(i32)inst.op0]) {
			const SsaType& t = mod.getType(fn.insts[(i32)inst.op0].aux_u32);
			if (inst.aux_u32 != t.byte_size) eligible[(i32)inst.op0] = 0;
			continue;
		}
		reject(inst.op0);
		reject(inst.op1);
		reject(inst.op2);
		if (inst.op == SsaOp::CALL_DIRECT || inst.op == SsaOp::CALL_INDIRECT
			|| inst.op == SsaOp::YIELD_BLOCK || inst.op == SsaOp::BREAK
			|| inst.op == SsaOp::CONTINUE || inst.op == SsaOp::LOOP) {
			for (u32 k = 0; k < inst.extra_count; ++k) reject(fn.extra_vals[(i32)(inst.extra_start + k)]);
		}
	}

	bool changed = false;
	for (i32 a = 0; a < n; ++a) {
		if (!eligible[a]) continue;
		const SsaType& t = mod.getType(fn.insts[a].aux_u32);
		const u32 fc = t.field_count;
		SsaVal field_allocas[16];
		for (u32 fi = 0; fi < fc; ++fi) {
			const SsaFieldLayout& fl = mod.fields[(i32)(t.field_start + fi)];
			SsaInst fa = {};
			fa.op = SsaOp::ALLOCA;
			fa.type = SSA_TYPE_PTR;
			fa.aux_u32 = fl.type;
			SsaVal fav = fn.addInst(fn.entry_block, fa, fn.locs[a]);
			SsaBlock& eb = fn.blocks[(i32)fn.entry_block];
			i32 pos = eb.insts.size() - 1;
			while (pos > 0 && fn.insts[(i32)eb.insts[pos - 1]].op != SsaOp::ALLOCA) {
				eb.insts[pos] = eb.insts[pos - 1];
				--pos;
			}
			eb.insts[pos] = fav;
			field_allocas[fi] = fav;
		}

		// Rewrite all LOAD/STORE/MEMZERO uses of `a`
		for (i32 bi = 0; bi < fn.blocks.size(); ++bi) {
			SsaBlock& blk = fn.blocks[bi];
			bool blk_modified = false;
			ExpArray<SsaVal> rebuilt(mod.arena);
			for (i32 k = 0; k < blk.insts.size(); ++k) {
				SsaVal id = blk.insts[k];
				SsaInst& inst = fn.insts[(i32)id];
				if (inst.op == SsaOp::LOAD && inst.op0 == (SsaVal)a) {
					i32 fi = findField(t, inst.aux_u32, inst.type);
					EX_ASSERT(fi >= 0);
					inst.op0 = field_allocas[fi];
					inst.aux_u32 = 0;
					rebuilt.push(id);
				} else if (inst.op == SsaOp::STORE && inst.op0 == (SsaVal)a) {
					const SsaInst& val = fn.insts[(i32)inst.op1];
					if (inst.aux_u32 == 0 && val.op == SsaOp::CONST_ZERO && val.type == fn.insts[a].aux_u32) {
						SsaSourceLoc loc = fn.locs[(i32)id];
						inst.op = SsaOp::NOP;
						inst.op0 = inst.op1 = SSA_INVALID_VAL;
						blk_modified = true;
						for (u32 fi = 0; fi < fc; ++fi) {
							const SsaFieldLayout& fl = mod.fields[(i32)(t.field_start + fi)];
							SsaInst z = {}; z.op = SsaOp::CONST_ZERO; z.type = fl.type; z.block = (SsaBlockId)bi;
							SsaVal zv = (SsaVal)fn.insts.size();
							fn.insts.push(z); fn.locs.push(loc);
							rebuilt.push(zv);
							SsaInst st = {}; st.op = SsaOp::STORE; st.type = SSA_TYPE_VOID; st.op0 = field_allocas[fi]; st.op1 = zv; st.block = (SsaBlockId)bi;
							SsaVal stv = (SsaVal)fn.insts.size();
							fn.insts.push(st); fn.locs.push(loc);
							rebuilt.push(stv);
						}
					} else {
						i32 fi = findField(t, inst.aux_u32, val.type);
						EX_ASSERT(fi >= 0);
						inst.op0 = field_allocas[fi];
						inst.aux_u32 = 0;
						rebuilt.push(id);
					}
				} else if (inst.op == SsaOp::MEMZERO && inst.op0 == (SsaVal)a) {
					SsaSourceLoc loc = fn.locs[(i32)id];
					inst.op = SsaOp::NOP;
					inst.op0 = SSA_INVALID_VAL;
					blk_modified = true;
					for (u32 fi = 0; fi < fc; ++fi) {
						const SsaFieldLayout& fl = mod.fields[(i32)(t.field_start + fi)];
						SsaInst z = {}; z.op = SsaOp::CONST_ZERO; z.type = fl.type; z.block = (SsaBlockId)bi;
						SsaVal zv = (SsaVal)fn.insts.size();
						fn.insts.push(z); fn.locs.push(loc);
						rebuilt.push(zv);
						SsaInst st = {}; st.op = SsaOp::STORE; st.type = SSA_TYPE_VOID; st.op0 = field_allocas[fi]; st.op1 = zv; st.block = (SsaBlockId)bi;
						SsaVal stv = (SsaVal)fn.insts.size();
						fn.insts.push(st); fn.locs.push(loc);
						rebuilt.push(stv);
					}
				} else {
					rebuilt.push(id);
				}
			}
			if (blk_modified) {
				blk.insts.clear();
				for (i32 k = 0; k < rebuilt.size(); ++k) blk.insts.push(rebuilt[k]);
			}
		}

		fn.insts[a].op = SsaOp::NOP;
		changed = true;
	}
	return changed;
}

// Pass 8: Loop-Invariant Code Motion (LICM)
// Hoists pure, non-trapping, non-memory instructions whose operands are all defined outside a LOOP
// into the block immediately preceding the LOOP.
bool passLICM(const SsaModule& mod, SsaFunction& fn) {
	if (fn.entry_block == SSA_INVALID_BLOCK) return false;
	const i32 nb = fn.blocks.size();
	bool changed = false;

	auto isLicmHoistable = [](SsaOp op) {
		switch (op) {
			case SsaOp::ADD: case SsaOp::SUB: case SsaOp::MUL:
			case SsaOp::NEG: case SsaOp::NOT: case SsaOp::BIT_NOT:
			case SsaOp::BIT_AND: case SsaOp::BIT_OR: case SsaOp::BIT_XOR:
			case SsaOp::SHL: case SsaOp::SHR: case SsaOp::CAST:
			case SsaOp::SELECT: case SsaOp::PTR_OFFSET:
			case SsaOp::EXTRACT: case SsaOp::INSERT:
			case SsaOp::SLICE_LEN: case SsaOp::SLICE_MAKE:
				return true;
			default:
				return false;
		}
	};

	ExpArray<u8> in_loop(mod.arena);
	in_loop.resize((u32)nb);

	auto markLoopBlocks = [&](auto&& self, SsaBlockId bid) -> void {
		if (bid == SSA_INVALID_BLOCK || (i32)bid >= nb || in_loop[(i32)bid]) return;
		in_loop[(i32)bid] = 1;
		const SsaBlock& blk = fn.blocks[(i32)bid];
		for (i32 i = 0; i < blk.insts.size(); ++i) {
			const SsaInst& inst = fn.insts[(i32)blk.insts[i]];
			if (inst.op == SsaOp::IF) {
				self(self, inst.blocks.block0);
				if (inst.blocks.block1 != SSA_INVALID_BLOCK) self(self, inst.blocks.block1);
			} else if (inst.op == SsaOp::LOOP || inst.op == SsaOp::BLOCK) {
				self(self, inst.blocks.block0);
			}
		}
	};

	auto opOutsideLoop = [&](SsaVal v) -> bool {
		if (v == SSA_INVALID_VAL) return true;
		SsaBlockId b = fn.insts[(i32)v].block;
		return b == SSA_INVALID_BLOCK || !in_loop[(i32)b];
	};

	for (i32 li = 0; li < fn.insts.size(); ++li) {
		const SsaInst& loop_inst = fn.insts[li];
		if (loop_inst.op != SsaOp::LOOP || loop_inst.block == SSA_INVALID_BLOCK) continue;
		SsaBlockId parent_bid = loop_inst.block;
		SsaBlockId body_bid = loop_inst.blocks.block0;
		if (body_bid == SSA_INVALID_BLOCK) continue;

		for (i32 b = 0; b < nb; ++b) in_loop[b] = 0;
		markLoopBlocks(markLoopBlocks, body_bid);

		ExpArray<SsaVal> hoisted(mod.arena);
		bool progress = true;
		while (progress && hoisted.size() < 8) {
			progress = false;
			SsaBlock& body = fn.blocks[(i32)body_bid];
			i32 write = 0;
			for (i32 i = 0; i < body.insts.size(); ++i) {
				SsaVal id = body.insts[i];
				SsaInst& inst = fn.insts[(i32)id];
				if (hoisted.size() < 8 && isLicmHoistable(inst.op)
					&& opOutsideLoop(inst.op0) && opOutsideLoop(inst.op1) && opOutsideLoop(inst.op2)) {
					inst.block = parent_bid;
					hoisted.push(id);
					progress = true;
					changed = true;
				} else {
					body.insts[write++] = id;
				}
			}
			body.insts.resize((u32)write);
		}

		if (hoisted.size() > 0) {
			SsaBlock& parent = fn.blocks[(i32)parent_bid];
			ExpArray<SsaVal> rebuilt(mod.arena);
			for (i32 i = 0; i < parent.insts.size(); ++i) {
				if (parent.insts[i] == (SsaVal)li) {
					for (i32 h = 0; h < hoisted.size(); ++h) rebuilt.push(hoisted[h]);
				}
				rebuilt.push(parent.insts[i]);
			}
			parent.insts.clear();
			for (i32 i = 0; i < rebuilt.size(); ++i) parent.insts.push(rebuilt[i]);
		}
	}
	return changed;
}

// Pass 8: Induction-variable Bounds Check Elimination (BCE) on promoted LOOP PARAMs.
// Recognizes structured loops with a LOOP PARAM `p` initialized to const >= 0,
// guarded by `if (p >= bound) break(0)`, and stepped only by `p` or `p + 1`
// on every CONTINUE targeting the loop.
// - For constant `bound`: eliminates dominated BOUNDS_CHECK(p, len) whenever bound <= len.
// - For slice-length `bound` (or slices proven >= bound by dominating pre-loop guards):
//   rewrites dominated SLICE_PTR(s, p) to INDEX_PTR(EXTRACT(s, 0), p, elem_size) with
//   the data pointer hoisted before the loop.
bool passBCE(const SsaModule& mod, SsaFunction& fn) {
	if (fn.entry_block == SSA_INVALID_BLOCK) return false;
	const i32 n = fn.insts.size();
	const i32 nb = fn.blocks.size();

	auto getConstNonNeg = [&](SsaVal v, i64& out) -> bool {
		if (v == SSA_INVALID_VAL || (i32)v >= fn.insts.size()) return false;
		const SsaInst& ci = fn.insts[(i32)v];
		SsaTypeKind tk = mod.getType(ci.type).kind;
		if (!ssaTypeIsInt(tk)) return false;
		u64 raw = 0;
		if (ci.op == SsaOp::CONST_INT) raw = maskIntBits(ci.imm_u64, tk);
		else if (ci.op == SsaOp::CONST_ZERO) raw = 0;
		else return false;
		if (ssaTypeIsSignedInt(tk)) {
			i64 sv = signExtendInt(raw, tk);
			if (sv < 0) return false;
			out = sv;
			return true;
		}
		if (raw > 0x7fffffffffffffffull) return false;
		out = (i64)raw;
		return true;
	};

	auto isValidStep = [&](SsaVal next_v, SsaVal param_v) -> bool {
		if (next_v == param_v) return true;
		if (next_v == SSA_INVALID_VAL || (i32)next_v >= fn.insts.size()) return false;
		const SsaInst& add = fn.insts[(i32)next_v];
		if (add.op != SsaOp::ADD) return false;
		i64 step = 0;
		if (add.op0 == param_v && getConstNonNeg(add.op1, step) && step == 1) return true;
		if (add.op1 == param_v && getConstNonNeg(add.op0, step) && step == 1) return true;
		return false;
	};

	ExpArray<u8> in_loop(mod.arena);
	in_loop.resize((u32)nb);
	auto markLoopBlocks = [&](auto&& self, SsaBlockId bid) -> void {
		if (bid == SSA_INVALID_BLOCK || (i32)bid >= nb || in_loop[(i32)bid]) return;
		in_loop[(i32)bid] = 1;
		const SsaBlock& blk = fn.blocks[(i32)bid];
		for (i32 i = 0; i < blk.insts.size(); ++i) {
			const SsaInst& inst = fn.insts[(i32)blk.insts[i]];
			if (inst.op == SsaOp::IF) {
				self(self, inst.blocks.block0);
				if (inst.blocks.block1 != SSA_INVALID_BLOCK) self(self, inst.blocks.block1);
			} else if (inst.op == SsaOp::LOOP || inst.op == SsaOp::BLOCK) {
				self(self, inst.blocks.block0);
			}
		}
	};
	auto isOutsideLoop = [&](SsaVal v) -> bool {
		if (v == SSA_INVALID_VAL || (i32)v >= fn.insts.size()) return false;
		SsaBlockId b = fn.insts[(i32)v].block;
		return b == SSA_INVALID_BLOCK || !in_loop[(i32)b];
	};
	auto blockAlwaysExits = [&](SsaBlockId bid) -> bool {
		if (bid == SSA_INVALID_BLOCK || (i32)bid >= nb) return false;
		const SsaBlock& blk = fn.blocks[(i32)bid];
		for (i32 i = blk.insts.size() - 1; i >= 0; --i) {
			SsaOp op = fn.insts[(i32)blk.insts[i]].op;
			if (op == SsaOp::NOP) continue;
			return op == SsaOp::RETURN || op == SsaOp::UNREACHABLE || op == SsaOp::BREAK;
		}
		return false;
	};

	bool changed = false;
	for (i32 li = 0; li < n; ++li) {
		const SsaInst loop_inst = fn.insts[li];
		if (loop_inst.op != SsaOp::LOOP || loop_inst.block == SSA_INVALID_BLOCK) continue;
		SsaBlockId parent_bid = loop_inst.block;
		SsaBlockId body_bid = loop_inst.blocks.block0;
		if (body_bid == SSA_INVALID_BLOCK) continue;
		if (fn.blocks[(i32)body_bid].params.empty()) continue;

		for (i32 b = 0; b < nb; ++b) in_loop[b] = 0;
		markLoopBlocks(markLoopBlocks, body_bid);

		// 1. Find leading `if (p >= bound) break(0)` guard in body_bid
		SsaVal iv_param = SSA_INVALID_VAL;
		u32 iv_param_idx = 0;
		bool has_const_bound = false;
		i64 bound_val = 0;
		SsaVal bound_ssa = SSA_INVALID_VAL;
		i32 guard_pos = -1;
		{
			const SsaBlock& body = fn.blocks[(i32)body_bid];
			for (i32 k = 0; k < body.insts.size(); ++k) {
				SsaVal kid = body.insts[k];
				const SsaInst& ki = fn.insts[(i32)kid];
				if (ki.op == SsaOp::NOP) continue;
				if (ki.op == SsaOp::IF && ki.result_count == 0 && ki.blocks.block1 == SSA_INVALID_BLOCK && ki.op0 != SSA_INVALID_VAL) {
					const SsaBlock& tb = fn.blocks[(i32)ki.blocks.block0];
					u32 lc = 0; SsaVal oi = SSA_INVALID_VAL;
					for (i32 j = 0; j < tb.insts.size(); ++j) {
						if (fn.insts[(i32)tb.insts[j]].op != SsaOp::NOP) { oi = tb.insts[j]; ++lc; }
					}
					if (lc == 1 && fn.insts[(i32)oi].op == SsaOp::BREAK && fn.insts[(i32)oi].aux_u32 == 0) {
						const SsaInst& cmp = fn.insts[(i32)ki.op0];
						if (cmp.op == SsaOp::GE && cmp.op0 != SSA_INVALID_VAL && cmp.op1 != SSA_INVALID_VAL) {
							const SsaInst& pinst = fn.insts[(i32)cmp.op0];
							if (pinst.op == SsaOp::PARAM && pinst.block == body_bid
								&& ssaTypeIsInt(mod.getType(pinst.type).kind)) {
								if (getConstNonNeg(cmp.op1, bound_val)) {
									has_const_bound = true;
									iv_param = cmp.op0;
									iv_param_idx = pinst.aux_u32;
									bound_ssa = cmp.op1;
									guard_pos = k;
								} else if (isOutsideLoop(cmp.op1)) {
									iv_param = cmp.op0;
									iv_param_idx = pinst.aux_u32;
									bound_ssa = cmp.op1;
									guard_pos = k;
								}
							}
						}
					}
					break;
				}
				if (!ssaOpIsPure(ki.op)) break;
			}
		}
		if (iv_param == SSA_INVALID_VAL || iv_param_idx >= loop_inst.extra_count) continue;

		// 2. Verify initial value is const >= 0
		i64 init_val = 0;
		if (!getConstNonNeg(fn.extra_vals[(i32)(loop_inst.extra_start + iv_param_idx)], init_val)) continue;

		// 3. Verify every CONTINUE targeting this LOOP steps iv_param by 0 or +1
		bool steps_ok = true;
		auto checkContinues = [&](auto&& self, SsaBlockId bid, u32 loop_depth) -> void {
			const SsaBlock& blk = fn.blocks[(i32)bid];
			for (i32 k = 0; k < blk.insts.size(); ++k) {
				if (!steps_ok) return;
				const SsaInst& inst = fn.insts[(i32)blk.insts[k]];
				if (inst.op == SsaOp::NOP) continue;
				if (inst.op == SsaOp::CONTINUE && inst.aux_u32 == loop_depth) {
					if (iv_param_idx >= inst.extra_count
						|| !isValidStep(fn.extra_vals[(i32)(inst.extra_start + iv_param_idx)], iv_param)) {
						steps_ok = false;
						return;
					}
				} else if (inst.op == SsaOp::IF) {
					self(self, inst.blocks.block0, loop_depth);
					if (inst.blocks.block1 != SSA_INVALID_BLOCK) self(self, inst.blocks.block1, loop_depth);
				} else if (inst.op == SsaOp::BLOCK) {
					self(self, inst.blocks.block0, loop_depth);
				} else if (inst.op == SsaOp::LOOP) {
					self(self, inst.blocks.block0, loop_depth + 1);
				}
			}
		};
		checkContinues(checkContinues, body_bid, 0);
		if (!steps_ok) continue;

		// 4. Collect slices proven to have length >= bound (only rewrite 64-bit IVs to match EX_OP_MUL_I64).
		const SsaTypeKind iv_kind = mod.getType(fn.insts[(i32)iv_param].type).kind;
		const bool can_rewrite_slice = (iv_kind == SsaTypeKind::I64 || iv_kind == SsaTypeKind::U64);
		ExpArray<SsaVal> proven_slices(mod.arena);
		ExpArray<SsaVal> slice_data_ptrs(mod.arena);
		auto addProvenSlice = [&](SsaVal sv) {
			if (!can_rewrite_slice || !isOutsideLoop(sv)) return;
			if (mod.getType(fn.insts[(i32)sv].type).kind != SsaTypeKind::SLICE) return;
			for (i32 p = 0; p < proven_slices.size(); ++p) {
				if (proven_slices[p] == sv) return;
			}
			proven_slices.push(sv);
			slice_data_ptrs.push(SSA_INVALID_VAL);
		};
		if (can_rewrite_slice && bound_ssa != SSA_INVALID_VAL) {
			const SsaInst& bi = fn.insts[(i32)bound_ssa];
			if (bi.op == SsaOp::SLICE_LEN) addProvenSlice(bi.op0);

			// Scan dominating pre-loop guards in parent_bid: `if (s.length < bound) return/panic/break`
			const SsaBlock& pblk = fn.blocks[(i32)parent_bid];
			for (i32 k = 0; k < pblk.insts.size(); ++k) {
				SsaVal pid = pblk.insts[k];
				if (pid == (SsaVal)li) break;
				const SsaInst& pi = fn.insts[(i32)pid];
				if (pi.op != SsaOp::IF || pi.blocks.block1 != SSA_INVALID_BLOCK || pi.op0 == SSA_INVALID_VAL) continue;
				if (!blockAlwaysExits(pi.blocks.block0)) continue;
				const SsaInst& gcmp = fn.insts[(i32)pi.op0];
				auto matchesBound = [&](SsaVal v) -> bool {
					if (v == bound_ssa) return true;
					i64 cv = 0;
					return has_const_bound && getConstNonNeg(v, cv) && cv >= bound_val;
				};
				if (gcmp.op == SsaOp::LT && gcmp.op0 != SSA_INVALID_VAL && gcmp.op1 != SSA_INVALID_VAL) {
					if (fn.insts[(i32)gcmp.op0].op == SsaOp::SLICE_LEN && matchesBound(gcmp.op1)) {
						addProvenSlice(fn.insts[(i32)gcmp.op0].op0);
					}
				} else if (gcmp.op == SsaOp::GT && gcmp.op0 != SSA_INVALID_VAL && gcmp.op1 != SSA_INVALID_VAL) {
					if (fn.insts[(i32)gcmp.op1].op == SsaOp::SLICE_LEN && matchesBound(gcmp.op0)) {
						addProvenSlice(fn.insts[(i32)gcmp.op1].op0);
					}
				} else if (gcmp.op == SsaOp::NE && gcmp.op0 != SSA_INVALID_VAL && gcmp.op1 != SSA_INVALID_VAL) {
					if (fn.insts[(i32)gcmp.op0].op == SsaOp::SLICE_LEN && gcmp.op1 == bound_ssa) {
						addProvenSlice(fn.insts[(i32)gcmp.op0].op0);
					} else if (fn.insts[(i32)gcmp.op1].op == SsaOp::SLICE_LEN && gcmp.op0 == bound_ssa) {
						addProvenSlice(fn.insts[(i32)gcmp.op1].op0);
					}
				}
			}
		}

		auto insertBeforeLoop = [&](SsaVal inst_id) {
			SsaBlock& pblk = fn.blocks[(i32)parent_bid];
			i32 insert_pos = pblk.insts.size();
			for (i32 k = 0; k < pblk.insts.size(); ++k) {
				if (pblk.insts[k] == (SsaVal)li) { insert_pos = k; break; }
			}
			pblk.insts.push(SSA_INVALID_VAL);
			for (i32 k = pblk.insts.size() - 1; k > insert_pos; --k) {
				pblk.insts[k] = pblk.insts[k - 1];
			}
			pblk.insts[insert_pos] = inst_id;
		};

		auto getOrHoistSliceDataPtr = [&](i32 idx) -> SsaVal {
			if (slice_data_ptrs[idx] != SSA_INVALID_VAL) return slice_data_ptrs[idx];
			SsaInst ext = {};
			ext.op = SsaOp::EXTRACT;
			ext.type = SSA_TYPE_PTR;
			ext.block = parent_bid;
			ext.op0 = proven_slices[idx];
			ext.aux_u32 = 0u;
			SsaVal ext_id = (SsaVal)fn.insts.size();
			fn.insts.push(ext);
			fn.locs.push(fn.locs[li]);
			insertBeforeLoop(ext_id);
			slice_data_ptrs[idx] = ext_id;
			return ext_id;
		};

		// Cache `iv_param * elem_size` once per distinct elem_size right after guard_pos in body_bid.
		ExpArray<u32> cached_elem_sizes(mod.arena);
		ExpArray<SsaVal> cached_byte_offs(mod.arena);
		i32 body_insert_pos = guard_pos + 1;
		auto getOrCreateByteOffset = [&](u32 elem_size) -> SsaVal {
			if (elem_size == 1u) return iv_param;
			for (i32 c = 0; c < cached_elem_sizes.size(); ++c) {
				if (cached_elem_sizes[c] == elem_size) return cached_byte_offs[c];
			}
			const SsaTypeId iv_tid = fn.insts[(i32)iv_param].type;
			SsaInst ci = {};
			ci.op = SsaOp::CONST_INT;
			ci.type = iv_tid;
			ci.block = parent_bid;
			ci.imm_u64 = (u64)elem_size;
			SsaVal ci_id = (SsaVal)fn.insts.size();
			fn.insts.push(ci);
			fn.locs.push(fn.locs[li]);
			insertBeforeLoop(ci_id);

			SsaInst mul = {};
			mul.op = SsaOp::MUL;
			mul.type = iv_tid;
			mul.block = body_bid;
			mul.op0 = iv_param;
			mul.op1 = ci_id;
			SsaVal mul_id = (SsaVal)fn.insts.size();
			fn.insts.push(mul);
			fn.locs.push(fn.locs[li]);

			SsaBlock& bblk = fn.blocks[(i32)body_bid];
			bblk.insts.push(SSA_INVALID_VAL);
			for (i32 k = bblk.insts.size() - 1; k > body_insert_pos; --k) {
				bblk.insts[k] = bblk.insts[k - 1];
			}
			bblk.insts[body_insert_pos] = mul_id;
			++body_insert_pos;

			cached_elem_sizes.push(elem_size);
			cached_byte_offs.push(mul_id);
			return mul_id;
		};

		// 5. Eliminate BOUNDS_CHECK(iv_param, len) and rewrite proven SLICE_PTR(s, iv_param) after guard_pos.
		auto elimInBlock = [&](auto&& self, SsaBlockId bid, i32 start_k) -> void {
			for (i32 k = start_k; k < fn.blocks[(i32)bid].insts.size(); ++k) {
				SsaVal id = fn.blocks[(i32)bid].insts[k];
				SsaOp op = fn.insts[(i32)id].op;
				if (has_const_bound && op == SsaOp::BOUNDS_CHECK && fn.insts[(i32)id].op0 == iv_param
					&& (u64)bound_val <= fn.insts[(i32)id].imm_u64) {
					SsaInst& inst = fn.insts[(i32)id];
					inst.op = SsaOp::NOP;
					inst.op0 = SSA_INVALID_VAL;
					changed = true;
				} else if (op == SsaOp::SLICE_PTR && fn.insts[(i32)id].op1 == iv_param && !proven_slices.empty()) {
					SsaVal sv = fn.insts[(i32)id].op0;
					u32 elem_size = fn.insts[(i32)id].aux_u32;
					for (i32 p = 0; p < proven_slices.size(); ++p) {
						if (proven_slices[p] == sv) {
							SsaVal data_ptr = getOrHoistSliceDataPtr(p);
							i32 prev_ins = body_insert_pos;
							SsaVal byte_off = getOrCreateByteOffset(elem_size);
							if (bid == body_bid && body_insert_pos != prev_ins) ++k;
							SsaInst& inst = fn.insts[(i32)id];
							inst.op = SsaOp::INDEX_PTR;
							inst.op0 = data_ptr;
							inst.op1 = byte_off;
							inst.aux_u32 = 1u;
							changed = true;
							break;
						}
					}
				} else if (op == SsaOp::IF) {
					SsaBlockId b0 = fn.insts[(i32)id].blocks.block0;
					SsaBlockId b1 = fn.insts[(i32)id].blocks.block1;
					self(self, b0, 0);
					if (b1 != SSA_INVALID_BLOCK) {
						self(self, b1, 0);
					}
				} else if (op == SsaOp::BLOCK || op == SsaOp::LOOP) {
					SsaBlockId b0 = fn.insts[(i32)id].blocks.block0;
					self(self, b0, 0);
				}
			}
		};
		elimInBlock(elimInBlock, body_bid, guard_pos + 1);
	}
	return changed;
}

// Pass 9: Flatten single-exit BLOCK regions (no early BREAK targeting the block) directly into
// their parent block, eliminating wrapper blocks and REGION_RESULT copies left behind by inlining.
bool passFlattenBlocks(const SsaModule& mod, SsaFunction& fn) {
	if (fn.entry_block == SSA_INVALID_BLOCK) return false;
	bool changed = false;
	const i32 n = fn.insts.size();
	ExpArray<SsaVal> repl(mod.arena);
	for (i32 i = 0; i < n; ++i) repl.push((SsaVal)i);

	auto walkBlock = [&](auto&& self, SsaBlockId bid) -> void {
		// First recurse into children so inner blocks flatten before outer blocks.
		{
			SsaBlock& blk = fn.blocks[(i32)bid];
			for (i32 i = 0; i < blk.insts.size(); ++i) {
				const SsaInst& inst = fn.insts[(i32)blk.insts[i]];
				if (inst.op == SsaOp::IF) {
					self(self, inst.blocks.block0);
					if (inst.blocks.block1 != SSA_INVALID_BLOCK) self(self, inst.blocks.block1);
				} else if (inst.op == SsaOp::LOOP || inst.op == SsaOp::BLOCK) {
					self(self, inst.blocks.block0);
				}
			}
		}

		// Now check if any BLOCK instruction in `bid` can be flattened.
		bool blk_changed = false;
		ExpArray<SsaVal> rebuilt(mod.arena);
		SsaBlock& blk = fn.blocks[(i32)bid];
		for (i32 i = 0; i < blk.insts.size(); ++i) {
			SsaVal id = blk.insts[i];
			SsaInst& inst = fn.insts[(i32)id];
			if (inst.op != SsaOp::BLOCK) {
				rebuilt.push(id);
				continue;
			}
			SsaBlockId body_bid = inst.blocks.block0;
			SsaBlock& body = fn.blocks[(i32)body_bid];
			if (body.params.size() != 0) {
				rebuilt.push(id);
				continue;
			}

			// Find last non-NOP instruction in body
			i32 last_idx = -1;
			for (i32 k = body.insts.size() - 1; k >= 0; --k) {
				if (fn.insts[(i32)body.insts[k]].op != SsaOp::NOP) {
					last_idx = k;
					break;
				}
			}
			if (last_idx < 0) {
				rebuilt.push(id);
				continue;
			}
			SsaVal last_id = body.insts[last_idx];
			SsaInst& last_inst = fn.insts[(i32)last_id];
			const bool valid_exit = (last_inst.op == SsaOp::YIELD_BLOCK)
				|| (last_inst.op == SsaOp::BREAK && last_inst.aux_u32 == 0);
			if (!valid_exit || last_inst.extra_count != inst.result_count) {
				rebuilt.push(id);
				continue;
			}

			// Verify no other BREAK targets this BLOCK (depth == 0), and no other top-level terminator exists.
			bool can_flatten = true;
			auto checkBody = [&](auto&& cself, SsaBlockId cbid, u32 depth) -> void {
				const SsaBlock& cblk = fn.blocks[(i32)cbid];
				for (i32 k = 0; k < cblk.insts.size(); ++k) {
					SsaVal cid = cblk.insts[k];
					if (cid == last_id) continue;
					const SsaInst& ci = fn.insts[(i32)cid];
					if (ci.op == SsaOp::NOP) continue;
					if (depth == 0 && ssaOpIsTerminator(ci.op)) {
						can_flatten = false;
						return;
					}
					if (ci.op == SsaOp::BREAK && ci.aux_u32 == depth) {
						can_flatten = false;
						return;
					}
					if (ci.op == SsaOp::IF) {
						cself(cself, ci.blocks.block0, depth);
						if (!can_flatten) return;
						if (ci.blocks.block1 != SSA_INVALID_BLOCK) {
							cself(cself, ci.blocks.block1, depth);
							if (!can_flatten) return;
						}
					} else if (ci.op == SsaOp::LOOP || ci.op == SsaOp::BLOCK) {
						cself(cself, ci.blocks.block0, depth + 1);
						if (!can_flatten) return;
					}
				}
			};
			checkBody(checkBody, body_bid, 0);
			if (!can_flatten) {
				rebuilt.push(id);
				continue;
			}

			// Adjust outer BREAK/CONTINUE depths inside body_bid since this BLOCK is being removed.
			auto adjustDepths = [&](auto&& aself, SsaBlockId cbid, u32 depth) -> void {
				const SsaBlock& cblk = fn.blocks[(i32)cbid];
				for (i32 k = 0; k < cblk.insts.size(); ++k) {
					SsaVal cid = cblk.insts[k];
					if (cid == last_id) continue;
					SsaInst& ci = fn.insts[(i32)cid];
					if (ci.op == SsaOp::NOP) continue;
					// CONTINUE depth counts only enclosing LOOPs, so removing a BLOCK only adjusts BREAK depths.
					if (ci.op == SsaOp::BREAK && ci.aux_u32 > depth) {
						--ci.aux_u32;
					} else if (ci.op == SsaOp::IF) {
						aself(aself, ci.blocks.block0, depth);
						if (ci.blocks.block1 != SSA_INVALID_BLOCK) aself(aself, ci.blocks.block1, depth);
					} else if (ci.op == SsaOp::LOOP || ci.op == SsaOp::BLOCK) {
						aself(aself, ci.blocks.block0, depth + 1);
					}
				}
			};
			adjustDepths(adjustDepths, body_bid, 0);

			// Splice body instructions (except last_id) into rebuilt, reparenting to `bid`.
			for (i32 k = 0; k < body.insts.size(); ++k) {
				SsaVal cid = body.insts[k];
				if (cid == last_id) continue;
				SsaInst& ci = fn.insts[(i32)cid];
				if (ci.op == SsaOp::NOP) continue;
				ci.block = bid;
				if (ci.op == SsaOp::IF) {
					fn.blocks[(i32)ci.blocks.block0].parent = bid;
					if (ci.blocks.block1 != SSA_INVALID_BLOCK) fn.blocks[(i32)ci.blocks.block1].parent = bid;
				} else if (ci.op == SsaOp::LOOP || ci.op == SsaOp::BLOCK) {
					fn.blocks[(i32)ci.blocks.block0].parent = bid;
				}
				rebuilt.push(cid);
			}

			// Replace REGION_RESULTs of `id` with `last_inst`'s exit values.
			const u32 res_count = last_inst.extra_count;
			const u32 res_start = last_inst.extra_start;
			if (res_count > 0) {
				for (i32 r = 0; r < n; ++r) {
					SsaInst& ri = fn.insts[r];
					if (ri.op == SsaOp::REGION_RESULT && ri.op0 == id && ri.aux_u32 < res_count) {
						repl[r] = fn.extra_vals[(i32)(res_start + ri.aux_u32)];
						ri.op = SsaOp::NOP;
						ri.op0 = SSA_INVALID_VAL;
					}
				}
			}

			last_inst.op = SsaOp::NOP;
			last_inst.extra_count = 0;
			inst.op = SsaOp::NOP;
			inst.result_count = 0;
			body.insts.clear();
			blk_changed = true;
			changed = true;
		}
		if (blk_changed) {
			blk.insts.clear();
			for (i32 k = 0; k < rebuilt.size(); ++k) blk.insts.push(rebuilt[k]);
		}
	};

	walkBlock(walkBlock, fn.entry_block);
	if (changed) applyReplacements(fn, repl);
	return changed;
}

static bool blockIsAncestor(const SsaFunction& fn, SsaBlockId ancestor, SsaBlockId child) {
	if (ancestor == SSA_INVALID_BLOCK || child == SSA_INVALID_BLOCK) return false;
	SsaBlockId cur = child;
	while (cur != SSA_INVALID_BLOCK) {
		if (cur == ancestor) return true;
		cur = fn.blocks[(i32)cur].parent;
	}
	return false;
}

static SsaVal findBreakTargetRegion(const SsaFunction& fn, SsaBlockId bid, u32 depth) {
	SsaBlockId cur = bid;
	while (cur != SSA_INVALID_BLOCK) {
		SsaVal owner = fn.blocks[(i32)cur].owner_region;
		if (owner != SSA_INVALID_VAL) {
			SsaOp op = fn.insts[(i32)owner].op;
			if (op == SsaOp::LOOP || op == SsaOp::BLOCK) {
				if (depth == 0) return owner;
				--depth;
			}
		}
		cur = fn.blocks[(i32)cur].parent;
	}
	return SSA_INVALID_VAL;
}

static SsaVal findContinueTargetRegion(const SsaFunction& fn, SsaBlockId bid, u32 depth) {
	SsaBlockId cur = bid;
	while (cur != SSA_INVALID_BLOCK) {
		SsaVal owner = fn.blocks[(i32)cur].owner_region;
		if (owner != SSA_INVALID_VAL && fn.insts[(i32)owner].op == SsaOp::LOOP) {
			if (depth == 0) return owner;
			--depth;
		}
		cur = fn.blocks[(i32)cur].parent;
	}
	return SSA_INVALID_VAL;
}

static void replaceAllValueUses(SsaFunction& fn, SsaVal old_val, SsaVal new_val) {
	for (i32 i = 0; i < fn.insts.size(); ++i) {
		SsaInst& inst = fn.insts[i];
		if (inst.op == SsaOp::NOP) continue;
		ssaForEachOperandMut(fn, inst, [&](SsaVal& v) {
			if (v == old_val) v = new_val;
		});
	}
}

static SsaVal blockYieldInst(const SsaFunction& fn, SsaBlockId bid) {
	if (bid == SSA_INVALID_BLOCK) return SSA_INVALID_VAL;
	const SsaBlock& blk = fn.blocks[(i32)bid];
	for (i32 i = blk.insts.size() - 1; i >= 0; --i) {
		SsaVal id = blk.insts[i];
		SsaOp op = fn.insts[(i32)id].op;
		if (op == SsaOp::NOP) continue;
		return op == SsaOp::YIELD_BLOCK ? id : SSA_INVALID_VAL;
	}
	return SSA_INVALID_VAL;
}

// Pass 10: Forward trivial IF region results, prune dead REGION_RESULTs, and prune dead LOOP PARAMs.
bool passPruneRegionValues(const SsaModule& mod, SsaFunction& fn) {
	bool changed = false;
	const i32 n = fn.insts.size();

	// 1) Forward IF REGION_RESULTs when only one arm yields (or both arms yield the same value)
	//    and the yielded value dominates the IF.
	for (i32 i = 0; i < n; ++i) {
		const SsaInst& r = fn.insts[i];
		if (r.op != SsaOp::IF || r.result_count == 0) continue;
		SsaVal yb0 = blockYieldInst(fn, r.blocks.block0);
		SsaVal yb1 = blockYieldInst(fn, r.blocks.block1);
		if (yb0 == SSA_INVALID_VAL && yb1 == SSA_INVALID_VAL) continue;
		for (i32 j = 0; j < n; ++j) {
			SsaInst& rr = fn.insts[j];
			if (rr.op != SsaOp::REGION_RESULT || rr.op0 != (SsaVal)i) continue;
			u32 k = rr.aux_u32;
			SsaVal v = SSA_INVALID_VAL;
			if (yb0 != SSA_INVALID_VAL && yb1 == SSA_INVALID_VAL) {
				v = fn.extra_vals[(i32)(fn.insts[(i32)yb0].extra_start + k)];
			} else if (yb1 != SSA_INVALID_VAL && yb0 == SSA_INVALID_VAL) {
				v = fn.extra_vals[(i32)(fn.insts[(i32)yb1].extra_start + k)];
			} else {
				SsaVal v0 = fn.extra_vals[(i32)(fn.insts[(i32)yb0].extra_start + k)];
				SsaVal v1 = fn.extra_vals[(i32)(fn.insts[(i32)yb1].extra_start + k)];
				if (v0 == v1) v = v0;
			}
			if (v != SSA_INVALID_VAL && v < (SsaVal)n && blockIsAncestor(fn, fn.insts[(i32)v].block, r.block)) {
				replaceAllValueUses(fn, (SsaVal)j, v);
				rr.op = SsaOp::NOP;
				rr.op0 = rr.op1 = rr.op2 = SSA_INVALID_VAL;
				changed = true;
			}
		}
	}

	// 2) Mark-live worklist from side-effecting roots to find all truly live REGION_RESULTs and LOOP PARAMs
	//    (catches arbitrary cross-loop and nested-region dead value cycles).
	ExpArray<u8> live(mod.arena);
	ExpArray<SsaVal> worklist(mod.arena);
	for (i32 i = 0; i < n; ++i) live.push(0);
	auto markLive = [&](SsaVal v) {
		if (v != SSA_INVALID_VAL && v < (SsaVal)n && !live[(i32)v] && fn.insts[(i32)v].op != SsaOp::NOP) {
			live[(i32)v] = 1;
			worklist.push(v);
		}
	};

	// Precompute terminator target region for every BREAK / CONTINUE / YIELD_BLOCK
	ExpArray<SsaVal> term_target(mod.arena);
	for (i32 i = 0; i < n; ++i) term_target.push(SSA_INVALID_VAL);
	for (i32 i = 0; i < n; ++i) {
		const SsaInst& t = fn.insts[i];
		if (t.block == SSA_INVALID_BLOCK) continue;
		if (t.op == SsaOp::YIELD_BLOCK) term_target[i] = fn.blocks[(i32)t.block].owner_region;
		else if (t.op == SsaOp::BREAK) term_target[i] = findBreakTargetRegion(fn, t.block, t.aux_u32);
		else if (t.op == SsaOp::CONTINUE) term_target[i] = findContinueTargetRegion(fn, t.block, t.aux_u32);
	}

	// Seed roots: all non-pure / side-effecting ops, IF conditions, entry PARAMs,
	// and operands of any terminator/LOOP that cannot be safely compacted.
	for (i32 i = 0; i < n; ++i) {
		const SsaInst& inst = fn.insts[i];
		if (inst.op == SsaOp::NOP) continue;
		if (inst.op == SsaOp::IF) {
			markLive(inst.op0);
			continue;
		}
		if (inst.op == SsaOp::YIELD_BLOCK || inst.op == SsaOp::BREAK) {
			const SsaVal r = term_target[i];
			const bool can_compact = r != SSA_INVALID_VAL && r < (SsaVal)n
				&& ssaOpIsRegion(fn.insts[(i32)r].op)
				&& inst.extra_count == fn.insts[(i32)r].result_count;
			if (!can_compact) {
				for (u32 k = 0; k < inst.extra_count; ++k) markLive(fn.extra_vals[(i32)(inst.extra_start + k)]);
			}
			continue;
		}
		if (inst.op == SsaOp::CONTINUE) {
			const SsaVal lid = term_target[i];
			bool can_compact = false;
			if (lid != SSA_INVALID_VAL && lid < (SsaVal)n && fn.insts[(i32)lid].op == SsaOp::LOOP) {
				const SsaInst& loop = fn.insts[(i32)lid];
				if (loop.blocks.block0 != SSA_INVALID_BLOCK) {
					const u32 pc = (u32)fn.blocks[(i32)loop.blocks.block0].params.size();
					can_compact = (loop.extra_count == pc && inst.extra_count == pc);
				}
			}
			if (!can_compact) {
				for (u32 k = 0; k < inst.extra_count; ++k) markLive(fn.extra_vals[(i32)(inst.extra_start + k)]);
			}
			continue;
		}
		if (inst.op == SsaOp::LOOP) {
			const SsaBlockId bid = inst.blocks.block0;
			const bool can_compact = bid != SSA_INVALID_BLOCK && inst.extra_count == (u32)fn.blocks[(i32)bid].params.size();
			if (!can_compact) {
				for (u32 k = 0; k < inst.extra_count; ++k) markLive(fn.extra_vals[(i32)(inst.extra_start + k)]);
				if (bid != SSA_INVALID_BLOCK) {
					const SsaBlock& body = fn.blocks[(i32)bid];
					for (i32 k = 0; k < body.params.size(); ++k) markLive(body.params[k]);
				}
			}
			continue;
		}
		if (inst.op == SsaOp::BLOCK || inst.op == SsaOp::REGION_RESULT) {
			continue;
		}
		if (inst.op == SsaOp::PARAM) {
			if (inst.block == fn.entry_block) markLive((SsaVal)i);
			continue;
		}
		if (!ssaOpIsPure(inst.op)) {
			markLive((SsaVal)i);
		}
	}

	// Propagate liveness backwards
	for (i32 wi = 0; wi < worklist.size(); ++wi) {
		SsaVal v = worklist[wi];
		const SsaInst& inst = fn.insts[(i32)v];
		if (inst.op == SsaOp::REGION_RESULT) {
			SsaVal r = inst.op0;
			u32 k = inst.aux_u32;
			for (i32 j = 0; j < n; ++j) {
				if (term_target[j] == r && (fn.insts[j].op == SsaOp::YIELD_BLOCK || fn.insts[j].op == SsaOp::BREAK)) {
					if (k < fn.insts[j].extra_count) {
						markLive(fn.extra_vals[(i32)(fn.insts[j].extra_start + k)]);
					}
				}
			}
		} else if (inst.op == SsaOp::PARAM) {
			if (inst.block != SSA_INVALID_BLOCK && inst.block != fn.entry_block) {
				SsaVal loop_id = fn.blocks[(i32)inst.block].owner_region;
				u32 k = inst.aux_u32;
				if (loop_id != SSA_INVALID_VAL && fn.insts[(i32)loop_id].op == SsaOp::LOOP) {
					const SsaInst& loop = fn.insts[(i32)loop_id];
					if (k < loop.extra_count) markLive(fn.extra_vals[(i32)(loop.extra_start + k)]);
					for (i32 j = 0; j < n; ++j) {
						if (term_target[j] == loop_id && fn.insts[j].op == SsaOp::CONTINUE) {
							if (k < fn.insts[j].extra_count) {
								markLive(fn.extra_vals[(i32)(fn.insts[j].extra_start + k)]);
							}
						}
					}
				}
			}
		} else {
			ssaForEachOperand(fn, inst, [&](SsaVal opv) { markLive(opv); });
		}
	}

	// Prune dead REGION_RESULTs now so step 2 can compact region result slots.
	// Dead pure instructions are pruned AFTER region/loop compaction (step 4) once their
	// terminator uses have been removed, so no uncompacted instruction can ever reference a NOP.
	for (i32 i = 0; i < n; ++i) {
		SsaInst& inst = fn.insts[i];
		if (!live[i] && inst.op == SsaOp::REGION_RESULT) {
			inst.op = SsaOp::NOP;
			inst.op0 = inst.op1 = inst.op2 = SSA_INVALID_VAL;
			inst.extra_count = 0;
			changed = true;
		}
	}

	for (i32 i = 0; i < n; ++i) {
		SsaInst& r = fn.insts[i];
		if (!ssaOpIsRegion(r.op) || r.result_count == 0) continue;
		const u32 rc = r.result_count;
		ExpArray<u32> new_idx(mod.arena);
		for (u32 k = 0; k < rc; ++k) new_idx.push(0xffffffffu);
		for (i32 j = 0; j < n; ++j) {
			const SsaInst& rr = fn.insts[j];
			if (rr.op == SsaOp::REGION_RESULT && rr.op0 == (SsaVal)i && rr.aux_u32 < rc) {
				new_idx[(i32)rr.aux_u32] = 1u;
			}
		}
		u32 kept = 0;
		for (u32 k = 0; k < rc; ++k) {
			if (new_idx[(i32)k] != 0xffffffffu) new_idx[(i32)k] = kept++;
		}
		if (kept == rc) continue;

		u32 old_start = r.result_start;
		if (kept > 0) {
			ExpArray<SsaTypeId> new_types(mod.arena);
			for (u32 k = 0; k < rc; ++k) {
				if (new_idx[(i32)k] != 0xffffffffu) {
					new_types.push(fn.region_result_types[(i32)(old_start + k)]);
				}
			}
			r.result_start = fn.addRegionResultTypes(new_types.data(), kept);
		} else {
			r.result_start = 0;
		}
		r.result_count = (u16)kept;

		for (i32 j = 0; j < n; ++j) {
			SsaInst& rr = fn.insts[j];
			if (rr.op == SsaOp::REGION_RESULT && rr.op0 == (SsaVal)i) {
				rr.aux_u32 = new_idx[(i32)rr.aux_u32];
			}
		}

		for (i32 j = 0; j < n; ++j) {
			SsaInst& term = fn.insts[j];
			if (term_target[j] != (SsaVal)i || (term.op != SsaOp::YIELD_BLOCK && term.op != SsaOp::BREAK)) continue;
			if (term.extra_count != rc) continue;
			u32 w = 0;
			for (u32 k = 0; k < rc; ++k) {
				if (new_idx[(i32)k] != 0xffffffffu) {
					fn.extra_vals[(i32)(term.extra_start + w)] = fn.extra_vals[(i32)(term.extra_start + k)];
					++w;
				}
			}
			term.extra_count = (u16)kept;
		}
		changed = true;
	}

	// 3) Prune dead LOOP PARAMs (!live[pv])
	for (i32 i = 0; i < n; ++i) {
		SsaInst& loop = fn.insts[i];
		if (loop.op != SsaOp::LOOP) continue;
		SsaBlockId body_id = loop.blocks.block0;
		if (body_id == SSA_INVALID_BLOCK) continue;
		SsaBlock& body = fn.blocks[(i32)body_id];
		const u32 pc = (u32)body.params.size();
		if (pc == 0 || loop.extra_count != pc) continue;

		ExpArray<u32> new_idx(mod.arena);
		u32 kept = 0;
		for (u32 k = 0; k < pc; ++k) {
			SsaVal pv = body.params[(i32)k];
			if (!live[(i32)pv]) new_idx.push(0xffffffffu);
			else new_idx.push(kept++);
		}
		if (kept == pc) continue;

		u32 w = 0;
		for (u32 k = 0; k < pc; ++k) {
			SsaVal pv = body.params[(i32)k];
			if (new_idx[(i32)k] == 0xffffffffu) {
				fn.insts[(i32)pv].op = SsaOp::NOP;
				fn.insts[(i32)pv].op0 = fn.insts[(i32)pv].op1 = fn.insts[(i32)pv].op2 = SSA_INVALID_VAL;
			} else {
				fn.insts[(i32)pv].aux_u32 = w;
				body.params[(i32)w] = pv;
				++w;
			}
		}
		body.params.resize((i32)kept);

		w = 0;
		for (u32 k = 0; k < pc; ++k) {
			if (new_idx[(i32)k] != 0xffffffffu) {
				fn.extra_vals[(i32)(loop.extra_start + w)] = fn.extra_vals[(i32)(loop.extra_start + k)];
				++w;
			}
		}
		loop.extra_count = (u16)kept;

		for (i32 j = 0; j < n; ++j) {
			SsaInst& c = fn.insts[j];
			if (term_target[j] != (SsaVal)i || c.op != SsaOp::CONTINUE || c.extra_count != pc) continue;
			w = 0;
			for (u32 k = 0; k < pc; ++k) {
				if (new_idx[(i32)k] != 0xffffffffu) {
					fn.extra_vals[(i32)(c.extra_start + w)] = fn.extra_vals[(i32)(c.extra_start + k)];
					++w;
				}
			}
			c.extra_count = (u16)kept;
		}
		changed = true;
	}

	// 4) Prune dead pure instructions with zero remaining uses (including broken dead value cycles).
	for (;;) {
		ExpArray<u32> uses(mod.arena);
		computeUseCounts(fn, uses);
		bool local_changed = false;
		for (i32 i = n - 1; i >= 0; --i) {
			SsaInst& inst = fn.insts[i];
			if (inst.op != SsaOp::NOP && !live[i] && uses[i] == 0u && ssaOpIsPure(inst.op)) {
				inst.op = SsaOp::NOP;
				inst.op0 = inst.op1 = inst.op2 = SSA_INVALID_VAL;
				inst.extra_count = 0;
				local_changed = true;
				changed = true;
			}
		}
		if (!local_changed) break;
	}

	return changed;
}

} // namespace

void ssaOptimizeFunction(SsaModule& mod, SsaFunction& fn, ex_host* host) {
	if (!fn.has_body) return;
	passHoistConstants(mod, fn);
	for (int iter = 0; iter < 8; ++iter) {
		bool changed = false;
		changed |= passFlattenBlocks(mod, fn);
		changed |= passSROA(mod, fn);
		changed |= passMem2Reg(mod, fn);
		changed |= passSimplify(mod, fn);
		changed |= passBCE(mod, fn);
		changed |= passGVN(mod, fn);
		changed |= passLICM(mod, fn);
		changed |= passDCE(mod, fn);
		changed |= passPruneRegionValues(mod, fn);
		if (!changed) break;
	}
#ifndef NDEBUG
	EX_ASSERT(ssaVerifyFunction(mod, fn, host));
#else
	(void)host;
#endif
}

void ssaOptimizeModule(SsaModule& mod, ex_host* host) {
	// First optimize individual functions so callees are compact before inlining
	for (i32 i = 0; i < mod.functions.size(); ++i) {
		if (mod.functions[i]) ssaOptimizeFunction(mod, *mod.functions[i], host);
	}
	// Inline small callees, then re-optimize callers
	for (i32 i = 0; i < mod.functions.size(); ++i) {
		if (mod.functions[i] && passInline(mod, *mod.functions[i])) {
			ssaOptimizeFunction(mod, *mod.functions[i], host);
		}
	}
}
