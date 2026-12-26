#include "cluster_builder.h"

#include "core/crt.h"
#include "core/job_system.h"
#include "core/log.h"
#include "core/profiler.h"
#include "core/sort.h"
#include "core/string.h"

#include "meshoptimizer/meshoptimizer.h"

namespace Lumix {

namespace {

// Cluster LOD DAG, voxel, vertex, and page builder (triangle DAG based on meshoptimizer's clusterlod, MIT License, Copyright (c) 2016-2026 Arseny Kapoulkine).

constexpr u32 MAX_CLUSTER_TRIANGLES = 128;
constexpr u32 MIN_CLUSTER_TRIANGLES = MAX_CLUSTER_TRIANGLES / 3;
constexpr u32 PARTITION_SIZE = 16;
constexpr float CLUSTER_SPLIT_FACTOR = 2.0f;
constexpr int OPTIMIZE_CLUSTERS_LEVEL = 1;
constexpr float SIMPLIFY_RATIO = 0.5f;
constexpr float SIMPLIFY_THRESHOLD = 0.85f;
constexpr float SIMPLIFY_ERROR_FACTOR_SLOPPY = 2.0f;
constexpr float UV_STEP = 1.f / 16384.f;
constexpr float QUAT_RANGE = 0.70710678f;
constexpr u32 INVALID_INDEX = 0xffFFffFF;

constexpr u32 VOXEL_BRICKS_PER_CLUSTER = 64;
static_assert(VOXEL_BRICKS_PER_CLUSTER <= 64, "voxel_bricks.hlsl uses 64-bit masks and 6-bit brick indices");
constexpr u32 VOXEL_GROUP_CLUSTERS = 8;			// clusters of a group that is downsampled to the next level
constexpr float VOXEL_MAX_RESOLUTION = 4000.f;	// the voxels of the finest level along the longest side of the mesh, so that bricks are less than 1024 apart
constexpr float VOXEL_HALF_DIAGONAL = 0.8660254f;	// the distance from the center of a voxel to its corner, in voxels: the error of a voxel level

struct DagBounds {
	Vec3 center;
	float radius;
	float error;
};

struct DagCluster {
	u32 index_offset;
	u32 index_count;
	int refined;
	u32 material;
	DagBounds bounds;
};

struct ClusterBuildContext {
	ClusterBuildContext(MeshClusters& out, IAllocator& allocator, const Vec3* positions, bool dilate_borders)
		: out(out)
		, allocator(allocator)
		, positions(positions)
		, dilate_borders(dilate_borders)
		, level_ranges(allocator)
	{}

