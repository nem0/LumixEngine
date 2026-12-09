#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "jit.h"
#include "platform.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_M_X64) || defined(__x86_64__)
#define EX_JIT_X64 1
#else
#define EX_JIT_X64 0
#endif

static void* jit_alloc(ex_host* host, size_t size, size_t align) {
	if (host && host->allocator.allocate) return host->allocator.allocate(host->allocator.user_data, size, align);
	return ex_platform_allocate(size, align);
}

static void jit_free(ex_host* host, void* ptr) {
	if (!ptr) return;
	if (host && host->allocator.allocate) {
		if (host->allocator.deallocate) host->allocator.deallocate(host->allocator.user_data, ptr);
	} else {
		ex_platform_deallocate(ptr);
	}
}

void ex_jit_destroy(ex_jit_state* jit, ex_host* host) {
	if (!jit) return;
	if (jit->owns_code && jit->code_buf) ex_platform_free_exec(jit->code_buf, jit->code_size);
	jit_free(host, jit->entries);
	jit_free(host, jit->fast_entries);
	jit_free(host, jit->frame_sizes);
	jit_free(host, jit);
}

static u64 fnv1a_bytes(u64 h, const void* data, size_t len) {
	const u8* p = (const u8*)data;
	for (size_t i = 0; i < len; ++i) {
		h ^= (u64)p[i];
		h *= 1099511628211ull;
	}
	return h;
}

u64 ex_jit_bytecode_hash(const ex_bytecode* bc) {
	if (!bc) return 0ull;
	u64 h = 14695981039346656037ull;
	h = fnv1a_bytes(h, &bc->function_count, sizeof(bc->function_count));
	h = fnv1a_bytes(h, &bc->global_size, sizeof(bc->global_size));
	h = fnv1a_bytes(h, &bc->const_data_size, sizeof(bc->const_data_size));
	h = fnv1a_bytes(h, &bc->string_count, sizeof(bc->string_count));
	for (u32 i = 0u; i < bc->function_count; ++i) {
		const ex_function_bc* fn = &bc->functions[i];
		h = fnv1a_bytes(h, &fn->kind, sizeof(fn->kind));
		h = fnv1a_bytes(h, &fn->param_size, sizeof(fn->param_size));
		h = fnv1a_bytes(h, &fn->return_size, sizeof(fn->return_size));
		h = fnv1a_bytes(h, &fn->frame_size, sizeof(fn->frame_size));
		h = fnv1a_bytes(h, &fn->fast_entry_offset, sizeof(fn->fast_entry_offset));
		h = fnv1a_bytes(h, &fn->code_size, sizeof(fn->code_size));
		if (fn->code && fn->code_size > 0u) h = fnv1a_bytes(h, fn->code, fn->code_size);
	}
	return h;
}

#if !EX_JIT_X64

bool ex_jit_compile_pic(const ex_bytecode* bc, bool allow_empty, u8** out_code, u32* out_code_size,
	u32** out_entry_offs, u32** out_fast_offs, u32* out_compiled) {
	(void)bc; (void)allow_empty; (void)out_code; (void)out_code_size;
	(void)out_entry_offs; (void)out_fast_offs; (void)out_compiled;
	return false;
}

ex_jit_state* ex_jit_compile_runtime(ex_runtime* runtime) { (void)runtime; return NULL; }
ex_jit_state* ex_jit_attach_aot(ex_runtime* runtime, const ex_aot_module* mod) { (void)runtime; (void)mod; return NULL; }
bool ex_runtime_attach_aot(ex_runtime* runtime, const ex_aot_module* mod) { (void)runtime; (void)mod; return false; }

#else

// ============================================================================
// x86-64 Machine Code Emitter
// ============================================================================

enum {
	R_RAX = 0, R_RCX = 1, R_RDX = 2, R_RBX = 3,
	R_RSP = 4, R_RBP = 5, R_RSI = 6, R_RDI = 7,
	R_R8  = 8, R_R9  = 9, R_R10 = 10, R_R11 = 11,
	R_R12 = 12, R_R13 = 13, R_R14 = 14, R_R15 = 15
};

enum {
	CC_B  = 0x2, CC_AE = 0x3, CC_E  = 0x4, CC_NE = 0x5,
	CC_BE = 0x6, CC_A  = 0x7, CC_S  = 0x8, CC_P  = 0xA, CC_NP = 0xB,
	CC_L  = 0xC, CC_GE = 0xD, CC_LE = 0xE, CC_G  = 0xF
};

#ifdef _WIN32
#define ARG0_REG R_RCX
#define ARG1_REG R_RDX
#define ARG2_REG R_R8
#define ARG3_REG R_R9
#else
#define ARG0_REG R_RDI
#define ARG1_REG R_RSI
#define ARG2_REG R_RDX
#define ARG3_REG R_RCX
#endif

// Pinned registers inside internal JIT functions:
//   RBX  = u8* frame
//   R12  = ex_task* task
//   R13  = u8* stack_end
//   R14D = u32 call_depth
// Internal JIT functions have NO prologue and NO epilogue (just `ret`).
// C-ABI entry goes through the single shared `trampoline(task, frame, target)`.

typedef struct jit_buf {
	u8* data;
	u32 size;
	u32 cap;
	bool oom;
} jit_buf;

static void jb_reserve(jit_buf* b, u32 extra) {
	if (b->oom || b->size + extra <= b->cap) return;
	u32 ncap = b->cap ? b->cap * 2u : 4096u;
	while (ncap < b->size + extra) ncap *= 2u;
	u8* nd = (u8*)realloc(b->data, ncap);
	if (!nd) { b->oom = true; return; }
	b->data = nd;
	b->cap = ncap;
}

static inline void jb_u8(jit_buf* b, u8 v)   { jb_reserve(b, 1); if (!b->oom) b->data[b->size++] = v; }
static inline void jb_u32(jit_buf* b, u32 v) { jb_reserve(b, 4); if (!b->oom) { memcpy(b->data + b->size, &v, 4); b->size += 4; } }
static inline void jb_i32(jit_buf* b, i32 v) { jb_u32(b, (u32)v); }
static inline void jb_u64(jit_buf* b, u64 v) { jb_reserve(b, 8); if (!b->oom) { memcpy(b->data + b->size, &v, 8); b->size += 8; } }

static inline void jb_rex(jit_buf* b, int w, int r, int x, int rm) {
	u8 rex = (u8)(0x40 | (w ? 8 : 0) | ((r & 8) ? 4 : 0) | ((x & 8) ? 2 : 0) | ((rm & 8) ? 1 : 0));
	if (rex != 0x40) jb_u8(b, rex);
}

static inline void jb_rex_force(jit_buf* b, int w, int r, int x, int rm) {
	jb_u8(b, (u8)(0x40 | (w ? 8 : 0) | ((r & 8) ? 4 : 0) | ((x & 8) ? 2 : 0) | ((rm & 8) ? 1 : 0)));
}

static inline void jb_modrm_rr(jit_buf* b, int reg, int rm) {
	jb_u8(b, (u8)(0xC0 | ((reg & 7) << 3) | (rm & 7)));
}

static void jb_modrm_disp(jit_buf* b, int reg, int base, i32 disp) {
	int mod = (disp == 0 && (base & 7) != 5) ? 0 : (disp >= -128 && disp <= 127) ? 1 : 2;
	jb_u8(b, (u8)((mod << 6) | ((reg & 7) << 3) | (base & 7)));
	if ((base & 7) == 4) jb_u8(b, 0x24); // SIB for RSP/R12
	if (mod == 1) jb_u8(b, (u8)(i8)disp);
	else if (mod == 2) jb_i32(b, disp);
}

static void jb_modrm_sib_disp(jit_buf* b, int reg, int base, int index, int scale_shift, i32 disp) {
	int mod = (disp == 0 && (base & 7) != 5) ? 0 : (disp >= -128 && disp <= 127) ? 1 : 2;
	jb_u8(b, (u8)((mod << 6) | ((reg & 7) << 3) | 4));
	jb_u8(b, (u8)((scale_shift << 6) | ((index & 7) << 3) | (base & 7)));
	if (mod == 1) jb_u8(b, (u8)(i8)disp);
	else if (mod == 2) jb_i32(b, disp);
}

static void emit_push(jit_buf* b, int r) { jb_rex(b, 0, 0, 0, r); jb_u8(b, (u8)(0x50 + (r & 7))); }
static void emit_pop(jit_buf* b, int r)  { jb_rex(b, 0, 0, 0, r); jb_u8(b, (u8)(0x58 + (r & 7))); }
static void emit_ret(jit_buf* b)         { jb_u8(b, 0xC3); }

static void emit_mov_rr(jit_buf* b, bool is64, int dst, int src) {
	jb_rex(b, is64, src, 0, dst); jb_u8(b, 0x89); jb_modrm_rr(b, src, dst);
}
static void emit_mov_ri32(jit_buf* b, int dst, u32 imm) {
	if (imm == 0) { jb_rex(b, 0, dst, 0, dst); jb_u8(b, 0x31); jb_modrm_rr(b, dst, dst); }
	else { jb_rex(b, 0, 0, 0, dst); jb_u8(b, (u8)(0xB8 + (dst & 7))); jb_u32(b, imm); }
}
static void emit_mov_ri64(jit_buf* b, int dst, u64 imm) {
	if (imm <= 0xffffffffull) emit_mov_ri32(b, dst, (u32)imm);
	else if ((i64)imm >= INT32_MIN && (i64)imm <= INT32_MAX) {
		jb_rex(b, 1, 0, 0, dst); jb_u8(b, 0xC7); jb_modrm_rr(b, 0, dst); jb_i32(b, (i32)imm);
	} else {
		jb_rex(b, 1, 0, 0, dst); jb_u8(b, (u8)(0xB8 + (dst & 7))); jb_u64(b, imm);
	}
}
static void emit_mov_rm(jit_buf* b, bool is64, int dst, int base, i32 disp) {
	jb_rex(b, is64, dst, 0, base); jb_u8(b, 0x8B); jb_modrm_disp(b, dst, base, disp);
}
static void emit_mov_mr(jit_buf* b, bool is64, int base, i32 disp, int src) {
	jb_rex(b, is64, src, 0, base); jb_u8(b, 0x89); jb_modrm_disp(b, src, base, disp);
}
static void emit_mov_mr16(jit_buf* b, int base, i32 disp, int src) {
	jb_u8(b, 0x66); jb_rex(b, 0, src, 0, base); jb_u8(b, 0x89); jb_modrm_disp(b, src, base, disp);
}
static void emit_mov_mr8(jit_buf* b, int base, i32 disp, int src) {
	if (src >= 4) jb_rex_force(b, 0, src, 0, base); else jb_rex(b, 0, src, 0, base);
	jb_u8(b, 0x88); jb_modrm_disp(b, src, base, disp);
}
static void emit_movzx_rm8(jit_buf* b, int dst, int base, i32 disp)  { jb_rex(b, 0, dst, 0, base); jb_u8(b, 0x0F); jb_u8(b, 0xB6); jb_modrm_disp(b, dst, base, disp); }
static void emit_movsx_rm8(jit_buf* b, int dst, int base, i32 disp)  { jb_rex(b, 1, dst, 0, base); jb_u8(b, 0x0F); jb_u8(b, 0xBE); jb_modrm_disp(b, dst, base, disp); }
static void emit_movzx_rm16(jit_buf* b, int dst, int base, i32 disp) { jb_rex(b, 0, dst, 0, base); jb_u8(b, 0x0F); jb_u8(b, 0xB7); jb_modrm_disp(b, dst, base, disp); }
static void emit_movsx_rm16(jit_buf* b, int dst, int base, i32 disp) { jb_rex(b, 1, dst, 0, base); jb_u8(b, 0x0F); jb_u8(b, 0xBF); jb_modrm_disp(b, dst, base, disp); }
static void emit_movsxd_rm(jit_buf* b, int dst, int base, i32 disp)  { jb_rex(b, 1, dst, 0, base); jb_u8(b, 0x63); jb_modrm_disp(b, dst, base, disp); }
static void emit_movsxd_rr(jit_buf* b, int dst, int src)             { jb_rex(b, 1, dst, 0, src);  jb_u8(b, 0x63); jb_modrm_rr(b, dst, src); }
static void emit_lea_disp(jit_buf* b, int dst, int base, i32 disp)   { jb_rex(b, 1, dst, 0, base); jb_u8(b, 0x8D); jb_modrm_disp(b, dst, base, disp); }

// ext: 0=ADD, 1=OR, 4=AND, 5=SUB, 6=XOR, 7=CMP
static void emit_alu_ri(jit_buf* b, bool is64, int ext, int dst, i32 imm) {
	jb_rex(b, is64, 0, 0, dst);
	if (imm >= -128 && imm <= 127) { jb_u8(b, 0x83); jb_modrm_rr(b, ext, dst); jb_u8(b, (u8)(i8)imm); }
	else { jb_u8(b, 0x81); jb_modrm_rr(b, ext, dst); jb_i32(b, imm); }
}
static void emit_alu_rm(jit_buf* b, bool is64, u8 op, int reg, int base, i32 disp) {
	jb_rex(b, is64, reg, 0, base); jb_u8(b, op); jb_modrm_disp(b, reg, base, disp);
}
static void emit_alu_rr(jit_buf* b, bool is64, u8 op, int dst, int src) {
	jb_rex(b, is64, src, 0, dst); jb_u8(b, op); jb_modrm_rr(b, src, dst);
}
static void emit_test_rr(jit_buf* b, bool is64, int a, int c) {
	jb_rex(b, is64, c, 0, a); jb_u8(b, 0x85); jb_modrm_rr(b, c, a);
}
static void emit_shift_ri(jit_buf* b, bool is64, int ext, int reg, u8 imm) {
	jb_rex(b, is64, 0, 0, reg); jb_u8(b, 0xC1); jb_modrm_rr(b, ext, reg); jb_u8(b, imm);
}
static void emit_imul_rr(jit_buf* b, bool is64, int dst, int src) {
	jb_rex(b, is64, dst, 0, src); jb_u8(b, 0x0F); jb_u8(b, 0xAF); jb_modrm_rr(b, dst, src);
}
static void emit_imul_rri64(jit_buf* b, int dst, int src, i32 imm) {
	jb_rex(b, 1, dst, 0, src);
	if (imm >= -128 && imm <= 127) { jb_u8(b, 0x6B); jb_modrm_rr(b, dst, src); jb_u8(b, (u8)(i8)imm); }
	else { jb_u8(b, 0x69); jb_modrm_rr(b, dst, src); jb_i32(b, imm); }
}
static void emit_setcc_zext32(jit_buf* b, int cc, int reg) {
	if (reg >= 4) jb_rex_force(b, 0, 0, 0, reg);
	jb_u8(b, 0x0F); jb_u8(b, (u8)(0x90 | cc)); jb_modrm_rr(b, 0, reg);
	if (reg >= 4) jb_rex_force(b, 0, reg, 0, reg);
	jb_u8(b, 0x0F); jb_u8(b, 0xB6); jb_modrm_rr(b, reg, reg);
}

static u32 emit_jmp_rel32(jit_buf* b)          { jb_u8(b, 0xE9); u32 p = b->size; jb_i32(b, 0); return p; }
static u32 emit_jcc_rel32(jit_buf* b, int cc)  { jb_u8(b, 0x0F); jb_u8(b, (u8)(0x80 | cc)); u32 p = b->size; jb_i32(b, 0); return p; }
static u32 emit_call_rel32(jit_buf* b)         { jb_u8(b, 0xE8); u32 p = b->size; jb_i32(b, 0); return p; }
static void emit_call_reg(jit_buf* b, int r)   { jb_rex(b, 0, 0, 0, r); jb_u8(b, 0xFF); jb_modrm_rr(b, 2, r); }
static void patch_rel32(jit_buf* b, u32 pos, u32 tgt) {
	if (b->oom) return;
	i32 rel = (i32)((i64)tgt - (i64)(pos + 4u));
	memcpy(b->data + pos, &rel, 4);
}

// SSE2 helpers
static void emit_sse_rm(jit_buf* b, u8 pfx, u8 op2, int xmm, int base, i32 disp) {
	if (pfx) jb_u8(b, pfx);
	jb_rex(b, 0, xmm, 0, base); jb_u8(b, 0x0F); jb_u8(b, op2); jb_modrm_disp(b, xmm, base, disp);
}
static void emit_sse_rr(jit_buf* b, u8 pfx, u8 op2, int dst, int src) {
	if (pfx) jb_u8(b, pfx);
	jb_rex(b, 0, dst, 0, src); jb_u8(b, 0x0F); jb_u8(b, op2); jb_modrm_rr(b, dst, src);
}
static void emit_fp_rm(jit_buf* b, bool is64, int xmm, int base, i32 disp) { emit_sse_rm(b, is64 ? 0xF2 : 0xF3, 0x10, xmm, base, disp); }
static void emit_fp_mr(jit_buf* b, bool is64, int base, i32 disp, int xmm) { emit_sse_rm(b, is64 ? 0xF2 : 0xF3, 0x11, xmm, base, disp); }
static void emit_fp_mov(jit_buf* b, bool is64, int dst, int src)            { emit_sse_rr(b, is64 ? 0x66 : 0, 0x28, dst, src); }
static void emit_mov_xr(jit_buf* b, bool is64, int xmm, int r) {
	jb_u8(b, 0x66); jb_rex(b, is64, xmm, 0, r); jb_u8(b, 0x0F); jb_u8(b, 0x6E); jb_modrm_rr(b, xmm, r);
}
static void emit_mov_rx(jit_buf* b, bool is64, int r, int xmm) {
	jb_u8(b, 0x66); jb_rex(b, is64, xmm, 0, r); jb_u8(b, 0x0F); jb_u8(b, 0x7E); jb_modrm_rr(b, xmm, r);
}

static inline u32 rd_u32(const u8* p) { u32 v; memcpy(&v, p, 4); return v; }
static inline i32 rd_i32(const u8* p) { i32 v; memcpy(&v, p, 4); return v; }
static inline u64 rd_u64(const u8* p) { u64 v; memcpy(&v, p, 8); return v; }

// ============================================================================
// Patch Lists, Trampoline, and C Call / Trap Helpers
// ============================================================================

typedef struct jit_jump_patch { u32 patch_pos; u32 bc_target; } jit_jump_patch;
typedef struct jit_call_patch { u32 patch_pos; u32 callee_idx; } jit_call_patch;
typedef struct jit_trap_site  { u32 patch_pos; u32 trap_kind; u32 bc_off; u32 aux; } jit_trap_site;

typedef struct jit_patch_list { jit_jump_patch* data; u32 count, cap; bool oom; } jit_patch_list;
typedef struct jit_call_list  { jit_call_patch* data; u32 count, cap; bool oom; } jit_call_list;
typedef struct jit_trap_list  { jit_trap_site*  data; u32 count, cap; bool oom; } jit_trap_list;

