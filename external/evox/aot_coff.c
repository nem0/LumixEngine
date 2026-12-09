// Windows x64 COFF (.obj) Emitter for Shipping AOT DLLs / Standalone EXEs.
// Separated from jit_x64.c to keep the JIT backend focused on code generation.

#include "jit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32) || !(defined(_M_X64) || defined(__x86_64__))

bool ex_jit_emit_coff_obj(const ex_bytecode* bc, const char* out_path, const char* symbol_name) {
	(void)bc; (void)out_path; (void)symbol_name;
	return false;
}

#else

typedef char ex_aot_module_size_check[sizeof(ex_aot_module) == 64u ? 1 : -1];

typedef struct coff_buf {
	u8* data;
	u32 size;
	u32 cap;
	bool oom;
} coff_buf;

static void coff_reserve(coff_buf* b, u32 extra) {
	if (b->oom || b->size + extra <= b->cap) return;
	u32 ncap = b->cap ? b->cap * 2u : 4096u;
	while (ncap < b->size + extra) ncap *= 2u;
	u8* nd = (u8*)realloc(b->data, ncap);
	if (!nd) { b->oom = true; return; }
	b->data = nd;
	b->cap = ncap;
}

static void coff_wr_u8(coff_buf* b, u8 v)   { coff_reserve(b, 1u); if (!b->oom) b->data[b->size++] = v; }
static void coff_wr_u16(coff_buf* b, u16 v) { coff_wr_u8(b, (u8)(v & 0xffu)); coff_wr_u8(b, (u8)((v >> 8) & 0xffu)); }
static void coff_wr_u32(coff_buf* b, u32 v) { coff_reserve(b, 4u); if (!b->oom) { memcpy(b->data + b->size, &v, 4u); b->size += 4u; } }
static void coff_wr_u64(coff_buf* b, u64 v) { coff_reserve(b, 8u); if (!b->oom) { memcpy(b->data + b->size, &v, 8u); b->size += 8u; } }

static void coff_wr_bytes(coff_buf* b, const void* p, u32 n) {
	if (!n || b->oom) return;
	coff_reserve(b, n);
	if (!b->oom) { memcpy(b->data + b->size, p, n); b->size += n; }
}

static void coff_wr_zeros(coff_buf* b, u32 n) {
	if (!n || b->oom) return;
	coff_reserve(b, n);
	if (!b->oom) { memset(b->data + b->size, 0, n); b->size += n; }
}

static void coff_bc_write_cb(void* userdata, const void* data, u64 size) {
	coff_buf* b = (coff_buf*)userdata;
	if (size > 0xffffffffull) { b->oom = true; return; }
	coff_wr_bytes(b, data, (u32)size);
}

static u32 coff_strtab_add(coff_buf* strtab, const char* s) {
	const u32 off = strtab->size;
	coff_wr_bytes(strtab, s, (u32)strlen(s) + 1u);
	return off;
}

static void coff_emit_sym(
	coff_buf* syms, coff_buf* strtab, const char* name,
	u32 value, i16 section_num, u16 type, u8 storage_class
) {
	const size_t len = strlen(name);
	if (len <= 8u) {
		char short_name[8] = {0};
		memcpy(short_name, name, len);
		coff_wr_bytes(syms, short_name, 8u);
	} else {
		const u32 off = coff_strtab_add(strtab, name);
		coff_wr_u32(syms, 0u);
		coff_wr_u32(syms, off);
	}
	coff_wr_u32(syms, value);
	coff_wr_u16(syms, (u16)section_num);
	coff_wr_u16(syms, type);
	coff_wr_u8(syms, storage_class);
	coff_wr_u8(syms, 0u); // NumberOfAuxSymbols
}