	MeshClusters& out;
	IAllocator& allocator;
	const Vec3* positions;
	bool dilate_borders;
	Array<u32> level_ranges;	// [first cluster, cluster count] pairs for each emitted level
	int level = -1;
	u32 level_first = 0;
};

template <typename T>
void appendSlice(Array<T>& dst, const T* src, u32 count) {
	if (count == 0) return;
	const u32 offset = dst.size();
	const u32 new_size = offset + count;
	if (new_size > dst.capacity()) {
		dst.reserve(maximum(dst.capacity() < 4 ? 4u : dst.capacity() + dst.capacity() / 2, new_size));
	}
	dst.resize(new_size);
	memcpy(dst.data() + offset, src, count * sizeof(T));
}

u32 packClusterFrame(const Vec3& normal, const Vec3* tangent) {
	Vec3 n = normal;
	const float normal_length = length(n);
	n = normal_length > 0 ? n * (1.f / normal_length) : Vec3(0, 1, 0);

	Vec3 t = tangent ? *tangent : Vec3(0, 0, 0);
	t = t - n * dot(n, t);
	float tangent_length = length(t);
	if (tangent_length < 1e-4f) {
		t = fabsf(n.x) < 0.9f ? cross(n, Vec3(1, 0, 0)) : cross(n, Vec3(0, 1, 0));
		tangent_length = length(t);
	}
	t = t * (1.f / tangent_length);
	const Vec3 b = cross(n, t);

	const float m00 = t.x, m01 = b.x, m02 = n.x;
	const float m10 = t.y, m11 = b.y, m12 = n.y;
	const float m20 = t.z, m21 = b.z, m22 = n.z;
	float q[4];
	const float trace = m00 + m11 + m22;
	if (trace > 0) {
		const float s = sqrtf(trace + 1.f) * 2.f;
		q[3] = 0.25f * s;
		q[0] = (m21 - m12) / s;
		q[1] = (m02 - m20) / s;
		q[2] = (m10 - m01) / s;
	}
	else if (m00 > m11 && m00 > m22) {
		const float s = sqrtf(1.f + m00 - m11 - m22) * 2.f;
		q[3] = (m21 - m12) / s;
		q[0] = 0.25f * s;
		q[1] = (m01 + m10) / s;
		q[2] = (m02 + m20) / s;
	}
	else if (m11 > m22) {
		const float s = sqrtf(1.f + m11 - m00 - m22) * 2.f;
		q[3] = (m02 - m20) / s;
		q[0] = (m01 + m10) / s;
		q[1] = 0.25f * s;
		q[2] = (m12 + m21) / s;
	}
	else {
		const float s = sqrtf(1.f + m22 - m00 - m11) * 2.f;
		q[3] = (m10 - m01) / s;
		q[0] = (m02 + m20) / s;
		q[1] = (m12 + m21) / s;
		q[2] = 0.25f * s;
	}
	const float q_length = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
	for (float& v : q) v /= q_length;

	u32 largest = 0;
	for (u32 i = 1; i < 4; ++i) {
		if (fabsf(q[i]) > fabsf(q[largest])) largest = i;
	}
	const float sign = q[largest] < 0 ? -1.f : 1.f;
	u32 packed = largest << 30;
	u32 shift = 0;
	for (u32 i = 0; i < 4; ++i) {
		if (i == largest) continue;
		const float v = clamp(q[i] * sign / QUAT_RANGE, -1.f, 1.f);
		const i32 iv = (i32)floorf(v * 511.f + 0.5f);
		packed |= (u32(iv) & 0x3ff) << shift;
		shift += 10;
	}
	return packed;
}

DagBounds dagBoundsCompute(const Vec3* positions, u32 vertex_count, const u32* indices, u32 index_count, float error) {
	const meshopt_Bounds b = meshopt_computeClusterBounds(indices, index_count, &positions[0].x, vertex_count, sizeof(Vec3));
	return { Vec3(b.center[0], b.center[1], b.center[2]), b.radius, error };
}

DagBounds dagBoundsMerge(const DagBounds* bounds, u32 count, size_t stride) {
	const meshopt_Bounds merged = meshopt_computeSphereBounds(&bounds[0].center.x, count, stride, &bounds[0].radius, stride);
	float error = 0.f;
	for (u32 i = 0; i < count; ++i) {
		const auto* b = reinterpret_cast<const DagBounds*>(reinterpret_cast<const char*>(bounds) + i * stride);
		error = maximum(error, b->error);
	}
	return { Vec3(merged.center[0], merged.center[1], merged.center[2]), merged.radius, error };
}

void closeClusterLevel(ClusterBuildContext& ctx) {
	if (ctx.level < 0) return;
	const u32 count = ctx.out.clusters.size() - ctx.level_first;
	if (ctx.level == 0) ctx.out.leaf_cluster_count = count;
	ctx.level_ranges.push(ctx.level_first);
	ctx.level_ranges.push(count);
}

u32 beginClusterGroup(ClusterBuildContext& ctx, u32 count, const DagBounds& parent, int group_depth) {
	ASSERT(count <= MeshGroupFile::MAX_CLUSTERS);
	if (group_depth != ctx.level) {
		closeClusterLevel(ctx);
		ctx.level = group_depth;
		ctx.level_first = ctx.out.clusters.size();
	}
	const u32 group_id = ctx.out.groups.size();
	MeshGroupFile group = {};
	group.first_cluster = ctx.out.clusters.size();
	group.cluster_count = count;
	group.parent_center = parent.center;
	group.parent_radius = parent.radius;
	group.parent_error = parent.error;
	ctx.out.groups.push(group);
	return group_id;
}

// ---- Voxel levels ----

struct Voxel {
	u64 key;
	i32 c[3];
	Vec3 normal;
	Vec3 color;
	float ao;
	float weight;
};

struct VoxelCluster {
	u32 first;		// in the voxels of the level
	u32 count;
	DagBounds bounds;
	int refined;
};

struct VoxelLevel {
	explicit VoxelLevel(IAllocator& allocator) : voxels(allocator), clusters(allocator) {}
	Array<Voxel> voxels;			// the voxels of a cluster are consecutive, sorted by key
	Array<VoxelCluster> clusters;	// ordered by the Morton code of their centers, so the neighbours are close
};

struct KeyIndex {
	u64 key;
	u32 index;
};

u64 spreadBits(u64 x) {
	x &= 0xffff;
	x = (x | (x << 32)) & 0x1f00000000ffffull;
	x = (x | (x << 16)) & 0x1f0000ff0000ffull;
	x = (x | (x << 8)) & 0x100f00f00f00f00full;
	x = (x | (x << 4)) & 0x10c30c30c30c30c3ull;
	x = (x | (x << 2)) & 0x1249249249249249ull;
	return x;
}

u64 mortonKey(u32 x, u32 y, u32 z) { return spreadBits(x) | (spreadBits(y) << 1) | (spreadBits(z) << 2); }

u64 voxelKey(i32 x, i32 y, i32 z) {
	const u64 brick = mortonKey(u32(x >> 2), u32(y >> 2), u32(z >> 2));
	return (brick << 6) | u32((x & 3) + (y & 3) * 4 + (z & 3) * 16);
}

// LSD radix sort of the 54 bits that the keys have, stable
template <typename T>
void radixSort(Array<T>& items, Array<T>& tmp) {
	tmp.resize(items.size());
	for (u32 pass = 0; pass < 6; ++pass) {
		const u32 shift = pass * 9;
		u32 counts[513] = {};
		for (const T& i : items) ++counts[((i.key >> shift) & 511) + 1];
		for (u32 i = 0; i < 512; ++i) counts[i + 1] += counts[i];
		for (const T& i : items) tmp[counts[(i.key >> shift) & 511]++] = i;
		items.swap(tmp);
	}
}

void sortAndMergeVoxels(Array<Voxel>& voxels, Array<Voxel>& tmp) {
	if (voxels.empty()) return;
	radixSort(voxels, tmp);
	u32 out = 0;
	for (u32 i = 0; i < (u32)voxels.size(); ++i) {
		if (out > 0 && voxels[out - 1].key == voxels[i].key) {
			Voxel& v = voxels[out - 1];
			v.normal += voxels[i].normal;
			v.color += voxels[i].color;
			v.ao += voxels[i].ao;
			v.weight += voxels[i].weight;
		}
		else {
			voxels[out++] = voxels[i];
		}
	}
	voxels.resize(out);
}

void clampVoxelWeight(Voxel& v) {
	if (v.weight > 1.f) {
		const float s = 1.f / v.weight;
		v.normal = v.normal * s;
		v.color = v.color * s;
		v.ao *= s;
		v.weight = 1.f;
	}
}

void filterVoxelsByCoverage(Array<Voxel>& voxels, float min_coverage) {
	if (voxels.empty()) return;
	u32 best = 0;
	u32 out = 0;
	for (u32 i = 0; i < (u32)voxels.size(); ++i) {
		if (voxels[i].weight > voxels[best].weight) best = i;
		if (voxels[i].weight >= min_coverage) {
			Voxel v = voxels[i];
			clampVoxelWeight(v);
			voxels[out++] = v;
		}
	}
	if (out == 0) {
		Voxel v = voxels[best];
		clampVoxelWeight(v);
		voxels[0] = v;
		out = 1;
	}
	voxels.resize(out);
}

void voxelizeTriangles(Array<Voxel>& out, const Vec3* positions, const Vec3* normals, const u32* colors, const u32* ao_src, const u32* indices, u32 index_count, const Vec3& origin, float size, i32 max_coord) {
	const float inv_size = 1.f / size;
	const float inv_face_area = inv_size * inv_size;
	for (u32 t = 0; t + 2 < index_count; t += 3) {
		const u32 i0 = indices[t], i1 = indices[t + 1], i2 = indices[t + 2];
		const Vec3 p0 = positions[i0], p1 = positions[i1], p2 = positions[i2];
		const Vec3 e1 = p1 - p0, e2 = p2 - p0;
		const Vec3 cross_n = cross(e1, e2);
		const float area = 0.5f * length(cross_n);
		if (area <= 1e-12f) continue;

		Vec3 normal = normals ? normals[i0] + normals[i1] + normals[i2] : cross_n;
		if (dot(normal, normal) < 1e-20f) normal = cross_n;
		if (dot(normal, normal) < 1e-20f) normal = Vec3(0, 1, 0);
		normal = normalize(normal);

		Vec3 color(1, 1, 1);
		float alpha_scale = 1.f;
		if (colors) {
			color = Vec3(0, 0, 0);
			float a_sum = 0.f;
			const u32 tri[3] = { i0, i1, i2 };
			for (u32 i : tri) {
				const u32 c = colors[i];
				color += Vec3(float(c & 0xff), float((c >> 8) & 0xff), float((c >> 16) & 0xff)) * (1.f / 255.f);
				a_sum += float(c >> 24) * (1.f / 255.f);
			}
			color = color * (1.f / 3.f);
			alpha_scale = clamp(a_sum * (1.f / 3.f), 0.1f, 1.f);
		}
		float ao = 1.f;
		if (ao_src) ao = float((ao_src[i0] & 0xff) + (ao_src[i1] & 0xff) + (ao_src[i2] & 0xff)) * (1.f / (3.f * 255.f));

		const float max_edge = maximum(length(e1), maximum(length(e2), length(p2 - p1)));
		const u32 n = clamp((u32)ceilf(max_edge * (2.f * inv_size)), 1u, 64u);
		const float inv_n = 1.f / float(n);
		const float w = (area * alpha_scale * inv_face_area) / float(n * n);
		const Vec3 wn = normal * w;
		const Vec3 wc = color * w;
		const float wao = ao * w;

		auto emit_sample = [&](float u, float v_bary) {
			const Vec3 p = p0 + e1 * u + e2 * v_bary;
			const i32 x = clamp((i32)floorf((p.x - origin.x) * inv_size), 0, max_coord);
			const i32 y = clamp((i32)floorf((p.y - origin.y) * inv_size), 0, max_coord);
			const i32 z = clamp((i32)floorf((p.z - origin.z) * inv_size), 0, max_coord);
			out.push({ voxelKey(x, y, z), { x, y, z }, wn, wc, wao, w });
		};
		for (u32 i = 0; i < n; ++i) {
			for (u32 j = 0; j < n - i; ++j) {
				emit_sample((float(i) + (1.f / 3.f)) * inv_n, (float(j) + (1.f / 3.f)) * inv_n);
				if (i + j + 1 < n) {
					emit_sample((float(i) + (2.f / 3.f)) * inv_n, (float(j) + (2.f / 3.f)) * inv_n);
				}
			}
		}
	}
}

void downsampleVoxels(Array<Voxel>& out, const Voxel* voxels, u32 count, float scale) {
	for (u32 i = 0; i < count; ++i) {
		Voxel v = voxels[i];
		v.c[0] >>= 1; v.c[1] >>= 1; v.c[2] >>= 1;
		v.key = voxelKey(v.c[0], v.c[1], v.c[2]);
		v.normal = v.normal * scale;
		v.color = v.color * scale;
		v.ao *= scale;
		v.weight *= scale;
		out.push(v);
	}
}

void appendVoxelClusters(VoxelLevel& level, const Array<Voxel>& voxels, int refined, const Vec3& origin, float size, float error) {
	u32 begin = 0;
	const u32 count = (u32)voxels.size();
	while (begin < count) {
		u32 end = begin;
		u32 bricks = 0;
		u64 brick = ~0ull;
		while (end < count) {
			const u64 b = voxels[end].key >> 6;
			if (b != brick) {
				if (bricks == VOXEL_BRICKS_PER_CLUSTER) break;
				++bricks;
				brick = b;
			}
			++end;
		}
		VoxelCluster cluster;
		cluster.first = (u32)level.voxels.size();
		cluster.count = end - begin;
		cluster.refined = refined;
		i32 mn[3] = { 0x7fffFFFF, 0x7fffFFFF, 0x7fffFFFF };
		i32 mx[3] = { -1, -1, -1 };
		for (u32 i = begin; i < end; ++i) {
			level.voxels.push(voxels[i]);
			for (u32 a = 0; a < 3; ++a) {
				mn[a] = minimum(mn[a], voxels[i].c[a]);
				mx[a] = maximum(mx[a], voxels[i].c[a]);
			}
		}
		const Vec3 lo = origin + Vec3((float)mn[0], (float)mn[1], (float)mn[2]) * size;
		const Vec3 hi = origin + Vec3(float(mx[0] + 1), float(mx[1] + 1), float(mx[2] + 1)) * size;
		cluster.bounds.center = (lo + hi) * 0.5f;
		cluster.bounds.radius = length(hi - lo) * 0.5f;
		cluster.bounds.error = error;
		level.clusters.push(cluster);
		begin = end;
	}
}

void sortVoxelLevel(VoxelLevel& level, VoxelLevel& tmp, const Vec3& origin, float size, IAllocator& allocator) {
	Array<KeyIndex> order(allocator), order_tmp(allocator);
	order.resize((u32)level.clusters.size());
	for (u32 i = 0; i < (u32)level.clusters.size(); ++i) {
		const Vec3 p = (level.clusters[i].bounds.center - origin) * (1.f / size);
		order[i].key = mortonKey((u32)clamp(p.x, 0.f, 65535.f), (u32)clamp(p.y, 0.f, 65535.f), (u32)clamp(p.z, 0.f, 65535.f));
		order[i].index = i;
	}
	radixSort(order, order_tmp);
	tmp.voxels.clear();
	tmp.clusters.clear();
	tmp.voxels.reserve((u32)level.voxels.size());
	for (const KeyIndex& o : order) {
		VoxelCluster c = level.clusters[o.index];
		const u32 first = (u32)tmp.voxels.size();
		for (u32 i = 0; i < c.count; ++i) tmp.voxels.push(level.voxels[c.first + i]);
		c.first = first;
		tmp.clusters.push(c);
	}
	level.voxels.swap(tmp.voxels);
	level.clusters.swap(tmp.clusters);
}

u8 voxelByte(float v) { return (u8)clamp(v * 255.f + 0.5f, 0.f, 255.f); }

u32 packVoxelCluster(MeshClusters& out, const Voxel* voxels, u32 count, const Vec3& origin, float size) {
	MeshVoxelCluster rec;
	i32 mn[3] = { 0x7fffFFFF, 0x7fffFFFF, 0x7fffFFFF };
	for (u32 i = 0; i < count; ++i) {
		for (u32 a = 0; a < 3; ++a) mn[a] = minimum(mn[a], voxels[i].c[a] >> 2);
	}
	rec.first_word = (u32)out.voxel_words.size();
	rec.base[0] = mn[0] * 4; rec.base[1] = mn[1] * 4; rec.base[2] = mn[2] * 4;
	rec.size = size;
	rec.origin = origin;
	rec.brick_count = 0;

	u32 i = 0;
	while (i < count) {
		const u64 brick = voxels[i].key >> 6;
		u64 mask = 0;
		u32 j = i;
		for (; j < count && (voxels[j].key >> 6) == brick; ++j) mask |= 1ull << (voxels[j].key & 63);
		const i32 bx = (voxels[i].c[0] >> 2) - mn[0], by = (voxels[i].c[1] >> 2) - mn[1], bz = (voxels[i].c[2] >> 2) - mn[2];
		ASSERT(bx >= 0 && by >= 0 && bz >= 0 && (u32)bx <= MAX_VOXEL_BRICK_COORD && (u32)by <= MAX_VOXEL_BRICK_COORD && (u32)bz <= MAX_VOXEL_BRICK_COORD);
		out.voxel_words.push((u32)mask);
		out.voxel_words.push((u32)(mask >> 32));
		out.voxel_words.push(u32(bx) | (u32(by) << 10) | (u32(bz) << 20));
		out.voxel_words.push(i);
		++rec.brick_count;
		i = j;
	}
	for (u32 k = 0; k < count; ++k) {
		const Voxel& v = voxels[k];
		Vec3 n = v.normal;
		n = dot(n, n) > 1e-12f ? normalize(n) : Vec3(0, 1, 0);
		const float inv = 1.f / maximum(v.weight, 1e-6f);
		out.voxel_words.push(packClusterFrame(n, nullptr));
		out.voxel_words.push(u32(voxelByte(v.color.x * inv)) | (u32(voxelByte(v.color.y * inv)) << 8) | (u32(voxelByte(v.color.z * inv)) << 16) | (u32(voxelByte(v.ao * inv)) << 24));
	}
	rec.word_count = (u32)out.voxel_words.size() - rec.first_word;
	out.voxel_clusters.push(rec);
	return (u32)out.voxel_clusters.size() - 1;
}

bool hasMoreThanOneBrick(const VoxelLevel& l) {
	if (l.clusters.empty()) return false;
	const VoxelCluster& c = l.clusters[0];
	const u64 brick = l.voxels[c.first].key >> 6;
	for (u32 i = 1; i < c.count; ++i) {
		if ((l.voxels[c.first + i].key >> 6) != brick) return true;
	}
	return false;
}

int emitVoxelGroup(ClusterBuildContext& ctx, const VoxelLevel& voxel_level, u32 first, u32 count, const DagBounds& simplified, int group_depth, const Vec3& origin, float size) {
	const u32 group_id = beginClusterGroup(ctx, count, simplified, group_depth);
	for (u32 i = 0; i < count; ++i) {
		const VoxelCluster& c = voxel_level.clusters[first + i];
		MeshClusterGPU cluster = {};
		cluster.first_index = packVoxelCluster(ctx.out, voxel_level.voxels.begin() + c.first, c.count, origin, size);
		cluster.group = group_id;
		cluster.refined_group = (u32)c.refined;
		cluster.center = c.bounds.center;
		cluster.radius = c.bounds.radius;
		ctx.out.clusters.push(cluster);
	}
	return (int)group_id;
}

float computeAvgEdge(const Vec3* pos, const u32* indices, u32 index_count) {
	double sum = 0.0;
	u32 edges = 0;
	for (u32 t = 0; t + 2 < index_count; t += 3) {
		const Vec3 p0 = pos[indices[t]], p1 = pos[indices[t + 1]], p2 = pos[indices[t + 2]];
		sum += length(p1 - p0) + length(p2 - p1) + length(p0 - p2);
		edges += 3;
	}
	return edges > 0 ? float(sum / double(edges)) : 0.f;
}

struct ClusterVoxelBuilder {
	explicit ClusterVoxelBuilder(IAllocator& allocator) : allocator(allocator), staged_levels(allocator) {}
	~ClusterVoxelBuilder() {
		for (VoxelLevel* lvl : staged_levels) LUMIX_DELETE(allocator, lvl);
	}