#define JIT_LIST_PUSH(l, T, init_cap, elem) do { \
	if (!(l)->oom) { \
		if ((l)->count == (l)->cap) { \
			u32 ncap = (l)->cap ? (l)->cap * 2u : (init_cap); \
			T* nd = (T*)realloc((l)->data, sizeof(T) * ncap); \
			if (!nd) { (l)->oom = true; break; } \
			(l)->data = nd; (l)->cap = ncap; \
		} \
		(l)->data[(l)->count++] = (elem); \
	} \
} while (0)

static void jpl_push(jit_patch_list* l, u32 pos, u32 tgt) { JIT_LIST_PUSH(l, jit_jump_patch, 64u, ((jit_jump_patch){ pos, tgt })); }
static void jcl_push(jit_call_list*  l, u32 pos, u32 idx) { JIT_LIST_PUSH(l, jit_call_patch, 64u, ((jit_call_patch){ pos, idx })); }
static void jtl_push_aux(jit_trap_list* l, u32 pos, u32 kind, u32 bc_off, u32 aux) {
	JIT_LIST_PUSH(l, jit_trap_site, 32u, ((jit_trap_site){ pos, kind, bc_off, aux }));
}
static void jtl_push(jit_trap_list* l, u32 pos, u32 kind, u32 bc_off) { jtl_push_aux(l, pos, kind, bc_off, 0u); }

// Shared C-ABI -> internal JIT trampoline:
//   ex_call_result trampoline(ex_task* task, u8* frame, void* target)
static void emit_trampoline(jit_buf* b) {
	emit_push(b, R_RBP);
	emit_mov_rr(b, true, R_RBP, R_RSP);
	emit_push(b, R_RBX);
	emit_push(b, R_R12);
	emit_push(b, R_R13);
	emit_push(b, R_R14);
	emit_push(b, R_R15);
#ifdef _WIN32
	emit_push(b, R_RDI);
	emit_push(b, R_RSI);
#endif
	// 6 pushes (POSIX) or 8 pushes (Win64) -> RSP % 16 == 8; sub rsp, 200 -> RSP % 16 == 0
	// Layout: [rsp+0..31] shadow, [rsp+32..191] saved xmm6..xmm15 (10 * 16 = 160 bytes)
	emit_alu_ri(b, true, 5, R_RSP, 200);
#ifdef _WIN32
	for (int i = 0; i < 10; ++i) emit_sse_rm(b, 0, 0x11, 6 + i, R_RSP, 32 + i * 16);
#endif
	emit_mov_rr(b, true, R_R12, ARG0_REG);
	emit_mov_rr(b, true, R_RBX, ARG1_REG);
	emit_mov_rm(b, true, R_R13, R_R12, (i32)offsetof(ex_task, stack_end));
	emit_mov_rm(b, false, R_R14, R_R12, (i32)offsetof(ex_task, call_depth));
	emit_call_reg(b, ARG2_REG);
	emit_mov_mr(b, false, R_R12, (i32)offsetof(ex_task, call_depth), R_R14);
#ifdef _WIN32
	for (int i = 0; i < 10; ++i) emit_sse_rm(b, 0, 0x10, 6 + i, R_RSP, 32 + i * 16);
#endif
	emit_alu_ri(b, true, 0, R_RSP, 200);
#ifdef _WIN32
	emit_pop(b, R_RSI);
	emit_pop(b, R_RDI);
#endif
	emit_pop(b, R_R15);
	emit_pop(b, R_R14);
	emit_pop(b, R_R13);
	emit_pop(b, R_R12);
	emit_pop(b, R_RBX);
	emit_pop(b, R_RBP);
	emit_ret(b);
}

// Dynamic 16-byte stack alignment around C calls from prologue-free JIT functions.
// Reserves 48 bytes: [rsp+0..31] Win64 shadow space, [rsp+32..39] 5th arg / scratch, [rsp+40..47] scratch.
static void emit_c_align_enter(jit_buf* b) {
	emit_push(b, R_RBP);
	emit_mov_rr(b, true, R_RBP, R_RSP);
	emit_alu_ri(b, true, 4, R_RSP, -16);
	emit_alu_ri(b, true, 5, R_RSP, 48);
}
static void emit_c_align_leave(jit_buf* b) {
	emit_mov_rr(b, true, R_RSP, R_RBP);
	emit_pop(b, R_RBP);
}
static void emit_helper_call(jit_buf* b, u32 helper_off) {
	emit_mov_rm(b, true, R_RAX, R_R12, (i32)offsetof(ex_task, runtime));
	emit_mov_rm(b, true, R_RAX, R_RAX, (i32)offsetof(ex_runtime, jit));
	emit_mov_rm(b, true, R_RAX, R_RAX, (i32)(offsetof(ex_jit_state, helpers) + helper_off));
	emit_call_reg(b, R_RAX);
}

// Overlap-safe copy from [src_base + src_disp] to [dst_base + dst_disp] of `size` bytes.
// For size in {1,2,4,8,16} only clobbers RAX/RDX (never touches RCX or RBX).
static void emit_mem_copy(jit_buf* b, int dst_base, i32 dst_disp, int src_base, i32 src_disp, u32 size) {
	if (size == 0u) return;
	if (size == 1u) {
		emit_movzx_rm8(b, R_RAX, src_base, src_disp);
		emit_mov_mr8(b, dst_base, dst_disp, R_RAX);
	} else if (size == 2u) {
		emit_movzx_rm16(b, R_RAX, src_base, src_disp);
		emit_mov_mr16(b, dst_base, dst_disp, R_RAX);
	} else if (size == 4u) {
		emit_mov_rm(b, false, R_RAX, src_base, src_disp);
		emit_mov_mr(b, false, dst_base, dst_disp, R_RAX);
	} else if (size == 8u) {
		emit_mov_rm(b, true, R_RAX, src_base, src_disp);
		emit_mov_mr(b, true, dst_base, dst_disp, R_RAX);
	} else if (size == 16u) {
		emit_mov_rm(b, true, R_RAX, src_base, src_disp);
		emit_mov_rm(b, true, R_RDX, src_base, src_disp + 8);
		emit_mov_mr(b, true, dst_base, dst_disp, R_RAX);
		emit_mov_mr(b, true, dst_base, dst_disp + 8, R_RDX);
	} else {
		emit_c_align_enter(b);
		if (src_base == ARG0_REG) {
			emit_lea_disp(b, ARG1_REG, src_base, src_disp);
			emit_lea_disp(b, ARG0_REG, dst_base, dst_disp);
		} else {
			emit_lea_disp(b, ARG0_REG, dst_base, dst_disp);
			emit_lea_disp(b, ARG1_REG, src_base, src_disp);
		}
		emit_mov_ri64(b, ARG2_REG, size);
		emit_helper_call(b, (u32)offsetof(ex_jit_helpers, memmove_fn));
		emit_c_align_leave(b);
	}
}

static void ex_jit_on_unwind(ex_task* task, u32 func_idx, u32 bc_off, u8* frame) {
	if (task->call_depth < task->call_stack_capacity) {
		const ex_function_bc* fn = &task->bytecode->functions[func_idx];
		task->call_stack[task->call_depth] = (runtime_call_frame){ fn, fn->code + bc_off, frame, frame + fn->frame_size };
	}
}

static void ex_jit_on_trap(ex_task* task, u32 func_idx, u32 bc_off, u8* frame) {
	if (task->jit_trap_from_vm) {
		ex_jit_on_unwind(task, func_idx, bc_off, frame);
		return;
	}
	const ex_function_bc* fn = &task->bytecode->functions[func_idx];
	task->suspended_frame = (runtime_call_frame){ fn, fn->code + bc_off, frame, frame + fn->frame_size };
	task->jit_trap_depth = task->call_depth;
	if (task->call_depth > task->call_stack_capacity) {
		u32 ncap = task->call_stack_capacity ? task->call_stack_capacity : 64u;
		while (ncap < task->call_depth) ncap *= 2u;
		runtime_call_frame* grown = (runtime_call_frame*)jit_alloc(task->runtime->host, sizeof(runtime_call_frame) * ncap, sizeof(void*));
		if (grown) {
			const u32 old_cap = task->call_stack_capacity;
			if (task->call_stack && old_cap > 0u) {
				memcpy(grown, task->call_stack, sizeof(runtime_call_frame) * old_cap);
				jit_free(task->runtime->host, task->call_stack);
			}
			if (ncap > old_cap) {
				memset(grown + old_cap, 0, sizeof(runtime_call_frame) * (size_t)(ncap - old_cap));
			}
			task->call_stack = grown;
			task->call_stack_capacity = ncap;
		} else {
			task->jit_trap_depth = task->call_stack_capacity;
		}
	}
}

static void ex_jit_on_panic(ex_task* task, u32 func_idx, u32 bc_off, u8* frame, u32 msg_off) {
	ex_jit_on_trap(task, func_idx, bc_off, frame);
	const char* data = NULL;
	i64 length = 0;
	memcpy(&data, frame + msg_off, sizeof(data));
	memcpy(&length, frame + msg_off + sizeof(void*), sizeof(length));
	task->pause_event.message.begin = data;
	task->pause_event.message.length = length > 0 ? length : 0;
}

enum {
	TRAP_UNWIND = 0,
	TRAP_NATIVE_FAIL,
	TRAP_PANIC,
	TRAP_DIV0,
	TRAP_MOD0,
	TRAP_OOB,
	TRAP_STACK,
	TRAP_DEPTH,
	TRAP_INVALID_CALL,
	TRAP_RUNTIME,
	TRAP_COUNT
};

static void emit_direct_call(
	jit_buf* b, jit_call_list* calls, jit_trap_list* traps,
	const ex_bytecode* bc, u32 callee_idx, u32 arg_base, u32 next_off
) {
	const ex_function_bc* callee = &bc->functions[callee_idx];
	emit_lea_disp(b, R_RAX, R_RBX, (i32)(arg_base + callee->frame_size));
	emit_alu_rr(b, true, 0x39, R_RAX, R_R13);
	jtl_push(traps, emit_jcc_rel32(b, CC_A), TRAP_STACK, next_off);

	emit_alu_ri(b, false, 7, R_R14, (i32)EX_MAX_CALL_DEPTH);
	jtl_push(traps, emit_jcc_rel32(b, CC_AE), TRAP_DEPTH, next_off);

	emit_alu_ri(b, false, 0, R_R14, 1);
	if (arg_base != 0u) emit_alu_ri(b, true, 0, R_RBX, (i32)arg_base);
	jcl_push(calls, emit_call_rel32(b), callee_idx);
	if (arg_base != 0u) emit_alu_ri(b, true, 5, R_RBX, (i32)arg_base);
	emit_alu_ri(b, false, 5, R_R14, 1);

	emit_test_rr(b, false, R_RAX, R_RAX);
	jtl_push(traps, emit_jcc_rel32(b, CC_NE), TRAP_UNWIND, next_off);
}

// ============================================================================
// Function-Wide Static Register Pinning (Leaf Functions Without C Calls / FRAME_PTR)
// ============================================================================

#define PIN_XMM_COUNT 13
#define PIN_GPR_COUNT 7

#ifdef _WIN32
// Callee-saved registers first so direct C math calls preserve them with zero spills.
static const int g_pin_xmm_regs[PIN_XMM_COUNT] = { 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 3, 4, 5 };
static const int g_pin_gpr_regs[PIN_GPR_COUNT] = { R_R15, R_RSI, R_RDI, R_R8, R_R9, R_R10, R_R11 };
static inline bool jit_is_caller_saved_xmm(int x) { return x < 6; }
static inline bool jit_is_caller_saved_gpr(int r) { return r == R_R8 || r == R_R9 || r == R_R10 || r == R_R11; }
#else
static const int g_pin_xmm_regs[PIN_XMM_COUNT] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
static const int g_pin_gpr_regs[PIN_GPR_COUNT] = { R_R15, R_R8, R_R9, R_R10, R_R11, R_RSI, R_RDI };
static inline bool jit_is_caller_saved_xmm(int x) { (void)x; return true; }
static inline bool jit_is_caller_saved_gpr(int r) { return r != R_R15; }
#endif

enum { PIN_NONE = 0, PIN_F32 = 1, PIN_F64 = 2, PIN_I32 = 4, PIN_I64 = 8, PIN_BAD = 16 };

typedef struct jit_pinmap {
	u8 kind[256];
	i8 hw[256];
	u8 is_const32[256];
	i32 const32[256];
	u8 xmm_used;
	u8 gpr_used;
} jit_pinmap;

static void pin_mark_range_bad(u8* km, u32 off, u32 size) {
	if (size == 0u) return;
	const u32 end = off + size;
	for (u32 r = 0u; r < 256u; ++r) {
		const u32 ro = r << 3;
		if (ro < end && off < ro + 8u) km[r] |= PIN_BAD;
	}
}

static bool jit_str_eq(ex_string_view sv, const char* s) {
	const size_t n = strlen(s);
	return sv.begin && sv.length == (i64)n && memcmp(sv.begin, s, n) == 0;
}

static int jit_match_builtin_math(const ex_bytecode* bc, u32 callee_idx, bool* out_is64) {
	if (!bc || callee_idx == 0u || callee_idx >= bc->function_count) return -1;
	const ex_function_bc* fn = &bc->functions[callee_idx];
	if (fn->kind != EX_FUNCTION_NATIVE || !fn->is_builtin_native) return -1;
	const ex_string_view n = fn->name;
	if (jit_str_eq(n, "sin"))       { *out_is64 = false; return EX_JIT_MATH_SIN; }
	if (jit_str_eq(n, "cos"))       { *out_is64 = false; return EX_JIT_MATH_COS; }
	if (jit_str_eq(n, "tan"))       { *out_is64 = false; return EX_JIT_MATH_TAN; }
	if (jit_str_eq(n, "asin"))      { *out_is64 = false; return EX_JIT_MATH_ASIN; }
	if (jit_str_eq(n, "acos"))      { *out_is64 = false; return EX_JIT_MATH_ACOS; }
	if (jit_str_eq(n, "atan"))      { *out_is64 = false; return EX_JIT_MATH_ATAN; }
	if (jit_str_eq(n, "exp"))       { *out_is64 = false; return EX_JIT_MATH_EXP; }
	if (jit_str_eq(n, "log"))       { *out_is64 = false; return EX_JIT_MATH_LOG; }
	if (jit_str_eq(n, "floor"))     { *out_is64 = false; return EX_JIT_MATH_FLOOR; }
	if (jit_str_eq(n, "ceil"))      { *out_is64 = false; return EX_JIT_MATH_CEIL; }
	if (jit_str_eq(n, "round"))     { *out_is64 = false; return EX_JIT_MATH_ROUND; }
	if (jit_str_eq(n, "abs"))       { *out_is64 = false; return EX_JIT_MATH_ABS; }
	if (jit_str_eq(n, "sin_f64"))   { *out_is64 = true;  return EX_JIT_MATH_SIN; }
	if (jit_str_eq(n, "cos_f64"))   { *out_is64 = true;  return EX_JIT_MATH_COS; }
	if (jit_str_eq(n, "tan_f64"))   { *out_is64 = true;  return EX_JIT_MATH_TAN; }
	if (jit_str_eq(n, "asin_f64"))  { *out_is64 = true;  return EX_JIT_MATH_ASIN; }
	if (jit_str_eq(n, "acos_f64"))  { *out_is64 = true;  return EX_JIT_MATH_ACOS; }
	if (jit_str_eq(n, "atan_f64"))  { *out_is64 = true;  return EX_JIT_MATH_ATAN; }
	if (jit_str_eq(n, "exp_f64"))   { *out_is64 = true;  return EX_JIT_MATH_EXP; }
	if (jit_str_eq(n, "log_f64"))   { *out_is64 = true;  return EX_JIT_MATH_LOG; }
	if (jit_str_eq(n, "floor_f64")) { *out_is64 = true;  return EX_JIT_MATH_FLOOR; }
	if (jit_str_eq(n, "ceil_f64"))  { *out_is64 = true;  return EX_JIT_MATH_CEIL; }
	if (jit_str_eq(n, "round_f64")) { *out_is64 = true;  return EX_JIT_MATH_ROUND; }
	if (jit_str_eq(n, "abs_f64"))   { *out_is64 = true;  return EX_JIT_MATH_ABS; }
	return -1;
}

static u8 jit_cast_pin_kind(ex_type_kind k) {
	switch (k) {
		case EX_TYPE_I32: case EX_TYPE_U32: return PIN_I32;
		case EX_TYPE_I64: return PIN_I64;
		case EX_TYPE_F32: return PIN_F32;
		case EX_TYPE_F64: return PIN_F64;
		default: return 0;
	}
}

static bool jit_is_inline_cast(u32 kinds) {
	const ex_type_kind src = (ex_type_kind)(kinds & 0xffu);
	const ex_type_kind dst = (ex_type_kind)((kinds >> 8) & 0xffu);
	const bool sf = (src == EX_TYPE_F32 || src == EX_TYPE_F64);
	const bool df = (dst == EX_TYPE_F32 || dst == EX_TYPE_F64);
	if (!sf && df) return src == EX_TYPE_I32 || src == EX_TYPE_U32 || src == EX_TYPE_I64;
	if (sf && !df) return dst == EX_TYPE_I32 || dst == EX_TYPE_U32 || dst == EX_TYPE_I64;
	if (!sf && !df) return (src == EX_TYPE_I32 || src == EX_TYPE_U32) && (dst == EX_TYPE_I32 || dst == EX_TYPE_U32);
	return false;
}

