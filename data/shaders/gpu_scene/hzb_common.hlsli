#ifndef HZB_COMMON_HLSLI
#define HZB_COMMON_HLSLI

// Shared HZB sphere occlusion culling helpers used by cluster_cull.hlsl and voxel_bricks.hlsl (expects common.hlsli included first).
// The pyramid has no level 0 (hzb.hlsl): its first level is half of the size of the depth buffer, so clusters/bricks whose rectangle
// is 4 pixels or smaller are tested at level 1 (a texel is 2 x 2 pixels).
#define HZB_MIN_MIP 1
#define HZB_MIP_OFFSET 2

// True if everything that covers the rectangle [mn, mx] (in uv) of the pyramid is nearer than `nearest` (reversed depth, larger is nearer), see isOccludedClip
bool isOccludedRect(float2 mn, float2 mx, float nearest, uint hzb_tex, float2 hzb_size, uint hzb_mips, bool coarse_first) {
	const float2 size_px = (mx - mn) * hzb_size;
	const float size_log = ceil(log2(max(max(size_px.x, size_px.y), 1.0)));
	Texture2D<float4> hzb = bindless_textures[hzb_tex];

	// First the level where a texel is at least as large as the rectangle, it covers 2 x 2 texels at most: 4 loads. A texel of a coarser level has the farthest depth
	// of the texels under it, so if the sphere is behind them, it is behind the texels of the finer level too, which is the test below: the result is the same,
	// most of the hidden spheres are decided with fewer loads.
	const uint coarse_mip = min((uint)max(size_log, HZB_MIN_MIP), hzb_mips - 1);
	// Then the level where the rectangle covers 2 to 4 texels in a row (at most 5), avoiding coarse-mip over-conservatism.
	const uint mip = min((uint)max(size_log - HZB_MIP_OFFSET, HZB_MIN_MIP), hzb_mips - 1);
	if (coarse_first && coarse_mip > mip) {
		const int2 coarse_size = max(int2(hzb_size) >> coarse_mip, 1);
		const int2 c0 = min(int2(mn * hzb_size) >> coarse_mip, coarse_size - 1);
		const int2 c1 = min(int2(mx * hzb_size) >> coarse_mip, coarse_size - 1);
		// more than 2 texels in a row only at the last level, then the test below decides
		if (all(c1 - c0 <= 1)) {
			const int coarse_level = coarse_mip - HZB_MIN_MIP;
			const float a = hzb.Load(int3(c0.x, c0.y, coarse_level)).r;
			const float b = hzb.Load(int3(c1.x, c0.y, coarse_level)).r;
			const float c = hzb.Load(int3(c0.x, c1.y, coarse_level)).r;
			const float d = hzb.Load(int3(c1.x, c1.y, coarse_level)).r;
			if (min(min(a, b), min(c, d)) > nearest * 1.0005 + 1e-6) return true;
		}
	}

	const int2 mip_size = max(int2(hzb_size) >> mip, 1);
	// A texel covers pixels [i << mip, (i + 1) << mip), so derive texel coords from pixel coords directly.
	const int2 t0 = min(int2(mn * hzb_size) >> mip, mip_size - 1);
	const int2 t1 = min(int2(mx * hzb_size) >> mip, mip_size - 1);
	float farthest = 1e30;
	const int2 count = t1 - t0 + 1;
	const int hzb_level = mip - HZB_MIN_MIP;
	if (count.x <= 5 && count.y <= 5) {
		// the usual footprint: the loads do not depend on each other, so they are all issued before the first result is needed (a loop with a
		// different trip count in each lane does them one after another)
		[unroll] for (int y = 0; y < 5; ++y) {
			[unroll] for (int x = 0; x < 5; ++x) {
				if (x < count.x && y < count.y) farthest = min(farthest, hzb.Load(int3(t0.x + x, t0.y + y, hzb_level)).r);
			}
		}
	}
	else {
		for (int y = t0.y; y <= t1.y; ++y) {
			for (int x = t0.x; x <= t1.x; ++x) {
				farthest = min(farthest, hzb.Load(int3(x, y, hzb_level)).r);
			}
		}
	}
	// Margin for rounding and 24-bit depth buffer precision
	return farthest > nearest * 1.0005 + 1e-6;
}

