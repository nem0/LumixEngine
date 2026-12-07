#include "engine/shaders/common/common.hlsli"
#include "engine/shaders/gpu_scene/scene_layout.hlsli"
#include "engine/shaders/gpu_scene/hzb_common.hlsli"

// GPU culling and compaction of decals and curve decals (see PipelineImpl::renderDecals).
//   CLEAR: initializes DrawIndexedIndirect args (0, 36, 0, 0, 0, 0) for each (group, side) slot.
//   CULL:  frustum + current-frame HZB culls each decal, splits by near-plane intersection
//          (side 0: CULL_BACK + depth test, side 1: CULL_FRONT without depth test),
//          and compacts visible decals into 52-byte (Decal) or 68-byte (CurveDecal) instance data.
// Uses register(b5) so UniformBuffer::DRAWCALL (b4, u_gbuffer_depth bound by geom.evox) stays intact.

struct UniformData {
	float4 planes[6];
	int3 cam_p;
	uint decal_count;
	float3 cam_frac;
	uint slot_count;			// group_count * 2
	BufferHandle decals;		// GPUDecal[decal_count], stride 80
	BufferHandle out_offsets;	// uint[slot_count], byte offset in out_buf for each (group, side)
	uint out_offsets_byte_offset;
	RWBufferHandle commands;	// DrawIndexedIndirect[slot_count], stride 24
	RWBufferHandle out_buf;		// compacted DecalData (52 B) / CurveDecalData (68 B)
	float3 cull_offset;			// cp.pos - cull_cp.pos (non-zero when cluster camera is frozen)
	HZBUniforms hzb;
};
ConstantBuffer<UniformData> u : register(b5);

static const uint GPU_DECAL_STRIDE = 80;
static const uint DRAW_CMD_STRIDE = 24;
static const float SQRT3 = 1.7320508;

#ifdef CLEAR

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
	const uint slot = id.x;
	if (slot >= u.slot_count) return;
	RWByteAddressBuffer cmds = bindless_rw_buffers[u.commands];
	const uint at = slot * DRAW_CMD_STRIDE;
	cmds.Store4(at, uint4(0, 36, 0, 0));
	cmds.Store2(at + 16, uint2(0, 0));
}

#else

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
	const uint idx = id.x;
	if (idx >= u.decal_count) return;

	ByteAddressBuffer decals = bindless_buffers[u.decals];
	const uint base = idx * GPU_DECAL_STRIDE;
	const uint4 w0 = decals.Load4(base + 0);	// int3 p, float radius
	const uint4 w1 = decals.Load4(base + 16);	// float4 rot
	const uint4 w2 = decals.Load4(base + 32);	// float3 half_extents, uint group_and_curve
	const uint4 w3 = decals.Load4(base + 48);	// float2 uv_scale, uint material_index, uint pad
	const uint4 w4 = decals.Load4(base + 64);	// float4 bezier

	const int3 p = asint(w0.xyz);
	const float radius = asfloat(w0.w);
	const float3 pos_ws = float3(p - u.cam_p) * SCENE_POS_UNIT - u.cam_frac;
	const float3 pos_cull = pos_ws + u.cull_offset;

	if (!insideFrustum(u.planes, pos_cull, radius)) return;

	const float3 half_extents = asfloat(w2.xyz);
	const float max_ext = max(half_extents.x, max(half_extents.y, half_extents.z));
	const bool intersecting = abs(dot(u.planes[0].xyz, pos_cull) + u.planes[0].w) < max_ext * SQRT3;

	if (!intersecting && u.hzb.mode == 2) {
		if (isOccludedHZB(u.hzb, pos_cull, radius, false)) return;
	}

	const uint group = w2.w & 0x7fffFFffu;
	const bool is_curve = (w2.w & 0x80000000u) != 0;
	const uint slot = group * 2 + (intersecting ? 1 : 0);

	uint local_idx;
	bindless_rw_buffers[u.commands].InterlockedAdd(slot * DRAW_CMD_STRIDE + 8, 1, local_idx);

	const uint out_base = bindless_buffers[u.out_offsets].Load(u.out_offsets_byte_offset + slot * 4);
	const uint stride = is_curve ? 68 : 52;
	const uint dst = out_base + local_idx * stride;

	RWByteAddressBuffer out_buf = bindless_rw_buffers[u.out_buf];
	out_buf.Store3(dst + 0, asuint(pos_ws));
	out_buf.Store4(dst + 12, w1);				// rot
	out_buf.Store3(dst + 28, w2.xyz);			// half_extents
	out_buf.Store2(dst + 40, w3.xy);			// uv_scale
	if (is_curve) {
		out_buf.Store4(dst + 48, w4);			// bezier
		out_buf.Store(dst + 64, w3.z);			// material_index
	}
	else {
		out_buf.Store(dst + 48, w3.z);			// material_index
	}
}

#endif