static void jit_compute_pinmap(const ex_bytecode* bc, const ex_function_bc* fn, jit_pinmap* pm) {
	memset(pm->kind, 0, sizeof(pm->kind));
	memset(pm->hw, -1, sizeof(pm->hw));
	memset(pm->is_const32, 0, sizeof(pm->is_const32));
	memset(pm->const32, 0, sizeof(pm->const32));
	pm->xmm_used = 0;
	pm->gpr_used = 0;

	const u32 word_count = fn->code_size / 4u;
	u8* in_loop = (u8*)calloc(word_count + 1u, 1);
	if (!in_loop) return;

	// Pre-scan: disable pinning if function has any C/script call (other than fast builtin math)
	// or FRAME_PTR, and mark backward-jump loop intervals for weighting.
	for (u32 off = 0u; off < fn->code_size; ) {
		const u32 insn = rd_u32(fn->code + off);
		const ex_op op = EX_DEC_OP(insn);
		const u32 next_off = off + (1u + ex_op_extra_words(op)) * 4u;
		if (next_off > fn->code_size) { free(in_loop); return; }
		if (op == EX_OP_CALL_NATIVE) {
			const u32 callee_idx = rd_u32(fn->code + off + 4u);
			bool is64 = false;
			if (jit_match_builtin_math(bc, callee_idx, &is64) < 0) { free(in_loop); return; }
		} else if (op == EX_OP_CALL_DIRECT || op == EX_OP_CALL_DIRECT_S
			|| op == EX_OP_CALL_INDIRECT || op == EX_OP_FRAME_PTR || op == EX_OP_MEMZERO || op == EX_OP_SLICE_EQ) {
			free(in_loop);
			return;
		}
		if (op == EX_OP_COPY) {
			const u32 sz = rd_u32(fn->code + off + 12u);
			if (sz != 0u && sz != 1u && sz != 2u && sz != 4u && sz != 8u && sz != 16u) { free(in_loop); return; }
		}
		if (op == EX_OP_LOAD_PTR || op == EX_OP_STORE_PTR) {
			const u32 sz = rd_u32(fn->code + off + 16u);
			if (sz != 0u && sz != 1u && sz != 2u && sz != 4u && sz != 8u && sz != 16u) { free(in_loop); return; }
		}
		i64 tgt = -1;
		if (op == EX_OP_JUMP) tgt = (i64)next_off + (i64)EX_DEC_S24(insn) * 4;
		else if ((op >= EX_OP_JE_I32 && op <= EX_OP_INC_JLT_I64) || op == EX_OP_JZ || op == EX_OP_JNZ) {
			tgt = (i64)next_off + rd_i32(fn->code + off + 4u);
		}
		if (tgt >= 0 && (u32)tgt < off && ((u32)tgt & 3u) == 0u) {
			for (u32 w = (u32)tgt / 4u; w < next_off / 4u && w < word_count; ++w) in_loop[w] = 1;
		}
		off = next_off;
	}

	u8 km[256] = {0}, szm[256] = {0}, def_cnt[256] = {0};
	u32 wt[256] = {0};
	i32 def_val[256] = {0};

	km[0] |= PIN_BAD;
	def_cnt[0] = 2u;
	pin_mark_range_bad(km, 0u, fn->param_size);
	pin_mark_range_bad(km, 0u, fn->return_size);
	pin_mark_range_bad(def_cnt, 0u, fn->param_size);
	pin_mark_range_bad(def_cnt, 0u, fn->return_size);

	for (u32 off = 0u; off < fn->code_size; ) {
		const u32 insn = rd_u32(fn->code + off);
		const ex_op op = EX_DEC_OP(insn);
		const u8* imm = fn->code + off + 4u;
		const u32 next_off = off + (1u + ex_op_extra_words(op)) * 4u;
		const u32 a = EX_DEC_A(insn), b = EX_DEC_B(insn), c = EX_DEC_C(insn);
		const u32 w = in_loop[off / 4u] ? 16u : 1u;
		if (off < fn->fast_entry_offset) { km[a] |= PIN_BAD; def_cnt[a] = 2u; }

		// Track single-def loop-invariant 32-bit constants (for power-of-2 div/mod strength reduction)
		if (op == EX_OP_LOAD_I16 || op == EX_OP_LOAD_CONST_32) {
			if (!in_loop[off / 4u] && def_cnt[a] == 0u) {
				def_cnt[a] = 1u;
				def_val[a] = (op == EX_OP_LOAD_I16) ? (i32)EX_DEC_S16(insn) : (i32)rd_u32(imm);
			} else def_cnt[a] = 2u;
		} else if (op == EX_OP_COPY) pin_mark_range_bad(def_cnt, rd_u32(imm), rd_u32(imm + 8));
		else if (op == EX_OP_LOAD_PTR) pin_mark_range_bad(def_cnt, rd_u32(imm), rd_u32(imm + 12));
		else if (op == EX_OP_SLICE || op == EX_OP_STRING_SLICE) pin_mark_range_bad(def_cnt, rd_u32(imm), 16u);
		else if (op >= EX_OP_STORE_F8 && op <= EX_OP_STORE_F64) pin_mark_range_bad(def_cnt, EX_DEC_U16(insn), 8u);
		else if (op == EX_OP_STORE_INDEXED_32 || op == EX_OP_STORE_INDEXED_64) {
			const u32 aux = rd_u32(imm), len = aux >> 16;
			pin_mark_range_bad(def_cnt, aux & 0xffffu, len ? len * c : 2048u);
		} else if (!(op == EX_OP_JUMP || op == EX_OP_RETURN_BASE || op == EX_OP_RETURN || op == EX_OP_PANIC
			|| op == EX_OP_JZ || op == EX_OP_JNZ || op == EX_OP_BOUNDS_CHECK
			|| op == EX_OP_STORE_PTR_32 || op == EX_OP_STORE_PTR_64 || op == EX_OP_STORE_PTR
			|| (op >= EX_OP_JE_I32 && op <= EX_OP_JGE_I32_S8))) {
			def_cnt[a] = 2u;
		}

		switch (op) {
			case EX_OP_LOAD_I16: km[a] |= PIN_I32; wt[a] += w; break;
			case EX_OP_LOAD_I16_64: km[a] |= PIN_I64; wt[a] += w; break;
			case EX_OP_LOAD_CONST_32: szm[a] |= 1; wt[a] += w; break;
			case EX_OP_LOAD_CONST_64: szm[a] |= 2; wt[a] += w; break;
			case EX_OP_MOV_32: szm[a] |= 1; szm[b] |= 1; wt[a] += w; wt[b] += w; break;
			case EX_OP_MOV_64: szm[a] |= 2; szm[b] |= 2; wt[a] += w; wt[b] += w; break;
			case EX_OP_COPY:
				pin_mark_range_bad(km, rd_u32(imm), rd_u32(imm + 8));
				pin_mark_range_bad(km, rd_u32(imm + 4), rd_u32(imm + 8));
				break;
			case EX_OP_STRING_SLICE: case EX_OP_PANIC:
				pin_mark_range_bad(km, rd_u32(imm), 16u);
				break;
			case EX_OP_LOAD_F8: case EX_OP_LOAD_F16: case EX_OP_STORE_F8: case EX_OP_STORE_F16:
				km[a] |= PIN_BAD;
				pin_mark_range_bad(km, EX_DEC_U16(insn), 8u);
				break;
			case EX_OP_LOAD_F32: case EX_OP_STORE_F32:
				szm[a] |= 1; wt[a] += w; pin_mark_range_bad(km, EX_DEC_U16(insn), 4u); break;
			case EX_OP_LOAD_F64: case EX_OP_STORE_F64:
				szm[a] |= 2; wt[a] += w; pin_mark_range_bad(km, EX_DEC_U16(insn), 8u); break;
			case EX_OP_GLOBAL_PTR: case EX_OP_CONST_PTR:
				km[a] |= PIN_BAD; break;
			case EX_OP_LOAD_PTR_32:  km[b] |= PIN_I64; wt[b] += w; szm[a] |= 1; wt[a] += w; break;
			case EX_OP_LOAD_PTR_64:  km[b] |= PIN_I64; wt[b] += w; szm[a] |= 2; wt[a] += w; break;
			case EX_OP_STORE_PTR_32: km[a] |= PIN_I64; wt[a] += w; szm[b] |= 1; wt[b] += w; break;
			case EX_OP_STORE_PTR_64: km[a] |= PIN_I64; wt[a] += w; szm[b] |= 2; wt[b] += w; break;
			case EX_OP_LOAD_PTR:
				pin_mark_range_bad(km, rd_u32(imm), rd_u32(imm + 12));
				pin_mark_range_bad(km, rd_u32(imm + 4), 8u);
				break;
			case EX_OP_STORE_PTR:
				pin_mark_range_bad(km, rd_u32(imm), 8u);
				pin_mark_range_bad(km, rd_u32(imm + 8), rd_u32(imm + 12));
				break;
			case EX_OP_LOAD_INDEXED_32: case EX_OP_STORE_INDEXED_32: {
				const u32 aux = rd_u32(imm), len = aux >> 16;
				pin_mark_range_bad(km, aux & 0xffffu, len ? len * c : 2048u);
				km[b] |= PIN_I32; wt[b] += w;
				if (c == 4u) { km[a] |= PIN_I32; wt[a] += w; }
				else if (c == 8u) { km[a] |= PIN_I64; wt[a] += w; }
				else km[a] |= PIN_BAD;
				break;
			}
			case EX_OP_LOAD_INDEXED_64: case EX_OP_STORE_INDEXED_64: {
				const u32 aux = rd_u32(imm), len = aux >> 16;
				pin_mark_range_bad(km, aux & 0xffffu, len ? len * c : 2048u);
				km[a] |= PIN_BAD; km[b] |= PIN_BAD;
				break;
			}
			case EX_OP_SLICE:
				pin_mark_range_bad(km, rd_u32(imm), 16u);
				pin_mark_range_bad(km, rd_u32(imm + 4), 16u);
				pin_mark_range_bad(km, rd_u32(imm + 8), 8u);
				pin_mark_range_bad(km, rd_u32(imm + 12), 8u);
				break;
			case EX_OP_SLICE_REF: {
				pin_mark_range_bad(km, rd_u32(imm), 16u);
				km[a] |= PIN_I64; wt[a] += w;
				const ex_type_kind ik = (ex_type_kind)c;
				if (ik == EX_TYPE_I32 || ik == EX_TYPE_U32 || ik == EX_TYPE_ENUM) { km[b] |= PIN_I32; wt[b] += w; }
				else if (ik == EX_TYPE_I64 || ik == EX_TYPE_U64) { km[b] |= PIN_I64; wt[b] += w; }
				else km[b] |= PIN_BAD;
				break;
			}
			case EX_OP_ADD_I32: case EX_OP_SUB_I32: case EX_OP_MUL_I32:
			case EX_OP_DIV_I32: case EX_OP_MOD_I32: case EX_OP_DIV_U32: case EX_OP_MOD_U32:
			case EX_OP_BAND_32: case EX_OP_BOR_32: case EX_OP_BXOR_32:
				km[a] |= PIN_I32; km[b] |= PIN_I32; km[c] |= PIN_I32; wt[a] += w; wt[b] += w; wt[c] += w; break;
			case EX_OP_ADD_I64: case EX_OP_SUB_I64: case EX_OP_MUL_I64:
			case EX_OP_DIV_I64: case EX_OP_MOD_I64: case EX_OP_DIV_U64: case EX_OP_MOD_U64:
			case EX_OP_BAND_64: case EX_OP_BOR_64: case EX_OP_BXOR_64:
				km[a] |= PIN_I64; km[b] |= PIN_I64; km[c] |= PIN_I64; wt[a] += w; wt[b] += w; wt[c] += w; break;
			case EX_OP_ADD_I32_S8: km[a] |= PIN_I32; km[b] |= PIN_I32; wt[a] += w; wt[b] += w; break;
			case EX_OP_ADD_I64_S8: km[a] |= PIN_I64; km[b] |= PIN_I64; wt[a] += w; wt[b] += w; break;
			case EX_OP_INC_I32: case EX_OP_DEC_I32: km[a] |= PIN_I32; wt[a] += w; break;
			case EX_OP_INC_I64: case EX_OP_DEC_I64: km[a] |= PIN_I64; wt[a] += w; break;
			case EX_OP_ADD_F32: case EX_OP_SUB_F32: case EX_OP_MUL_F32: case EX_OP_DIV_F32:
				km[a] |= PIN_F32; km[b] |= PIN_F32; km[c] |= PIN_F32; wt[a] += w; wt[b] += w; wt[c] += w; break;
			case EX_OP_ADD_F64: case EX_OP_SUB_F64: case EX_OP_MUL_F64: case EX_OP_DIV_F64:
				km[a] |= PIN_F64; km[b] |= PIN_F64; km[c] |= PIN_F64; wt[a] += w; wt[b] += w; wt[c] += w; break;
			case EX_OP_MADD_F32: case EX_OP_MSUB_F32: case EX_OP_NMADD_F32: {
				const u32 d = rd_u32(imm);
				km[a] |= PIN_F32; km[b] |= PIN_F32; km[c] |= PIN_F32; km[d] |= PIN_F32;
				wt[a] += w; wt[b] += w; wt[c] += w; wt[d] += w; break;
			}
			case EX_OP_MADD_F64: case EX_OP_MSUB_F64: case EX_OP_NMADD_F64: {
				const u32 d = rd_u32(imm);
				km[a] |= PIN_F64; km[b] |= PIN_F64; km[c] |= PIN_F64; km[d] |= PIN_F64;
				wt[a] += w; wt[b] += w; wt[c] += w; wt[d] += w; break;
			}
			case EX_OP_SQRT_F32: km[a] |= PIN_F32; km[b] |= PIN_F32; wt[a] += w; wt[b] += w; break;
			case EX_OP_SQRT_F64: km[a] |= PIN_F64; km[b] |= PIN_F64; wt[a] += w; wt[b] += w; break;
			case EX_OP_JE_I32: case EX_OP_JNE_I32: case EX_OP_JLT_I32:
			case EX_OP_JLE_I32: case EX_OP_JGT_I32: case EX_OP_JGE_I32: case EX_OP_INC_JLT_I32:
				km[a] |= PIN_I32; km[b] |= PIN_I32; wt[a] += w; wt[b] += w; break;
			case EX_OP_JE_I64: case EX_OP_JNE_I64: case EX_OP_JLT_I64:
			case EX_OP_JLE_I64: case EX_OP_JGT_I64: case EX_OP_JGE_I64: case EX_OP_INC_JLT_I64:
				km[a] |= PIN_I64; km[b] |= PIN_I64; wt[a] += w; wt[b] += w; break;
			case EX_OP_JE_I32_S8: case EX_OP_JNE_I32_S8: case EX_OP_JLT_I32_S8:
			case EX_OP_JLE_I32_S8: case EX_OP_JGT_I32_S8: case EX_OP_JGE_I32_S8:
				km[a] |= PIN_I32; wt[a] += w; break;
			case EX_OP_JLT_F64: case EX_OP_JLE_F64: case EX_OP_JGT_F64: case EX_OP_JGE_F64:
				km[a] |= PIN_F64; km[b] |= PIN_F64; wt[a] += w; wt[b] += w; break;
			case EX_OP_JUMP: case EX_OP_RETURN_BASE: break;
			case EX_OP_RETURN: pin_mark_range_bad(km, rd_u32(imm), rd_u32(imm + 4)); break;
			case EX_OP_CALL_NATIVE: {
				const u32 callee_idx = rd_u32(imm), arg_base = rd_u32(imm + 4);
				bool is64 = false;
				(void)jit_match_builtin_math(bc, callee_idx, &is64);
				pin_mark_range_bad(km, arg_base, is64 ? 8u : 4u);
				break;
			}
			case EX_OP_CAST: {
				const u32 kinds = rd_u32(imm);
				if (jit_is_inline_cast(kinds)) {
					const ex_type_kind src = (ex_type_kind)(kinds & 0xffu);
					const ex_type_kind dst = (ex_type_kind)((kinds >> 8) & 0xffu);
					km[b] |= jit_cast_pin_kind(src);
					km[a] |= jit_cast_pin_kind(dst);
					wt[a] += w; wt[b] += w;
				} else {
					km[a] |= PIN_BAD; km[b] |= PIN_BAD;
				}
				break;
			}
			default:
				km[a] |= PIN_BAD;
				if (op != EX_OP_JZ && op != EX_OP_JNZ && op != EX_OP_BOUNDS_CHECK) km[b] |= PIN_BAD;
				if ((op >= EX_OP_SHL_8 && op <= EX_OP_SHR_U64) || (op >= EX_OP_EQ && op <= EX_OP_GE)
					|| (op >= EX_OP_DIV_I8 && op <= EX_OP_MOD_U64)) km[c] |= PIN_BAD;
				if (op == EX_OP_NMSUB_F32 || op == EX_OP_NMSUB_F64) { km[c] |= PIN_BAD; km[rd_u32(imm)] |= PIN_BAD; }
				break;
		}
		off = next_off;
	}

	// Propagate kind through MOV_32 / MOV_64 so copy-only temps inherit kind
	for (int pass = 0; pass < 2; ++pass) {
		for (u32 off = 0u; off < fn->code_size; ) {
			const u32 insn = rd_u32(fn->code + off);
			const ex_op op = EX_DEC_OP(insn);
			if (op == EX_OP_MOV_32 || op == EX_OP_MOV_64) {
				const u32 a = EX_DEC_A(insn), b = EX_DEC_B(insn);
				if ((km[a] & PIN_BAD) == 0 && km[a] == 0 && (km[b] & PIN_BAD) == 0 && km[b] != 0) km[a] = km[b];
				if ((km[b] & PIN_BAD) == 0 && km[b] == 0 && (km[a] & PIN_BAD) == 0 && km[a] != 0) km[b] = km[a];
			}
			off += (1u + ex_op_extra_words(op)) * 4u;
		}
	}

	for (int r = 1; r < 256; ++r) {
		if ((km[r] == PIN_F32 || km[r] == PIN_I32) && (szm[r] & 2)) km[r] |= PIN_BAD;
		if ((km[r] == PIN_F64 || km[r] == PIN_I64) && (szm[r] & 1)) km[r] |= PIN_BAD;
	}

	int xmm_used = 0, gpr_used = 0;
	for (int iter = 0; iter < PIN_XMM_COUNT; ++iter) {
		int best = -1; u32 best_w = 0u;
		for (int r = 1; r < 256 && (u32)(r << 3) < fn->frame_size; ++r) {
			if (pm->hw[r] < 0 && wt[r] > best_w && (km[r] == PIN_F32 || km[r] == PIN_F64)) { best = r; best_w = wt[r]; }
		}
		if (best < 0) break;
		pm->kind[best] = km[best]; pm->hw[best] = (i8)g_pin_xmm_regs[xmm_used++];
	}
	for (int iter = 0; iter < PIN_GPR_COUNT; ++iter) {
		int best = -1; u32 best_w = 0u;
		for (int r = 1; r < 256 && (u32)(r << 3) < fn->frame_size; ++r) {
			if (pm->hw[r] < 0 && wt[r] > best_w && (km[r] == PIN_I32 || km[r] == PIN_I64)) { best = r; best_w = wt[r]; }
		}
		if (best < 0) break;
		pm->kind[best] = km[best]; pm->hw[best] = (i8)g_pin_gpr_regs[gpr_used++];
	}
	pm->xmm_used = (u8)xmm_used;
	pm->gpr_used = (u8)gpr_used;
	for (int r = 1; r < 256; ++r) {
		if (def_cnt[r] == 1u) { pm->is_const32[r] = 1u; pm->const32[r] = def_val[r]; }
	}
	free(in_loop);
}