	bool init(const ClusterVoxelSource* src, const Vec3* pos, const Vec3* norm, u32 vertex_count,
		const Array<DagCluster>& leaf_clusters, const Array<u32>& cluster_indices, bool dilate_borders)
	{
		source = src;
		normals = norm;
		enabled = false;
		if (!src) return false;

		min_coverage = clamp(src->min_coverage, 0.f, 1.f);
		downsample_scale = clamp(src->downsample_scale, 0.125f, 1.f);
		stall_threshold = clamp(src->stall_threshold, SIMPLIFY_RATIO, 1.f);
		const float max_res = clamp(float(src->max_resolution), 64.f, VOXEL_MAX_RESOLUTION);

		Vec3 mn(FLT_MAX, FLT_MAX, FLT_MAX), mx(-FLT_MAX, -FLT_MAX, -FLT_MAX);
		for (u32 i = 0; i < vertex_count; ++i) {
			mn = minimum(mn, pos[i]);
			mx = maximum(mx, pos[i]);
		}
		const Vec3 ext = mx - mn;
		const float mesh_diagonal = length(ext);
		const float max_ext = maximum(ext.x, maximum(ext.y, ext.z));
		// Leave margin around the initial AABB when border dilation is enabled so dilated vertices do not clamp to the grid walls.
		const float pad = dilate_borders ? max_ext * 0.05f : 0.f;
		origin = mn - Vec3(pad);
		extent = max_ext + pad * 2.f;
		if (src->error > 0.f && mesh_diagonal > 0.f) error_threshold = src->error * mesh_diagonal;
		if (extent > 0.f) {
			float min_avg_edge = FLT_MAX;
			for (const DagCluster& c : leaf_clusters) {
				const float e = computeAvgEdge(pos, cluster_indices.data() + c.index_offset, c.index_count);
				if (e > 0.f) min_avg_edge = minimum(min_avg_edge, e);
			}
			if (min_avg_edge == FLT_MAX) min_avg_edge = 0.f;
			base_size = maximum(min_avg_edge * 0.5f, extent / max_res);
		}
		enabled = extent > 0.f && base_size > 0.f;
		return enabled;
	}

	float levelSize(u32 k) const { return base_size * float(1u << k); }
	float levelError(u32 k) const { return levelSize(k) * VOXEL_HALF_DIAGONAL; }

	u32 chooseLevel(float min_error, float group_avg_edge) const {
		const float target_error = maximum(min_error, group_avg_edge * 0.5f * VOXEL_HALF_DIAGONAL);
		u32 k = 0;
		while (k < 20 && levelError(k) < target_error) ++k;
		if (k > 0 && levelError(k - 1) >= min_error && target_error < levelError(k - 1) * 1.41421356f) --k;
		return k;
	}

	bool shouldSwitchGroup(u32 merged_count, u32 simplified_count, float prev_error, float simplify_error, float group_avg_edge) const {
		const bool stalled = simplified_count > merged_count * stall_threshold || simplified_count >= merged_count;
		const float next_error = maximum(prev_error, simplify_error);
		const float err_limit = source->error > 0.f ? error_threshold : group_avg_edge * 0.5f;
		return stalled || next_error >= err_limit;
	}

	void voxelizeGroup(ClusterBuildContext& ctx, const u32* tri_indices, u32 tri_index_count, int refined, u32 k) {
		const float size = levelSize(k);
		const float error = levelError(k);
		const i32 max_coord = (i32)(extent / size) + 1;
		Array<Voxel> vox_temp(allocator), vox_sort(allocator);
		voxelizeTriangles(vox_temp, ctx.positions, normals, source->colors, source->ao, tri_indices, tri_index_count, origin, size, max_coord);
		sortAndMergeVoxels(vox_temp, vox_sort);
		filterVoxelsByCoverage(vox_temp, min_coverage);
		if (!vox_temp.empty()) {
			while ((u32)staged_levels.size() <= k) staged_levels.push(LUMIX_NEW(allocator, VoxelLevel)(allocator));
			appendVoxelClusters(*staged_levels[k], vox_temp, refined, origin, size, error);
		}
		else {
			ctx.out.groups[refined].parent_error = FLT_MAX;
		}
	}

	void buildStagedLevels(ClusterBuildContext& ctx, int first_depth) {
		PROFILE_BLOCK("clod voxels");
		if (staged_levels.empty()) return;
		u32 first_k = (u32)staged_levels.size();
		u32 last_k = 0;
		for (u32 k = 0; k < (u32)staged_levels.size(); ++k) {
			if (!staged_levels[k]->clusters.empty()) {
				first_k = minimum(first_k, k);
				last_k = maximum(last_k, k);
			}
		}
		if (first_k >= (u32)staged_levels.size()) return;

		VoxelLevel cur(allocator), next(allocator), tmp_level(allocator);
		Array<Voxel> vox_temp(allocator), vox_sort(allocator);
		int voxel_depth = first_depth;
		for (u32 k = first_k; ; ++k) {
			if (k < (u32)staged_levels.size() && !staged_levels[k]->clusters.empty()) {
				const VoxelLevel& src_lvl = *staged_levels[k];
				for (const VoxelCluster& sc : src_lvl.clusters) {
					VoxelCluster c = sc;
					c.first = (u32)cur.voxels.size();
					for (u32 vi = 0; vi < sc.count; ++vi) cur.voxels.push(src_lvl.voxels[sc.first + vi]);
					cur.clusters.push(c);
				}
			}
			if (cur.clusters.empty()) {
				if (k >= last_k) break;
				continue;
			}
			const float size = levelSize(k);
			sortVoxelLevel(cur, tmp_level, origin, size, allocator);
			if (k >= last_k && cur.clusters.size() <= 1 && !hasMoreThanOneBrick(cur)) {
				DagBounds bounds = cur.clusters[0].bounds;
				bounds.error = FLT_MAX;
				emitVoxelGroup(ctx, cur, 0, 1, bounds, voxel_depth, origin, size);
				++voxel_depth;
				break;
			}
			const float next_size = levelSize(k + 1);
			const float next_error = levelError(k + 1);
			next.voxels.clear();
			next.clusters.clear();
			for (u32 first = 0; first < (u32)cur.clusters.size(); first += VOXEL_GROUP_CLUSTERS) {
				const u32 count = minimum(VOXEL_GROUP_CLUSTERS, (u32)cur.clusters.size() - first);
				const VoxelCluster* group = &cur.clusters[first];
				DagBounds child_lods[VOXEL_GROUP_CLUSTERS];
				for (u32 ci = 0; ci < count; ++ci) {
					const MeshGroupFile& g = ctx.out.groups[group[ci].refined];
					child_lods[ci] = { g.parent_center, g.parent_radius, g.parent_error };
				}
				DagBounds bounds = dagBoundsMerge(child_lods, count, sizeof(DagBounds));
				bounds.error = next_error;
				const int id = emitVoxelGroup(ctx, cur, first, count, bounds, voxel_depth, origin, size);
				vox_temp.clear();
				const VoxelCluster& last = group[count - 1];
				downsampleVoxels(vox_temp, cur.voxels.begin() + group[0].first, last.first + last.count - group[0].first, downsample_scale);
				sortAndMergeVoxels(vox_temp, vox_sort);
				filterVoxelsByCoverage(vox_temp, min_coverage);
				appendVoxelClusters(next, vox_temp, id, origin, next_size, next_error);
			}
			cur.voxels.swap(next.voxels);
			cur.clusters.swap(next.clusters);
			++voxel_depth;
		}
		u32 bricks = 0;
		for (const MeshVoxelCluster& v : ctx.out.voxel_clusters) bricks += v.brick_count;
		logInfo("Voxel levels (per-group): base size ", base_size, ", first_k ", first_k, " (size ", levelSize(first_k), "), ", voxel_depth - first_depth, " levels, ", (u32)ctx.out.voxel_clusters.size()
			, " voxel clusters, ", bricks, " bricks, ", (u32)ctx.out.voxel_words.size() * 4, " bytes, triangle clusters below: ", (u32)ctx.out.clusters.size() - (u32)ctx.out.voxel_clusters.size());
	}

