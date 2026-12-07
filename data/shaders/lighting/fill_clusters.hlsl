#include "engine/shaders/common/common.hlsli"

// Builds the 3D light & probe cluster grid on the GPU (see PipelineImpl::fillClusters).
//   CLEAR: resets the atomic map append counter to 0 (dispatch 1, 1, 1).
//   FILL:  1 thread per cluster (x, y, z); tests lights, env probes and reflection probes against the
//          cluster's 6 bounding planes and appends matching indices into b_cluster_map.

struct UniformData {
	float4 frustum_points[8];
	float4 cam_dir;				// xyz: normalized camera forward
	uint3 grid_size;			// (tiles_x, tiles_y, 16)
	uint map_capacity;			// max int entries in maps_buf
	uint lights_count;
	uint env_probes_count;
	uint refl_probes_count;
	uint counter_buf;			// RWByteAddressBuffer (1 uint)
	uint lights_buf;			// ByteAddressBuffer (Light[], stride 64)
	uint env_probes_buf;		// ByteAddressBuffer (EnvProbe[], stride 208)
	uint refl_probes_buf;		// ByteAddressBuffer (ReflectionProbe[], stride 48)
	uint clusters_buf;			// RWByteAddressBuffer (Cluster[], stride 16)
	uint maps_buf;				// RWByteAddressBuffer (int[], stride 4)
	uint3 pad;
};
ConstantBuffer<UniformData> u : register(b4);

static const uint LIGHT_STRIDE = 64;
static const uint ENV_PROBE_STRIDE = 208;
static const uint REFL_PROBE_STRIDE = 48;
static const uint MAX_LOCAL_LIGHTS = 64;
static const uint MAX_LOCAL_ENV_PROBES = 16;
static const uint MAX_LOCAL_REFL_PROBES = 16;

float4 makePlane(float3 n, float3 p) {
	return float4(n, -dot(n, p));
}

float4 makeXPlane(uint i) {
	const float t = float(i) / float(u.grid_size.x);
	const float3 a = lerp(u.frustum_points[1].xyz, u.frustum_points[0].xyz, t);
	const float3 b = lerp(u.frustum_points[2].xyz, u.frustum_points[3].xyz, t);
	const float3 c = lerp(u.frustum_points[5].xyz, u.frustum_points[4].xyz, t);
	return makePlane(normalize(cross(b - a, c - a)), a);
}

float4 makeYPlane(uint i) {
	const float t = float(i) / float(u.grid_size.y);
	const float3 a = lerp(u.frustum_points[0].xyz, u.frustum_points[3].xyz, t);
	const float3 b = lerp(u.frustum_points[1].xyz, u.frustum_points[2].xyz, t);
	const float3 c = lerp(u.frustum_points[4].xyz, u.frustum_points[7].xyz, t);
	return makePlane(normalize(cross(b - a, c - a)), a);
}

float4 makeZPlane(uint i) {
	const float znear = 0.1;
	const float zfar = 10000.0;
	const float z = znear * pow(zfar / znear, float(i) / float(u.grid_size.z));
	return float4(u.cam_dir.xyz, -z);
}

bool intersectsCluster(float3 p, float r, float4 px0, float4 px1, float4 py0, float4 py1, float4 pz0, float4 pz1) {
	return dot(px0.xyz, p) + px0.w >= -r && dot(px1.xyz, p) + px1.w <= r
		&& dot(py0.xyz, p) + py0.w >= -r && dot(py1.xyz, p) + py1.w <= r
		&& dot(pz0.xyz, p) + pz0.w >= -r && dot(pz1.xyz, p) + pz1.w <= r;
}

#ifdef CLEAR

[numthreads(1, 1, 1)]
void main() {
	bindless_rw_buffers[u.counter_buf].Store(0, 0);
}

#else

[numthreads(4, 4, 4)]
void main(uint3 id : SV_DispatchThreadID) {
	if (any(id >= u.grid_size)) return;

	const float4 px0 = makeXPlane(id.x);
	const float4 px1 = makeXPlane(id.x + 1);
	const float4 py0 = makeYPlane(id.y);
	const float4 py1 = makeYPlane(id.y + 1);
	const float4 pz0 = makeZPlane(id.z);
	const float4 pz1 = makeZPlane(id.z + 1);

	uint local_lights[MAX_LOCAL_LIGHTS];
	uint local_env[MAX_LOCAL_ENV_PROBES];
	uint local_refl[MAX_LOCAL_REFL_PROBES];
	uint lc = 0;
	uint ec = 0;
	uint rc = 0;

	if (u.lights_count > 0) {
		ByteAddressBuffer lights = bindless_buffers[u.lights_buf];
		for (uint i = 0; i < u.lights_count; ++i) {
			const uint4 pr = lights.Load4(i * LIGHT_STRIDE);
			const float3 p = fromFixedPos(asint(pr.xyz));
			if (intersectsCluster(p, asfloat(pr.w), px0, px1, py0, py1, pz0, pz1)) {
				if (lc < MAX_LOCAL_LIGHTS) local_lights[lc++] = i;
			}
		}
	}

	if (u.env_probes_count > 0) {
		ByteAddressBuffer probes = bindless_buffers[u.env_probes_buf];
		for (uint i = 0; i < u.env_probes_count; ++i) {
			const float3 p = fromFixedPos(asint(probes.Load3(i * ENV_PROBE_STRIDE)));
			const float3 outer_range = asfloat(probes.Load3(i * ENV_PROBE_STRIDE + 48));
			if (intersectsCluster(p, length(outer_range), px0, px1, py0, py1, pz0, pz1)) {
				if (ec < MAX_LOCAL_ENV_PROBES) local_env[ec++] = i;
			}
		}
	}

	if (u.refl_probes_count > 0) {
		ByteAddressBuffer probes = bindless_buffers[u.refl_probes_buf];
		for (uint i = 0; i < u.refl_probes_count; ++i) {
			const float3 p = fromFixedPos(asint(probes.Load3(i * REFL_PROBE_STRIDE)));
			const float3 half_extents = asfloat(probes.Load3(i * REFL_PROBE_STRIDE + 32));
			if (intersectsCluster(p, length(half_extents), px0, px1, py0, py1, pz0, pz1)) {
				if (rc < MAX_LOCAL_REFL_PROBES) local_refl[rc++] = i;
			}
		}
	}

	const uint total = lc + ec + rc;
	uint offset = 0;
	if (total > 0) {
		bindless_rw_buffers[u.counter_buf].InterlockedAdd(0, total, offset);
		if (offset + total <= u.map_capacity) {
			RWByteAddressBuffer maps = bindless_rw_buffers[u.maps_buf];
			uint dst = offset;
			for (uint i = 0; i < lc; ++i) maps.Store((dst++) * 4, local_lights[i]);
			for (uint i = 0; i < ec; ++i) maps.Store((dst++) * 4, local_env[i]);
			for (uint i = 0; i < rc; ++i) maps.Store((dst++) * 4, local_refl[i]);
		}
		else {
			offset = 0;
			lc = 0;
			ec = 0;
			rc = 0;
		}
	}

	const uint cluster_idx = id.x + id.y * u.grid_size.x + id.z * u.grid_size.x * u.grid_size.y;
	bindless_rw_buffers[u.clusters_buf].Store4(cluster_idx * 16, uint4(offset, lc, ec, rc));
}

#endif