static inline int pin_rd_xmm(const jit_pinmap* pm, jit_buf* b, u32 r, bool is64, int scratch) {
	const u8 k = is64 ? PIN_F64 : PIN_F32;
	if (pm->kind[r] == k) return pm->hw[r];
	emit_fp_rm(b, is64, scratch, R_RBX, (i32)(r << 3));
	return scratch;
}
static inline void pin_wr_xmm(const jit_pinmap* pm, jit_buf* b, u32 r, bool is64, int src_xmm) {
	const u8 k = is64 ? PIN_F64 : PIN_F32;
	if (pm->kind[r] == k) { if (pm->hw[r] != src_xmm) emit_fp_mov(b, is64, pm->hw[r], src_xmm); }
	else emit_fp_mr(b, is64, R_RBX, (i32)(r << 3), src_xmm);
}
static inline int pin_rd_gpr(const jit_pinmap* pm, jit_buf* b, u32 r, bool is64, int scratch) {
	const u8 k = is64 ? PIN_I64 : PIN_I32;
	if (pm->kind[r] == k) return pm->hw[r];
	emit_mov_rm(b, is64, scratch, R_RBX, (i32)(r << 3));
	return scratch;
}
static inline void pin_wr_gpr(const jit_pinmap* pm, jit_buf* b, u32 r, bool is64, int src_gpr) {
	const u8 k = is64 ? PIN_I64 : PIN_I32;
	if (pm->kind[r] == k) { if (pm->hw[r] != src_gpr) emit_mov_rr(b, is64, pm->hw[r], src_gpr); }
	else emit_mov_mr(b, is64, R_RBX, (i32)(r << 3), src_gpr);
}

static void emit_spill_pinned(const jit_pinmap* pm, jit_buf* b) {
	for (u32 r = 1u; r < 256u; ++r) {
		if (pm->hw[r] < 0) continue;
		const i32 disp = (i32)(r << 3);
		switch (pm->kind[r]) {
			case PIN_I32: emit_mov_mr(b, false, R_RBX, disp, pm->hw[r]); break;
			case PIN_I64: emit_mov_mr(b, true,  R_RBX, disp, pm->hw[r]); break;
			case PIN_F32: emit_fp_mr(b, false,  R_RBX, disp, pm->hw[r]); break;
			case PIN_F64: emit_fp_mr(b, true,   R_RBX, disp, pm->hw[r]); break;
			default: break;
		}
	}
}

// ============================================================================
// Deduplicated Per-Opcode Codegen Helpers
// ============================================================================

static void emit_mov_slot(const jit_pinmap* pm, jit_buf* b, bool is64, u32 reg_a, u32 reg_b) {
	if (reg_a == reg_b) return;
	const u8 fk = is64 ? PIN_F64 : PIN_F32;
	const u8 ik = is64 ? PIN_I64 : PIN_I32;
	const u8 ka = pm->kind[reg_a], kb = pm->kind[reg_b];
	const i32 ra = (i32)(reg_a << 3), rb = (i32)(reg_b << 3);
	if (ka == fk && kb == fk) emit_fp_mov(b, is64, pm->hw[reg_a], pm->hw[reg_b]);
	else if (ka == fk && kb == ik) emit_mov_xr(b, is64, pm->hw[reg_a], pm->hw[reg_b]);
	else if (ka == fk) emit_fp_rm(b, is64, pm->hw[reg_a], R_RBX, rb);
	else if (ka == ik && kb == fk) emit_mov_rx(b, is64, pm->hw[reg_a], pm->hw[reg_b]);
	else if (ka == ik && kb == ik) emit_mov_rr(b, is64, pm->hw[reg_a], pm->hw[reg_b]);
	else if (ka == ik) emit_mov_rm(b, is64, pm->hw[reg_a], R_RBX, rb);
	else if (kb == fk) emit_fp_mr(b, is64, R_RBX, ra, pm->hw[reg_b]);
	else if (kb == ik) emit_mov_mr(b, is64, R_RBX, ra, pm->hw[reg_b]);
	else { emit_mov_rm(b, is64, R_RAX, R_RBX, rb); emit_mov_mr(b, is64, R_RBX, ra, R_RAX); }
}

static void emit_frame_scalar(const jit_pinmap* pm, jit_buf* b, bool is64, bool is_store, u32 reg_a, i32 foff) {
	const u8 fk = is64 ? PIN_F64 : PIN_F32;
	const u8 ik = is64 ? PIN_I64 : PIN_I32;
	const i32 ra = (i32)(reg_a << 3);
	if (!is_store) {
		if (pm->kind[reg_a] == fk) emit_fp_rm(b, is64, pm->hw[reg_a], R_RBX, foff);
		else if (pm->kind[reg_a] == ik) emit_mov_rm(b, is64, pm->hw[reg_a], R_RBX, foff);
		else { emit_mov_rm(b, is64, R_RAX, R_RBX, foff); emit_mov_mr(b, is64, R_RBX, ra, R_RAX); }
	} else {
		if (pm->kind[reg_a] == fk) emit_fp_mr(b, is64, R_RBX, foff, pm->hw[reg_a]);
		else if (pm->kind[reg_a] == ik) emit_mov_mr(b, is64, R_RBX, foff, pm->hw[reg_a]);
		else { emit_mov_rm(b, is64, R_RAX, R_RBX, ra); emit_mov_mr(b, is64, R_RBX, foff, R_RAX); }
	}
}

static void emit_ptr_scalar(const jit_pinmap* pm, jit_buf* b, jit_trap_list* traps,
	bool is64, bool is_store, u32 ptr_reg, u32 val_reg, i32 disp, u32 next_off) {
	const u8 fk = is64 ? PIN_F64 : PIN_F32;
	const u8 ik = is64 ? PIN_I64 : PIN_I32;
	const i32 voff = (i32)(val_reg << 3);
	int p = pin_rd_gpr(pm, b, ptr_reg, true, R_RCX);
	emit_test_rr(b, true, p, p);
	jtl_push(traps, emit_jcc_rel32(b, CC_E), TRAP_RUNTIME, next_off);
	if (!is_store) {
		if (pm->kind[val_reg] == fk) emit_fp_rm(b, is64, pm->hw[val_reg], p, disp);
		else if (pm->kind[val_reg] == ik) emit_mov_rm(b, is64, pm->hw[val_reg], p, disp);
		else { emit_mov_rm(b, is64, R_RAX, p, disp); emit_mov_mr(b, is64, R_RBX, voff, R_RAX); }
	} else {
		if (pm->kind[val_reg] == fk) emit_fp_mr(b, is64, p, disp, pm->hw[val_reg]);
		else if (pm->kind[val_reg] == ik) emit_mov_mr(b, is64, p, disp, pm->hw[val_reg]);
		else { emit_mov_rm(b, is64, R_RAX, R_RBX, voff); emit_mov_mr(b, is64, p, disp, R_RAX); }
	}
}

static void emit_indexed_mem(const jit_pinmap* pm, jit_buf* b, jit_trap_list* traps,
	bool is64_idx, bool is_load, u32 reg_a, u32 reg_b, u32 esz, i32 base_off, u32 len, u32 next_off) {
	const int scale = (esz == 1u) ? 0 : (esz == 2u) ? 1 : (esz == 4u) ? 2 : 3;
	const i32 ra = (i32)(reg_a << 3);
	if (is64_idx) {
		emit_mov_rm(b, true, R_RCX, R_RBX, (i32)(reg_b << 3));
	} else {
		int sb = pin_rd_gpr(pm, b, reg_b, false, R_RCX);
		if (sb != R_RCX) emit_mov_rr(b, false, R_RCX, sb); // zero-extend u32 -> rcx
	}
	if (len != 0u) {
		emit_alu_ri(b, true, 7, R_RCX, (i32)len);
		jtl_push(traps, emit_jcc_rel32(b, CC_AE), TRAP_OOB, next_off);
	}
	const bool pin_ok = !is64_idx && (esz == 4u || esz == 8u);
	if (is_load) {
		if (esz == 4u || esz == 8u) {
			const bool w64 = (esz == 8u);
			const int dst = (pin_ok && pm->kind[reg_a] == (w64 ? PIN_I64 : PIN_I32)) ? pm->hw[reg_a] : R_RAX;
			jb_rex(b, w64, dst, R_RCX, R_RBX); jb_u8(b, 0x8B);
			jb_modrm_sib_disp(b, dst, R_RBX, R_RCX, scale, base_off);
			if (dst == R_RAX) emit_mov_mr(b, w64, R_RBX, ra, R_RAX);
		} else {
			jb_rex(b, 0, R_RAX, R_RCX, R_RBX); jb_u8(b, 0x0F); jb_u8(b, esz == 1u ? 0xB6 : 0xB7);
			jb_modrm_sib_disp(b, R_RAX, R_RBX, R_RCX, scale, base_off);
			if (esz == 1u) emit_mov_mr8(b, R_RBX, ra, R_RAX);
			else emit_mov_mr16(b, R_RBX, ra, R_RAX);
		}
	} else {
		if (esz == 4u || esz == 8u) {
			const bool w64 = (esz == 8u);
			const int src = pin_ok ? pin_rd_gpr(pm, b, reg_a, w64, R_RAX) : (emit_mov_rm(b, w64, R_RAX, R_RBX, ra), R_RAX);
			jb_rex(b, w64, src, R_RCX, R_RBX); jb_u8(b, 0x89);
			jb_modrm_sib_disp(b, src, R_RBX, R_RCX, scale, base_off);
		} else if (esz == 1u) {
			emit_movzx_rm8(b, R_RAX, R_RBX, ra);
			jb_rex(b, 0, R_RAX, R_RCX, R_RBX); jb_u8(b, 0x88);
			jb_modrm_sib_disp(b, R_RAX, R_RBX, R_RCX, scale, base_off);
		} else {
			emit_movzx_rm16(b, R_RAX, R_RBX, ra);
			jb_u8(b, 0x66); jb_rex(b, 0, R_RAX, R_RCX, R_RBX); jb_u8(b, 0x89);
			jb_modrm_sib_disp(b, R_RAX, R_RBX, R_RCX, scale, base_off);
		}
	}
}

static void emit_gpr_binop(const jit_pinmap* pm, jit_buf* b, bool is64, ex_op op, u32 reg_a, u32 reg_b, u32 reg_c) {
	int db = pin_rd_gpr(pm, b, reg_b, is64, R_RAX);
	int dc = pin_rd_gpr(pm, b, reg_c, is64, R_RCX);
	int da = (pm->kind[reg_a] == (is64 ? PIN_I64 : PIN_I32)) ? pm->hw[reg_a] : R_RAX;
	int dst = (da == dc && da != db) ? R_RDX : da;
	if (dst != db) emit_mov_rr(b, is64, dst, db);
	if (op == EX_OP_ADD_I32 || op == EX_OP_ADD_I64) emit_alu_rr(b, is64, 0x01, dst, dc);
	else if (op == EX_OP_SUB_I32 || op == EX_OP_SUB_I64) emit_alu_rr(b, is64, 0x29, dst, dc);
	else if (op == EX_OP_MUL_I32 || op == EX_OP_MUL_I64) emit_imul_rr(b, is64, dst, dc);
	else if (op == EX_OP_BAND_32 || op == EX_OP_BAND_64) emit_alu_rr(b, is64, 0x21, dst, dc);
	else if (op == EX_OP_BOR_32  || op == EX_OP_BOR_64)  emit_alu_rr(b, is64, 0x09, dst, dc);
	else emit_alu_rr(b, is64, 0x31, dst, dc);
	pin_wr_gpr(pm, b, reg_a, is64, dst);
}

static void emit_fp_binop(const jit_pinmap* pm, jit_buf* b, jit_trap_list* traps,
	bool is64, u8 sse_op, bool is_div, u32 reg_a, u32 reg_b, u32 reg_c, u32 next_off) {
	const u8 pfx = is64 ? 0xF2 : 0xF3;
	const u8 pfx_p = is64 ? 0x66 : 0;
	int db = pin_rd_xmm(pm, b, reg_b, is64, 0);
	int dc = pin_rd_xmm(pm, b, reg_c, is64, 1);
	if (is_div) {
		emit_sse_rr(b, pfx_p, 0x57, 2, 2); // xorps/xorpd xmm2, xmm2
		emit_sse_rr(b, pfx_p, 0x2E, dc, 2);
		u32 jp_ok = emit_jcc_rel32(b, CC_P);
		jtl_push(traps, emit_jcc_rel32(b, CC_E), TRAP_DIV0, next_off);
		patch_rel32(b, jp_ok, b->size);
	}
	int da = (pm->kind[reg_a] == (is64 ? PIN_F64 : PIN_F32)) ? pm->hw[reg_a] : 0;
	int dst = (da == dc && da != db) ? 2 : da;
	if (dst != db) emit_fp_mov(b, is64, dst, db);
	emit_sse_rr(b, pfx, sse_op, dst, dc);
	pin_wr_xmm(pm, b, reg_a, is64, dst);
}

static void emit_fp_fma(const jit_pinmap* pm, jit_buf* b, bool is64, ex_op op,
	u32 reg_a, u32 reg_b, u32 reg_c, u32 reg_d) {
	const u8 pfx = is64 ? 0xF2 : 0xF3;
	if (op == EX_OP_NMSUB_F32 || op == EX_OP_NMSUB_F64) {
		emit_fp_rm(b, is64, 0, R_RBX, (i32)(reg_b << 3));
		emit_sse_rm(b, pfx, 0x59, 0, R_RBX, (i32)(reg_c << 3));
		emit_mov_rx(b, is64, R_RAX, 0);
		if (is64) { emit_mov_ri64(b, R_RCX, 0x8000000000000000ull); emit_alu_rr(b, true, 0x31, R_RAX, R_RCX); }
		else emit_alu_ri(b, false, 6, R_RAX, (i32)0x80000000u);
		emit_mov_xr(b, is64, 0, R_RAX);
		emit_sse_rm(b, pfx, 0x5C, 0, R_RBX, (i32)(reg_d << 3));
		emit_fp_mr(b, is64, R_RBX, (i32)(reg_a << 3), 0);
		return;
	}
	int db = pin_rd_xmm(pm, b, reg_b, is64, 0);
	int dc = pin_rd_xmm(pm, b, reg_c, is64, 1);
	int dd = pin_rd_xmm(pm, b, reg_d, is64, 2);
	if (db != 0) emit_fp_mov(b, is64, 0, db);
	emit_sse_rr(b, pfx, 0x59, 0, dc);
	if (op == EX_OP_NMADD_F32 || op == EX_OP_NMADD_F64) {
		if (dd != 2) emit_fp_mov(b, is64, 2, dd);
		emit_sse_rr(b, pfx, 0x5C, 2, 0);
		pin_wr_xmm(pm, b, reg_a, is64, 2);
	} else {
		const bool is_add = (op == EX_OP_MADD_F32 || op == EX_OP_MADD_F64);
		emit_sse_rr(b, pfx, is_add ? 0x58 : 0x5C, 0, dd);
		pin_wr_xmm(pm, b, reg_a, is64, 0);
	}
}

static void emit_int_divmod(const jit_pinmap* pm, jit_buf* b, jit_trap_list* traps,
	bool is64, bool is_signed, bool is_mod, u32 reg_a, u32 reg_b, u32 reg_c, u32 next_off) {
	// Power-of-2 constant strength reduction for 32-bit div/mod
	if (!is64 && pm->is_const32[reg_c]) {
		const u32 ud = (u32)pm->const32[reg_c];
		const bool is_pow2 = is_signed ? (pm->const32[reg_c] > 1 && (ud & (ud - 1u)) == 0u)
			: (ud > 1u && (ud & (ud - 1u)) == 0u);
		if (is_pow2 && (!is_signed || !is_mod)) {
			u8 k = 0u; while ((1u << k) < ud) ++k;
			int sb = pin_rd_gpr(pm, b, reg_b, false, R_RAX);
			if (sb != R_RAX) emit_mov_rr(b, false, R_RAX, sb);
			if (is_signed) {
				emit_mov_rr(b, false, R_RDX, R_RAX);
				if (k == 1u) emit_shift_ri(b, false, 5, R_RDX, 31u);
				else { emit_shift_ri(b, false, 7, R_RDX, 31u); emit_shift_ri(b, false, 5, R_RDX, (u8)(32u - k)); }
				emit_alu_rr(b, false, 0x01, R_RAX, R_RDX);
				emit_shift_ri(b, false, 7, R_RAX, k);
			} else if (is_mod) {
				emit_alu_ri(b, false, 4, R_RAX, (i32)(ud - 1u));
			} else {
				emit_shift_ri(b, false, 5, R_RAX, k);
			}
			pin_wr_gpr(pm, b, reg_a, false, R_RAX);
			return;
		}
	}
	int sc = pin_rd_gpr(pm, b, reg_c, is64, R_RCX);
	if (sc != R_RCX) emit_mov_rr(b, is64, R_RCX, sc);
	emit_test_rr(b, is64, R_RCX, R_RCX);
	jtl_push(traps, emit_jcc_rel32(b, CC_E), is_mod ? TRAP_MOD0 : TRAP_DIV0, next_off);
	int sb = pin_rd_gpr(pm, b, reg_b, is64, R_RAX);
	if (sb != R_RAX) emit_mov_rr(b, is64, R_RAX, sb);
	if (is_signed) {
		emit_alu_ri(b, is64, 7, R_RCX, -1);
		u32 j1 = emit_jcc_rel32(b, CC_NE);
		if (is64) { emit_mov_ri64(b, R_RDX, 0x8000000000000000ull); emit_alu_rr(b, true, 0x39, R_RAX, R_RDX); }
		else emit_alu_ri(b, false, 7, R_RAX, (i32)0x80000000u);
		u32 j2 = emit_jcc_rel32(b, CC_NE);
		if (is_mod) emit_mov_ri32(b, R_RDX, 0);
		u32 j_done = emit_jmp_rel32(b);
		patch_rel32(b, j1, b->size);
		patch_rel32(b, j2, b->size);
		if (is64) jb_u8(b, 0x48);
		jb_u8(b, 0x99); // cdq / cqo
		if (is64) jb_u8(b, 0x48);
		jb_u8(b, 0xF7); jb_modrm_rr(b, 7, R_RCX); // idiv
		patch_rel32(b, j_done, b->size);
	} else {
		emit_mov_ri32(b, R_RDX, 0);
		if (is64) jb_u8(b, 0x48);
		jb_u8(b, 0xF7); jb_modrm_rr(b, 6, R_RCX); // div
	}
	pin_wr_gpr(pm, b, reg_a, is64, is_mod ? R_RDX : R_RAX);
}

static void emit_int_shift(jit_buf* b, bool is64, int ext, i32 ra, i32 rb, i32 rc_off) {
	emit_mov_rm(b, is64, R_RAX, R_RBX, rb);
	emit_mov_rm(b, true, R_RCX, R_RBX, rc_off);
	emit_alu_ri(b, true, 7, R_RCX, is64 ? 64 : 32);
	u32 j_over = emit_jcc_rel32(b, CC_AE);
	jb_rex(b, is64, 0, 0, R_RAX); jb_u8(b, 0xD3); jb_modrm_rr(b, ext, R_RAX);
	u32 j_done = emit_jmp_rel32(b);
	patch_rel32(b, j_over, b->size);
	if (ext == 7) emit_shift_ri(b, is64, 7, R_RAX, is64 ? 63u : 31u);
	else emit_mov_ri32(b, R_RAX, 0);
	patch_rel32(b, j_done, b->size);
	emit_mov_mr(b, is64, R_RBX, ra, R_RAX);
}