bool ex_jit_emit_coff_obj(const ex_bytecode* bc, const char* out_path, const char* symbol_name) {
	if (!bc || !out_path) return false;
	if (!symbol_name || !symbol_name[0]) symbol_name = "ex_aot_image";

	u8* code_data = NULL;
	u32 code_size = 0u, compiled = 0u;
	u32* entry_offs = NULL;
	u32* fast_offs = NULL;
	if (!ex_jit_compile_pic(bc, true, &code_data, &code_size, &entry_offs, &fast_offs, &compiled)) return false;

	const u32 fn_count = bc->function_count;
	const u64 bc_hash = ex_jit_bytecode_hash(bc);

	coff_buf bc_blob = { NULL, 0, 0, false };
	if (ex_bytecode_save(bc, &coff_bc_write_cb, &bc_blob) != EX_RESULT_OK || bc_blob.oom) {
		free(bc_blob.data); free(code_data); free(entry_offs); free(fast_offs);
		return false;
	}

	const u64 entries_off = 64ull;
	const u64 fast_off = 64ull + (u64)fn_count * 4ull;
	const u64 bc_off = (64ull + (u64)fn_count * 8ull + 7ull) & ~7ull;
	coff_buf rdata = { NULL, 0, 0, false };
	coff_wr_u32(&rdata, EX_AOT_ABI_VERSION);
	coff_wr_u32(&rdata, fn_count);
	coff_wr_u64(&rdata, bc_hash);
	coff_wr_u64(&rdata, 0ull);         // code_base (reloc -> .text + 0)
	coff_wr_u32(&rdata, code_size);
	coff_wr_u32(&rdata, 0u);           // trampoline_offset
	coff_wr_u64(&rdata, entries_off);  // entry_offsets (reloc -> .rdata + 64)
	coff_wr_u64(&rdata, fast_off);     // fast_entry_offsets (reloc -> .rdata + 64 + 4*N)
	coff_wr_u64(&rdata, bc_off);       // bytecode_data (reloc -> .rdata + bc_off)
	coff_wr_u32(&rdata, bc_blob.size);
	coff_wr_u32(&rdata, 0u);
	coff_wr_bytes(&rdata, entry_offs, fn_count * 4u);
	coff_wr_bytes(&rdata, fast_offs, fn_count * 4u);
	coff_wr_zeros(&rdata, (u32)(bc_off - (u64)rdata.size));
	coff_wr_bytes(&rdata, bc_blob.data, bc_blob.size);
	free(bc_blob.data);

	coff_buf syms = { NULL, 0, 0, false };
	coff_buf strtab = { NULL, 0, 0, false };
	coff_wr_u32(&strtab, 0u);

	coff_emit_sym(&syms, &strtab, ".text", 0u, 1, 0x00u, 3u);
	coff_emit_sym(&syms, &strtab, ".rdata", 0u, 2, 0x00u, 3u);
	coff_emit_sym(&syms, &strtab, symbol_name, 0u, 2, 0x00u, 2u);
	coff_emit_sym(&syms, &strtab, "ex_aot_trampoline", 0u, 1, 0x20u, 3u);

	for (u32 i = 1u; i < fn_count; ++i) {
		if (entry_offs[i] == EX_AOT_NO_FUNC) continue;
		char sname[128];
		const ex_string_view fn_name = bc->functions[i].name;
		if (fn_name.begin && fn_name.length > 0) {
			u32 pos = 0u;
			const char* pfx = "evox_";
			while (pfx[pos]) { sname[pos] = pfx[pos]; ++pos; }
			for (i64 k = 0; k < fn_name.length && pos < sizeof(sname) - 1u; ++k) {
				const char ch = fn_name.begin[k];
				const bool ok_ch = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
					|| (ch >= '0' && ch <= '9') || ch == '_';
				sname[pos++] = ok_ch ? ch : '_';
			}
			sname[pos] = '\0';
		} else {
			snprintf(sname, sizeof(sname), "evox_fn_%u", i);
		}
		coff_emit_sym(&syms, &strtab, sname, entry_offs[i], 1, 0x20u, 3u);
	}

	const u32 num_syms = syms.size / 18u;
	if (!strtab.oom) memcpy(strtab.data, &strtab.size, 4u);

	const u32 text_off = (20u + 2u * 40u + 15u) & ~15u;
	const u32 rdata_off = (text_off + code_size + 15u) & ~15u;
	const u32 reloc_off = rdata_off + rdata.size;
	const u32 sym_off = reloc_off + 4u * 10u;

	coff_buf obj = { NULL, 0, 0, false };
	// COFF File Header (20 bytes)
	coff_wr_u16(&obj, 0x8664u); // IMAGE_FILE_MACHINE_AMD64
	coff_wr_u16(&obj, 2u);      // NumberOfSections
	coff_wr_u32(&obj, 0u);      // TimeDateStamp
	coff_wr_u32(&obj, sym_off);
	coff_wr_u32(&obj, num_syms);
	coff_wr_u16(&obj, 0u);      // SizeOfOptionalHeader
	coff_wr_u16(&obj, 0u);      // Characteristics

	// Section 1: .text
	coff_wr_bytes(&obj, ".text\0\0\0", 8u);
	coff_wr_u32(&obj, 0u); coff_wr_u32(&obj, 0u);
	coff_wr_u32(&obj, code_size); coff_wr_u32(&obj, text_off);
	coff_wr_u32(&obj, 0u); coff_wr_u32(&obj, 0u);
	coff_wr_u16(&obj, 0u); coff_wr_u16(&obj, 0u);
	coff_wr_u32(&obj, 0x60500020u); // CNT_CODE | ALIGN_16BYTES | MEM_EXECUTE | MEM_READ

	// Section 2: .rdata
	coff_wr_bytes(&obj, ".rdata\0\0", 8u);
	coff_wr_u32(&obj, 0u); coff_wr_u32(&obj, 0u);
	coff_wr_u32(&obj, rdata.size); coff_wr_u32(&obj, rdata_off);
	coff_wr_u32(&obj, reloc_off); coff_wr_u32(&obj, 0u);
	coff_wr_u16(&obj, 4u); coff_wr_u16(&obj, 0u);
	coff_wr_u32(&obj, 0x40400040u); // CNT_INITIALIZED_DATA | ALIGN_8BYTES | MEM_READ

	coff_wr_zeros(&obj, text_off - obj.size);
	coff_wr_bytes(&obj, code_data, code_size);
	coff_wr_zeros(&obj, rdata_off - obj.size);
	coff_wr_bytes(&obj, rdata.data, rdata.size);

	// .rdata relocations (IMAGE_REL_AMD64_ADDR64 = 0x0001)
	coff_wr_u32(&obj, 16u); coff_wr_u32(&obj, 0u); coff_wr_u16(&obj, 0x0001u);
	coff_wr_u32(&obj, 32u); coff_wr_u32(&obj, 1u); coff_wr_u16(&obj, 0x0001u);
	coff_wr_u32(&obj, 40u); coff_wr_u32(&obj, 1u); coff_wr_u16(&obj, 0x0001u);
	coff_wr_u32(&obj, 48u); coff_wr_u32(&obj, 1u); coff_wr_u16(&obj, 0x0001u);

	coff_wr_bytes(&obj, syms.data, syms.size);
	coff_wr_bytes(&obj, strtab.data, strtab.size);

	bool ok = !rdata.oom && !syms.oom && !strtab.oom && !obj.oom;
	if (ok) {
		FILE* f = fopen(out_path, "wb");
		if (!f) ok = false;
		else { ok = (fwrite(obj.data, 1u, obj.size, f) == obj.size); fclose(f); }
	}

	free(obj.data); free(strtab.data); free(syms.data); free(rdata.data);
	free(code_data); free(entry_offs); free(fast_offs);
	return ok;
}

#endif