	IAllocator& allocator;
	const ClusterVoxelSource* source = nullptr;
	const Vec3* normals = nullptr;
	bool enabled = false;
	Vec3 origin = Vec3(0, 0, 0);
	float extent = 0.f;
	float base_size = 0.f;
	float error_threshold = FLT_MAX;
	float min_coverage = 0.25f;
	float downsample_scale = 0.25f;
	float stall_threshold = 0.65f;
	Array<VoxelLevel*> staged_levels;
};

// ---- Triangle DAG ----

void clusterize(Array<DagCluster>& clusters, Array<u32>& cluster_indices, const Vec3* positions, u32 vertex_count, const u32* indices, u32 index_count, int refined = -1, u32 material = 0) {
	const size_t max_meshlets = meshopt_buildMeshletsBound(index_count, MAX_CLUSTER_VERTICES, MIN_CLUSTER_TRIANGLES);
	const size_t buffer_size = max_meshlets * sizeof(meshopt_Meshlet) + index_count * (sizeof(u32) + sizeof(u8));

	alignas(meshopt_Meshlet) char buffer_stack[32768];
	Array<char> buffer_heap(clusters.getAllocator());
	char* buffer = buffer_stack;
	if (buffer_size > sizeof(buffer_stack)) {
		buffer_heap.resize(u32(buffer_size));
		buffer = buffer_heap.data();
	}

	auto* meshlets = reinterpret_cast<meshopt_Meshlet*>(buffer);
	auto* meshlet_vertices = reinterpret_cast<u32*>(meshlets + max_meshlets);
	auto* meshlet_triangles = reinterpret_cast<u8*>(meshlet_vertices + index_count);

	const u32 meshlet_count = u32(meshopt_buildMeshletsFlex(
		meshlets, meshlet_vertices, meshlet_triangles, indices, index_count,
		&positions[0].x, vertex_count, sizeof(Vec3),
		MAX_CLUSTER_VERTICES, MIN_CLUSTER_TRIANGLES, MAX_CLUSTER_TRIANGLES, 0.f, CLUSTER_SPLIT_FACTOR));

	const u32 cluster_offset = clusters.size();
	clusters.resize(cluster_offset + meshlet_count);

	u32 index_offset = cluster_indices.size();
	cluster_indices.resize(index_offset + index_count);

	for (u32 i = 0; i < meshlet_count; ++i) {
		const meshopt_Meshlet& meshlet = meshlets[i];
		DagCluster& cluster = clusters[cluster_offset + i];

		meshopt_optimizeMeshletLevel(&meshlet_vertices[meshlet.vertex_offset], meshlet.vertex_count, &meshlet_triangles[meshlet.triangle_offset], meshlet.triangle_count, OPTIMIZE_CLUSTERS_LEVEL);

		cluster.index_offset = index_offset;
		cluster.index_count = meshlet.triangle_count * 3;
		for (u32 j = 0; j < cluster.index_count; ++j) {
			cluster_indices[index_offset + j] = meshlet_vertices[meshlet.vertex_offset + meshlet_triangles[meshlet.triangle_offset + j]];
		}
		index_offset += cluster.index_count;
		cluster.refined = refined;
		cluster.material = material;
	}
}

struct PartitionGroup {
	u32 offset;
	u32 count;
	bool is_single_root;
};

void partitionMaterialSlice(DagCluster* clusters, u32 cluster_count, u32 base_offset, const Vec3* positions, const Array<u32>& indices, const Array<u32>& remap, Array<PartitionGroup>& out_groups, IAllocator& allocator) {
	if (cluster_count <= 1) {
		if (cluster_count == 1) out_groups.push({ base_offset, 1, true });
		return;
	}
	if (cluster_count <= PARTITION_SIZE) {
		out_groups.push({ base_offset, cluster_count, false });
		return;
	}

	Array<u32> cluster_counts(allocator);
	cluster_counts.resize(cluster_count);
	Array<u32> cluster_indices(allocator);
	cluster_indices.reserve(cluster_count * MAX_CLUSTER_TRIANGLES * 3);

	for (u32 i = 0; i < cluster_count; ++i) {
		const DagCluster& cluster = clusters[i];
		cluster_counts[i] = cluster.index_count;
		for (u32 j = 0; j < cluster.index_count; ++j) {
			cluster_indices.push(remap[indices[cluster.index_offset + j]]);
		}
	}

	Array<u32> cluster_part(allocator);
	cluster_part.resize(cluster_count);
	const u32 partition_count = u32(meshopt_partitionClusters(
		cluster_part.data(), cluster_indices.data(), cluster_indices.size(), cluster_counts.data(), cluster_counts.size(),
		&positions[0].x, remap.size(), sizeof(Vec3), PARTITION_SIZE));

	// sort partitions spatially so neighbouring clusters stay close in the output
	Array<Vec3> partition_point(allocator);
	partition_point.resize(partition_count);
	for (u32 i = 0; i < cluster_count; ++i) {
		partition_point[cluster_part[i]] = clusters[i].bounds.center;
	}

	Array<u32> partition_remap(allocator);
	partition_remap.resize(partition_count);
	meshopt_spatialSortRemap(partition_remap.data(), &partition_point[0].x, partition_count, sizeof(Vec3));

	for (u32 i = 0; i < cluster_count; ++i) {
		cluster_part[i] = partition_remap[cluster_part[i]];
	}

	Array<u32> partition_offsets(allocator);
	partition_offsets.resize(partition_count + 1);
	memset(partition_offsets.data(), 0, partition_offsets.byte_size());
	for (u32 i = 0; i < cluster_count; ++i) partition_offsets[cluster_part[i] + 1]++;
	for (u32 i = 1; i <= partition_count; ++i) partition_offsets[i] += partition_offsets[i - 1];

	Array<u32> write(allocator);
	partition_offsets.copyTo(write);
	Array<DagCluster> result(allocator);
	result.resize(cluster_count);
	for (u32 i = 0; i < cluster_count; ++i) {
		result[write[cluster_part[i]]++] = clusters[i];
	}
	memcpy(clusters, result.data(), cluster_count * sizeof(DagCluster));

	for (u32 p = 0; p < partition_count; ++p) {
		const u32 cnt = partition_offsets[p + 1] - partition_offsets[p];
		if (cnt > 0) out_groups.push({ base_offset + partition_offsets[p], cnt, false });
	}
}

Array<PartitionGroup> partitionClusters(Array<DagCluster>& clusters, const Vec3* positions, const Array<u32>& indices, const Array<u32>& remap) {
	IAllocator& allocator = clusters.getAllocator();
	Array<PartitionGroup> groups(allocator);
	const u32 total = clusters.size();
	if (total == 0) return groups;

	// Group clusters by material (preserving relative order within each material) so triangle clusters and simplification groups stay single-material.
	u32 max_mat = 0;
	for (const DagCluster& c : clusters) max_mat = maximum(max_mat, c.material);
	if (max_mat > 0) {
		Array<u32> mat_offsets(allocator);
		mat_offsets.resize(max_mat + 2);
		memset(mat_offsets.data(), 0, mat_offsets.byte_size());
		for (const DagCluster& c : clusters) mat_offsets[c.material + 1]++;
		for (u32 m = 1; m <= max_mat + 1; ++m) mat_offsets[m] += mat_offsets[m - 1];
		Array<u32> write(allocator);
		mat_offsets.copyTo(write);
		Array<DagCluster> sorted(allocator);
		sorted.resize(total);
		for (const DagCluster& c : clusters) sorted[write[c.material]++] = c;
		clusters.swap(sorted);
		for (u32 m = 0; m <= max_mat; ++m) {
			const u32 start = mat_offsets[m];
			const u32 count = mat_offsets[m + 1] - start;
			if (count > 0) partitionMaterialSlice(clusters.data() + start, count, start, positions, indices, remap, groups, allocator);
		}
	}
	else {
		partitionMaterialSlice(clusters.data(), total, 0, positions, indices, remap, groups, allocator);
	}
	return groups;
}

void lockBoundary(Array<u8>& locks, const DagCluster* clusters, const PartitionGroup* groups, u32 group_count, const Array<u32>& cluster_indices, const Array<u32>& remap) {
	// bit 7 is temporary storage indicating the vertex was seen by an earlier group
	for (u8& lock : locks) lock &= ~((1 << 0) | (1 << 7));

	for (u32 i = 0; i < group_count; ++i) {
		const DagCluster* group = clusters + groups[i].offset;
		const u32 group_size = groups[i].count;

		for (u32 j = 0; j < group_size; ++j) {
			const DagCluster& cluster = group[j];
			for (u32 k = 0; k < cluster.index_count; ++k) {
				const u32 r = remap[cluster_indices[cluster.index_offset + k]];
				locks[r] |= locks[r] >> 7;
			}
		}

		for (u32 j = 0; j < group_size; ++j) {
			const DagCluster& cluster = group[j];
			for (u32 k = 0; k < cluster.index_count; ++k) {
				const u32 r = remap[cluster_indices[cluster.index_offset + k]];
				locks[r] |= 1 << 7;
			}
		}
	}

	for (u32 i = 0, c = locks.size(); i < c; ++i) {
		const u32 r = remap[i];
		locks[i] = (locks[r] & 1) | (locks[i] & meshopt_SimplifyVertex_Protect);
	}
}

void simplifyFallback(Array<u32>& lod, const Vec3* positions, u32 vertex_count, const Array<u32>& indices, const Array<u8>& locks, u32 target_count, float* error) {
	struct SloppyVertex {
		Vec3 pos;
		u32 id;
	};

	IAllocator& allocator = lod.getAllocator();
	const u32 index_count = indices.size();
	Array<SloppyVertex> subset(allocator);
	subset.resize(index_count);
	Array<u8> subset_locks(allocator);
	subset_locks.resize(index_count);
	lod.resize(index_count);

	for (u32 i = 0; i < index_count; ++i) {
		const u32 v = indices[i];
		ASSERT(v < vertex_count);
		subset[i] = { positions[v], v };
		subset_locks[i] = locks[v];
		lod[i] = i;
	}

	lod.resize(u32(meshopt_simplifySloppy(lod.data(), lod.data(), lod.size(), &subset[0].pos.x, subset.size(), sizeof(SloppyVertex), subset_locks.data(), target_count, FLT_MAX, error)));
	*error *= meshopt_simplifyScale(&subset[0].pos.x, subset.size(), sizeof(SloppyVertex));

	for (u32& v : lod) v = subset[v].id;
}

void simplifyGroup(Array<u32>& lod, const Vec3* positions, u32 vertex_count, const Vec3* normals, const Array<u32>& indices, const Array<u8>& locks, u32 target_count, bool allow_fallback, float* error) {
	ASSERT(target_count <= u32(indices.size()));
	lod.resize(indices.size());

	static constexpr float attribute_weights[3] = { 0.5f, 0.5f, 0.5f };
	const u32 options = meshopt_SimplifySparse | meshopt_SimplifyErrorAbsolute | meshopt_SimplifyErrorClamped | meshopt_SimplifyPermissive;

	lod.resize(u32(meshopt_simplifyWithAttributes(
		lod.data(), indices.data(), indices.size(),
		&positions[0].x, vertex_count, sizeof(Vec3),
		normals ? &normals[0].x : nullptr, normals ? sizeof(Vec3) : 0, normals ? attribute_weights : nullptr, normals ? 3 : 0,
		locks.data(), target_count, FLT_MAX, options, error)));

	if (allow_fallback && u32(lod.size()) > target_count) {
		simplifyFallback(lod, positions, vertex_count, indices, locks, target_count, error);
		*error *= SIMPLIFY_ERROR_FACTOR_SLOPPY;
	}

	// replace degenerate outputs with the first triangle to keep DAG invariants
	if (lod.empty() && !indices.empty()) {
		lod.resize(3);
		memcpy(lod.data(), indices.data(), 3 * sizeof(u32));
	}
}

u64* edgeLookup(Array<u64>& table, u64 key) {
	const u32 mask = table.size() - 1;
	u32 h = u32((key * 0x9E3779B97F4A7C15ull) >> 32) & mask;
	while (table[h] != ~0ull && table[h] != key) h = (h + 1) & mask;
	return &table[h];
}

float boundaryArea(const Vec3* positions, const Array<u32>& indices, const Array<u8>& locks, const Array<u32>& remap, Array<u64>& table) {
	memset(table.data(), -1, table.byte_size());

	for (u32 i = 0, c = indices.size(); i < c; i += 3) {
		for (int e = 0; e < 3; ++e) {
			const u32 a = remap[indices[i + e]];
			const u32 b = remap[indices[i + (e == 2 ? 0 : e + 1)]];
			const u64 id = (u64)a << 32 | b;
			*edgeLookup(table, id) = id;
		}
	}

	float area = 0.f;
	for (u32 i = 0, c = indices.size(); i < c; i += 3) {
		bool border = false;
		for (int e = 0; e < 3; ++e) {
			const u32 a = remap[indices[i + e]];
			const u32 b = remap[indices[i + (e == 2 ? 0 : e + 1)]];
			const u64 id = (u64)b << 32 | a;
			border |= (locks[a] & locks[b] & 1) == 0 && *edgeLookup(table, id) == ~0ull;
		}
		if (!border) continue;

		const Vec3& va = positions[indices[i + 0]];
		const Vec3& vb = positions[indices[i + 1]];
		const Vec3& vc = positions[indices[i + 2]];
		area += length(cross(vb - va, vc - va)) * 0.5f;
	}
	return area;
}

void dilateBorders(Vec3* positions, const Array<u32>& merged, const Array<u32>& simplified, const Array<u8>& locks, const Array<u32>& remap, DagBounds& bounds, Array<Vec4>& dilate_offsets, Array<u64>& edge_table) {
	u32 table_size = 16;
	while (table_size < u32(merged.size()) + u32(merged.size()) / 2) table_size *= 2;
	edge_table.resize(table_size);

	const float old_area = boundaryArea(positions, merged, locks, remap, edge_table);
	if (old_area == 0.f) return;

	const float new_area = boundaryArea(positions, simplified, locks, remap, edge_table);
	if (new_area >= old_area || new_area < old_area / 4) return;

	float perimeter = 0.f;
	for (u32 i = 0, c = simplified.size(); i < c; i += 3) {
		for (int e = 0; e < 3; ++e) {
			const u32 ia = simplified[i + e];
			const u32 ib = simplified[i + (e == 2 ? 0 : e + 1)];
			const u32 ic = simplified[i + (e + 2) % 3];
			const u32 a = remap[ia];
			const u32 b = remap[ib];
			const u64 id = (u64)b << 32 | a;

			if ((locks[a] & locks[b] & 1) != 0 || *edgeLookup(edge_table, id) != ~0ull) continue;

			const Vec3 ev = positions[ib] - positions[ia];
			const float el = length(ev);
			const Vec3 cv = positions[ia] - positions[ic];
			const float cp = dot(cv, ev) / (el > 0.f ? el * el : 1.f);
			const Vec3 nv = cv - ev * cp;
			const float nl = length(nv);
			const float ns = nl > 0.f ? el / nl : 0.f;
			const Vec4 delta(nv * ns, el);

			if ((locks[a] & 1) == 0) dilate_offsets[a] += delta;
			if ((locks[b] & 1) == 0) dilate_offsets[b] += delta;
			perimeter += el;
		}
	}

	const float distance = perimeter > 0.f ? (old_area - new_area) / perimeter : 0.f;
	for (u32 v : simplified) {
		const u32 r = remap[v];
		if (locks[r] & 1) continue;

		Vec3& vi = positions[v];
		Vec3& vr = positions[r];
		Vec4& n = dilate_offsets[r];

		if (n.w > 0.f) {
			const Vec3 dir = Vec3(n.x, n.y, n.z) * (1.f / n.w);
			const float nn = dot(dir, dir);
			const float ns = distance / maximum(nn, 0.15f);
			vr += dir * ns;
			n = Vec4(0);
			bounds.radius = maximum(bounds.radius, length(vr - bounds.center));
		}

		vi = vr;
	}
}

struct ClusterSphere {
	Vec3 center;
	float radius;
};

ClusterSphere computeBounds(const Vec3* positions, const u32* indices, u32 count) {
	Vec3 mn(FLT_MAX, FLT_MAX, FLT_MAX);
	Vec3 mx(-FLT_MAX, -FLT_MAX, -FLT_MAX);
	for (u32 i = 0; i < count; ++i) {
		const Vec3 p = positions[indices[i]];
		mn = minimum(mn, p);
		mx = maximum(mx, p);
	}
	ClusterSphere res;
	res.center = (mn + mx) * 0.5f;
	res.radius = 0;
	for (u32 i = 0; i < count; ++i) {
		res.radius = maximum(res.radius, length(positions[indices[i]] - res.center));
	}
	return res;
}

ClusterSphere unionSpheres(const ClusterSphere* spheres, u32 count) {
	ClusterSphere res;
	res.center = Vec3(0, 0, 0);
	for (u32 i = 0; i < count; ++i) res.center += spheres[i].center;
	res.center = res.center * (1.f / maximum(count, 1u));
	res.radius = 0;
	for (u32 i = 0; i < count; ++i) res.radius = maximum(res.radius, length(spheres[i].center - res.center) + spheres[i].radius);
	return res;
}

u32 checkedStreamSize(u64 bytes) {
	ASSERT(bytes <= MeshGroupFile::MAX_STREAM_SIZE);
	return u32(bytes);
}

// Fills what the culling tests for each group of the level (MeshGroupFile::center and the rest) and adds the record of the level (MeshLodGPU).
bool buildLod(MeshClusters& out, u32 first, u32 count) {
	if (count == 0) return true;
	constexpr float NO_PARENT = FLT_MAX * 0.5f;

	u32 first_group = MeshClusterGPU::NO_GROUP;
	u32 group_count = 0;
	Array<ClusterSphere> group_lods(out.lods.getAllocator());
	float level_min_error = FLT_MAX;
	float level_max_parent_error = 0;
	for (u32 c = 0, n = 0; c < count; c += n) {
		const u32 group_id = out.clusters[first + c].group;
		n = 1;
		while (c + n < count && out.clusters[first + c + n].group == group_id) ++n;
		MeshGroupFile& group = out.groups[group_id];
		if (group.first_cluster != first + c || group.cluster_count != n || (first_group != MeshClusterGPU::NO_GROUP && group_id != first_group + group_count)) {
			logError("The groups of a level of clusters are not consecutive: group ", group_id, " has ", n, " clusters from ", first + c);
			return false;
		}
		if (first_group == MeshClusterGPU::NO_GROUP) first_group = group_id;
		++group_count;

		ClusterSphere bounds[MeshGroupFile::MAX_CLUSTERS];
		ClusterSphere lods[MeshGroupFile::MAX_CLUSTERS * 2];
		u32 lod_count = 0;
		float min_error = FLT_MAX;
		for (u32 i = 0; i < n; ++i) {
			const MeshClusterGPU& cl = out.clusters[first + c + i];
			bounds[i] = { cl.center, cl.radius };
			// the error of a cluster and the sphere that it is projected from are the parent error and sphere of the group that it was refined from (the finest clusters: 0, their own sphere)
			float cl_error = 0;
			if (cl.refined_group != MeshClusterGPU::NO_GROUP) {
				const MeshGroupFile& refined = out.groups[cl.refined_group];
				lods[lod_count++] = { refined.parent_center, refined.parent_radius };
				cl_error = refined.parent_error;
			}
			else {
				lods[lod_count++] = { cl.center, cl.radius };
			}
			if (group.parent_error < NO_PARENT) lods[lod_count++] = { group.parent_center, group.parent_radius };
			min_error = minimum(min_error, cl_error);
		}
		const ClusterSphere b = unionSpheres(bounds, n);
		const ClusterSphere l = unionSpheres(lods, lod_count);
		group.center = b.center;
		group.radius = b.radius;
		group.lod_center = l.center;
		group.lod_radius = l.radius;
		group.min_error = min_error;
		group_lods.push(l);
		level_min_error = minimum(level_min_error, min_error);
		level_max_parent_error = maximum(level_max_parent_error, group.parent_error);
	}

	const ClusterSphere l = unionSpheres(group_lods.begin(), group_count);
	MeshLodGPU lod = {};
	lod.lod_center = l.center;
	lod.lod_radius = l.radius;
	lod.min_error = level_min_error;
	lod.max_parent_error = level_max_parent_error;
	lod.first_group = first_group;
	lod.count_and_flags = group_count;
	out.lods.push(lod);
	return true;
}

struct GroupResult {
	explicit GroupResult(IAllocator& alloc)
		: clusters(alloc)
		, indices(alloc)
		, merged(alloc)
		, simplified(alloc)
	{}