static void emit_load_int64(jit_buf* b, int dst, ex_type_kind kind, i32 disp) {
	switch (kind) {
		case EX_TYPE_BOOL: case EX_TYPE_U8:  emit_movzx_rm8(b, dst, R_RBX, disp); break;
		case EX_TYPE_I8:                     emit_movsx_rm8(b, dst, R_RBX, disp); break;
		case EX_TYPE_U16:                    emit_movzx_rm16(b, dst, R_RBX, disp); break;
		case EX_TYPE_I16:                    emit_movsx_rm16(b, dst, R_RBX, disp); break;
		case EX_TYPE_I32:                    emit_movsxd_rm(b, dst, R_RBX, disp); break;
		case EX_TYPE_U32: case EX_TYPE_ENUM: emit_mov_rm(b, false, dst, R_RBX, disp); break;
		default:                             emit_mov_rm(b, true, dst, R_RBX, disp); break;
	}
}

static void emit_store_small(jit_buf* b, ex_type_kind kind, i32 disp, int src) {
	if (kind == EX_TYPE_I8 || kind == EX_TYPE_U8) emit_mov_mr8(b, R_RBX, disp, src);
	else emit_mov_mr16(b, R_RBX, disp, src);
}

// 8/16-bit div/mod: operands are widened to 32 bits, so INT8_MIN / -1 cannot fault and
// truncates back to INT8_MIN (mod gives 0), matching the VM.
static void emit_small_divmod(jit_buf* b, jit_trap_list* traps, ex_type_kind kind, bool is_mod,
	i32 ra, i32 rb, i32 rc_off, u32 next_off) {
	emit_load_int64(b, R_RCX, kind, rc_off);
	emit_test_rr(b, false, R_RCX, R_RCX);
	jtl_push(traps, emit_jcc_rel32(b, CC_E), is_mod ? TRAP_MOD0 : TRAP_DIV0, next_off);
	emit_load_int64(b, R_RAX, kind, rb);
	if (kind == EX_TYPE_I8 || kind == EX_TYPE_I16) {
		jb_u8(b, 0x99); // cdq
		jb_u8(b, 0xF7); jb_modrm_rr(b, 7, R_RCX); // idiv ecx
	} else {
		emit_mov_ri32(b, R_RDX, 0);
		jb_u8(b, 0xF7); jb_modrm_rr(b, 6, R_RCX); // div ecx
	}
	emit_store_small(b, kind, ra, is_mod ? R_RDX : R_RAX);
}

// 8/16-bit shifts: the count is a u64; counts >= width give 0 (or the sign fill for SAR).
static void emit_small_shift(jit_buf* b, ex_type_kind kind, int ext, i32 ra, i32 rb, i32 rc_off) {
	const i32 bits = (kind == EX_TYPE_I8 || kind == EX_TYPE_U8) ? 8 : 16;
	emit_load_int64(b, R_RAX, kind, rb);
	emit_mov_rm(b, true, R_RCX, R_RBX, rc_off);
	emit_alu_ri(b, true, 7, R_RCX, bits);
	u32 j_over = emit_jcc_rel32(b, CC_AE);
	jb_u8(b, 0xD3); jb_modrm_rr(b, ext, R_RAX); // shl/shr/sar eax, cl
	u32 j_done = emit_jmp_rel32(b);
	patch_rel32(b, j_over, b->size);
	if (ext == 7) emit_shift_ri(b, false, 7, R_RAX, 31u);
	else emit_mov_ri32(b, R_RAX, 0);
	patch_rel32(b, j_done, b->size);
	emit_store_small(b, kind, ra, R_RAX);
}

static void emit_cvtsi2sd_rax(jit_buf* b, int xmm, int gpr) {
	jb_u8(b, 0xF2); jb_rex(b, 1, xmm, 0, gpr); jb_u8(b, 0x0F); jb_u8(b, 0x2A); jb_modrm_rr(b, xmm, gpr);
}
static void emit_cvttsd2si(jit_buf* b, int gpr, int xmm) {
	jb_u8(b, 0xF2); jb_rex(b, 1, gpr, 0, xmm); jb_u8(b, 0x0F); jb_u8(b, 0x2C); jb_modrm_rr(b, gpr, xmm);
}

// u64 -> f32/f64 as the VM does it: exact-rounded to double first, then narrowed for f32.
static void emit_cast_u64_to_fp(jit_buf* b, bool d64, i32 ra, i32 rb) {
	emit_mov_rm(b, true, R_RAX, R_RBX, rb);
	emit_test_rr(b, true, R_RAX, R_RAX);
	u32 j_high = emit_jcc_rel32(b, CC_S);
	emit_cvtsi2sd_rax(b, 0, R_RAX);
	u32 j_done = emit_jmp_rel32(b);
	patch_rel32(b, j_high, b->size);
	// Halve with the low bit folded in (keeps rounding correct), convert, double.
	emit_mov_rr(b, true, R_RCX, R_RAX);
	emit_shift_ri(b, true, 5, R_RCX, 1u);
	emit_alu_ri(b, false, 4, R_RAX, 1);
	emit_alu_rr(b, true, 0x09, R_RCX, R_RAX);
	emit_cvtsi2sd_rax(b, 0, R_RCX);
	emit_sse_rr(b, 0xF2, 0x58, 0, 0); // addsd xmm0, xmm0
	patch_rel32(b, j_done, b->size);
	if (!d64) emit_sse_rr(b, 0xF2, 0x5A, 0, 0); // cvtsd2ss xmm0, xmm0
	emit_fp_mr(b, d64, R_RBX, ra, 0);
}

// f32/f64 -> u64: values >= 2^63 are biased down before the signed truncation.
static void emit_cast_fp_to_u64(jit_buf* b, bool s64, i32 ra, i32 rb) {
	if (s64) emit_fp_rm(b, true, 0, R_RBX, rb);
	else emit_sse_rm(b, 0xF3, 0x5A, 0, R_RBX, rb); // cvtss2sd xmm0, [rb]
	emit_mov_ri64(b, R_RAX, 0x43E0000000000000ull); // 2^63
	emit_mov_xr(b, true, 1, R_RAX);
	emit_sse_rr(b, 0x66, 0x2F, 0, 1); // comisd xmm0, xmm1
	u32 j_big = emit_jcc_rel32(b, CC_AE);
	emit_cvttsd2si(b, R_RAX, 0);
	u32 j_done = emit_jmp_rel32(b);
	patch_rel32(b, j_big, b->size);
	emit_sse_rr(b, 0xF2, 0x5C, 0, 1); // subsd xmm0, xmm1
	emit_cvttsd2si(b, R_RAX, 0);
	emit_mov_ri64(b, R_RCX, 0x8000000000000000ull);
	emit_alu_rr(b, true, 0x31, R_RAX, R_RCX);
	patch_rel32(b, j_done, b->size);
	emit_mov_mr(b, true, R_RBX, ra, R_RAX);
}

static bool jit_type_is_numeric_scalar(ex_type_kind k, bool allow_fn_cptr) {
	switch (k) {
		case EX_TYPE_BOOL: case EX_TYPE_I8: case EX_TYPE_U8:
		case EX_TYPE_I16: case EX_TYPE_U16: case EX_TYPE_I32: case EX_TYPE_U32:
		case EX_TYPE_I64: case EX_TYPE_U64: case EX_TYPE_ENUM:
		case EX_TYPE_F32: case EX_TYPE_F64:
			return true;
		case EX_TYPE_FUNCTION: case EX_TYPE_CPTR:
			return allow_fn_cptr;
		default:
			return false;
	}
}

// ============================================================================
// Per-Function Codegen
// ============================================================================