// True if the projected sphere (with precomputed clip position and row_scale = float2(length(vp[0].xyz), length(vp[1].xyz)) * radius)
// is certainly behind what `hzb_tex` has: every pixel it can cover has a nearer depth than the nearest point of the sphere.
// `coarse_first`: test a coarse level first (the result is the same), it pays off where most of the tested spheres are hidden; the voxel bricks, which are
// mostly visible, measured 5-10% slower with it, the clusters of a dense forest 25% faster.
bool isOccludedClip(float4 clip, float radius, float2 row_scale, uint hzb_tex, float2 hzb_size, uint hzb_mips, bool coarse_first = true) {
	const float w_near = clip.w - radius;
	if (w_near <= 1e-4) return false; // may touch the near plane
	const float w_far = clip.w + radius;
	const float2 n_max = clip.xy + row_scale;
	const float2 n_min = clip.xy - row_scale;
	const float2 ndc_max = n_max / float2(n_max.x > 0 ? w_near : w_far, n_max.y > 0 ? w_near : w_far);
	const float2 ndc_min = n_min / float2(n_min.x < 0 ? w_near : w_far, n_min.y < 0 ? w_near : w_far);
	// reversed depth: larger is nearer
	const float nearest = clip.z / w_near;
	const float2 uv_a = toScreenUV(ndc_min * 0.5 + 0.5);
	const float2 uv_b = toScreenUV(ndc_max * 0.5 + 0.5);
	const float2 mn = saturate(min(uv_a, uv_b));
	const float2 mx = saturate(max(uv_a, uv_b));

	return isOccludedRect(mn, mx, nearest, hzb_tex, hzb_size, hzb_mips, coarse_first);
}

struct HZBUniforms {
	float4 prev_vp[4];
	float4 cur_vp[4];
	float4 prev_delta;
	uint mode;
	uint prev;
	uint cur;
	uint mips;
	float2 size;
	uint2 pad;
};

float4 projectRowPoint(float4 vp[4], float3 p) {
	const float4 p4 = float4(p, 1.0);
	return float4(dot(vp[0], p4), dot(vp[1], p4), dot(vp[2], p4), dot(vp[3], p4));
}

float4 projectRowVector(float4 vp[4], float3 v) {
	return float4(dot(vp[0].xyz, v), dot(vp[1].xyz, v), dot(vp[2].xyz, v), dot(vp[3].xyz, v));
}

void projectRowBox(float4 vp[4], float3 origin, float3 vx, float3 vy, float3 vz, out float4 c0, out float4 cx, out float4 cy, out float4 cz) {
	c0 = projectRowPoint(vp, origin);
	cx = projectRowVector(vp, vx);
	cy = projectRowVector(vp, vy);
	cz = projectRowVector(vp, vz);
}

bool isOccludedSphere(float3 center, float radius, float4 vp[4], uint hzb_tex, float2 hzb_size, uint hzb_mips, bool coarse_first) {
	const float4 clip = projectRowPoint(vp, center);
	const float2 row_scale = float2(length(vp[0].xyz), length(vp[1].xyz)) * radius;
	return isOccludedClip(clip, radius, row_scale, hzb_tex, hzb_size, hzb_mips, coarse_first);
}

bool isOccludedHZB(HZBUniforms hzb, float3 center, float radius, bool previous, bool coarse_first = true) {
	if (previous) return isOccludedSphere(center + hzb.prev_delta.xyz, radius, hzb.prev_vp, hzb.prev, hzb.size, hzb.mips, coarse_first);
	return isOccludedSphere(center, radius, hzb.cur_vp, hzb.cur, hzb.size, hzb.mips, coarse_first);
}

#endif