	DagBounds bounds = {};
	bool stuck = false;
	bool to_voxels = false;
	u32 voxel_level = 0;
	int refined = -1;
	Array<DagCluster> clusters;
	Array<u32> indices;
	Array<u32> merged;
	Array<u32> simplified;
};

int emitTriangleGroup(ClusterBuildContext& ctx, const DagCluster* group, u32 count, const Array<u32>& cluster_indices, const DagBounds& simplified, int group_depth) {
	PROFILE_BLOCK("clod output group");
	const u32 group_id = beginClusterGroup(ctx, count, simplified, group_depth);
	for (u32 i = 0; i < count; ++i) {
		const DagCluster& c = group[i];
		ASSERT(c.index_count <= CLUSTER_INDEX_COUNT_MASK && c.material <= (0xffffffffu >> CLUSTER_MATERIAL_SHIFT));
		MeshClusterGPU cluster = {};
		cluster.first_index = ctx.out.indices.size();
		cluster.index_count_material = c.index_count | (c.material << CLUSTER_MATERIAL_SHIFT);
		cluster.group = group_id;
		cluster.refined_group = c.refined >= 0 ? (u32)c.refined : MeshClusterGPU::NO_GROUP;
		const u32* src_indices = cluster_indices.data() + c.index_offset;
		for (u32 j = 0; j < c.index_count; ++j) {
			ctx.out.indices.push(src_indices[j]);
			if (ctx.dilate_borders) ctx.out.index_positions.push(ctx.positions[src_indices[j]]);
		}
		const ClusterSphere bounds = computeBounds(ctx.positions, &ctx.out.indices[cluster.first_index], c.index_count);
		cluster.center = bounds.center;
		cluster.radius = bounds.radius;
		ctx.out.clusters.push(cluster);
	}
	return (int)group_id;
}

void simplifyAndClassifyGroup(const DagCluster* group, u32 group_size, bool is_single_root, const Array<u32>& cluster_indices,
	const Vec3* positions, u32 vertex_count, const Vec3* normals, const Array<u8>& locks,
	const ClusterVoxelBuilder& voxel_builder, GroupResult& res)
{
	for (u32 j = 0; j < group_size; ++j) {
		appendSlice(res.merged, cluster_indices.data() + group[j].index_offset, group[j].index_count);
	}

	if (is_single_root) {
		DagBounds bounds = group[0].bounds;
		if (voxel_builder.enabled) {
			const float avg_edge = computeAvgEdge(positions, res.merged.data(), res.merged.size());
			const u32 k = voxel_builder.chooseLevel(bounds.error, avg_edge);
			bounds.error = voxel_builder.levelError(k);
			res.bounds = bounds;
			res.stuck = true;
			res.to_voxels = true;
			res.voxel_level = k;
		}
		else {
			bounds.error = FLT_MAX;
			res.bounds = bounds;
			res.stuck = true;
		}
		return;
	}

	const u32 target_size = u32((res.merged.size() / 3) * SIMPLIFY_RATIO) * 3;
	DagBounds bounds = dagBoundsMerge(&group[0].bounds, group_size, sizeof(DagCluster));
	const float prev_error = bounds.error;

	float error = 0.f;
	{
		PROFILE_BLOCK("clod simplify");
		simplifyGroup(res.simplified, positions, vertex_count, normals, res.merged, locks, target_size, !voxel_builder.enabled, &error);
	}

	if (voxel_builder.enabled) {
		const float group_avg_edge = computeAvgEdge(positions, res.merged.data(), res.merged.size());
		if (voxel_builder.shouldSwitchGroup(res.merged.size(), res.simplified.size(), prev_error, error, group_avg_edge)) {
			const u32 k = voxel_builder.chooseLevel(prev_error, group_avg_edge);
			bounds.error = voxel_builder.levelError(k);
			res.bounds = bounds;
			res.stuck = true;
			res.to_voxels = true;
			res.voxel_level = k;
			return;
		}
	}
	else if (res.simplified.size() > res.merged.size() * SIMPLIFY_THRESHOLD) {
		bounds.error = FLT_MAX;
		res.bounds = bounds;
		res.stuck = true;
		return;
	}

	bounds.error = maximum(bounds.error, error);
	res.bounds = bounds;
	res.stuck = false;
}

// edges key[i] -> value[i] as a list for each key, without duplicates: the values of key `k` are list[first[k] .. first[k] + count[k])
void buildAdjacency(const Array<u32>& key, const Array<u32>& value, u32 key_count, Array<u32>& first, Array<u32>& count, Array<u32>& list) {
	first.resize(key_count + 1);
	count.resize(key_count);
	for (u32& f : first) f = 0;
	for (u32& c : count) c = 0;
	for (u32 k : key) ++first[k + 1];
	for (u32 i = 0; i < key_count; ++i) first[i + 1] += first[i];
	list.resize(key.size());
	for (u32 i = 0; i < (u32)key.size(); ++i) {
		const u32 k = key[i];
		bool exists = false;
		for (u32 j = 0; j < count[k]; ++j) exists = exists || list[first[k] + j] == value[i];
		if (!exists) list[first[k] + count[k]++] = value[i];
	}
}

} // anonymous namespace

bool buildMeshClusters(Span<const Vec3> positions, Span<const Vec3> normals, Span<const Vec2> uvs, Span<const ClusterSubmesh> submeshes, bool dilate_borders, MeshClusters& out, IAllocator& allocator, const ClusterVoxelSource* voxels) {
	PROFILE_FUNCTION();
	if (submeshes.length() == 0 || positions.length() == 0) return false;
	const u32 vertex_count = positions.length();

	Array<Vec3> dilated_positions(allocator);
	if (dilate_borders) {
		dilated_positions.resize(vertex_count);
		memcpy(dilated_positions.begin(), positions.begin(), vertex_count * sizeof(Vec3));
	}
	const Vec3* cluster_positions = dilate_borders ? dilated_positions.begin() : positions.begin();
	const Vec3* mesh_normals = normals.length() == vertex_count ? normals.begin() : nullptr;

	Array<u8> locks(allocator);
	locks.resize(vertex_count);
	memset(locks.data(), 0, locks.byte_size());

	Array<u32> remap(allocator);
	remap.resize(vertex_count);
	{
		PROFILE_BLOCK("clod position remap");
		meshopt_generatePositionRemap(remap.data(), &cluster_positions[0].x, vertex_count, sizeof(Vec3));
	}

	if (uvs.length() == vertex_count) {
		PROFILE_BLOCK("clod protect seams");
		for (u32 i = 0; i < vertex_count; ++i) {
			const u32 r = remap[i];
			if (r != i && uvs[i] != uvs[r]) locks[i] |= meshopt_SimplifyVertex_Protect;
		}
	}

	Array<Vec4> dilate_offsets(allocator);
	if (dilate_borders) {
		dilate_offsets.resize(vertex_count);
		memset(dilate_offsets.data(), 0, dilate_offsets.byte_size());
	}

	Array<u32> cluster_indices(allocator);
	Array<DagCluster> clusters(allocator);
	{
		PROFILE_BLOCK("clod initial clusterize");
		for (const ClusterSubmesh& sub : submeshes) {
			if (sub.indices.length() < 3) continue;
			clusterize(clusters, cluster_indices, cluster_positions, vertex_count, sub.indices.begin(), sub.indices.length(), -1, sub.material);
		}
		if (clusters.empty()) return false;
		for (DagCluster& cluster : clusters) {
			cluster.bounds = dagBoundsCompute(cluster_positions, vertex_count, cluster_indices.data() + cluster.index_offset, cluster.index_count, 0.f);
		}
	}

	ClusterBuildContext ctx(out, allocator, cluster_positions, dilate_borders);
	ClusterVoxelBuilder voxel_builder(allocator);
	voxel_builder.init(voxels, cluster_positions, mesh_normals, vertex_count, clusters, cluster_indices, dilate_borders);

	Array<DagCluster> pending(allocator);
	Array<u32> pending_indices(allocator);
	pending.reserve(clusters.size());
	pending_indices.reserve(u32(cluster_indices.size() * SIMPLIFY_THRESHOLD));

	int depth = 0;
	while (!clusters.empty()) {
		PROFILE_BLOCK("clod level");

		Array<PartitionGroup> groups(allocator);
		{
			PROFILE_BLOCK("clod partition");
			groups = partitionClusters(clusters, cluster_positions, cluster_indices, remap);
		}

		pending.clear();
		pending_indices.clear();

		const u32 group_count = groups.size();
		{
			PROFILE_BLOCK("clod lock boundary");
			lockBoundary(locks, clusters.data(), groups.data(), group_count, cluster_indices, remap);
		}

		Array<GroupResult> results(allocator);
		results.reserve(group_count);
		for (u32 i = 0; i < group_count; ++i) results.emplace(allocator);

		PROFILE_BLOCK("clod groups");
		// 1. Simplify each group in parallel and classify whether it continues, stops, or switches to voxels.
		jobs::forEach(group_count, 1, [&](u32 from, u32 to) {
			for (u32 i = from; i < to; ++i) {
				const DagCluster* group = clusters.data() + groups[i].offset;
				simplifyAndClassifyGroup(group, groups[i].count, groups[i].is_single_root, cluster_indices, cluster_positions, vertex_count, mesh_normals, locks, voxel_builder, results[i]);
			}
		});

		// 2. Emit pre-dilation clusters for this level and stage any groups switching to voxels.
		for (u32 i = 0; i < group_count; ++i) {
			const DagCluster* group = clusters.data() + groups[i].offset;
			results[i].refined = emitTriangleGroup(ctx, group, groups[i].count, cluster_indices, results[i].bounds, depth);
			if (results[i].to_voxels) {
				voxel_builder.voxelizeGroup(ctx, results[i].merged.data(), results[i].merged.size(), results[i].refined, results[i].voxel_level);
			}
		}

		// 3. Optionally dilate open borders (mutates dilated_positions in place) and re-clusterize simplified geometry in parallel.
		jobs::forEach(group_count, 1, [&](u32 from, u32 to) {
			Array<u64> dilate_table(allocator);
			for (u32 i = from; i < to; ++i) {
				GroupResult& res = results[i];
				if (res.stuck) continue;
				const u32 group_material = clusters[groups[i].offset].material;
				if (dilate_borders) {
					PROFILE_BLOCK("clod dilate borders");
					dilateBorders(dilated_positions.begin(), res.merged, res.simplified, locks, remap, res.bounds, dilate_offsets, dilate_table);
				}
				{
					PROFILE_BLOCK("clod clusterize group");
					clusterize(res.clusters, res.indices, cluster_positions, vertex_count, res.simplified.data(), res.simplified.size(), res.refined, group_material);
				}
				for (DagCluster& c : res.clusters) c.bounds = res.bounds;
			}
		});

		// 4. Gather next level's clusters.
		for (u32 i = 0; i < group_count; ++i) {
			GroupResult& res = results[i];
			if (res.stuck) continue;
			const u32 index_offset = pending_indices.size();
			appendSlice(pending_indices, res.indices.data(), res.indices.size());
			for (DagCluster& c : res.clusters) {
				c.index_offset += index_offset;
				pending.push(c);
			}
		}

		clusters.swap(pending);
		cluster_indices.swap(pending_indices);
		depth++;
	}

	if (voxel_builder.enabled) voxel_builder.buildStagedLevels(ctx, depth);

	closeClusterLevel(ctx);
	{
		PROFILE_BLOCK("build cluster levels");
		for (u32 i = 0; i + 1 < (u32)ctx.level_ranges.size(); i += 2) {
			if (!buildLod(out, ctx.level_ranges[i], ctx.level_ranges[i + 1])) return false;
		}
	}

	return true;
}

bool packClusterVertices(const ClusterVertexSource& source, MeshClusters& out, IAllocator& allocator) {
	PROFILE_FUNCTION();
	if (!source.positions || !source.normals || source.vertex_count == 0 || out.clusters.empty()) return false;
	const u32 vertex_count = source.vertex_count;
	const u32 cluster_count = (u32)out.clusters.size();

	double max_coordinate = 0;
	auto add_coordinate = [&](const Vec3& p) {
		max_coordinate = maximum(max_coordinate, (double)maximum(fabsf(p.x), maximum(fabsf(p.y), fabsf(p.z))));
	};
	for (u32 i = 0; i < vertex_count; ++i) add_coordinate(source.positions[i]);
	for (const Vec3& p : out.index_positions) add_coordinate(p);
	float step = 1.f / 16384.f;
	while (max_coordinate / step >= 16777216.0) step *= 2.f;
	auto to_lattice = [&](const Vec3& p, i32* result) {
		result[0] = (i32)floor((double)p.x / step + 0.5);
		result[1] = (i32)floor((double)p.y / step + 0.5);
		result[2] = (i32)floor((double)p.z / step + 0.5);
	};

	out.attribute_flags = 0;
	if (source.uvs) out.attribute_flags |= (u32)ClusterAttribute::UV;
	if (source.ao) out.attribute_flags |= (u32)ClusterAttribute::AO;
	if (source.colors) out.attribute_flags |= (u32)ClusterAttribute::COLOR;
	if (source.tangents) out.attribute_flags |= (u32)ClusterAttribute::TANGENT;
	out.attribute_stride = 4 + (source.uvs ? 4 : 0) + (source.ao ? 4 : 0) + (source.colors ? 4 : 0);

	out.vertex_headers.clear();
	out.vertex_words.clear();
	out.local_indices.clear();
	out.local_indices.reserve(out.indices.size());
	out.group_index_offsets.resize(out.groups.size() + 1);

	Array<u32> local_of(allocator);
	local_of.resize(vertex_count);
	for (u32& l : local_of) l = INVALID_INDEX;
	Array<u32> vertices(allocator);
	Array<i32> cluster_lattice(allocator);

	u64 bit_cursor = 0;
	u64 group_start_bit = 0;
	u32 current_group = MeshClusterGPU::NO_GROUP;
	auto align_cursor = [&]() { bit_cursor = (bit_cursor + 31) & ~u64(31); };
	auto write_bits = [&](u32 value, u32 count) {
		if (count == 0) return;
		const u32 word = (u32)(bit_cursor >> 5);
		const u32 shift = (u32)(bit_cursor & 31);
		while ((u32)out.vertex_words.size() < word + 2) out.vertex_words.push(0);
		out.vertex_words[word] |= value << shift;
		if (shift + count > 32) out.vertex_words[word + 1] |= value >> (32 - shift);
		bit_cursor += count;
	};

	for (u32 ci = 0; ci < cluster_count; ++ci) {
		MeshClusterGPU& cluster = out.clusters[ci];
		if (cluster.group >= (u32)out.groups.size() || (current_group != MeshClusterGPU::NO_GROUP && cluster.group < current_group)) {
			logError("Cluster ", ci, " has an invalid group");
			return false;
		}
		if (cluster.group != current_group) {
			align_cursor();
			const u32 idx_at = (u32)out.local_indices.size();
			if (current_group != MeshClusterGPU::NO_GROUP) {
				out.groups[current_group].stream_size = checkedStreamSize(bit_cursor / 8 - out.groups[current_group].stream_offset);
				for (u32 g = current_group + 1; g <= cluster.group; ++g) out.group_index_offsets[g] = idx_at;
			}
			else {
				for (u32 g = 0; g <= cluster.group; ++g) out.group_index_offsets[g] = 0;
			}
			current_group = cluster.group;
			group_start_bit = bit_cursor;
			out.groups[current_group].stream_offset = (u32)(bit_cursor / 8);
		}
		const u32 idx_count = clusterIndexCount(cluster);
		const u32 orig_first = cluster.first_index;
		cluster.first_index = (u32)out.local_indices.size() - out.group_index_offsets[current_group];

		if (idx_count == 0) {
			if (orig_first >= (u32)out.voxel_clusters.size()) {
				logError("Cluster ", ci, " has no triangles and no voxels");
				return false;
			}
			const MeshVoxelCluster& voxel = out.voxel_clusters[orig_first];
			align_cursor();
			if (bit_cursor + u64(voxel.word_count) * 32 >= (1ull << 32)) {
				logError("Vertices of clusters are larger than 512 MB");
				return false;
			}
			MeshVoxelClusterHeaderGPU vh = {};
			vh.base_voxel[0] = voxel.base[0];
			vh.base_voxel[1] = voxel.base[1];
			vh.base_voxel[2] = voxel.base[2];
			vh.brick_count = voxel.brick_count;
			vh.payload_bit_offset = (u32)(bit_cursor - group_start_bit);
			vh.voxel_size = voxel.size;
			vh.grid_origin = voxel.origin;
			MeshClusterVertexGPU header;
			memcpy(&header, &vh, sizeof(header));
			for (u32 w = 0; w < voxel.word_count; ++w) write_bits(out.voxel_words[voxel.first_word + w], 32);
			out.vertex_headers.push(header);
			continue;
		}
		vertices.clear();
		cluster_lattice.clear();
		for (u32 k = 0; k < idx_count; ++k) {
			const u32 g = out.indices[orig_first + k];
			if (local_of[g] == INVALID_INDEX) {
				local_of[g] = (u32)vertices.size();
				vertices.push(g);
				i32 p[3];
				to_lattice(out.index_positions.empty() ? source.positions[g] : out.index_positions[orig_first + k], p);
				cluster_lattice.push(p[0]);
				cluster_lattice.push(p[1]);
				cluster_lattice.push(p[2]);
			}
			if (local_of[g] >= MAX_CLUSTER_VERTICES) {
				for (u32 v : vertices) local_of[v] = INVALID_INDEX;
				logError("Cluster ", ci, " has more than ", MAX_CLUSTER_VERTICES, " vertices");
				return false;
			}
			out.local_indices.push((u8)local_of[g]);
		}
		for (u32 g : vertices) local_of[g] = INVALID_INDEX;

		MeshClusterVertexGPU header = {};
		i32 mn[3] = { 0x7fffFFFF, 0x7fffFFFF, 0x7fffFFFF };
		i32 mx[3] = { -0x7fffFFFF, -0x7fffFFFF, -0x7fffFFFF };
		Vec2 uv_min(FLT_MAX, FLT_MAX), uv_max(-FLT_MAX, -FLT_MAX);
		for (u32 v = 0; v < (u32)vertices.size(); ++v) {
			const u32 g = vertices[v];
			for (u32 a = 0; a < 3; ++a) {
				mn[a] = minimum(mn[a], cluster_lattice[v * 3 + a]);
				mx[a] = maximum(mx[a], cluster_lattice[v * 3 + a]);
			}
			if (source.uvs) {
				uv_min = minimum(uv_min, source.uvs[g]);
				uv_max = maximum(uv_max, source.uvs[g]);
			}
		}
		u32 bits[3];
		for (u32 a = 0; a < 3; ++a) {
			const u32 range = u32(mx[a] - mn[a]);
			bits[a] = 0;
			while (bits[a] < 32 && (range >> bits[a]) != 0) ++bits[a];
			if (bits[a] > MAX_CLUSTER_POSITION_BITS) {
				logError("Cluster ", ci, " is too large for its positions");
				return false;
			}
			header.pos_start[a] = mn[a];
		}
		header.vertex_count = (u32)vertices.size();
		header.pos_bit_offset = (u32)(bit_cursor - group_start_bit);
		header.pos_step = step;

		u32 uv_bits[2] = { 0, 0 };
		if (source.uvs) {
			header.uv_min[0] = uv_min.x;
			header.uv_min[1] = uv_min.y;
			header.uv_extent[0] = uv_max.x - uv_min.x;
			header.uv_extent[1] = uv_max.y - uv_min.y;
			for (u32 a = 0; a < 2; ++a) {
				while (uv_bits[a] < 16 && header.uv_extent[a] > UV_STEP * float((1u << uv_bits[a]) - 1)) ++uv_bits[a];
			}
		}
		header.uv_bits = uv_bits[0] | (uv_bits[1] << 8);

		const u32 attribute_bits = 32 + (source.uvs ? uv_bits[0] + uv_bits[1] : 0) + (source.ao ? 8 : 0) + (source.colors ? 32 : 0);
		header.pos_bits = bits[0] | (bits[1] << 8) | (bits[2] << 16) | (attribute_bits << 24);
		if (bit_cursor + u64((u32)vertices.size()) * (bits[0] + bits[1] + bits[2] + attribute_bits) >= (1ull << 32)) {
			logError("Vertices of clusters are larger than 512 MB");
			return false;
		}

		for (u32 vi = 0; vi < (u32)vertices.size(); ++vi) {
			const u32 g = vertices[vi];
			for (u32 a = 0; a < 3; ++a) write_bits(u32(cluster_lattice[vi * 3 + a] - mn[a]), bits[a]);

			const Vec3 tangent = source.tangents ? source.tangents[g] : Vec3(0, 0, 0);
			write_bits(packClusterFrame(source.normals[g], source.tangents ? &tangent : nullptr), 32);
			if (source.uvs) {
				for (u32 a = 0; a < 2; ++a) {
					const float extent = header.uv_extent[a];
					const float v = (a == 0 ? source.uvs[g].x : source.uvs[g].y) - header.uv_min[a];
					const float max_q = float((1u << uv_bits[a]) - 1);
					write_bits(extent > 0 ? (u32)clamp(floorf(v / extent * max_q + 0.5f), 0.f, max_q) : 0, uv_bits[a]);
				}
			}
			if (source.ao) write_bits(source.ao[g] & 0xff, 8);
			if (source.colors) write_bits(source.colors[g], 32);
		}
		out.vertex_headers.push(header);
	}

	for (u32 g = (current_group == MeshClusterGPU::NO_GROUP ? 0 : current_group + 1); g <= (u32)out.groups.size(); ++g) {
		out.group_index_offsets[g] = (u32)out.local_indices.size();
	}

	// shaders read two words at any bit
	const u32 words = (u32)((bit_cursor + 31) >> 5) + 2;
	while ((u32)out.vertex_words.size() < words) out.vertex_words.push(0);
	if (current_group != MeshClusterGPU::NO_GROUP) out.groups[current_group].stream_size = checkedStreamSize(u64(words) * 4 - out.groups[current_group].stream_offset);

	return true;
}

bool buildMeshPages(const MeshClusterGPU* clusters, u32 cluster_count, const MeshGroupFile* groups, u32 group_count, MeshPages& out, IAllocator& allocator) {
	PROFILE_FUNCTION();
	out.pages.clear();
	out.parents.clear();
	out.children.clear();
	out.root_bytes = 0;
	if (group_count == 0) return false;

	Array<u32> group_index_bytes(allocator);
	group_index_bytes.resize(group_count);
	for (u32& b : group_index_bytes) b = 0;
	for (u32 i = 0; i < cluster_count; ++i) {
		if (clusters[i].group >= group_count) return false;
		if (clusters[i].refined_group != MeshClusterGPU::NO_GROUP && clusters[i].refined_group >= group_count) return false;
		group_index_bytes[clusters[i].group] += clusterIndexCount(clusters[i]);
	}

	// Permanent groups are never unloaded: groups without a parent (coarsest level or stuck groups) plus the coarsest of the others up to PERMANENT_BYTES.
	auto payload_bytes = [&](u32 g) -> u64 { return u64(groups[g].stream_size) + u64(group_index_bytes[g]); };
	Array<u8> permanent(allocator);
	permanent.resize(group_count);
	u64 permanent_bytes = 0;
	for (u32 g = 0; g < group_count; ++g) {
		permanent[g] = groups[g].parent_error >= 1e30f ? 1 : 0;
		if (permanent[g]) permanent_bytes += payload_bytes(g);
	}
	out.root_bytes = (u32)minimum(permanent_bytes, (u64)0xffFFffFFu);
	for (u32 g = group_count; g > 0;) {
		--g;
		if (permanent[g]) continue;
		const u64 bytes = payload_bytes(g);
		if (permanent_bytes + bytes > MeshPageFile::PERMANENT_BYTES) break;
		permanent[g] = 1;
		permanent_bytes += bytes;
	}

	Array<u32> group_page(allocator);
	group_page.resize(group_count);
	u64 page_bytes = 0;
	for (u32 g = 0; g < group_count; ++g) {
		const u64 bytes = payload_bytes(g);
		const u32 is_permanent = permanent[g] ? 1 : 0;
		if (out.pages.empty() || out.pages.back().permanent != is_permanent || (page_bytes > 0 && page_bytes + bytes > MeshPageFile::PAGE_BYTES)) {
			out.pages.push(MeshPageFile{g, 0, is_permanent, 0, 0, 0, 0});
			page_bytes = 0;
		}
		out.pages.back().group_count++;
		group_page[g] = (u32)out.pages.size() - 1;
		page_bytes += bytes;
	}

	// Page priority: largest parent_error among its groups (non-negative floats compare as u32). Permanent pages are never requested.
	Array<float> page_error(allocator);
	page_error.resize((u32)out.pages.size());
	for (float& e : page_error) e = 0;
	for (u32 g = 0; g < group_count; ++g) {
		const float e = groups[g].parent_error;
		if (e > 0 && e < 1e30f) page_error[group_page[g]] = maximum(page_error[group_page[g]], e);
	}
	for (u32 p = 0; p < (u32)out.pages.size(); ++p) {
		if (out.pages[p].permanent) out.pages[p].priority = 0xffFFffFFu;
		else memcpy(&out.pages[p].priority, &page_error[p], sizeof(u32));
	}

	Array<u32> child_page(allocator), parent_page(allocator);
	for (u32 i = 0; i < cluster_count; ++i) {
		if (clusters[i].refined_group == MeshClusterGPU::NO_GROUP) continue;
		const u32 c = group_page[clusters[i].refined_group];
		const u32 p = group_page[clusters[i].group];
		if (c == p) continue;
		if (p < c) return false;	// must follow level order so there are no cycles
		child_page.push(c);
		parent_page.push(p);
	}
	Array<u32> first(allocator), count(allocator), list(allocator);
	buildAdjacency(child_page, parent_page, (u32)out.pages.size(), first, count, list);
	for (u32 p = 0; p < (u32)out.pages.size(); ++p) {
		out.pages[p].parent_first = (u32)out.parents.size();
		out.pages[p].parent_count = count[p];
		for (u32 j = 0; j < count[p]; ++j) {
			out.parents.push(list[first[p] + j]);
			++out.pages[list[first[p] + j]].child_count;
		}
	}
	u32 child_at = 0;
	for (MeshPageFile& page : out.pages) {
		page.child_first = child_at;
		child_at += page.child_count;
		page.child_count = 0;
	}
	out.children.resize(out.parents.size());
	for (u32 p = 0; p < (u32)out.pages.size(); ++p) {
		for (u32 j = 0; j < out.pages[p].parent_count; ++j) {
			MeshPageFile& parent = out.pages[out.parents[out.pages[p].parent_first + j]];
			out.children[parent.child_first + parent.child_count++] = p;
		}
	}
	return true;
}

} // namespace Lumix