static bool jit_compile_function(
	jit_buf* b,
	jit_call_list* calls,
	const ex_bytecode* bc,
	u32 func_idx,
	bool allow_indirect,
	u32* out_entry_off,
	u32* out_fast_off
) {
	const ex_function_bc* fn = &bc->functions[func_idx];
	const u32 word_count = fn->code_size / 4u;

	u32* bc_to_native = (u32*)malloc(sizeof(u32) * (word_count + 1u));
	if (!bc_to_native) return false;
	for (u32 i = 0; i <= word_count; ++i) bc_to_native[i] = 0xffffffffu;

	jit_pinmap pm;
	jit_compute_pinmap(bc, fn, &pm);

	jit_patch_list jumps = { NULL, 0, 0, false };
	jit_trap_list traps = { NULL, 0, 0, false };

	while ((b->size & 15u) != 0u) jb_u8(b, 0x90);
	*out_entry_off = b->size;
	*out_fast_off = b->size;

	bool ok = true;
	u32 off = 0u;
	while (off < fn->code_size && ok && !b->oom) {
		bc_to_native[off / 4u] = b->size;
		if (fn->fast_entry_offset > 0u && off == fn->fast_entry_offset) *out_fast_off = b->size;

		const u32 insn = rd_u32(fn->code + off);
		const ex_op op = EX_DEC_OP(insn);
		const u32 next_off = off + (1u + ex_op_extra_words(op)) * 4u;
		if (next_off > fn->code_size) { ok = false; break; }
		const u8* imm = fn->code + off + 4u;
		const u32 reg_a = EX_DEC_A(insn), reg_b = EX_DEC_B(insn), reg_c = EX_DEC_C(insn);
		const i32 ra = (i32)(reg_a << 3), rb = (i32)(reg_b << 3), rc_off = (i32)(reg_c << 3);

		switch (op) {
			case EX_OP_LOAD_I16: {
				const int dst = (pm.kind[reg_a] == PIN_I32) ? pm.hw[reg_a] : R_RAX;
				emit_mov_ri32(b, dst, (u32)(i32)EX_DEC_S16(insn));
				if (dst == R_RAX) emit_mov_mr(b, false, R_RBX, ra, R_RAX);
				break;
			}
			case EX_OP_LOAD_I16_64: {
				const int dst = (pm.kind[reg_a] == PIN_I64) ? pm.hw[reg_a] : R_RAX;
				emit_mov_ri64(b, dst, (u64)(i64)EX_DEC_S16(insn));
				if (dst == R_RAX) emit_mov_mr(b, true, R_RBX, ra, R_RAX);
				break;
			}
			case EX_OP_LOAD_CONST_32:
			case EX_OP_LOAD_CONST_64: {
				const bool is64 = (op == EX_OP_LOAD_CONST_64);
				const u8 fk = is64 ? PIN_F64 : PIN_F32, ik = is64 ? PIN_I64 : PIN_I32;
				const int tmp = (pm.kind[reg_a] == ik) ? pm.hw[reg_a] : R_RAX;
				if (is64) emit_mov_ri64(b, tmp, rd_u64(imm));
				else emit_mov_ri32(b, tmp, rd_u32(imm));
				if (pm.kind[reg_a] == fk) emit_mov_xr(b, is64, pm.hw[reg_a], tmp);
				else if (pm.kind[reg_a] != ik) emit_mov_mr(b, is64, R_RBX, ra, tmp);
				break;
			}
			case EX_OP_MOV_32: emit_mov_slot(&pm, b, false, reg_a, reg_b); break;
			case EX_OP_MOV_64: emit_mov_slot(&pm, b, true,  reg_a, reg_b); break;

			case EX_OP_STRING_SLICE: {
				const u32 dst_off = rd_u32(imm), idx = rd_u32(imm + 4);
				emit_mov_rm(b, true, R_RAX, R_R12, (i32)offsetof(ex_task, bytecode));
				emit_mov_rm(b, true, R_RAX, R_RAX, (i32)offsetof(ex_bytecode, strings));
				emit_mov_rm(b, true, R_RCX, R_RAX, (i32)(idx * sizeof(ex_string_view) + offsetof(ex_string_view, begin)));
				emit_mov_mr(b, true, R_RBX, (i32)dst_off, R_RCX);
				emit_mov_rm(b, true, R_RCX, R_RAX, (i32)(idx * sizeof(ex_string_view) + offsetof(ex_string_view, length)));
				emit_mov_mr(b, true, R_RBX, (i32)(dst_off + 8u), R_RCX);
				break;
			}
			case EX_OP_COPY:
				emit_mem_copy(b, R_RBX, (i32)rd_u32(imm), R_RBX, (i32)rd_u32(imm + 4), rd_u32(imm + 8));
				break;
			case EX_OP_MEMZERO: {
				const u32 dst_off = rd_u32(imm), size = rd_u32(imm + 4);
				if (size > 0u) {
					emit_c_align_enter(b);
					emit_lea_disp(b, ARG0_REG, R_RBX, (i32)dst_off);
					emit_mov_ri32(b, ARG1_REG, 0);
					emit_mov_ri64(b, ARG2_REG, size);
					emit_helper_call(b, (u32)offsetof(ex_jit_helpers, memset_fn));
					emit_c_align_leave(b);
				}
				break;
			}
			case EX_OP_LOAD_F8:  emit_movzx_rm8(b,  R_RAX, R_RBX, (i32)EX_DEC_U16(insn)); emit_mov_mr(b, false, R_RBX, ra, R_RAX); break;
			case EX_OP_LOAD_F16: emit_movzx_rm16(b, R_RAX, R_RBX, (i32)EX_DEC_U16(insn)); emit_mov_mr(b, false, R_RBX, ra, R_RAX); break;
			case EX_OP_STORE_F8:  emit_movzx_rm8(b,  R_RAX, R_RBX, ra); emit_mov_mr8(b,  R_RBX, (i32)EX_DEC_U16(insn), R_RAX); break;
			case EX_OP_STORE_F16: emit_movzx_rm16(b, R_RAX, R_RBX, ra); emit_mov_mr16(b, R_RBX, (i32)EX_DEC_U16(insn), R_RAX); break;
			case EX_OP_LOAD_F32:  emit_frame_scalar(&pm, b, false, false, reg_a, (i32)EX_DEC_U16(insn)); break;
			case EX_OP_LOAD_F64:  emit_frame_scalar(&pm, b, true,  false, reg_a, (i32)EX_DEC_U16(insn)); break;
			case EX_OP_STORE_F32: emit_frame_scalar(&pm, b, false, true,  reg_a, (i32)EX_DEC_U16(insn)); break;
			case EX_OP_STORE_F64: emit_frame_scalar(&pm, b, true,  true,  reg_a, (i32)EX_DEC_U16(insn)); break;

			case EX_OP_FRAME_PTR:
				emit_lea_disp(b, R_RAX, R_RBX, (i32)rd_u32(imm));
				emit_mov_mr(b, true, R_RBX, ra, R_RAX);
				break;
			case EX_OP_GLOBAL_PTR: {
				const u32 g_off = rd_u32(imm);
				emit_mov_rm(b, true, R_RAX, R_R12, (i32)offsetof(ex_task, globals));
				if (g_off != 0u) emit_lea_disp(b, R_RAX, R_RAX, (i32)g_off);
				emit_mov_mr(b, true, R_RBX, ra, R_RAX);
				break;
			}
			case EX_OP_CONST_PTR: {
				const u32 c_off = rd_u32(imm);
				emit_mov_rm(b, true, R_RAX, R_R12, (i32)offsetof(ex_task, bytecode));
				emit_mov_rm(b, true, R_RAX, R_RAX, (i32)offsetof(ex_bytecode, const_data));
				if (c_off != 0u) emit_lea_disp(b, R_RAX, R_RAX, (i32)c_off);
				emit_mov_mr(b, true, R_RBX, ra, R_RAX);
				break;
			}
			case EX_OP_LOAD_PTR_32:  emit_ptr_scalar(&pm, b, &traps, false, false, reg_b, reg_a, (i32)reg_c, next_off); break;
			case EX_OP_LOAD_PTR_64:  emit_ptr_scalar(&pm, b, &traps, true,  false, reg_b, reg_a, (i32)reg_c, next_off); break;
			case EX_OP_STORE_PTR_32: emit_ptr_scalar(&pm, b, &traps, false, true,  reg_a, reg_b, (i32)reg_c, next_off); break;
			case EX_OP_STORE_PTR_64: emit_ptr_scalar(&pm, b, &traps, true,  true,  reg_a, reg_b, (i32)reg_c, next_off); break;

			case EX_OP_LOAD_PTR:
			case EX_OP_STORE_PTR: {
				const bool is_store = (op == EX_OP_STORE_PTR);
				const u32 ptr_off = rd_u32(imm + (is_store ? 0 : 4));
				const u32 offset  = rd_u32(imm + (is_store ? 4 : 8));
				const u32 val_off = rd_u32(imm + (is_store ? 8 : 0));
				const u32 size    = rd_u32(imm + 12);
				emit_mov_rm(b, true, R_RCX, R_RBX, (i32)ptr_off);
				emit_test_rr(b, true, R_RCX, R_RCX);
				jtl_push(&traps, emit_jcc_rel32(b, CC_E), TRAP_RUNTIME, next_off);
				if (is_store) emit_mem_copy(b, R_RCX, (i32)offset, R_RBX, (i32)val_off, size);
				else          emit_mem_copy(b, R_RBX, (i32)val_off, R_RCX, (i32)offset, size);
				break;
			}
			case EX_OP_SLICE: {
				const u32 dst_off = rd_u32(imm), src_off = rd_u32(imm + 4);
				const u32 begin_off = rd_u32(imm + 8), end_off = rd_u32(imm + 12), elem_size = rd_u32(imm + 16);
				emit_mov_rm(b, true, R_RAX, R_RBX, (i32)begin_off);
				emit_mov_rm(b, true, R_RCX, R_RBX, (i32)end_off);
				emit_mov_rm(b, true, R_RDX, R_RBX, (i32)(src_off + 8u));
				emit_test_rr(b, true, R_RAX, R_RAX);
				jtl_push(&traps, emit_jcc_rel32(b, CC_L), TRAP_OOB, next_off);
				emit_alu_rr(b, true, 0x39, R_RCX, R_RAX);
				jtl_push(&traps, emit_jcc_rel32(b, CC_L), TRAP_OOB, next_off);
				emit_alu_rr(b, true, 0x39, R_RCX, R_RDX);
				jtl_push(&traps, emit_jcc_rel32(b, CC_A), TRAP_OOB, next_off);
				emit_alu_rr(b, true, 0x29, R_RCX, R_RAX);
				emit_mov_rm(b, true, R_RDX, R_RBX, (i32)src_off);
				emit_test_rr(b, true, R_RDX, R_RDX);
				u32 j_null = emit_jcc_rel32(b, CC_E);
				if (elem_size != 1u) emit_imul_rri64(b, R_RAX, R_RAX, (i32)elem_size);
				emit_alu_rr(b, true, 0x01, R_RDX, R_RAX);
				patch_rel32(b, j_null, b->size);
				emit_mov_mr(b, true, R_RBX, (i32)dst_off, R_RDX);
				emit_mov_mr(b, true, R_RBX, (i32)(dst_off + 8u), R_RCX);
				break;
			}
			case EX_OP_SLICE_REF: {
				const u32 slice_off = rd_u32(imm), elem_size = rd_u32(imm + 4);
				const ex_type_kind ik = (ex_type_kind)reg_c;
				if (ik == EX_TYPE_I32) { emit_movsxd_rr(b, R_RCX, pin_rd_gpr(&pm, b, reg_b, false, R_RCX)); }
				else if (ik == EX_TYPE_U32 || ik == EX_TYPE_ENUM) {
					int sb = pin_rd_gpr(&pm, b, reg_b, false, R_RCX);
					if (sb != R_RCX) emit_mov_rr(b, false, R_RCX, sb);
				} else if (ik == EX_TYPE_I64 || ik == EX_TYPE_U64) {
					int sb = pin_rd_gpr(&pm, b, reg_b, true, R_RCX);
					if (sb != R_RCX) emit_mov_rr(b, true, R_RCX, sb);
				} else if (ik == EX_TYPE_BOOL || ik == EX_TYPE_U8) emit_movzx_rm8(b, R_RCX, R_RBX, rb);
				else if (ik == EX_TYPE_I8)  emit_movsx_rm8(b, R_RCX, R_RBX, rb);
				else if (ik == EX_TYPE_U16) emit_movzx_rm16(b, R_RCX, R_RBX, rb);
				else if (ik == EX_TYPE_I16) emit_movsx_rm16(b, R_RCX, R_RBX, rb);
				else { ok = false; break; }

				emit_mov_rm(b, true, R_RAX, R_RBX, (i32)slice_off);
				emit_test_rr(b, true, R_RAX, R_RAX);
				jtl_push(&traps, emit_jcc_rel32(b, CC_E), TRAP_OOB, next_off);
				emit_alu_rm(b, true, 0x3B, R_RCX, R_RBX, (i32)(slice_off + 8u));
				jtl_push(&traps, emit_jcc_rel32(b, CC_AE), TRAP_OOB, next_off);
				const int dst = (pm.kind[reg_a] == PIN_I64) ? pm.hw[reg_a] : R_RAX;
				if (elem_size == 1u || elem_size == 2u || elem_size == 4u || elem_size == 8u) {
					const int scale = (elem_size == 1u) ? 0 : (elem_size == 2u) ? 1 : (elem_size == 4u) ? 2 : 3;
					jb_rex(b, 1, dst, R_RCX, R_RAX); jb_u8(b, 0x8D);
					jb_modrm_sib_disp(b, dst, R_RAX, R_RCX, scale, 0);
				} else {
					emit_imul_rri64(b, R_RCX, R_RCX, (i32)elem_size);
					if (dst != R_RAX) emit_mov_rr(b, true, dst, R_RAX);
					emit_alu_rr(b, true, 0x01, dst, R_RCX);
				}
				if (dst == R_RAX) emit_mov_mr(b, true, R_RBX, ra, R_RAX);
				break;
			}
			case EX_OP_SLICE_EQ: {
				const u32 lhs_off = rd_u32(imm), rhs_off = rd_u32(imm + 4), elem_size = rd_u32(imm + 8);
				emit_c_align_enter(b);
				emit_lea_disp(b, ARG0_REG, R_RBX, (i32)lhs_off);
				emit_lea_disp(b, ARG1_REG, R_RBX, (i32)rhs_off);
				emit_mov_ri32(b, ARG2_REG, elem_size);
				emit_mov_ri32(b, ARG3_REG, reg_b);
				emit_helper_call(b, (u32)offsetof(ex_jit_helpers, slice_eq));
				emit_c_align_leave(b);
				emit_mov_mr(b, false, R_RBX, ra, R_RAX);
				break;
			}
			case EX_OP_PANIC:
				jtl_push_aux(&traps, emit_jmp_rel32(b), TRAP_PANIC, next_off, rd_u32(imm));
				break;

			case EX_OP_LOAD_INDEXED_32:  case EX_OP_STORE_INDEXED_32:
			case EX_OP_LOAD_INDEXED_64:  case EX_OP_STORE_INDEXED_64: {
				if (reg_c != 1u && reg_c != 2u && reg_c != 4u && reg_c != 8u) { ok = false; break; }
				const u32 aux = rd_u32(imm);
				emit_indexed_mem(&pm, b, &traps,
					op == EX_OP_LOAD_INDEXED_64 || op == EX_OP_STORE_INDEXED_64,
					op == EX_OP_LOAD_INDEXED_32 || op == EX_OP_LOAD_INDEXED_64,
					reg_a, reg_b, reg_c, (i32)(aux & 0xffffu), aux >> 16, next_off);
				break;
			}
			case EX_OP_BOUNDS_CHECK: {
				const ex_type_kind kind = (ex_type_kind)reg_b;
				if (!jit_type_is_numeric_scalar(kind, false) || kind == EX_TYPE_F32 || kind == EX_TYPE_F64) { ok = false; break; }
				emit_load_int64(b, R_RAX, kind, ra);
				emit_mov_ri64(b, R_RCX, rd_u64(imm));
				emit_alu_rr(b, true, 0x39, R_RAX, R_RCX);
				jtl_push(&traps, emit_jcc_rel32(b, CC_AE), TRAP_OOB, next_off);
				break;
			}

			case EX_OP_ADD_I32: case EX_OP_SUB_I32: case EX_OP_MUL_I32:
			case EX_OP_BAND_32: case EX_OP_BOR_32:  case EX_OP_BXOR_32:
				emit_gpr_binop(&pm, b, false, op, reg_a, reg_b, reg_c); break;
			case EX_OP_ADD_I64: case EX_OP_SUB_I64: case EX_OP_MUL_I64:
			case EX_OP_BAND_64: case EX_OP_BOR_64:  case EX_OP_BXOR_64:
				emit_gpr_binop(&pm, b, true,  op, reg_a, reg_b, reg_c); break;

			case EX_OP_ADD_I32_S8:
			case EX_OP_ADD_I64_S8: {
				const bool is64 = (op == EX_OP_ADD_I64_S8);
				int db = pin_rd_gpr(&pm, b, reg_b, is64, R_RAX);
				int dst = (pm.kind[reg_a] == (is64 ? PIN_I64 : PIN_I32)) ? pm.hw[reg_a] : R_RAX;
				if (dst != db) emit_mov_rr(b, is64, dst, db);
				emit_alu_ri(b, is64, 0, dst, (i32)EX_DEC_S8C(insn));
				pin_wr_gpr(&pm, b, reg_a, is64, dst);
				break;
			}
			case EX_OP_INC_I32: case EX_OP_DEC_I32:
			case EX_OP_INC_I64: case EX_OP_DEC_I64: {
				const bool is64 = (op == EX_OP_INC_I64 || op == EX_OP_DEC_I64);
				const bool is_dec = (op == EX_OP_DEC_I32 || op == EX_OP_DEC_I64);
				if (pm.kind[reg_a] == (is64 ? PIN_I64 : PIN_I32)) emit_alu_ri(b, is64, is_dec ? 5 : 0, pm.hw[reg_a], 1);
				else { jb_rex(b, is64, 0, 0, R_RBX); jb_u8(b, 0xFF); jb_modrm_disp(b, is_dec ? 1 : 0, R_RBX, ra); }
				break;
			}

			case EX_OP_ADD_F32: emit_fp_binop(&pm, b, &traps, false, 0x58, false, reg_a, reg_b, reg_c, next_off); break;
			case EX_OP_SUB_F32: emit_fp_binop(&pm, b, &traps, false, 0x5C, false, reg_a, reg_b, reg_c, next_off); break;
			case EX_OP_MUL_F32: emit_fp_binop(&pm, b, &traps, false, 0x59, false, reg_a, reg_b, reg_c, next_off); break;
			case EX_OP_DIV_F32: emit_fp_binop(&pm, b, &traps, false, 0x5E, true,  reg_a, reg_b, reg_c, next_off); break;
			case EX_OP_ADD_F64: emit_fp_binop(&pm, b, &traps, true,  0x58, false, reg_a, reg_b, reg_c, next_off); break;
			case EX_OP_SUB_F64: emit_fp_binop(&pm, b, &traps, true,  0x5C, false, reg_a, reg_b, reg_c, next_off); break;
			case EX_OP_MUL_F64: emit_fp_binop(&pm, b, &traps, true,  0x59, false, reg_a, reg_b, reg_c, next_off); break;
			case EX_OP_DIV_F64: emit_fp_binop(&pm, b, &traps, true,  0x5E, true,  reg_a, reg_b, reg_c, next_off); break;

			case EX_OP_MADD_F32: case EX_OP_MSUB_F32: case EX_OP_NMADD_F32: case EX_OP_NMSUB_F32:
				emit_fp_fma(&pm, b, false, op, reg_a, reg_b, reg_c, rd_u32(imm)); break;
			case EX_OP_MADD_F64: case EX_OP_MSUB_F64: case EX_OP_NMADD_F64: case EX_OP_NMSUB_F64:
				emit_fp_fma(&pm, b, true,  op, reg_a, reg_b, reg_c, rd_u32(imm)); break;

			case EX_OP_DIV_I32: emit_int_divmod(&pm, b, &traps, false, true,  false, reg_a, reg_b, reg_c, next_off); break;
			case EX_OP_MOD_I32: emit_int_divmod(&pm, b, &traps, false, true,  true,  reg_a, reg_b, reg_c, next_off); break;
			case EX_OP_DIV_U32: emit_int_divmod(&pm, b, &traps, false, false, false, reg_a, reg_b, reg_c, next_off); break;
			case EX_OP_MOD_U32: emit_int_divmod(&pm, b, &traps, false, false, true,  reg_a, reg_b, reg_c, next_off); break;
			case EX_OP_DIV_I64: emit_int_divmod(&pm, b, &traps, true,  true,  false, reg_a, reg_b, reg_c, next_off); break;
			case EX_OP_MOD_I64: emit_int_divmod(&pm, b, &traps, true,  true,  true,  reg_a, reg_b, reg_c, next_off); break;
			case EX_OP_DIV_U64: emit_int_divmod(&pm, b, &traps, true,  false, false, reg_a, reg_b, reg_c, next_off); break;
			case EX_OP_MOD_U64: emit_int_divmod(&pm, b, &traps, true,  false, true,  reg_a, reg_b, reg_c, next_off); break;
			case EX_OP_DIV_I8:  emit_small_divmod(b, &traps, EX_TYPE_I8,  false, ra, rb, rc_off, next_off); break;
			case EX_OP_DIV_U8:  emit_small_divmod(b, &traps, EX_TYPE_U8,  false, ra, rb, rc_off, next_off); break;
			case EX_OP_DIV_I16: emit_small_divmod(b, &traps, EX_TYPE_I16, false, ra, rb, rc_off, next_off); break;
			case EX_OP_DIV_U16: emit_small_divmod(b, &traps, EX_TYPE_U16, false, ra, rb, rc_off, next_off); break;
			case EX_OP_MOD_I8:  emit_small_divmod(b, &traps, EX_TYPE_I8,  true,  ra, rb, rc_off, next_off); break;
			case EX_OP_MOD_U8:  emit_small_divmod(b, &traps, EX_TYPE_U8,  true,  ra, rb, rc_off, next_off); break;
			case EX_OP_MOD_I16: emit_small_divmod(b, &traps, EX_TYPE_I16, true,  ra, rb, rc_off, next_off); break;
			case EX_OP_MOD_U16: emit_small_divmod(b, &traps, EX_TYPE_U16, true,  ra, rb, rc_off, next_off); break;

			case EX_OP_NEG_I32: case EX_OP_NEG_I64:
			case EX_OP_BNOT_32: case EX_OP_BNOT_64: {
				const bool is64 = (op == EX_OP_NEG_I64 || op == EX_OP_BNOT_64);
				const int ext = (op == EX_OP_NEG_I32 || op == EX_OP_NEG_I64) ? 3 : 2;
				emit_mov_rm(b, is64, R_RAX, R_RBX, rb);
				jb_rex(b, is64, 0, 0, R_RAX); jb_u8(b, 0xF7); jb_modrm_rr(b, ext, R_RAX);
				emit_mov_mr(b, is64, R_RBX, ra, R_RAX);
				break;
			}
			case EX_OP_NEG_F32:
				emit_mov_rm(b, false, R_RAX, R_RBX, rb);
				emit_alu_ri(b, false, 6, R_RAX, (i32)0x80000000u);
				emit_mov_mr(b, false, R_RBX, ra, R_RAX);
				break;
			case EX_OP_NEG_F64:
				emit_mov_rm(b, true, R_RAX, R_RBX, rb);
				emit_mov_ri64(b, R_RCX, 0x8000000000000000ull);
				emit_alu_rr(b, true, 0x31, R_RAX, R_RCX);
				emit_mov_mr(b, true, R_RBX, ra, R_RAX);
				break;
			case EX_OP_SQRT_F32:
			case EX_OP_SQRT_F64: {
				const bool is64 = (op == EX_OP_SQRT_F64);
				int db = pin_rd_xmm(&pm, b, reg_b, is64, 0);
				int da = (pm.kind[reg_a] == (is64 ? PIN_F64 : PIN_F32)) ? pm.hw[reg_a] : 0;
				emit_sse_rr(b, is64 ? 0xF2 : 0xF3, 0x51, da, db);
				pin_wr_xmm(&pm, b, reg_a, is64, da);
				break;
			}
			case EX_OP_NOT:
				emit_movzx_rm8(b, R_RAX, R_RBX, rb);
				emit_test_rr(b, false, R_RAX, R_RAX);
				emit_setcc_zext32(b, CC_E, R_RAX);
				emit_mov_mr(b, false, R_RBX, ra, R_RAX);
				break;

			case EX_OP_SHL_32:  emit_int_shift(b, false, 4, ra, rb, rc_off); break;
			case EX_OP_SHR_U32: emit_int_shift(b, false, 5, ra, rb, rc_off); break;
			case EX_OP_SHR_I32: emit_int_shift(b, false, 7, ra, rb, rc_off); break;
			case EX_OP_SHL_64:  emit_int_shift(b, true,  4, ra, rb, rc_off); break;
			case EX_OP_SHR_U64: emit_int_shift(b, true,  5, ra, rb, rc_off); break;
			case EX_OP_SHR_I64: emit_int_shift(b, true,  7, ra, rb, rc_off); break;
			case EX_OP_SHL_8:   emit_small_shift(b, EX_TYPE_U8,  4, ra, rb, rc_off); break;
			case EX_OP_SHL_16:  emit_small_shift(b, EX_TYPE_U16, 4, ra, rb, rc_off); break;
			case EX_OP_SHR_U8:  emit_small_shift(b, EX_TYPE_U8,  5, ra, rb, rc_off); break;
			case EX_OP_SHR_U16: emit_small_shift(b, EX_TYPE_U16, 5, ra, rb, rc_off); break;
			case EX_OP_SHR_I8:  emit_small_shift(b, EX_TYPE_I8,  7, ra, rb, rc_off); break;
			case EX_OP_SHR_I16: emit_small_shift(b, EX_TYPE_I16, 7, ra, rb, rc_off); break;

			case EX_OP_EQ: case EX_OP_NE: case EX_OP_LT:
			case EX_OP_LE: case EX_OP_GT: case EX_OP_GE: {
				const ex_type_kind kind = (ex_type_kind)rd_u32(imm);
				if (!jit_type_is_numeric_scalar(kind, true)) { ok = false; break; }
				if (kind == EX_TYPE_F32 || kind == EX_TYPE_F64) {
					const bool is64 = (kind == EX_TYPE_F64);
					const u8 pfx = is64 ? 0x66 : 0;
					emit_fp_rm(b, is64, 0, R_RBX, rb);
					emit_fp_rm(b, is64, 1, R_RBX, rc_off);
					const bool swap = (op == EX_OP_LT || op == EX_OP_LE);
					emit_sse_rr(b, pfx, 0x2E, swap ? 1 : 0, swap ? 0 : 1);
					if (op == EX_OP_EQ || op == EX_OP_NE) {
						emit_setcc_zext32(b, op == EX_OP_EQ ? CC_E : CC_NE, R_RAX);
						emit_setcc_zext32(b, op == EX_OP_EQ ? CC_NP : CC_P, R_RCX);
						emit_alu_rr(b, false, op == EX_OP_EQ ? 0x21 : 0x09, R_RAX, R_RCX);
					} else {
						emit_setcc_zext32(b, (op == EX_OP_GT || op == EX_OP_LT) ? CC_A : CC_AE, R_RAX);
					}
				} else {
					const bool is_signed = (kind == EX_TYPE_I8 || kind == EX_TYPE_I16 || kind == EX_TYPE_I32
						|| kind == EX_TYPE_ENUM || kind == EX_TYPE_I64);
					if (kind == EX_TYPE_I32 || kind == EX_TYPE_U32 || kind == EX_TYPE_ENUM || kind == EX_TYPE_FUNCTION) {
						emit_mov_rm(b, false, R_RAX, R_RBX, rb);
						emit_alu_rm(b, false, 0x3B, R_RAX, R_RBX, rc_off);
					} else if (kind == EX_TYPE_I64 || kind == EX_TYPE_U64 || kind == EX_TYPE_CPTR) {
						emit_mov_rm(b, true, R_RAX, R_RBX, rb);
						emit_alu_rm(b, true, 0x3B, R_RAX, R_RBX, rc_off);
					} else {
						emit_load_int64(b, R_RAX, kind, rb);
						emit_load_int64(b, R_RCX, kind, rc_off);
						emit_alu_rr(b, true, 0x39, R_RAX, R_RCX);
					}
					static const u8 s_cc[6] = { CC_E, CC_NE, CC_L, CC_LE, CC_G, CC_GE };
					static const u8 u_cc[6] = { CC_E, CC_NE, CC_B, CC_BE, CC_A, CC_AE };
					emit_setcc_zext32(b, (is_signed ? s_cc : u_cc)[op - EX_OP_EQ], R_RAX);
				}
				emit_mov_mr(b, false, R_RBX, ra, R_RAX);
				break;
			}

			case EX_OP_JE_I32: case EX_OP_JNE_I32: case EX_OP_JLT_I32:
			case EX_OP_JLE_I32: case EX_OP_JGT_I32: case EX_OP_JGE_I32:
			case EX_OP_JE_I64: case EX_OP_JNE_I64: case EX_OP_JLT_I64:
			case EX_OP_JLE_I64: case EX_OP_JGT_I64: case EX_OP_JGE_I64: {
				static const u8 ccs[6] = { CC_E, CC_NE, CC_L, CC_LE, CC_G, CC_GE };
				const bool is64 = (op >= EX_OP_JE_I64);
				const int cc = ccs[op - (is64 ? EX_OP_JE_I64 : EX_OP_JE_I32)];
				const u32 target = (u32)((i64)next_off + rd_i32(imm));
				int da = pin_rd_gpr(&pm, b, reg_a, is64, R_RAX);
				if (pm.kind[reg_b] == (is64 ? PIN_I64 : PIN_I32)) emit_alu_rr(b, is64, 0x39, da, pm.hw[reg_b]);
				else emit_alu_rm(b, is64, 0x3B, da, R_RBX, rb);
				jpl_push(&jumps, emit_jcc_rel32(b, cc), target);
				break;
			}
			case EX_OP_JLT_F64: case EX_OP_JLE_F64: case EX_OP_JGT_F64: case EX_OP_JGE_F64: {
				const u32 target = (u32)((i64)next_off + rd_i32(imm));
				int da = pin_rd_xmm(&pm, b, reg_a, true, 0);
				int db = pin_rd_xmm(&pm, b, reg_b, true, 1);
				if (op == EX_OP_JLT_F64 || op == EX_OP_JLE_F64) emit_sse_rr(b, 0x66, 0x2E, da, db);
				else emit_sse_rr(b, 0x66, 0x2E, db, da);
				jpl_push(&jumps, emit_jcc_rel32(b, (op == EX_OP_JLT_F64 || op == EX_OP_JGT_F64) ? CC_B : CC_BE), target);
				break;
			}
			case EX_OP_JE_I32_S8: case EX_OP_JNE_I32_S8: case EX_OP_JLT_I32_S8:
			case EX_OP_JLE_I32_S8: case EX_OP_JGT_I32_S8: case EX_OP_JGE_I32_S8: {
				static const u8 ccs[6] = { CC_E, CC_NE, CC_L, CC_LE, CC_G, CC_GE };
				const u32 target = (u32)((i64)next_off + rd_i32(imm));
				int da = pin_rd_gpr(&pm, b, reg_a, false, R_RAX);
				emit_alu_ri(b, false, 7, da, (i32)(i8)reg_b);
				jpl_push(&jumps, emit_jcc_rel32(b, ccs[op - EX_OP_JE_I32_S8]), target);
				break;
			}
			case EX_OP_INC_JLT_I32:
			case EX_OP_INC_JLT_I64: {
				const bool is64 = (op == EX_OP_INC_JLT_I64);
				const u32 target = (u32)((i64)next_off + rd_i32(imm));
				int da = pin_rd_gpr(&pm, b, reg_a, is64, R_RAX);
				emit_alu_ri(b, is64, 0, da, 1);
				pin_wr_gpr(&pm, b, reg_a, is64, da);
				if (pm.kind[reg_b] == (is64 ? PIN_I64 : PIN_I32)) emit_alu_rr(b, is64, 0x39, da, pm.hw[reg_b]);
				else emit_alu_rm(b, is64, 0x3B, da, R_RBX, rb);
				jpl_push(&jumps, emit_jcc_rel32(b, CC_L), target);
				break;
			}
			case EX_OP_JUMP:
				jpl_push(&jumps, emit_jmp_rel32(b), (u32)((i64)next_off + (i64)EX_DEC_S24(insn) * 4));
				break;
			case EX_OP_JZ:
			case EX_OP_JNZ:
				emit_movzx_rm8(b, R_RAX, R_RBX, ra);
				emit_test_rr(b, false, R_RAX, R_RAX);
				jpl_push(&jumps, emit_jcc_rel32(b, op == EX_OP_JZ ? CC_E : CC_NE), (u32)((i64)next_off + rd_i32(imm)));
				break;

			case EX_OP_CAST: {
				const u32 kinds = rd_u32(imm);
				const ex_type_kind src = (ex_type_kind)(kinds & 0xffu);
				const ex_type_kind dst = (ex_type_kind)((kinds >> 8) & 0xffu);
				const bool sf = (src == EX_TYPE_F32 || src == EX_TYPE_F64);
				const bool df = (dst == EX_TYPE_F32 || dst == EX_TYPE_F64);
				if (!jit_type_is_numeric_scalar(src, false) || !jit_type_is_numeric_scalar(dst, false)) { ok = false; break; }

				if (src == EX_TYPE_U64 && df) emit_cast_u64_to_fp(b, dst == EX_TYPE_F64, ra, rb);
				else if (sf && dst == EX_TYPE_U64) emit_cast_fp_to_u64(b, src == EX_TYPE_F64, ra, rb);
				else if (sf && df) {
					if (src == dst) emit_mem_copy(b, R_RBX, ra, R_RBX, rb, src == EX_TYPE_F64 ? 8u : 4u);
					else {
						emit_sse_rm(b, src == EX_TYPE_F64 ? 0xF2 : 0xF3, 0x5A, 0, R_RBX, rb);
						emit_fp_mr(b, dst == EX_TYPE_F64, R_RBX, ra, 0);
					}
				} else if (!sf && df) {
					const bool d64 = (dst == EX_TYPE_F64);
					if (jit_is_inline_cast(kinds)) {
						int src_gpr = R_RAX;
						if (src == EX_TYPE_I32) {
							int db = pin_rd_gpr(&pm, b, reg_b, false, R_RAX);
							emit_movsxd_rr(b, R_RAX, db);
						} else if (src == EX_TYPE_U32) {
							int db = pin_rd_gpr(&pm, b, reg_b, false, R_RAX);
							emit_mov_rr(b, false, R_RAX, db);
						} else {
							src_gpr = pin_rd_gpr(&pm, b, reg_b, true, R_RAX);
						}
						int da = (pm.kind[reg_a] == (d64 ? PIN_F64 : PIN_F32)) ? pm.hw[reg_a] : 0;
						jb_u8(b, d64 ? 0xF2 : 0xF3); jb_rex(b, 1, da, 0, src_gpr);
						jb_u8(b, 0x0F); jb_u8(b, 0x2A); jb_modrm_rr(b, da, src_gpr);
						pin_wr_xmm(&pm, b, reg_a, d64, da);
					} else {
						emit_load_int64(b, R_RAX, src, rb);
						jb_u8(b, d64 ? 0xF2 : 0xF3); jb_rex(b, 1, 0, 0, R_RAX);
						jb_u8(b, 0x0F); jb_u8(b, 0x2A); jb_modrm_rr(b, 0, R_RAX);
						emit_fp_mr(b, d64, R_RBX, ra, 0);
					}
				} else if (sf && !df) {
					const bool s64 = (src == EX_TYPE_F64);
					if (dst == EX_TYPE_BOOL) {
						const u8 pfx = s64 ? 0x66 : 0;
						emit_fp_rm(b, s64, 0, R_RBX, rb);
						emit_sse_rr(b, pfx, 0x57, 1, 1);
						emit_sse_rr(b, pfx, 0x2E, 0, 1);
						emit_setcc_zext32(b, CC_NE, R_RAX);
						emit_setcc_zext32(b, CC_P, R_RCX);
						emit_alu_rr(b, false, 0x09, R_RAX, R_RCX);
						emit_mov_mr(b, false, R_RBX, ra, R_RAX);
					} else if (jit_is_inline_cast(kinds)) {
						int sb = pin_rd_xmm(&pm, b, reg_b, s64, 0);
						const bool d64 = (dst == EX_TYPE_I64);
						int da = (pm.kind[reg_a] == (d64 ? PIN_I64 : PIN_I32)) ? pm.hw[reg_a] : R_RAX;
						jb_u8(b, s64 ? 0xF2 : 0xF3); jb_rex(b, 1, da, 0, sb);
						jb_u8(b, 0x0F); jb_u8(b, 0x2C); jb_modrm_rr(b, da, sb);
						pin_wr_gpr(&pm, b, reg_a, d64, da);
					} else {
						jb_u8(b, s64 ? 0xF2 : 0xF3); jb_rex(b, 1, R_RAX, 0, R_RBX);
						jb_u8(b, 0x0F); jb_u8(b, 0x2C); jb_modrm_disp(b, R_RAX, R_RBX, rb);
						if (dst == EX_TYPE_I64) emit_mov_mr(b, true, R_RBX, ra, R_RAX);
						else if (dst == EX_TYPE_I32 || dst == EX_TYPE_U32 || dst == EX_TYPE_ENUM) emit_mov_mr(b, false, R_RBX, ra, R_RAX);
						else if (dst == EX_TYPE_I16 || dst == EX_TYPE_U16) emit_mov_mr16(b, R_RBX, ra, R_RAX);
						else emit_mov_mr8(b, R_RBX, ra, R_RAX);
					}
				} else if (jit_is_inline_cast(kinds)) {
					int db = pin_rd_gpr(&pm, b, reg_b, false, R_RAX);
					pin_wr_gpr(&pm, b, reg_a, false, db);
				} else {
					emit_load_int64(b, R_RAX, src, rb);
					if (dst == EX_TYPE_BOOL) {
						emit_test_rr(b, true, R_RAX, R_RAX);
						emit_setcc_zext32(b, CC_NE, R_RAX);
						emit_mov_mr(b, false, R_RBX, ra, R_RAX);
					} else if (dst == EX_TYPE_I64 || dst == EX_TYPE_U64) emit_mov_mr(b, true, R_RBX, ra, R_RAX);
					else if (dst == EX_TYPE_I32 || dst == EX_TYPE_U32 || dst == EX_TYPE_ENUM) emit_mov_mr(b, false, R_RBX, ra, R_RAX);
					else if (dst == EX_TYPE_I16 || dst == EX_TYPE_U16) emit_mov_mr16(b, R_RBX, ra, R_RAX);
					else emit_mov_mr8(b, R_RBX, ra, R_RAX);
				}
				break;
			}

			case EX_OP_CALL_DIRECT_S:
			case EX_OP_CALL_DIRECT: {
				const u32 callee_idx = (op == EX_OP_CALL_DIRECT_S) ? EX_DEC_U16(insn) : rd_u32(imm);
				const u32 arg_base   = (op == EX_OP_CALL_DIRECT_S) ? (u32)ra : rd_u32(imm + 4);
				if (callee_idx == 0u || callee_idx >= bc->function_count) { ok = false; break; }
				emit_direct_call(b, calls, &traps, bc, callee_idx, arg_base, next_off);
				break;
			}
			case EX_OP_CALL_NATIVE: {
				const u32 callee_idx = rd_u32(imm), arg_base = rd_u32(imm + 4);
				if (callee_idx == 0u || callee_idx >= bc->function_count) { ok = false; break; }
				bool math_is64 = false;
				const int math_id = jit_match_builtin_math(bc, callee_idx, &math_is64);
				if (math_id == EX_JIT_MATH_ABS) {
					if (math_is64) {
						emit_mov_rm(b, true, R_RAX, R_RBX, (i32)arg_base);
						emit_mov_ri64(b, R_RCX, 0x7fffffffffffffffull);
						emit_alu_rr(b, true, 0x21, R_RAX, R_RCX);
						emit_mov_mr(b, true, R_RBX, (i32)arg_base, R_RAX);
					} else {
						emit_mov_rm(b, false, R_RAX, R_RBX, (i32)arg_base);
						emit_alu_ri(b, false, 4, R_RAX, 0x7fffffff);
						emit_mov_mr(b, false, R_RBX, (i32)arg_base, R_RAX);
					}
					break;
				}
				if (math_id >= 0) {
					int save_gprs[PIN_GPR_COUNT];
					int save_xmms[PIN_XMM_COUNT];
					int ng = 0, nx = 0;
					for (int k = 0; k < (int)pm.gpr_used; ++k) {
						if (jit_is_caller_saved_gpr(g_pin_gpr_regs[k])) save_gprs[ng++] = g_pin_gpr_regs[k];
					}
					for (int k = 0; k < (int)pm.xmm_used; ++k) {
						if (jit_is_caller_saved_xmm(g_pin_xmm_regs[k])) save_xmms[nx++] = g_pin_xmm_regs[k];
					}
					const i32 save_bytes = (ng + nx) * 8;
					const i32 frame_bytes = (32 + save_bytes + 15) & ~15;
					emit_push(b, R_RBP);
					emit_mov_rr(b, true, R_RBP, R_RSP);
					emit_alu_ri(b, true, 4, R_RSP, -16);
					emit_alu_ri(b, true, 5, R_RSP, frame_bytes);
					for (int k = 0; k < ng; ++k) emit_mov_mr(b, true, R_RSP, 32 + k * 8, save_gprs[k]);
					for (int k = 0; k < nx; ++k) emit_fp_mr(b, true, R_RSP, 32 + (ng + k) * 8, save_xmms[k]);

					emit_fp_rm(b, math_is64, 0, R_RBX, (i32)arg_base);
					const u32 helper_off = math_is64
						? (u32)(offsetof(ex_jit_helpers, math_f64) + (size_t)math_id * sizeof(void*))
						: (u32)(offsetof(ex_jit_helpers, math_f32) + (size_t)math_id * sizeof(void*));
					emit_helper_call(b, helper_off);
					emit_fp_mr(b, math_is64, R_RBX, (i32)arg_base, 0);

					for (int k = 0; k < nx; ++k) emit_fp_rm(b, true, save_xmms[k], R_RSP, 32 + (ng + k) * 8);
					for (int k = 0; k < ng; ++k) emit_mov_rm(b, true, save_gprs[k], R_RSP, 32 + k * 8);
					emit_c_align_leave(b);
					break;
				}
				emit_c_align_enter(b);
#ifdef _WIN32
				emit_mov_mr(b, false, R_RSP, 32, R_R14);
#else
				emit_mov_rr(b, false, R_R8, R_R14);
#endif
				emit_mov_rr(b, true, ARG0_REG, R_R12);
				emit_mov_rr(b, true, ARG1_REG, R_RBX);
				emit_mov_ri64(b, ARG2_REG, ((u64)callee_idx << 32) | (u64)arg_base);
				emit_mov_ri64(b, ARG3_REG, ((u64)func_idx << 32) | (u64)next_off);
				emit_helper_call(b, (u32)offsetof(ex_jit_helpers, call_native));
				emit_c_align_leave(b);
				emit_test_rr(b, false, R_RAX, R_RAX);
				jtl_push(&traps, emit_jcc_rel32(b, CC_NE), TRAP_NATIVE_FAIL, next_off);
				break;
			}
			case EX_OP_CALL_INDIRECT: {
				if (!allow_indirect) { ok = false; break; }
				const u32 dst = rd_u32(imm), arg_size = rd_u32(imm + 4);
				emit_mov_rm(b, false, R_R9, R_RBX, (i32)dst);
				if (arg_size > 0u) {
					if (arg_size <= 32u) {
						u32 copied = 0u;
						while (copied + 8u <= arg_size) { emit_mem_copy(b, R_RBX, (i32)(dst + copied), R_RBX, (i32)(dst + 4u + copied), 8u); copied += 8u; }
						while (copied + 4u <= arg_size) { emit_mem_copy(b, R_RBX, (i32)(dst + copied), R_RBX, (i32)(dst + 4u + copied), 4u); copied += 4u; }
						while (copied < arg_size)        { emit_mem_copy(b, R_RBX, (i32)(dst + copied), R_RBX, (i32)(dst + 4u + copied), 1u); copied += 1u; }
					} else {
						emit_c_align_enter(b);
						emit_mov_mr(b, false, R_RSP, 32, R_R9);
						emit_lea_disp(b, ARG0_REG, R_RBX, (i32)dst);
						emit_lea_disp(b, ARG1_REG, R_RBX, (i32)(dst + 4u));
						emit_mov_ri64(b, ARG2_REG, arg_size);
						emit_helper_call(b, (u32)offsetof(ex_jit_helpers, memmove_fn));
						emit_mov_rm(b, false, R_R9, R_RSP, 32);
						emit_c_align_leave(b);
					}
				}
				emit_alu_ri(b, false, 7, R_R9, (i32)bc->function_count);
				jtl_push(&traps, emit_jcc_rel32(b, CC_AE), TRAP_INVALID_CALL, next_off);
				emit_mov_rm(b, true, R_RAX, R_R12, (i32)offsetof(ex_task, runtime));
				emit_mov_rm(b, true, R_RAX, R_RAX, (i32)offsetof(ex_runtime, jit));
				emit_mov_rm(b, true, R_R10, R_RAX, (i32)offsetof(ex_jit_state, entries));
				jb_rex(b, 1, R_R10, R_R9, R_R10); jb_u8(b, 0x8B); jb_modrm_sib_disp(b, R_R10, R_R10, R_R9, 3, 0);
				emit_test_rr(b, true, R_R10, R_R10);
				u32 j_fallback = emit_jcc_rel32(b, CC_E);

				emit_mov_rm(b, true, R_R11, R_RAX, (i32)offsetof(ex_jit_state, frame_sizes));
				jb_rex(b, 0, R_R11, R_R9, R_R11); jb_u8(b, 0x8B); jb_modrm_sib_disp(b, R_R11, R_R11, R_R9, 2, 0);
				emit_lea_disp(b, R_RAX, R_RBX, (i32)dst);
				emit_alu_rr(b, true, 0x01, R_R11, R_RAX);
				emit_alu_rr(b, true, 0x39, R_R11, R_R13);
				jtl_push(&traps, emit_jcc_rel32(b, CC_A), TRAP_STACK, next_off);
				emit_alu_ri(b, false, 7, R_R14, (i32)EX_MAX_CALL_DEPTH);
				jtl_push(&traps, emit_jcc_rel32(b, CC_AE), TRAP_DEPTH, next_off);
				emit_alu_ri(b, false, 0, R_R14, 1);
				if (dst != 0u) emit_alu_ri(b, true, 0, R_RBX, (i32)dst);
				emit_call_reg(b, R_R10);
				if (dst != 0u) emit_alu_ri(b, true, 5, R_RBX, (i32)dst);
				emit_alu_ri(b, false, 5, R_R14, 1);
				emit_test_rr(b, false, R_RAX, R_RAX);
				jtl_push(&traps, emit_jcc_rel32(b, CC_NE), TRAP_UNWIND, next_off);
				u32 j_done = emit_jmp_rel32(b);

				patch_rel32(b, j_fallback, b->size);
				emit_c_align_enter(b);
				// Pack ((u64)callee_idx << 32) | dst into R_RAX before setting ARG3_REG (R_R9 on Win64)
				emit_mov_rr(b, false, R_RAX, R_R9);
				emit_shift_ri(b, true, 4, R_RAX, 32);
				if (dst != 0u) {
					emit_mov_ri32(b, R_R10, dst);
					emit_alu_rr(b, true, 0x09, R_RAX, R_R10);
				}
#ifdef _WIN32
				emit_mov_mr(b, false, R_RSP, 32, R_R14);
#else
				emit_mov_rr(b, false, R_R8, R_R14);
#endif
				emit_mov_rr(b, true, ARG0_REG, R_R12);
				emit_mov_rr(b, true, ARG1_REG, R_RBX);
				emit_mov_rr(b, true, ARG2_REG, R_RAX);
				emit_mov_ri64(b, ARG3_REG, ((u64)func_idx << 32) | (u64)next_off);
				emit_helper_call(b, (u32)offsetof(ex_jit_helpers, call_indirect_fallback));
				emit_c_align_leave(b);
				emit_test_rr(b, false, R_RAX, R_RAX);
				jtl_push(&traps, emit_jcc_rel32(b, CC_NE), TRAP_NATIVE_FAIL, next_off);
				patch_rel32(b, j_done, b->size);
				break;
			}
			case EX_OP_RETURN: {
				const u32 src = rd_u32(imm), size = rd_u32(imm + 4);
				if (size > 0u && src != 0u) emit_mem_copy(b, R_RBX, 0, R_RBX, (i32)src, size);
				emit_mov_ri32(b, R_RAX, EX_CALL_RESULT_OK);
				emit_ret(b);
				break;
			}
			case EX_OP_RETURN_BASE:
				emit_mov_ri32(b, R_RAX, EX_CALL_RESULT_OK);
				emit_ret(b);
				break;

			default:
				ok = false;
				break;
		}
		off = next_off;
	}

	// Patch internal bytecode jumps
	ok = ok && !b->oom && !jumps.oom && !traps.oom;
	for (u32 i = 0; ok && i < jumps.count; ++i) {
		const u32 target_bc = jumps.data[i].bc_target;
		if (target_bc >= fn->code_size || (target_bc & 3u) != 0u || bc_to_native[target_bc / 4u] == 0xffffffffu) {
			ok = false;
			break;
		}
		patch_rel32(b, jumps.data[i].patch_pos, bc_to_native[target_bc / 4u]);
	}

	// Emit cold trap & unwind stubs
	static const ex_call_result trap_codes[TRAP_COUNT] = {
		EX_CALL_RESULT_OK, EX_CALL_RESULT_OK, EX_CALL_RESULT_PANIC,
		EX_CALL_RESULT_DIVISION_BY_ZERO, EX_CALL_RESULT_MODULO_BY_ZERO,
		EX_CALL_RESULT_INDEX_OUT_OF_BOUNDS, EX_CALL_RESULT_STACK_OVERFLOW,
		EX_CALL_RESULT_CALL_DEPTH, EX_CALL_RESULT_INVALID_FUNCTION_CALL,
		EX_CALL_RESULT_RUNTIME_ERROR
	};
	for (u32 i = 0; ok && i < traps.count; ++i) {
		const u32 kind = traps.data[i].trap_kind;
		const bool preserve_rax = (kind == TRAP_UNWIND || kind == TRAP_NATIVE_FAIL);
		patch_rel32(b, traps.data[i].patch_pos, b->size);
		if (kind != TRAP_UNWIND) emit_spill_pinned(&pm, b);
		emit_mov_mr(b, false, R_R12, (i32)offsetof(ex_task, call_depth), R_R14);
		emit_c_align_enter(b);
		if (preserve_rax) emit_mov_mr(b, false, R_RSP, 40, R_RAX);
		if (kind == TRAP_PANIC) {
#ifdef _WIN32
			emit_mov_ri32(b, R_RAX, traps.data[i].aux);
			emit_mov_mr(b, false, R_RSP, 32, R_RAX);
#else
			emit_mov_ri32(b, R_R8, traps.data[i].aux);
#endif
		}
		emit_mov_rr(b, true, ARG0_REG, R_R12);
		emit_mov_ri32(b, ARG1_REG, func_idx);
		emit_mov_ri32(b, ARG2_REG, traps.data[i].bc_off);
		emit_mov_rr(b, true, ARG3_REG, R_RBX);
		const u32 h_off = (kind == TRAP_UNWIND) ? (u32)offsetof(ex_jit_helpers, on_unwind)
			: (kind == TRAP_PANIC) ? (u32)offsetof(ex_jit_helpers, on_panic)
			: (u32)offsetof(ex_jit_helpers, on_trap);
		emit_helper_call(b, h_off);
		if (preserve_rax) emit_mov_rm(b, false, R_RAX, R_RSP, 40);
		emit_c_align_leave(b);
		if (!preserve_rax) emit_mov_ri32(b, R_RAX, (u32)trap_codes[kind]);
		emit_ret(b);
	}

	free(jumps.data);
	free(traps.data);
	free(bc_to_native);
	return ok;
}

// ============================================================================
// Module PIC Compilation, Runtime Attach, and AOT Binding
// ============================================================================

static f32 jit_math_sinf(f32 x)   { return sinf(x); }
static f32 jit_math_cosf(f32 x)   { return cosf(x); }
static f32 jit_math_tanf(f32 x)   { return tanf(x); }
static f32 jit_math_asinf(f32 x)  { return asinf(x); }
static f32 jit_math_acosf(f32 x)  { return acosf(x); }
static f32 jit_math_atanf(f32 x)  { return atanf(x); }
static f32 jit_math_expf(f32 x)   { return expf(x); }
static f32 jit_math_logf(f32 x)   { return logf(x); }
static f32 jit_math_floorf(f32 x) { return floorf(x); }
static f32 jit_math_ceilf(f32 x)  { return ceilf(x); }
static f32 jit_math_roundf(f32 x) { return roundf(x); }
static f32 jit_math_fabsf(f32 x)  { return fabsf(x); }
static f64 jit_math_sin(f64 x)    { return sin(x); }
static f64 jit_math_cos(f64 x)    { return cos(x); }
static f64 jit_math_tan(f64 x)    { return tan(x); }
static f64 jit_math_asin(f64 x)   { return asin(x); }
static f64 jit_math_acos(f64 x)   { return acos(x); }
static f64 jit_math_atan(f64 x)   { return atan(x); }
static f64 jit_math_exp(f64 x)    { return exp(x); }
static f64 jit_math_log(f64 x)    { return log(x); }
static f64 jit_math_floor(f64 x)  { return floor(x); }
static f64 jit_math_ceil(f64 x)   { return ceil(x); }
static f64 jit_math_round(f64 x)  { return round(x); }
static f64 jit_math_fabs(f64 x)   { return fabs(x); }

static void ex_jit_init_helpers(ex_jit_helpers* h) {
	h->memmove_fn = &memmove;
	h->memset_fn = &memset;
	h->call_native = &ex_jit_call_native;
	h->call_indirect_fallback = &ex_jit_call_indirect_fallback;
	h->on_trap = &ex_jit_on_trap;
	h->on_unwind = &ex_jit_on_unwind;
	h->on_panic = &ex_jit_on_panic;
	h->slice_eq = &ex_jit_slice_equal;
	h->math_f32[EX_JIT_MATH_SIN]   = &jit_math_sinf;
	h->math_f32[EX_JIT_MATH_COS]   = &jit_math_cosf;
	h->math_f32[EX_JIT_MATH_TAN]   = &jit_math_tanf;
	h->math_f32[EX_JIT_MATH_ASIN]  = &jit_math_asinf;
	h->math_f32[EX_JIT_MATH_ACOS]  = &jit_math_acosf;
	h->math_f32[EX_JIT_MATH_ATAN]  = &jit_math_atanf;
	h->math_f32[EX_JIT_MATH_EXP]   = &jit_math_expf;
	h->math_f32[EX_JIT_MATH_LOG]   = &jit_math_logf;
	h->math_f32[EX_JIT_MATH_FLOOR] = &jit_math_floorf;
	h->math_f32[EX_JIT_MATH_CEIL]  = &jit_math_ceilf;
	h->math_f32[EX_JIT_MATH_ROUND] = &jit_math_roundf;
	h->math_f32[EX_JIT_MATH_ABS]   = &jit_math_fabsf;
	h->math_f64[EX_JIT_MATH_SIN]   = &jit_math_sin;
	h->math_f64[EX_JIT_MATH_COS]   = &jit_math_cos;
	h->math_f64[EX_JIT_MATH_TAN]   = &jit_math_tan;
	h->math_f64[EX_JIT_MATH_ASIN]  = &jit_math_asin;
	h->math_f64[EX_JIT_MATH_ACOS]  = &jit_math_acos;
	h->math_f64[EX_JIT_MATH_ATAN]  = &jit_math_atan;
	h->math_f64[EX_JIT_MATH_EXP]   = &jit_math_exp;
	h->math_f64[EX_JIT_MATH_LOG]   = &jit_math_log;
	h->math_f64[EX_JIT_MATH_FLOOR] = &jit_math_floor;
	h->math_f64[EX_JIT_MATH_CEIL]  = &jit_math_ceil;
	h->math_f64[EX_JIT_MATH_ROUND] = &jit_math_round;
	h->math_f64[EX_JIT_MATH_ABS]   = &jit_math_fabs;
}

bool ex_jit_compile_pic(
	const ex_bytecode* bc,
	bool allow_empty,
	u8** out_code,
	u32* out_code_size,
	u32** out_entry_offs,
	u32** out_fast_offs,
	u32* out_compiled
) {
	if (!bc || (!allow_empty && bc->function_count <= 1u)) return false;
	const u32 fn_count = bc->function_count;

	bool module_has_yield = false;
	u8* can_jit = (u8*)calloc(fn_count ? fn_count : 1u, 1);
	if (!can_jit) return false;

	for (u32 i = 1u; i < fn_count; ++i) {
		const ex_function_bc* fn = &bc->functions[i];
		if (fn->kind != EX_FUNCTION_SCRIPT || !fn->code || fn->code_size == 0u || (fn->code_size & 3u) != 0u) continue;
		if (fn->fast_entry_offset > fn->code_size || (fn->fast_entry_offset & 3u) != 0u) continue;
		can_jit[i] = 1u;
		for (u32 off = 0u; off < fn->code_size && !module_has_yield; ) {
			const ex_op op = EX_DEC_OP(rd_u32(fn->code + off));
			if (op == EX_OP_YIELD) module_has_yield = true;
			const u32 step = (1u + ex_op_extra_words(op)) * 4u;
			if (off + step > fn->code_size) break;
			off += step;
		}
	}

	jit_buf buf = { NULL, 0, 0, false };
	emit_trampoline(&buf);
	const u32 trampoline_end = buf.size;
	jit_call_list calls = { NULL, 0, 0, false };
	u32* entry_offs = (u32*)malloc(sizeof(u32) * (fn_count ? fn_count : 1u));
	u32* fast_offs = (u32*)malloc(sizeof(u32) * (fn_count ? fn_count : 1u));
	if (!entry_offs || !fast_offs) {
		free(buf.data); free(can_jit); free(entry_offs); free(fast_offs);
		return false;
	}

	u32 compiled = 0u;
	bool ok = true;
	for (;;) {
		// Fixed-point transitive eligibility over direct calls (guarantees no JIT -> VM direct call)
		bool changed = true;
		while (changed) {
			changed = false;
			for (u32 i = 1u; i < fn_count; ++i) {
				if (!can_jit[i]) continue;
				const ex_function_bc* fn = &bc->functions[i];
				for (u32 off = 0u; off < fn->code_size; ) {
					const u32 insn = rd_u32(fn->code + off);
					const ex_op op = EX_DEC_OP(insn);
					const u32 step = (1u + ex_op_extra_words(op)) * 4u;
					if (off + step > fn->code_size) { can_jit[i] = 0u; changed = true; break; }
					if (op == EX_OP_CALL_DIRECT_S || op == EX_OP_CALL_DIRECT) {
						const u32 callee = (op == EX_OP_CALL_DIRECT_S) ? EX_DEC_U16(insn) : rd_u32(fn->code + off + 4u);
						if (callee == 0u || callee >= fn_count || !can_jit[callee]) {
							can_jit[i] = 0u; changed = true; break;
						}
					}
					off += step;
				}
			}
		}

		buf.size = trampoline_end;
		calls.count = 0u;
		compiled = 0u;
		for (u32 i = 0u; i < fn_count; ++i) { entry_offs[i] = EX_AOT_NO_FUNC; fast_offs[i] = EX_AOT_NO_FUNC; }

		bool any_failed = false;
		for (u32 i = 1u; i < fn_count && !buf.oom && !calls.oom; ++i) {
			if (!can_jit[i]) continue;
			const u32 saved_size = buf.size, saved_calls = calls.count;
			u32 e_off = 0, f_off = 0;
			if (jit_compile_function(&buf, &calls, bc, i, !module_has_yield, &e_off, &f_off)) {
				entry_offs[i] = e_off;
				fast_offs[i] = f_off;
				++compiled;
			} else {
				buf.size = saved_size;
				calls.count = saved_calls;
				can_jit[i] = 0u;
				any_failed = true;
			}
		}
		if (buf.oom || calls.oom) { ok = false; break; }
		if (!any_failed) break;
		// Check if any compiled caller referenced a function that just failed; if not, no retry needed.
		bool broken_call = false;
		for (u32 i = 0u; i < calls.count; ++i) {
			if (fast_offs[calls.data[i].callee_idx] == EX_AOT_NO_FUNC) { broken_call = true; break; }
		}
		if (!broken_call) break;
	}

	ok = ok && !buf.oom && !calls.oom && (compiled > 0u || allow_empty);
	for (u32 i = 0u; ok && i < calls.count; ++i) {
		const u32 callee = calls.data[i].callee_idx;
		if (callee >= fn_count || fast_offs[callee] == EX_AOT_NO_FUNC) { ok = false; break; }
		patch_rel32(&buf, calls.data[i].patch_pos, fast_offs[callee]);
	}

	free(calls.data);
	free(can_jit);
	if (!ok) {
		free(buf.data); free(entry_offs); free(fast_offs);
		return false;
	}
	*out_code = buf.data;
	*out_code_size = buf.size;
	*out_entry_offs = entry_offs;
	*out_fast_offs = fast_offs;
	*out_compiled = compiled;
	return true;
}

ex_jit_state* ex_jit_compile_runtime(ex_runtime* runtime) {
	if (!runtime || !runtime->bytecode || runtime->bytecode->function_count <= 1u) return NULL;
	const ex_bytecode* bc = runtime->bytecode;
	const u32 fn_count = bc->function_count;

	u8* code_data = NULL;
	u32 code_size = 0u, compiled = 0u;
	u32* entry_offs = NULL;
	u32* fast_offs = NULL;
	if (!ex_jit_compile_pic(bc, false, &code_data, &code_size, &entry_offs, &fast_offs, &compiled)) return NULL;

	ex_jit_state* jit = NULL;
	void* exec_mem = ex_platform_alloc_exec(code_size);
	if (exec_mem) {
		memcpy(exec_mem, code_data, code_size);
		if (ex_platform_protect_exec(exec_mem, code_size)) {
			jit = (ex_jit_state*)jit_alloc(runtime->host, sizeof(ex_jit_state), sizeof(void*));
			if (jit) {
				memset(jit, 0, sizeof(ex_jit_state));
				jit->code_buf = exec_mem;
				jit->code_size = code_size;
				jit->owns_code = true;
				jit->trampoline = (ex_jit_trampoline_fn)exec_mem;
				jit->function_count = fn_count;
				jit->compiled_count = compiled;
				ex_jit_init_helpers(&jit->helpers);
				jit->entries = (void**)jit_alloc(runtime->host, sizeof(void*) * fn_count, sizeof(void*));
				jit->fast_entries = (void**)jit_alloc(runtime->host, sizeof(void*) * fn_count, sizeof(void*));
				jit->frame_sizes = (u32*)jit_alloc(runtime->host, sizeof(u32) * fn_count, sizeof(u32));
				if (jit->entries && jit->fast_entries && jit->frame_sizes) {
					memset(jit->entries, 0, sizeof(void*) * fn_count);
					memset(jit->fast_entries, 0, sizeof(void*) * fn_count);
					for (u32 i = 0u; i < fn_count; ++i) {
						jit->frame_sizes[i] = bc->functions[i].frame_size;
						if (i > 0u && entry_offs[i] != EX_AOT_NO_FUNC) {
							jit->entries[i] = (u8*)exec_mem + entry_offs[i];
							jit->fast_entries[i] = (u8*)exec_mem + fast_offs[i];
						}
					}
				} else {
					ex_jit_destroy(jit, runtime->host);
					jit = NULL;
				}
			} else {
				ex_platform_free_exec(exec_mem, code_size);
			}
		} else {
			ex_platform_free_exec(exec_mem, code_size);
		}
	}

	if (getenv("EVOX_JIT_STATS")) {
		fprintf(stderr, "[JIT] compiled %u/%u functions (%u bytes)\n", compiled, fn_count - 1u, code_size);
	}
	free(code_data);
	free(entry_offs);
	free(fast_offs);
	return jit;
}

ex_jit_state* ex_jit_attach_aot(ex_runtime* runtime, const ex_aot_module* mod) {
	if (!runtime || !runtime->bytecode || !mod) return NULL;
	const ex_bytecode* bc = runtime->bytecode;
	if (mod->abi_version != EX_AOT_ABI_VERSION) return NULL;
	if (mod->function_count != bc->function_count) return NULL;
	if (mod->bytecode_hash != ex_jit_bytecode_hash(bc)) return NULL;
	if (!mod->code_base || mod->code_size == 0u || mod->trampoline_offset >= mod->code_size) return NULL;
	if (!mod->entry_offsets || !mod->fast_entry_offsets) return NULL;

	const u32 fn_count = bc->function_count;
	ex_jit_state* jit = (ex_jit_state*)jit_alloc(runtime->host, sizeof(ex_jit_state), sizeof(void*));
	if (!jit) return NULL;
	memset(jit, 0, sizeof(ex_jit_state));
	jit->code_buf = (void*)mod->code_base;
	jit->code_size = mod->code_size;
	jit->owns_code = false;
	jit->trampoline = (ex_jit_trampoline_fn)(mod->code_base + mod->trampoline_offset);
	jit->function_count = fn_count;
	ex_jit_init_helpers(&jit->helpers);
	jit->entries = (void**)jit_alloc(runtime->host, sizeof(void*) * fn_count, sizeof(void*));
	jit->fast_entries = (void**)jit_alloc(runtime->host, sizeof(void*) * fn_count, sizeof(void*));
	jit->frame_sizes = (u32*)jit_alloc(runtime->host, sizeof(u32) * fn_count, sizeof(u32));
	if (!jit->entries || !jit->fast_entries || !jit->frame_sizes) {
		ex_jit_destroy(jit, runtime->host);
		return NULL;
	}
	memset(jit->entries, 0, sizeof(void*) * fn_count);
	memset(jit->fast_entries, 0, sizeof(void*) * fn_count);
	u32 compiled = 0u;
	for (u32 i = 0u; i < fn_count; ++i) {
		jit->frame_sizes[i] = bc->functions[i].frame_size;
		if (i > 0u && mod->entry_offsets[i] != EX_AOT_NO_FUNC) {
			if (mod->entry_offsets[i] >= mod->code_size || mod->fast_entry_offsets[i] >= mod->code_size) {
				ex_jit_destroy(jit, runtime->host);
				return NULL;
			}
			jit->entries[i] = (void*)(mod->code_base + mod->entry_offsets[i]);
			jit->fast_entries[i] = (void*)(mod->code_base + mod->fast_entry_offsets[i]);
			++compiled;
		}
	}
	jit->compiled_count = compiled;
	if (getenv("EVOX_JIT_STATS")) {
		fprintf(stderr, "[AOT] attached %u/%u functions (%u bytes)\n", compiled, fn_count - 1u, mod->code_size);
	}
	return jit;
}

bool ex_runtime_attach_aot(ex_runtime* runtime, const ex_aot_module* mod) {
	if (!runtime || !mod) return false;
	ex_jit_state* aot = ex_jit_attach_aot(runtime, mod);
	if (!aot) return false;
	if (runtime->jit) ex_jit_destroy(runtime->jit, runtime->host);
	runtime->jit = aot;
	return true;
}

#endif
