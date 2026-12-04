#include "core/command_line_parser.h"
#include "core/arena_allocator.h"
#include "core/associative_array.h"
#include "core/atomic.h"
#include "core/geometry.h"
#include "core/hash.h"
#include "core/job_system.h"
#include "core/log.h"
#include "core/math.h"
#include "core/os.h"
#include "core/page_allocator.h"
#include "core/path.h"
#include "core/profiler.h"
#include "core/simd_math.h"
#include "core/sort.h"
#include "core/stack_array.h"
#include "core/sync.h"
#include "cluster_streaming.h"
#include "culling_system.h"
#include "draw_stream.h"
#include "draw2d.h"
#include "engine/component_types.h"
#include "engine/engine.h"
#include "engine/file_system.h"
#include "engine/resource_manager.h"
#include "engine/world.h"
#include "evox_render.h"
#include "font.h"
#include "gpu_scene.h"
#include "gpu_scene_chunks.h"
#include "gpu/gpu.h"
#include "material.h"
#include "mesh_clusters.h"
#include "model.h"
#include "particle_system.h"
#include "pipeline.h"
#include "pose.h"
#include "render_module.h"
#include "renderer.h"
#include "shader.h"
#include "terrain.h"
#include "texture.h"

namespace Lumix {

namespace {

enum class DrawCommandTypes : u8 {
	DECAL,
	CURVE_DECAL,
	PARTICLES,
	MESH_PARTICLES,
	RIBBONS,
	RIBBON_TUBES,
};

// converts float to u32 so it can be used in radix sort
// float float_value = 0;
// u32 sort_key = floatFlip(*(u32*)&float_value);
// http://stereopsis.com/radix.html
static LUMIX_FORCE_INLINE u32 floatFlip(u32 float_bits_value) {
	u32 mask = -i32(float_bits_value >> 31) | 0x80000000;
	return float_bits_value ^ mask;
}

// sort key:
// bucket 64-56
// depth bits 31 - 0; if bucket is depth sorted
// mesh key 31 - 8; if bucket is not depth sorted

static constexpr u64 SORT_KEY_BUCKET_SHIFT = 56;

static constexpr u64 SORT_VALUE_EMITTER_SHIFT = 40;
static constexpr u32 SORT_VALUE_TYPE_MASK = (1 << 5) - 1;
static constexpr u64 SORT_VALUE_MESH_IDX_SHIFT = 40;
static constexpr u64 SORT_VALUE_TYPE_SHIFT = 32;

enum class SortKey : u64;
enum class SortValue : u64;

// sort key makers
LUMIX_FORCE_INLINE SortKey makeDecalSortKey(const Material* material, u8 bucket) {
	return SortKey(material->getSortKey() | ((u64)bucket << SORT_KEY_BUCKET_SHIFT));
}

LUMIX_FORCE_INLINE SortKey makeParticleSortKey(const Material* material, u8 bucket) {
	return SortKey(material->getSortKey() | ((u64)bucket << SORT_KEY_BUCKET_SHIFT));
}

// sort value makers
LUMIX_FORCE_INLINE SortValue makeParticleSortValue(EntityPtr entity, u32 emitter_idx) {
	const u64 type_mask = (u64)DrawCommandTypes::PARTICLES << SORT_VALUE_TYPE_SHIFT;
	return SortValue(entity.index | type_mask | ((u64)emitter_idx << SORT_VALUE_EMITTER_SHIFT));
}

LUMIX_FORCE_INLINE SortValue makeMeshParticleSortValue(EntityPtr entity, u32 emitter_idx) {
	const u64 type_mask = (u64)DrawCommandTypes::MESH_PARTICLES << SORT_VALUE_TYPE_SHIFT;
	return SortValue(entity.index | type_mask | ((u64)emitter_idx << SORT_VALUE_EMITTER_SHIFT));
}

LUMIX_FORCE_INLINE SortValue makeRibbonsSortValue(EntityPtr entity, u32 emitter_idx) {
	const u64 type_mask = (u64)DrawCommandTypes::RIBBONS << SORT_VALUE_TYPE_SHIFT;
	return SortValue(entity.index | type_mask | ((u64)emitter_idx << SORT_VALUE_EMITTER_SHIFT));
}

LUMIX_FORCE_INLINE SortValue makeRibbonTubesSortValue(EntityPtr entity, u32 emitter_idx) {
	const u64 type_mask = (u64)DrawCommandTypes::RIBBON_TUBES << SORT_VALUE_TYPE_SHIFT;
	return SortValue(entity.index | type_mask | ((u64)emitter_idx << SORT_VALUE_EMITTER_SHIFT));
}

LUMIX_FORCE_INLINE SortValue makeDecalSortValue(EntityPtr entity) {
	return SortValue(entity.index | (u64(DrawCommandTypes::DECAL) << SORT_VALUE_TYPE_SHIFT));
}

LUMIX_FORCE_INLINE SortValue makeCurveDecalSortValue(EntityPtr entity) {
	return SortValue(entity.index | (u64(DrawCommandTypes::CURVE_DECAL) << SORT_VALUE_TYPE_SHIFT));
}


struct GlobalState {
	struct SMSlice {
		Matrix3x4 world_to_slice;
		float size;
		float rcp_size;
		float size_world;
		float texel_world;
	};
	SMSlice sm_slices[4];
	Matrix camera_projection;
	Matrix camera_prev_projection;
	Matrix camera_projection_no_jitter;
	Matrix camera_prev_projection_no_jitter;
	Matrix camera_inv_projection;
	Matrix camera_view;
	Matrix camera_inv_view;
	Matrix camera_view_projection;
	Matrix camera_view_projection_no_jitter;
	Matrix camera_prev_view_projection_no_jitter;
	Matrix camera_inv_view_projection;
	Matrix camera_reprojection;
	Matrix camera_ws_to_prev_ndc_no_jitter;	// camera_reprojection * camera_view_projection_no_jitter, the vertex shaders of meshes do it for every vertex otherwise
	Vec4 cam_world_pos;
	Vec4 view_dir;
	Vec4 fog_scattering;
	Vec4 to_prev_frame_camera_translation;
	Vec4 light_direction;
	Vec4 light_color;
	IVec2 random_uint2;
	Vec2 random_vec2_normalized;
	IVec2 framebuffer_size;
	Vec2 rcp_framebuffer_size;
	Vec2 pixel_jitter;
	Vec2 prev_pixel_jitter;
	float fog_enabled;
	float fog_top;
	float light_intensity;
	float light_indirect_intensity;
	float time;
	float frame_time_delta;
	float shadow_cam_depth_range;
	float shadow_cam_rcp_depth_range;
	u32 frame_idx;
	gpu::BindlessHandle shadowmap_bindless; 
	gpu::BindlessHandle shadow_atlas_bindless;
	gpu::BindlessHandle reflection_probes_bindless;
};

struct ShadowAtlas {
	static constexpr u32 SIZE = 2048;
	static constexpr u32 SLOTS = 1 + 4 + 32; // sum of group sizes, see add()

	ShadowAtlas(IAllocator& allocator)
		: map(allocator)
	{
		for (EntityPtr& e : inv_map) e = INVALID_ENTITY;
	}

	void clear() {
		for (EntityPtr& e : inv_map) e = INVALID_ENTITY;
		map.clear();
	}

	// must match getShadowAtlasResolution in shader
	static Vec4 getUV(u32 idx) {
		switch(getGroup(idx)) {
			case 0: return Vec4(0, 0, 0.5f, 0.5f);
			case 1: return Vec4(
				0.5f + ((idx - 1) % 2) * 0.25f,
				((idx - 1) / 2) * 0.25f,
				0.25f,
				0.25f
			);
			case 2: return Vec4(
				((idx - 5) % 8) * 0.125f,
				0.5f + ((idx - 5) / 8) * 0.125f,
				0.125f,
				0.125f
			);
		}
		ASSERT(false);
		return Vec4(-1);
	}

	static u32 getGroup(u32 idx) {
		if (idx < 1) return 0;
		if (idx < 5) return 1;
		return 2;
	}

	u32 add(u32 group, EntityRef e) {
		ASSERT(group < 3);
		u32 group_starts[] = { 0, 1, 5 };
		u32 group_sizes[] = { 1, 4, 32 };

		for (u32 i = group_starts[group], c = group_starts[group] + group_sizes[group]; i < c; ++i) {
			if (!inv_map[i].isValid()) {
				map.insert(e, i);
				inv_map[i] = e;
				return i;
			}
		}
		ASSERT(false);
		return -1;
	}

	void remove(EntityRef e) {
		auto iter = map.find(e);
		u32 idx = iter.value();
		map.erase(iter);
		inv_map[idx] = INVALID_ENTITY;
	}

	gpu::TextureHandle texture = gpu::INVALID_TEXTURE;
	HashMap<EntityRef, u32> map;
	EntityPtr inv_map[64];
};

static const float SHADOW_CAM_FAR = 500.0f;

} // anonymous namespace

void bindPulledBuffers(DrawStream& stream, UniformPool& pool, gpu::BufferHandle vertices, gpu::BufferHandle instances, u32 instances_offset, gpu::BufferHandle bones) {
	const Mesh::VertexBufferBinding binding = {
		gpu::getBindlessHandle(vertices).value,
		instances ? gpu::getBindlessHandle(instances).value : 0,
		instances_offset,
		bones ? gpu::getBindlessHandle(bones).value : 0
	};
	const TransientSlice slice = alloc(pool, &binding, sizeof(binding));
	stream.bindUniformBuffer(UniformBuffer::VERTEX_BUFFER, slice.buffer, slice.offset, slice.size);
}

// use to wait for all jobs in the group to finish
struct JobsGroup {
	AtomicI32 counter = 0;
	jobs::Signal signal;

	// beginJob can only be called between begin()/end() pair
	void begin() {
		ASSERT(counter == 0);
		counter = 1;
		jobs::turnRed(&signal);
	}

	void end() {
		endJob();
	}

	void beginJob() {
		counter.inc();
	}

	void endJob() {
		if (counter.dec() == 1) {
			jobs::turnGreen(&signal);
		} 
	}

	// wait until all endJobs are called
	void wait() {
		jobs::wait(&signal);
	}
};

// Counts of the GPU cluster culling (the selected and occluded lists, the work queues), read back some frames after the cull and pushed to the profiler.
// One instance for each read, it deletes itself in the callback, which runs on the render thread (with an empty span if the read failed).
struct SceneStatsRead {
	enum Kind : u32 { SELECTED, OCCLUDED, CULL, VOXELS, VOXEL_POOL, VOXEL_CULL };			// what is read: selected count, occluded count, the counters of the cull (COUNTER_* of scene_layout.hlsli), the bricks of voxels of a view, the end of the pool of bricks
	enum Stat : u32 { STAT_SELECTED, STAT_OCCLUDED, STAT_CHUNKS, STAT_VOXEL_BRICKS, STAT_VOXEL_TESTED, STAT_VOXEL_FRUSTUM, STAT_VOXEL_HZB, STAT_CANDIDATES, STAT_GROUP_ENTRIES, STAT_COUNT };
	enum View : u32 { VIEW_MAIN, VIEW_SHADOW, VIEW_SHADOW_0, VIEW_SHADOW_3 = VIEW_SHADOW_0 + 3, VIEW_MAIN_POST, VIEW_COUNT };
	static constexpr u32 CULL_WORDS = 6; // COUNTER_COUNT in scene_layout.hlsli

	static View getView(bool post, bool is_shadow, i32 shadow_slice) {
		if (post) return VIEW_MAIN_POST;
		if (!is_shadow) return VIEW_MAIN;
		if (shadow_slice < 0) return VIEW_SHADOW;
		return View(VIEW_SHADOW_0 + minimum((u32)shadow_slice, 3u));
	}

	static void pushStat(Stat stat, View view, u32 value) {
		#define VIEW_NAMES(p) { p " (main)", p " (shadow)", p " (shadow 0)", p " (shadow 1)", p " (shadow 2)", p " (shadow 3)", p " (main post)" }
		static const char* const names[STAT_COUNT][VIEW_COUNT] = {
			VIEW_NAMES("Selected clusters"), VIEW_NAMES("Occluded clusters"), VIEW_NAMES("Chunk items"), VIEW_NAMES("Voxel bricks"), VIEW_NAMES("Voxel bricks in selected clusters"), VIEW_NAMES("Voxel bricks outside frustum"), VIEW_NAMES("Voxel bricks hidden by HZB"), VIEW_NAMES("Leaf cull candidates"), VIEW_NAMES("Group ranges")
		};
		#undef VIEW_NAMES
		static u32 ids[STAT_COUNT][VIEW_COUNT];
		static bool created[STAT_COUNT][VIEW_COUNT] = {};
		if (!created[stat][view]) {
			ids[stat][view] = profiler::createCounter(names[stat][view], 0);
			created[stat][view] = true;
		}
		profiler::pushCounter(ids[stat][view], (float)value);
	}

	// how much a list went over its capacity (the counters count what was appended, the entries beyond the capacity were dropped), zero if all is fine
	static void pushOverflow(const char* name, u32 count, u32 capacity) {
		static const char* names[8];
		static u32 ids[8];
		u32 i = 0;
		while (i < 8 && names[i] && names[i] != name) ++i;
		if (i == 8) return;
		if (!names[i]) {
			names[i] = name;
			ids[i] = profiler::createCounter(name, 0);
		}
		profiler::pushCounter(ids[i], count > capacity ? (float)(count - capacity) : 0.f);
	}

	void onRead(Span<const u8> data) {
		const u32 words = kind == VOXEL_POOL ? 5 : kind == VOXEL_CULL ? 3 : kind == CULL ? CULL_WORDS : 1;
		if (data.length() >= words * sizeof(u32)) {
			u32 v[CULL_WORDS];
			memcpy(v, data.begin(), words * sizeof(u32));
			switch (kind) {
				case SELECTED:
					pushStat(STAT_SELECTED, view, v[0]);
					pushOverflow("Selected clusters overflow", v[0], capacity0);
					break;
				case OCCLUDED:
					pushStat(STAT_OCCLUDED, view, v[0]);
					pushOverflow("Occluded clusters overflow", v[0], capacity0);
					break;
				case VOXELS:
					pushStat(STAT_VOXEL_BRICKS, view, v[0]);
					break;
				case VOXEL_CULL:
					pushStat(STAT_VOXEL_TESTED, view, v[0]);
					pushStat(STAT_VOXEL_FRUSTUM, view, v[1]);
					pushStat(STAT_VOXEL_HZB, view, v[2]);
					break;
				case VOXEL_POOL:
					pushOverflow("Voxel bricks overflow", v[0], capacity0);
					pushOverflow("Occluded voxel bricks overflow", v[4], capacity1);
					break;
				case CULL:
					pushStat(STAT_CHUNKS, view, v[1]);			// COUNTER_CHUNK
					pushOverflow("Chunk items overflow", v[1], capacity1);
					pushStat(STAT_GROUP_ENTRIES, view, v[4]);	// COUNTER_GROUP_ENTRIES: the ranges of groups of the needed levels
					pushStat(STAT_CANDIDATES, view, v[5]);		// COUNTER_CANDIDATES: the clusters that LEAF_CULL tests
					break;
			}
		}
		LUMIX_DELETE(*allocator, this);
	}

	IAllocator* allocator;
	Kind kind;
	View view;
	u32 capacity0;
	u32 capacity1;
};

struct PipelineImpl final : Pipeline {
	struct Bucket {
		Bucket(Renderer& renderer) 
			: stream(renderer)
		{
			for (DrawStream*& s : substreams) {
				s = &stream.createSubstream();
			}
		}

		u8 layer;
		char layer_name[32];
		BucketDesc::Sort sort = BucketDesc::DEFAULT;
		u64 define_mask = 0;
		gpu::StateFlags state = gpu::StateFlags::DEPTH_WRITE | gpu::StateFlags::DEPTH_FN_GREATER;
		DrawStream stream;
		DrawStream* substreams[32];
	};

	struct Sorter {
		struct alignas(4096) Page {
			struct Header {
				Page* next = nullptr;
				u32 count = 0;
			} header;

			static constexpr u32 MAX_COUNT = (PageAllocator::PAGE_SIZE - sizeof(Header)) / sizeof(u64) / 2;
			SortKey keys[MAX_COUNT];
			SortValue values[MAX_COUNT];
		};

		static_assert(sizeof(Page) == PageAllocator::PAGE_SIZE);

		struct Inserter {
			Inserter(Sorter& sorter) 
				: sorter(sorter)
			{
				first_page = last_page = getNewPage();
			}

			Page* getNewPage() {
				void* mem = sorter.page_allocator.allocate();
				return new (NewPlaceholder(), mem) Page;
			}

			void push(SortKey key, SortValue value) {
				if (last_page->header.count == lengthOf(last_page->keys)) {
					Page* p = getNewPage();
					last_page->header.next = p;
					last_page = p;
				}
				const u32 c = last_page->header.count;
				last_page->keys[c] = key;
				last_page->values[c] = value;
				last_page->header.count = c + 1;
			}

			~Inserter() {
				jobs::MutexGuard guard(sorter.mutex);
				if (!sorter.first_page) {
					sorter.first_page = first_page;
					sorter.last_page = last_page;
					return;
				}

				sorter.last_page->header.next = first_page;
				sorter.last_page = last_page;
			}

			Page* first_page = nullptr;
			Page* last_page = nullptr;
			Sorter& sorter;
		};

		Sorter(IAllocator& allocator, PageAllocator& page_allocator)
			: allocator(allocator)
			, page_allocator(page_allocator)
			, keys(allocator)
			, values(allocator)
		{}

		Sorter(Sorter&& rhs)
			: allocator(rhs.allocator)
			, page_allocator(rhs.page_allocator)
			, first_page(rhs.first_page)
			, last_page(rhs.last_page)
			, keys(rhs.keys.move())
			, values(rhs.values.move())
		{
			// we can't move sorters after inserters have been created, since it holds reference to sorter
			// this check does not cover all cases, but it's better than nothing
			ASSERT(first_page == nullptr);
		}

		~Sorter() {
			Page* p = first_page;
			while (p) {
				Page* n = p->header.next;
				page_allocator.deallocate(p);
				p = n;
			}
		}

		void operator=(Sorter&&) = delete;

		void pack() {
			u32 count = 0;
			Page* p = first_page;
			while (p) {
				count += p->header.count;
				p = p->header.next;
			}

			keys.resize(count);
			values.resize(count);

			p = first_page;
			u32 offset =0 ;
			while (p) {
				if (p->header.count) {
					memcpy(&keys[offset], p->keys, sizeof(p->keys[0]) * p->header.count);
					memcpy(&values[offset], p->values, sizeof(p->values[0]) * p->header.count);
					offset += p->header.count;
				}
				p = p->header.next;
			}

			p = first_page;
			while (p) {
				Page* n = p->header.next;
				page_allocator.deallocate(p);
				p = n;
			}
			first_page = last_page = nullptr;
		}

		IAllocator& allocator;
		PageAllocator& page_allocator;
		Page* first_page = nullptr;
		Page* last_page = nullptr;
		jobs::Mutex mutex;
		Array<u64> keys;
		Array<u64> values;
	};

	// Indirect dispatch argument byte offsets in m_scene_cull_args / m_voxel_args (matching scene_layout.hlsli)
	static constexpr u32 ARGS_MODEL_INSTANCES = 0;
	static constexpr u32 ARGS_POST = 16;
	static constexpr u32 ARGS_BIN = 48;
	static constexpr u32 ARGS_CHUNK_INSTANCES = 64;
	static constexpr u32 ARGS_LEAVES = 80;
	static constexpr u32 ARGS_GROUPS = 96;
	static constexpr u32 VOXEL_ARGS_EXPAND = 0;
	static constexpr u32 VOXEL_ARGS_RETEST = 16;

	// Shared HZB occlusion culling block, matching HZBUniforms in hzb_common.hlsli
	struct HZBUniforms {
		Vec4 prev_vp[4];
		Vec4 cur_vp[4];
		Vec4 prev_delta;
		u32 mode;
		gpu::BindlessHandle prev;
		gpu::BindlessHandle cur;
		u32 mips;
		float size[2];
		u32 pad[2];
	};
	static_assert(sizeof(HZBUniforms) == 176);

	// The uniforms of cluster_cull.hlsl
	struct ClusterViewUniforms {
		Vec4 planes[6];
		Vec4 cull_offset;		// camera of the drawing - camera of the culling, for the depth bins
		float lod_k;
		u32 is_ortho;
		gpu::BindlessHandle items;
		u32 selected_capacity;
		i32 cam_p[3];			// the camera in the fixed point of the GPU scene
		gpu::RWBindlessHandle scratch;
		float cam_frac[3];
		gpu::RWBindlessHandle selected;
		gpu::BindlessHandle models;		// GPUClusterModel[]
		gpu::BindlessHandle instances;	// the model instances of the GPU scene
		gpu::BindlessHandle chunks;		// the chunks of instanced models
		gpu::BindlessHandle cluster_data;	// the buffer with clusters, levels and groups of all meshes
		gpu::RWBindlessHandle counts;
		gpu::RWBindlessHandle feedback;	// streaming of clusters, see ClusterStreamer::getFeedbackBuffer
		gpu::RWBindlessHandle occluded;	// clusters hidden by pass 1 HZB, re-tested by POST_OCCLUDED
		gpu::RWBindlessHandle args;		// indirect dispatch args, ARGS_GROUPS (GROUP_ARGS), ARGS_LEAVES (LEAF_ARGS) and ARGS_POST (POST_ARGS)
		gpu::RWBindlessHandle voxel_clusters;	// selected voxel clusters (index_count == 0)
		gpu::BindlessHandle occluded_ro;	// read-only view of occluded, for POST_OCCLUDED
		u32 feedback_capacity;			// page ids (bits) in the feedback, 0: no feedback
		u32 occluded_capacity;			// entries of occluded
		gpu::BindlessHandle bounds;		// GPUSceneBounds[] of the model instances, for the instances that POST_OCCLUDED tests
		u32 padding[3];
		HZBUniforms hzb;
	};
	static_assert(sizeof(ClusterViewUniforms) == 400);

	struct View {
		View(ArenaAllocator& allocator, PageAllocator& page_allocator) 
			: sorter(allocator, page_allocator)
			, buckets(allocator)
		{}
		~View() {
			ASSERT((ready.state & 1) == 0);
		}

		View(View&& rhs) = delete;
		View(const View& rhs) = delete;
		void operator=(View&&) = delete;

		Array<Bucket> buckets;
		Sorter sorter;
		CullResult* renderables = nullptr;
		CameraParams cp;
		u8 layer_to_bucket[255];
		jobs::Signal ready;

		// Occlusion culling in two passes (Pipeline::cull with `occlusion`), the values are copied when the view is made and when the pyramid of the frame is built: the
		// culling runs in jobs, the pipeline changes them.
		bool occlusion = false;			// the first pass skips the clusters that the pyramid of the previous frame hides, renderPostCull draws the visible ones
		bool hzb_prev_valid = false;	// there is a pyramid of the previous frame (without it nothing is skipped)
		gpu::TextureHandle hzb_prev = gpu::INVALID_TEXTURE;
		gpu::TextureHandle hzb_cur = gpu::INVALID_TEXTURE;	// the pyramid made after the first pass
		Vec4 hzb_prev_vp[4];
		DVec3 hzb_prev_pos;
		u32 hzb_mips = 0;
		IVec2 hzb_size = IVec2(0, 0);
	};

	PipelineImpl(Renderer& renderer, PipelineType type, IAllocator& allocator)
		: m_allocator(allocator)
		, m_renderer(renderer)
		, m_type(type)
		, m_module(nullptr)
		, m_draw2d(m_allocator, &renderer.getFontManager())
		, m_output(INVALID_RENDERBUFFER)
		, m_shadow_atlas(m_allocator)
		, m_textures(m_allocator)
		, m_buffers(m_allocator)
		, m_views(m_allocator)
		, m_render_states(m_allocator)
		, m_instance_data(m_allocator)
	{
		m_viewport.w = m_viewport.h = 800;
		ResourceManagerHub& rm = renderer.getEngine().getResourceManager();
		m_blit_shader = rm.load<Shader>(Path("engine/shaders/common/blit.hlsl"));
		m_draw2d_shader = rm.load<Shader>(Path("engine/shaders/editor/draw2d.hlsl"));
		m_downscale_depth_shader = rm.load<Shader>(Path("engine/shaders/common/downscale_depth.hlsl"));
		m_debug_shape_shader = rm.load<Shader>(Path("engine/shaders/editor/debug_shape.hlsl"));
		m_cluster_shader = rm.load<Shader>(Path("engine/shaders/gpu_scene/cluster_cull.hlsl"));
		m_scene_cull_shader = rm.load<Shader>(Path("engine/shaders/gpu_scene/scene_cull.hlsl"));
		m_hzb_shader = rm.load<Shader>(Path("engine/shaders/gpu_scene/hzb.hlsl"));
		m_scene_variants_shader = rm.load<Shader>(Path("engine/shaders/gpu_scene/scene_variants.hlsl"));
		m_flatten_shader = rm.load<Shader>(Path("engine/shaders/common/flatten_cube.hlsl"));
		m_voxel_bricks_shader = rm.load<Shader>(Path("engine/shaders/voxels/voxel_bricks.hlsl"));
		m_voxel_shader = rm.load<Shader>(Path("engine/shaders/voxels/voxels.hlsl"));

		m_draw2d.clear();

		float cube_verts[] = {
			-1, -1, -1,
			1, -1, -1,
			1, -1, 1,
			-1, -1, 1,
			-1, 1, -1,
			1, 1, -1,
			1, 1, 1,
			-1, 1, 1
		};
		const Renderer::MemRef vb_mem = m_renderer.copy(cube_verts, sizeof(cube_verts));
		m_cube_vb = m_renderer.createBuffer(vb_mem, gpu::BufferFlags::IMMUTABLE, "cube");

		u16 cube_indices[] = {
			0, 1, 2,
			0, 2, 3,
			4, 6, 5,
			4, 7, 6,
			0, 4, 5,
			0, 5, 1,
			2, 6, 7,
			2, 7, 3,
			0, 3, 7,
			0, 7, 4,
			1, 6, 2,
			1, 5, 6
		};

		const Renderer::MemRef ib_mem = m_renderer.copy(cube_indices, sizeof(cube_indices));
		m_cube_ib = m_renderer.createBuffer(ib_mem, gpu::BufferFlags::IMMUTABLE, "cube_indices");

		// the screen-space quad of a brick of voxels, the corner is bit 0: x, bit 1: y of SV_VertexID (voxels.hlsl)
		const u16 voxel_indices[6] = { 0, 2, 1, 1, 2, 3 };
		const Renderer::MemRef voxel_ib_mem = m_renderer.copy(voxel_indices, sizeof(voxel_indices));
		m_voxel_quad_ib = m_renderer.createBuffer(voxel_ib_mem, gpu::BufferFlags::IMMUTABLE, "voxel quad indices");

		createClusterBuffers();



		// decals pull vertices of the cube (float3 positions) and their instances, see decal.hlsl
		const AttributeSemantic cube_semantics[] = { AttributeSemantic::POSITION };
		VertexDecl cube_decl;
		cube_decl.addAttribute(0, 3, AttributeType::FLOAT, 0);
		m_cube_pulling_defines = m_renderer.getSemanticDefines(Span(cube_semantics), cube_decl, 12);


		if (m_type == PipelineType::PREVIEW) m_clear_color = { 0.2f, 0.2f, 0.2f };

		m_mesh_instance_define_idx = m_renderer.getShaderDefineIdx("MESH_INSTANCE");
		m_skinned_define_idx = m_renderer.getShaderDefineIdx("SKINNED");
		m_mesh_particle_define_idx = m_renderer.getShaderDefineIdx("MESH_PARTICLE");
	}

	~PipelineImpl()
	{
		for (void* ptr : m_instance_data) m_allocator.deallocate(ptr);
		for (RenderPlugin* plugin : m_renderer.getPlugins()) {
			plugin->pipelineDestroyed(*this);
		}

		DrawStream& stream = m_renderer.getEndFrameDrawStream();
		for (gpu::TextureHandle t : m_textures) stream.destroy(t);
		for (gpu::BufferHandle b : m_buffers) stream.destroy(b);

		m_blit_shader->decRefCount();
		m_draw2d_shader->decRefCount();
		m_downscale_depth_shader->decRefCount();
		m_debug_shape_shader->decRefCount();
		m_cluster_shader->decRefCount();
		m_scene_cull_shader->decRefCount();
		m_hzb_shader->decRefCount();
		for (gpu::TextureHandle t : m_hzb) {
			if (t) stream.destroy(t);
		}
		m_scene_variants_shader->decRefCount();
		m_flatten_shader->decRefCount();
		m_voxel_bricks_shader->decRefCount();
		m_voxel_shader->decRefCount();

		stream.destroy(m_cube_ib);
		stream.destroy(m_cube_vb);
		stream.destroy(m_voxel_quad_ib);
		if (m_voxel_bricks) stream.destroy(m_voxel_bricks);
		if (m_voxel_quads) stream.destroy(m_voxel_quads);
		if (m_voxel_counters) stream.destroy(m_voxel_counters);
		if (m_voxel_occluded) stream.destroy(m_voxel_occluded);
		if (m_voxel_clusters) stream.destroy(m_voxel_clusters);
		if (m_voxel_args) stream.destroy(m_voxel_args);
		if (m_scene_cull_counter) stream.destroy(m_scene_cull_counter);
		if (m_scene_cull_args) stream.destroy(m_scene_cull_args);
		if (m_scene_tree_items) stream.destroy(m_scene_tree_items);
		if (m_scene_chunk_items) stream.destroy(m_scene_chunk_items);
		if (m_scene_selected) stream.destroy(m_scene_selected);
		if (m_scene_occluded) stream.destroy(m_scene_occluded);
		if (m_scene_counters) stream.destroy(m_scene_counters);
		if (m_scene_commands) stream.destroy(m_scene_commands);
		if (m_scene_cluster_commands) stream.destroy(m_scene_cluster_commands);
		if (m_scene_out) stream.destroy(m_scene_out);
		stream.destroy(m_shadow_atlas.texture);
		stream.destroy(m_cluster_buffers.clusters.buffer);
		stream.destroy(m_cluster_buffers.lights.buffer);
		stream.destroy(m_cluster_buffers.maps.buffer);
		stream.destroy(m_cluster_buffers.env_probes.buffer);
		stream.destroy(m_cluster_buffers.refl_probes.buffer);
		
		if (m_blit_screen_program) {
			stream.destroy(m_blit_screen_program);
		}
	}

	const Viewport& getViewport() override {
		return m_viewport;
	}

	void setClearColor(Vec3 color) override { m_clear_color = color; }
	Vec3 getClearColor() const override { return m_clear_color; }
	gpu::BindlessHandle getShadowAtlasBindless() const override { return m_shadow_atlas.texture ? gpu::getBindlessHandle(m_shadow_atlas.texture) : gpu::INVALID_BINDLESS_HANDLE; }

	void setViewport(const Viewport& viewport) override 
	{
		m_viewport = viewport;
		m_display_size.x = m_viewport.w;
		m_display_size.y = m_viewport.h;
		m_viewport.w = i32(m_viewport.w / m_render_to_display_scale);
		m_viewport.h = i32(m_viewport.h / m_render_to_display_scale);
		if (m_first_set_viewport) {
			m_prev_viewport = viewport;
			m_first_set_viewport = false;
		}
	}

	void prepareShadowCameras(GlobalState& global_state)
	{
		for (int slice = 0; slice < 4; ++slice) {
			const int shadowmap_width = 1024;

			const World& world = m_module->getWorld();
			const EntityPtr light = m_module->getActiveEnvironment();
			const Vec4 cascades = light.isValid() ? m_module->getEnvironmentShadowmapCascades((EntityRef)light) : Vec4(3, 10, 60, 150);
			const Matrix light_mtx = light.isValid() ? world.getRelativeMatrix((EntityRef)light, m_viewport.pos) : Matrix::IDENTITY;

			const float camera_height = (float)m_viewport.h;
			const float camera_fov = m_viewport.fov;
			const float camera_ratio = m_viewport.w / camera_height;
			const float split_distances[] = { 0.1f, cascades.x, cascades.y, cascades.z, cascades.w };

			Frustum camera_frustum;
			if (m_viewport.is_ortho) {
				const float ratio = m_viewport.h > 0 ? m_viewport.w / (float)m_viewport.h : 1;
				camera_frustum.computeOrtho(Vec3::ZERO
					, m_viewport.rot * Vec3(0, 0, -1)
					, m_viewport.rot * Vec3(0, 1, 0)
					, m_viewport.ortho_size * ratio
					, m_viewport.ortho_size
					, split_distances[slice]
					, split_distances[slice + 1]);
			}
			else {
				camera_frustum.computePerspective(Vec3::ZERO,
					m_viewport.rot * Vec3(0, 0, -1),
					m_viewport.rot * Vec3(0, 1, 0),
					camera_fov,
					camera_ratio,
					split_distances[slice],
					split_distances[slice + 1]);
			}

			const Sphere frustum_bounding_sphere = camera_frustum.computeBoundingSphere();
			const float bb_size = frustum_bounding_sphere.radius;
			const Vec3 light_forward = light_mtx.getZVector();

			const Vec3 view_dir = m_viewport.rot * Vec3(0, 0, -1);
			const Vec3 xvec = normalize(cross(light_forward, view_dir));
			const Vec3 yvec = normalize(cross(light_forward, xvec));

			Vec2 min = Vec2(FLT_MAX);
			Vec2 max = Vec2(-FLT_MAX);
			for (u32 i = 0; i < 8; ++i) {
				const Vec2 proj = Vec2(dot(xvec, camera_frustum.points[i]), dot(yvec, camera_frustum.points[i]));
				min.x = minimum(min.x, proj.x);
				min.y = minimum(min.y, proj.y);
				max.x = maximum(max.x, proj.x);
				max.y = maximum(max.y, proj.y);
			}

			const float ortho_size = maximum(max.x - min.x, max.y - min.y) * 0.5f;
			Vec3 shadow_cam_pos = xvec * (max.x + min.x) * 0.5f;
			shadow_cam_pos += yvec * (max.y + min.y) * 0.5f;
			shadow_cam_pos -= light_forward * (SHADOW_CAM_FAR - 2 * bb_size);
			Matrix view_matrix;
			view_matrix.lookAt(shadow_cam_pos, shadow_cam_pos + light_forward, yvec);

			const float ymul = gpu::isOriginBottomLeft() ? 0.5f : -0.5f;
			const Matrix bias_matrix(
				Vec4(0.5, 0.0, 0.0, 0.0),
				Vec4(0.0, ymul, 0.0, 0.0),
				Vec4(0.0, 0.0, 1.0, 0.0),
				Vec4(0.5, 0.5, 0.0, 1.0));

			Viewport& vp = m_shadow_camera_viewports[slice];
			vp.is_ortho = true;
			vp.w = shadowmap_width;
			vp.h = shadowmap_width;
			vp.ortho_size = ortho_size;
			vp.pos = m_viewport.pos + shadow_cam_pos;
			vp.rot = view_matrix.getRotation().conjugated();
			vp.near = 0;
			vp.far = SHADOW_CAM_FAR + 2 * bb_size;

			view_matrix = vp.getView(m_viewport.pos);

			const Matrix projection_matrix = vp.getProjectionNoJitter();
			const Matrix m = bias_matrix * projection_matrix * view_matrix;

			global_state.sm_slices[slice].world_to_slice = Matrix4x3(m).transposed();
			global_state.sm_slices[slice].size = shadowmap_width;
			global_state.sm_slices[slice].rcp_size = 1.f / shadowmap_width;
			global_state.sm_slices[slice].size_world = bb_size * 2;
			global_state.sm_slices[slice].texel_world = global_state.sm_slices[slice].size_world * global_state.sm_slices[slice].rcp_size;
			global_state.shadow_cam_depth_range = SHADOW_CAM_FAR;
			global_state.shadow_cam_rcp_depth_range = 1.f / SHADOW_CAM_FAR;

			//findExtraShadowcasterPlanes(light_forward, camera_frustum, &cp.frustum);
		}
	}

	bool bakeShadow(const PointLight& light, u32 atlas_idx) {
		PROFILE_FUNCTION();
		if (!m_flatten_shader->isReady()) return false;

		m_renderer.releaseRenderbuffer(m_output);
		UniformPool& uniform_pool = m_renderer.getUniformPool();
		m_output = INVALID_RENDERBUFFER;
		const World& world = m_module->getWorld();
		const Viewport backup_viewport = m_viewport;

		beginBlock("bake_shadow");
		const Vec4 uv = ShadowAtlas::getUV(atlas_idx);
		m_viewport = {};
		m_viewport.is_ortho = false;
		m_viewport.pos = world.getPosition(light.entity);
		m_viewport.near = 0.1f;
		m_viewport.far = light.range;
		m_viewport.w = u32(ShadowAtlas::SIZE * uv.z + 0.5f);
		m_viewport.h = u32(ShadowAtlas::SIZE * uv.w + 0.5f);
		
		const BucketDesc bucket[] = {{ .layer = "default", .define = "DEPTH"}};

		// we treat every light with fov > PI as omnidirecitonal
		if (light.fov > PI) {
			const u32 face_size = m_viewport.w;
			DrawStream& stream = m_renderer.getDrawStream();
			RenderBufferHandle depthbuf = m_renderer.createRenderbuffer({
				.size = {m_viewport.w, m_viewport.h},
				.format = gpu::TextureFormat::D32,
				.debug_name = "bake_shadow_depth",
			});

			const Quat faces_rot[] = {
				Quat(Vec3(0, 1, 0), -PI * 0.5f),
				Quat(Vec3(0, 1, 0), PI * 0.5f),
				Quat(Vec3(1, 0, 0), PI * 0.5f),
				Quat(Vec3(1, 0, 0), -PI * 0.5f),
				Quat(Vec3(0, 1, 0), 0),
				Quat(Vec3(0, 1, 0), PI)
			};
			
			for (u32 i = 0; i < 6; ++i) {
				// render scene
				m_renderer.setRenderTargets({}, depthbuf);
				clear(gpu::ClearFlags::ALL, 0, 0, 0, 1, 0);
				
				m_viewport.fov = PI * 0.5f;
				m_viewport.rot = faces_rot[i];
				CameraParams cp = getMainCamera();
				pass(cp);

				u32 view_idx = cull(cp, bucket);
				renderBucket(view_idx, 0);
				renderTerrains(cp, gpu::StateFlags::NONE, "DEPTH");

				// copy into atlas
				const gpu::TextureHandle src = m_renderer.toTexture(depthbuf);
				const gpu::TextureHandle dst = m_shadow_atlas.texture;
				stream.barrier(dst, gpu::BarrierType::WRITE);

				struct UBData {
					u32 dst_x;
					u32 dst_y;
					u32 w;
					u32 h;
					u32 face;
					gpu::BindlessHandle src;
					gpu::RWBindlessHandle dst;
				} ub = {
					.dst_x = u32(ShadowAtlas::SIZE * uv.x + 0.5f),
					.dst_y = u32(ShadowAtlas::SIZE * uv.y + 0.5f),
					.w = (u32)m_viewport.w,
					.h = (u32)m_viewport.h,
					.face = i,
					.src = toBindless(depthbuf, stream),
					.dst = gpu::getRWBindlessHandle(dst)
				};
				
				const TransientSlice ub_mem = alloc(uniform_pool, &ub, sizeof(ub));
				stream.bindUniformBuffer(UniformBuffer::DRAWCALL, ub_mem.buffer, ub_mem.offset, ub_mem.size);

				ASSERT(m_viewport.w % 16 == 0);
				ASSERT(m_viewport.h % 16 == 0);
				const gpu::ProgramHandle shader = m_flatten_shader->getProgram(0);
				stream.useProgram(shader);
				stream.dispatch(m_viewport.w / 16, m_viewport.h / 16, 1);
			}
			
			// the flatten dispatches left the atlas in UAV state, it's sampled as SRV by the light pass
			stream.barrier(m_shadow_atlas.texture, gpu::BarrierType::READ);
			m_renderer.releaseRenderbuffer(depthbuf);


			/*const gpu::TextureHandle dst = m_shadow_atlas.texture;
			const u32 x = u32(ShadowAtlas::SIZE * uv.x + 0.5f);
			const u32 y = u32(ShadowAtlas::SIZE * uv.y + 0.5f);
			
			// TODO this should be a single blit from cubemap to 2d texture array in GPU
			for (u32 i = 0; i < 6; ++i) {
				m_renderer.getDrawStream().copy(dst, src, x, y + i * face_size, i);
			}*/
		}
		else {
			m_viewport.fov = light.fov;
			m_viewport.rot = world.getRotation(light.entity);
			RenderBufferHandle depthbuf = m_renderer.createRenderbuffer({
				.size = {m_viewport.w, m_viewport.h},
				.format = gpu::TextureFormat::D32,
				.debug_name = "bake_shadow_depth",

			});
			m_renderer.setRenderTargets({}, depthbuf);
			clear(gpu::ClearFlags::ALL, 0, 0, 0, 1, 0);
			CameraParams cp = getMainCamera();
			pass(cp);

			u32 view_idx = cull(cp, bucket);
			renderBucket(view_idx, 0);
			renderTerrains(cp, gpu::StateFlags::NONE, "DEPTH");
			
			const gpu::TextureHandle src = m_renderer.toTexture(depthbuf);
			const gpu::TextureHandle dst = m_shadow_atlas.texture;
			const u32 x = u32(ShadowAtlas::SIZE * uv.x + 0.5f);
			const u32 y = u32(ShadowAtlas::SIZE * uv.y + 0.5f);
			m_renderer.getDrawStream().copy(dst, src, x, y);
			m_renderer.releaseRenderbuffer(depthbuf);
		}
		m_viewport = backup_viewport;
		endBlock();
		return true;
	}

	void render3DUI(EntityRef e, const Draw2D& drawdata, Vec2 canvas_size, bool orient_to_cam) override {
		Matrix matrix = m_module->getWorld().getRelativeMatrix(e, m_viewport.pos);
		Matrix normalize(
			Vec4(1 / canvas_size.x, 0, 0, 0),
			Vec4(0, -1 / canvas_size.y, 0, 0),
			Vec4(0, 0, 1, 0),
			Vec4(-0.5f, 0.5f, 0, 1)
		);
		if (orient_to_cam) {
			const Transform tr = m_module->getWorld().getTransform(e);
			matrix = m_viewport.rot.toMatrix();
			matrix.setTranslation(Vec3(tr.pos - m_viewport.pos));
			matrix.multiply3x3(tr.scale);
		}
		matrix = m_viewport.getProjectionWithJitter() * m_viewport.getViewRotation() * matrix * normalize;
		renderUIHelper(drawdata, true, matrix, IVec2(m_viewport.w, m_viewport.h));
	}

	static Matrix computeReprojection(const Viewport& current, const Viewport& prev) {
		Matrix translation = Matrix::IDENTITY;
		translation.setTranslation(Vec3(current.pos - prev.pos));
		return prev.getProjectionNoJitter() * prev.getViewRotation() * translation * current.getViewRotation().inverted() * current.getProjectionNoJitter().inverted();
	}

	void clear(gpu::ClearFlags flags, float r, float g, float b, float a, float depth) override {
		const Vec4 color = Vec4(r, g, b, a);
		DrawStream& stream = m_renderer.getDrawStream();
		stream.clear(flags, &color.x, depth);
	}

	u32 cull(const CameraParams& cp, Span<const BucketDesc> buckets, bool occlusion = false) override {
		PROFILE_FUNCTION();

		UniquePtr<View>& view = m_views.emplace();
		ArenaAllocator& allocator = m_renderer.getCurrentFrameAllocator();
		view = UniquePtr<View>::create(allocator, allocator, m_renderer.getEngine().getPageAllocator());
		view->cp = cp;
		memset(view->layer_to_bucket, 0xff, sizeof(view->layer_to_bucket));

		// Occlusion culling: the pyramids are created here, the culling of the view (a job) uses the one of the previous frame. A camera that is not the main one (shadows, ortho
		// cameras, the frozen camera of the clusters) is culled as before. Without a pyramid of the previous frame the first pass skips nothing.
		// While the camera of the clusters is frozen the pyramids are not updated: the one the frozen camera made in its last frame is what the culling tests with (first pass only,
		// there is no second pass), so the occlusion culling is frozen with the rest of the culling. m_cluster_frozen is set by the culling job of the frame the freezing starts in,
		// that frame is still culled and its pyramid is made as usual.
		const bool hzb_frozen = m_cluster_frozen && m_cluster_freeze_camera;
		if (occlusion && !cp.is_shadow && cp.projection.columns[3].w != 1.f && ensureOcclusionPyramids()) {
			view->occlusion = true;
			view->hzb_prev_valid = m_hzb_prev_valid;
			view->hzb_prev = m_hzb[m_hzb_prev];
			view->hzb_cur = m_hzb[1 - m_hzb_prev];
			view->hzb_prev_pos = m_hzb_prev_pos;
			for (u32 i = 0; i < 4; ++i) view->hzb_prev_vp[i] = m_hzb_prev_vp[i];
			view->hzb_size = m_hzb_size;
			view->hzb_mips = m_hzb_mips;
			if (!hzb_frozen) {
				m_hzb_frame_cp = cp;
				m_hzb_frame_cp_valid = true;
				m_hzb_cur_built = false;
			}
		}

		view->buckets.reserve(buckets.length());
		for (const BucketDesc& desc : buckets) {
			Bucket& bucket = view->buckets.emplace(m_renderer);
			bucket.layer = m_renderer.getLayerIdx(desc.layer);
			copyString(Span(bucket.layer_name), desc.layer);

			bucket.sort = desc.sort;
			if (desc.define) {
				bucket.define_mask = 1ull << m_renderer.getShaderDefineIdx(desc.define);
			}
			bucket.state = desc.state;
		}

		for (i32 i = 0; i < view->buckets.size(); ++i) {
			Bucket& bucket = view->buckets[i];
			view->layer_to_bucket[bucket.layer] = i;
		}

		const HashMap<EntityRef, InstancedModel>& ims = m_module->getInstancedModels();
		for (auto iter = ims.begin(), end = ims.end(); iter != end; ++iter) {
			if (iter.value().dirty) {
				m_module->initInstancedModelGPUData(iter.key());
			}
		}

		View* view_ptr = view.get();
		jobs::turnRed(&view->ready);

		m_sort_keys_group.beginJob();
		m_renderer.pushJob("prepare view", [this, view_ptr](DrawStream& stream) {
			setupParticles(*view_ptr);
			encodeProceduralGeometry(*view_ptr);

			updateClusterFreeze(*view_ptr);
			// with the frozen camera the instances of its frustum are culled, as the clusters are
			view_ptr->renderables = m_module->getRenderables(!view_ptr->cp.is_shadow && m_cluster_frozen ? m_cluster_frozen_cp.frustum : view_ptr->cp.frustum);

			// Model instances that the GPU scene can draw (meshes with clusters or with buffers of their own, skinned too) and instanced models with clusters are
			// culled and drawn by the GPU. They are not in the culling system, so this does not depend on its result (it is empty if there are no lights or decals in the view).
			runGPUSceneCulling(stream, view_ptr);

			if (view_ptr->renderables) {
				if (view_ptr->renderables->header.count != 0 || view_ptr->renderables->header.next) {
					createSortKeys(*view_ptr);
				}
				view_ptr->renderables->free(m_renderer.getEngine().getPageAllocator());
				view_ptr->renderables = nullptr;
			}
			m_sort_keys_group.endJob();
			view_ptr->sorter.pack();
				
			if (!view_ptr->sorter.keys.empty()) {
				radixSort(view_ptr->sorter.keys.begin(), view_ptr->sorter.values.begin(), view_ptr->sorter.keys.size());
				// Wait for all createSortKeys jobs to finish
				m_sort_keys_group.wait(); 
				createCommands(*view_ptr);
			}
			
			jobs::turnGreen(&view_ptr->ready);
		});

		return m_views.size() - 1;
	}

	void renderBucket(u32 view_idx, u32 bucket_idx) const override {
		View* view = m_views[view_idx].get();
		m_renderer.pushJob("render bucket", [view, bucket_idx](DrawStream& stream) {
			jobs::wait(&view->ready);
			Bucket& bucket = view->buckets[bucket_idx];
			stream.merge(bucket.stream);
		});
	}

	// rows of the matrix, so that the shader gets `clip = float4(dot(rows[0], p), dot(rows[1], p), dot(rows[2], p), dot(rows[3], p))` for a position `p` (w = 1)
	static void setMatrixRows(const Matrix& m, Vec4* rows) {
		rows[0] = Vec4(m.columns[0].x, m.columns[1].x, m.columns[2].x, m.columns[3].x);
		rows[1] = Vec4(m.columns[0].y, m.columns[1].y, m.columns[2].y, m.columns[3].y);
		rows[2] = Vec4(m.columns[0].z, m.columns[1].z, m.columns[2].z, m.columns[3].z);
		rows[3] = Vec4(m.columns[0].w, m.columns[1].w, m.columns[2].w, m.columns[3].w);
	}

	// The two pyramids of depths (R32F, all the levels but the first one, the texture is half of the size of the viewport and its mip i is the level i + 1 of cluster_cull.hlsl): the one
	// that the frame before made (m_hzb[m_hzb_prev]) and the one of this frame. Made again if the size of the viewport changed. False if the shaders are not ready.
	bool ensureOcclusionPyramids() {
		if (!m_hzb_shader->isReady()) return false;
		const IVec2 size(maximum(m_viewport.w, 1), maximum(m_viewport.h, 1));
		if (maximum(size.x, size.y) < 2) return false;
		if (m_hzb[0] && m_hzb[1] && m_hzb_size == size) return true;
		DrawStream& end_frame_stream = m_renderer.getEndFrameDrawStream();
		for (gpu::TextureHandle& t : m_hzb) {
			if (t) end_frame_stream.destroy(t);
			t = m_renderer.createTexture(maximum(size.x >> 1, 1), maximum(size.y >> 1, 1), 1, gpu::TextureFormat::R32F, gpu::TextureFlags::COMPUTE_WRITE, Renderer::MemRef(), "occlusion pyramid");
		}
		m_hzb_size = size;
		m_hzb_mips = 1 + log2((u32)maximum(size.x, size.y));
		m_hzb_prev = 0;
		m_hzb_prev_valid = false;
		return m_hzb[0] && m_hzb[1];
	}

	void buildHZB(RenderBufferHandle depth, bool final) override {
		if (!m_hzb_frame_cp_valid || !m_hzb[0] || !m_hzb[1] || !m_hzb_shader->isReady() || depth == INVALID_RENDERBUFFER) return;
		if (m_hzb_size != IVec2(m_viewport.w, m_viewport.h)) return;	// the size changed since the view was culled

		DrawStream& stream = m_renderer.getDrawStream();
		DrawStream& end_frame_stream = m_renderer.getEndFrameDrawStream();
		const u32 target = 1 - m_hzb_prev;
		const gpu::TextureHandle tex = m_hzb[target];

		stream.beginProfileBlock(final ? "occlusion pyramid (final)" : "occlusion pyramid", 0, false);
		// the texture starts at the pyramid level 1: its mip `i` is the level `i + 1` (half of the size of the depth buffer for i = 0)
		gpu::TextureHandle views[16];
		const u32 mips = minimum(m_hzb_mips - 1, (u32)lengthOf(views));
		for (u32 i = 0; i < mips; ++i) {
			views[i] = gpu::allocTextureHandle();
			stream.createTextureView(views[i], tex, 0, i);
			end_frame_stream.destroy(views[i]);
		}

		struct {
			u32 mode;
			u32 src;
			u32 dst;
			u32 levels;
			u32 src_size[2];
			u32 dst_size[2];
			u32 dst1;
			u32 dst2;
			u32 dst3;
			u32 dst4;
		} ub = {};
		stream.barrier(tex, gpu::BarrierType::WRITE);
		// Several levels in a dispatch, a group per texel of the last level that the dispatch makes (see hzb.hlsl). The source level s (0: the depth buffer) makes the levels
		// s + 1 ... s + count, in the mips s ... s + count - 1 of the texture.
		for (u32 s = 0; s < mips;) {
			const u32 count = minimum(s == 0 ? 5u : 4u, mips - s);
			if (s > 0) stream.memoryBarrier(tex);	// the mip s - 1 is written
			ub.mode = s == 0 ? 0 : 1;
			ub.levels = count;
			ub.src = s == 0 ? toBindless(depth, stream).value : gpu::getRWBindlessHandle(views[s - 1]).value;
			ub.src_size[0] = maximum((u32)m_hzb_size.x >> s, 1u);
			ub.src_size[1] = maximum((u32)m_hzb_size.y >> s, 1u);
			ub.dst = gpu::getRWBindlessHandle(views[s]).value;
			ub.dst1 = count > 1 ? gpu::getRWBindlessHandle(views[s + 1]).value : 0;
			ub.dst2 = count > 2 ? gpu::getRWBindlessHandle(views[s + 2]).value : 0;
			ub.dst3 = count > 3 ? gpu::getRWBindlessHandle(views[s + 3]).value : 0;
			ub.dst4 = count > 4 ? gpu::getRWBindlessHandle(views[s + 4]).value : 0;
			ub.dst_size[0] = maximum(ub.src_size[0] >> count, 1u);
			ub.dst_size[1] = maximum(ub.src_size[1] >> count, 1u);
			setUniform(ub);
			dispatch(*m_hzb_shader, ub.dst_size[0], ub.dst_size[1], 1);
			s += count;
		}
		stream.barrier(tex, gpu::BarrierType::READ);
		stream.endProfileBlock();

		if (final) {
			// the next frame culls with it: this one is the previous frame for it
			m_hzb_prev = target;
			m_hzb_prev_valid = true;
			m_hzb_prev_pos = m_hzb_frame_cp.pos;
			setMatrixRows(m_hzb_frame_cp.projection * m_hzb_frame_cp.view, m_hzb_prev_vp);
			m_hzb_frame_cp_valid = false;
			m_hzb_cur_built = false;
		}
		else {
			m_hzb_cur_built = true;
		}
	}

	void renderPostCull(u32 view_idx) override {
		View* view = m_views[view_idx].get();
		// without the pyramids nothing was skipped by the first pass
		if (!view->occlusion || !view->hzb_prev_valid || !m_hzb_cur_built) return;
		m_renderer.pushJob("cull post pass", [this, view](DrawStream& stream) {
			jobs::wait(&view->ready);
			runGPUSceneCulling(stream, view, true);
		});
	}

	void pass(const CameraParams& cp) const override {
		PassState pass_state;
		pass_state.view = cp.view;
		pass_state.projection = cp.projection;
		pass_state.inv_projection = cp.projection.inverted();
		pass_state.inv_view = cp.view.fastInverted();
		pass_state.view_projection = cp.projection * cp.view;
		pass_state.inv_view_projection = pass_state.view_projection.inverted();
		pass_state.view_dir = Vec4(cp.view.inverted().transformVector(Vec3(0, 0, -1)), 0);
		pass_state.camera_up = Vec4(cp.view.inverted().transformVector(Vec3(0, 1, 0)), 0);
		toPlanes(cp, Span(pass_state.camera_planes));
		if (cp.is_shadow) {
			pass_state.shadow_to_camera = Vec4(Vec3(m_viewport.pos - cp.pos), 1);
		}

		UniformPool& uniform_pool = m_renderer.getUniformPool();
		DrawStream& stream = m_renderer.getDrawStream();
		const TransientSlice ub = alloc(uniform_pool, &pass_state, sizeof(PassState));
		stream.bindUniformBuffer(UniformBuffer::PASS, ub.buffer, ub.offset, ub.size);
	}

	void drawArray(u32 indices_offset, u32 indices_count, Shader& shader, u64 define_mask = 0, gpu::StateFlags state = gpu::StateFlags::DEPTH_WRITE | gpu::StateFlags::DEPTH_FN_GREATER) override {
		PROFILE_FUNCTION();
		if (!shader.isReady()) return;

		DrawStream& stream = m_renderer.getDrawStream();
		const gpu::ProgramHandle program = shader.getProgram(state, gpu::PrimitiveType::TRIANGLE_STRIP, define_mask, "");
		stream.useProgram(program);
		stream.bindIndexBuffer(gpu::INVALID_BUFFER);
		stream.drawArrays(indices_offset, indices_count);
	}

	void blit(gpu::BindlessHandle src, gpu::RWBindlessHandle dst, IVec2 size, bool flip_x, bool flip_y) override {
		struct {
			Vec4 r_mask = Vec4(1, 0, 0, 0);
			Vec4 g_mask = Vec4(0, 1, 0, 0);
			Vec4 b_mask = Vec4(0, 0, 1, 0);
			Vec4 a_mask = Vec4(0, 0, 0, 1);;
			Vec4 offsets = Vec4(0, 0, 0, 1);
			IVec2 position = IVec2(0, 0);
			IVec2 scale = IVec2(1, 1);
			gpu::BindlessHandle src;
			gpu::RWBindlessHandle dst;
		} udata;
		udata.src = src;
		udata.dst= dst;
		if (flip_x) {
			udata.position.x = size.x - 1;
			udata.scale.x = -1;
		}
		if (flip_y) {
			udata.position.y = size.y - 1;
			udata.scale.y = -1;
		}
		setUniform(udata);
		dispatch(*m_blit_shader, (size.x + 15) / 16, (size.y + 15) / 16, 1);
	}

	void setUniformRaw(Span<const u8> mem, UniformBuffer::Enum bind_point = UniformBuffer::DRAWCALL) override {
		DrawStream& stream = m_renderer.getDrawStream();
		UniformPool& pool = m_renderer.getUniformPool();
		TransientSlice ub = alloc(pool, mem.begin(), mem.length());
		stream.bindUniformBuffer(bind_point, ub.buffer, ub.offset, ub.size);
	}

	InstanceData getData(u32 idx, u32 size, u32 align) override {
		auto iter = m_instance_data.find(idx);
		if (iter.isValid()) return { iter.value(), false };

		void* data = m_allocator.allocate(size, align);
		m_instance_data.insert(idx, data);
		return { data, true };
	}


	void dispatch(Shader& shader, u32 x, u32 y, u32 z, const char* define = nullptr) override {
		if (!shader.isReady()) return;

		gpu::ProgramHandle program = shader.getProgram(define ? 1ull << m_renderer.getShaderDefineIdx(define) : 0);
		if (!program) return;

		DrawStream& stream = m_renderer.getDrawStream();
		stream.useProgram(program);
		stream.dispatch(x, y, z);
	}

	CameraParams getShadowCamera(u32 slice) const override {
		const Viewport& vp = m_shadow_camera_viewports[slice];
		CameraParams cp;
		cp.pos = vp.pos;
		cp.frustum = vp.getFrustum();
		cp.lod_multiplier = m_module->getCameraLODMultiplier(vp.fov, vp.is_ortho);
		cp.is_shadow = true;
		cp.shadow_slice = (i32)slice;
		cp.viewport_height = (u32)maximum(vp.h, 1);
		cp.view = vp.getView(cp.pos);
		cp.projection = vp.getProjectionNoJitter();
		return cp;
	}

	u32 getBucketCount(u32 view_idx) const override {
		return view_idx < (u32)m_views.size() ? (u32)m_views[view_idx]->buckets.size() : 0;
	}

	CameraParams getMainCamera() const override {
		CameraParams cp;
		cp.pos = m_viewport.pos;
		cp.frustum = m_viewport.getFrustum();
		cp.lod_multiplier = m_module->getCameraLODMultiplier(m_viewport.fov, m_viewport.is_ortho);
		cp.is_shadow = false;
		cp.viewport_height = (u32)maximum(m_viewport.h, 1);
		cp.view = m_viewport.getView(cp.pos);
		cp.projection = m_viewport.getProjectionWithJitter();
		return cp;
	}

	void copy(RenderBufferHandle dst, RenderBufferHandle src, IVec2 size, Vec4 r = Vec4(1, 0, 0, 0), Vec4 g = Vec4(0, 1, 0, 0), Vec4 b = Vec4(0, 0, 1, 0)) override {
		struct {
			Vec4 r_mask;
			Vec4 g_mask;
			Vec4 b_mask;
			Vec4 a_mask;
			Vec4 offsets;
			IVec2 position;
			IVec2 scale;
			gpu::BindlessHandle src;
			gpu::RWBindlessHandle dst;
		} copy_ub = {
			r,
			g,
			b,
			Vec4(0, 0, 0, 1),
			Vec4(0, 0, 0, 1),
			IVec2(0, 0),
			IVec2(1, 1)
		};
		DrawStream& stream = m_renderer.getDrawStream();
		copy_ub.src = toBindless(src, stream);
		copy_ub.dst = toRWBindless(dst, stream);
		setUniform(copy_ub);
		dispatch(*m_blit_shader, (size.x + 15) / 16, (size.y + 15) / 16, 1);
	}

	gpu::BindlessHandle toBindless(RenderBufferHandle rb_idx, DrawStream& stream) override { 
		if (rb_idx == INVALID_RENDERBUFFER) return gpu::INVALID_BINDLESS_HANDLE;
		gpu::TextureHandle tex = m_renderer.toTexture(rb_idx);
		stream.barrier(tex, gpu::BarrierType::READ);
		return gpu::getBindlessHandle(tex);
	}

	RenderBufferHandle getDownscaledDepth(RenderBufferHandle depth_buffer) override {
		if (m_downscaled_depth != INVALID_RENDERBUFFER) return m_downscaled_depth;
		if (!m_downscale_depth_shader->isReady()) return INVALID_RENDERBUFFER;

		m_downscaled_depth = m_renderer.createRenderbuffer({
			.size = {m_viewport.w, m_viewport.h},
			.format = gpu::TextureFormat::R32F,
			.flags = gpu::TextureFlags::COMPUTE_WRITE,
			.debug_name = "downscaled_depth"
		});

		DrawStream& stream = m_renderer.getDrawStream();
		DrawStream& end_frame_stream = m_renderer.getEndFrameDrawStream();

		stream.beginProfileBlock("downscale_depth", 0, false);
		gpu::TextureHandle mip_views[5];
		gpu::TextureHandle tex = m_renderer.toTexture(m_downscaled_depth);
		for (u32 i = 0; i < lengthOf(mip_views); ++i) {
			mip_views[i] = gpu::allocTextureHandle();
			stream.createTextureView(mip_views[i], tex, 0, i); 
			end_frame_stream.destroy(mip_views[i]);
		}

		struct {
			gpu::BindlessHandle input;
			gpu::RWBindlessHandle mip0;
			gpu::RWBindlessHandle mip1;
			gpu::RWBindlessHandle mip2;
			gpu::RWBindlessHandle mip3;
			gpu::RWBindlessHandle mip4;
		} udata = {
			toBindless(depth_buffer, stream),
			gpu::getRWBindlessHandle(mip_views[0]),
			gpu::getRWBindlessHandle(mip_views[1]),
			gpu::getRWBindlessHandle(mip_views[2]),
			gpu::getRWBindlessHandle(mip_views[3]),
			gpu::getRWBindlessHandle(mip_views[4]),
		};

		stream.barrier(m_renderer.toTexture(m_downscaled_depth), gpu::BarrierType::WRITE);

		setUniform(udata);
		dispatch(*m_downscale_depth_shader, (m_viewport.w + 7) / 8, (m_viewport.h + 7) / 8, 1);
		stream.endProfileBlock();

		return m_downscaled_depth;
	}

	gpu::RWBindlessHandle toRWBindless(RenderBufferHandle rb_idx, DrawStream& stream) override { 
		if (rb_idx == INVALID_RENDERBUFFER) return gpu::INVALID_RW_BINDLESS_HANDLE;
		gpu::TextureHandle tex = m_renderer.toTexture(rb_idx);
		stream.barrier(tex, gpu::BarrierType::WRITE);
		return gpu::getRWBindlessHandle(tex);
	}

	void render2DOnly() {
		m_renderer.releaseRenderbuffer(m_output);
		const RenderBufferHandle rb = m_renderer.createRenderbuffer({
			.size = m_display_size,
			.format = gpu::TextureFormat::SRGBA,
			.debug_name = "2D only"
			});
		m_renderer.setRenderTargets(Span(&rb, 1));
		clear(gpu::ClearFlags::ALL, m_clear_color.r, m_clear_color.g, m_clear_color.b, 1, 0);
		render2D(rb);
		m_output = rb;
	}

	void beginFrame3D() override {
		m_sort_keys_group.begin();
		fillClusters(m_renderer.getDrawStream(), getMainCamera());
		m_renderer.releaseRenderbuffer(m_output);
		m_output = INVALID_RENDERBUFFER;
		m_downscaled_depth = INVALID_RENDERBUFFER;
	}

	void bindGlobalState(RenderBufferHandle shadowmap) override {
		DrawStream& stream = m_renderer.getDrawStream();
		m_global_state.shadowmap_bindless = toBindless(shadowmap, stream);
		TransientSlice gsb = alloc(m_renderer.getUniformPool(), &m_global_state, sizeof(GlobalState));
		stream.bindUniformBuffer(UniformBuffer::GLOBAL, gsb.buffer, gsb.offset, sizeof(GlobalState));
	}

	void endFrame3D() override {
		m_sort_keys_group.end();
		m_sort_keys_group.wait();
	}

	// The 3D frame is a script (render.evox, core:render/frame). Without it (e.g. while the scripts are still compiling) only the UI is drawn.
	void renderMain() {
		RenderBufferHandle output;
		if (m_renderer.getRenderScript().renderFrame(output, *this)) {
			m_output = output;
			return;
		}
		render2DOnly();
	}

	void blitOutputToScreen() override {
		PROFILE_FUNCTION();
		DrawStream& stream = m_renderer.getDrawStream();
		stream.beginProfileBlock("blit_to_screen", 0, true);

		if (m_blit_screen_program == gpu::INVALID_PROGRAM) {
			const char* src =
				R"#(cbuffer State : register(b4) {
						uint c_texture;
					};

					struct VSOutput {
						float2 uv : TEXCOORD0;
						float4 position : SV_POSITION;
					};

					float2 toScreenUV(float2 uv) {
						#ifdef _ORIGIN_BOTTOM_LEFT
							return uv;
						#else
							return float2(uv.x, 1 - uv.y);
						#endif
					}

					float4 fullscreenQuad(int vertexID, out float2 screen_uv) {
						screen_uv = float2((vertexID & 1) * 2, vertexID & 2);
						return float4(toScreenUV(screen_uv) * 2 - 1, 0, 1);
					}

					VSOutput mainVS(uint vertex_id : SV_VertexID) {
						VSOutput output;
						output.position = fullscreenQuad(vertex_id, output.uv);
						return output;
					}

					float4 mainPS(VSOutput input) : SV_Target {
						return sampleBindlessLod(LinearSamplerClamp, c_texture, input.uv, 0);
					}
				)#";

			m_blit_screen_program = gpu::allocProgramHandle();
			stream.createProgram(m_blit_screen_program, gpu::StateFlags::NONE, gpu::PrimitiveType::TRIANGLE_STRIP, src, gpu::ShaderType::SURFACE, nullptr, 0, "blit to screen");
		}

		stream.setFramebuffer(nullptr, 0, gpu::INVALID_TEXTURE, gpu::FramebufferFlags::NONE);
		stream.viewport(0, 0, m_viewport.w, m_viewport.h);
		stream.useProgram(m_blit_screen_program);

		gpu::BindlessHandle texture = gpu::getBindlessHandle(m_renderer.toTexture(m_output));
		UniformPool& uniform_pool = m_renderer.getUniformPool();

		const TransientSlice ub = alloc(uniform_pool, &texture, sizeof(texture));
		stream.bindUniformBuffer(UniformBuffer::DRAWCALL, ub.buffer, ub.offset, ub.size);
		stream.drawArrays(0, 4);
		stream.endProfileBlock();
	}

	bool render(bool only_2d) override {
		PROFILE_FUNCTION();

		if (!m_module) {
			logError("Pipeline is missing world, render won't run");
			return false;
		}

		if (m_viewport.w <= 0 || m_viewport.h <= 0) {
			if (m_module) {
				m_module->clearDebugLines();
				m_module->clearDebugTriangles();
			}
			m_draw2d.clear();
			return false;
		}

		m_module->invalidateStaleMaterialOverrides();
		m_module->flushGPUScene();	// resolves the material overrides that became ready too
		ensureSceneWorkBuffers();
		prepareSkinnedPoses();

		m_renderer.waitCanSetup();

		m_viewport.pixel_offset = Vec2(0);

		if (m_is_pixel_jitter_enabled) {
			m_viewport.pixel_offset.x = (halton(m_renderer.frameNumber() % 8 + 1, 2) * 2 - 1) / m_viewport.w;
			m_viewport.pixel_offset.y = (halton(m_renderer.frameNumber() % 8 + 1, 3) * 2 - 1) / m_viewport.h;
		}

		const Matrix view = m_viewport.getViewRotation();
		const Matrix prev_view = m_prev_viewport.getViewRotation();
		const Matrix projection = m_viewport.getProjectionWithJitter();
		const Matrix prev_projection = m_prev_viewport.getProjectionWithJitter();
		const Matrix projection_no_jitter = m_viewport.getProjectionNoJitter();
		const Matrix prev_projection_no_jitter = m_prev_viewport.getProjectionNoJitter();
		GlobalState& global_state = m_global_state;
		global_state.pixel_jitter = m_viewport.pixel_offset;
		global_state.prev_pixel_jitter = m_prev_viewport.pixel_offset;
		global_state.camera_projection = projection;
		global_state.camera_prev_projection = prev_projection;
		global_state.camera_projection_no_jitter = projection_no_jitter;
		global_state.camera_prev_projection_no_jitter = prev_projection_no_jitter;
		global_state.camera_inv_projection = projection.inverted();
		global_state.camera_view = view;
		global_state.camera_inv_view = view.fastInverted();
		global_state.camera_view_projection = projection * view;
		global_state.camera_view_projection_no_jitter = projection_no_jitter * view;
		global_state.camera_prev_view_projection_no_jitter = prev_projection_no_jitter * prev_view;
		global_state.camera_inv_view_projection = global_state.camera_view_projection.inverted();
		global_state.time = m_timer.getTimeSinceStart();
		global_state.frame_time_delta = m_timer.getTimeSinceTick();
		global_state.camera_reprojection = computeReprojection(m_viewport, m_prev_viewport);
		global_state.camera_ws_to_prev_ndc_no_jitter = global_state.camera_reprojection * global_state.camera_view_projection_no_jitter;
		m_timer.tick();
		global_state.reflection_probes_bindless = gpu::getBindlessHandle(m_module->getReflectionProbesTexture());
		global_state.shadow_atlas_bindless = m_shadow_atlas.texture ? gpu::getBindlessHandle(m_shadow_atlas.texture) : gpu::INVALID_BINDLESS_HANDLE;
		global_state.frame_idx = m_renderer.frameNumber();
		global_state.random_uint2 = IVec2((i32)rand(), (i32)rand());
		global_state.random_vec2_normalized = Vec2(randFloat(), randFloat());
		global_state.framebuffer_size = IVec2(m_viewport.w, m_viewport.h);
		global_state.rcp_framebuffer_size = Vec2(1.f / m_viewport.w, 1.f / m_viewport.h);
		global_state.cam_world_pos = Vec4(Vec3(m_viewport.pos), 1);
		global_state.view_dir = Vec4(m_viewport.rot * Vec3(0, 0, -1), 0);
		global_state.to_prev_frame_camera_translation = Vec4(Vec3(m_viewport.pos - m_prev_viewport.pos), 1);
		m_prev_viewport = m_viewport;
		m_scene_view_count = 0;
		m_scene_cluster_cmd_cursor = 0;
		pushSceneDrawClear();

		if(m_module) {
			const EntityPtr env_entity = m_module->getActiveEnvironment();
			if(env_entity.isValid()) {
				EntityRef gl = (EntityRef)env_entity;
				const Environment& env = m_module->getEnvironment(gl);
				global_state.light_direction = Vec4(normalize(m_module->getWorld().getRotation(gl).rotate(Vec3(0, 0, -1))), 456); 
				global_state.light_color = Vec4(env.light_color, 456);
				global_state.light_intensity = env.direct_intensity;
				global_state.light_indirect_intensity = env.indirect_intensity * m_indirect_light_multiplier;
				global_state.fog_enabled = env.fog_density > 0;
				global_state.fog_scattering = Vec4(env.fog_scattering * env.fog_density * 0.0001f, 0);
				global_state.fog_top = env.fog_top;
			}
		}

		if (!only_2d) {
			prepareShadowCameras(global_state);
		}

		switch (m_type) {
			case PipelineType::PREVIEW: beginBlock("Preview"); break;
			case PipelineType::SCENE_VIEW: beginBlock("Scene view"); break;
			case PipelineType::GAME_VIEW: beginBlock("Game view"); break;
			case PipelineType::PROBE: beginBlock("Probe"); break;
			case PipelineType::GUI_EDITOR: beginBlock("GUI editor"); break;
		}

		DrawStream& stream = m_renderer.getDrawStream();
		UniformPool& uniform_pool = m_renderer.getUniformPool();
		const TransientSlice global_state_buffer = alloc(uniform_pool, &global_state, sizeof(GlobalState));

		stream.bindUniformBuffer(UniformBuffer::GLOBAL, global_state_buffer.buffer, global_state_buffer.offset, sizeof(GlobalState));
		stream.bindUniformBuffer(UniformBuffer::PASS, gpu::INVALID_BUFFER, 0, 0);
		stream.bindUniformBuffer(UniformBuffer::DRAWCALL, gpu::INVALID_BUFFER, 0, 0);
		stream.bindUniformBuffer(UniformBuffer::SHADOW, gpu::INVALID_BUFFER, 0, 0);

		ASSERT(m_views.empty());
		
		if (only_2d) {
			render2DOnly();
		}
		else {
			renderMain();
		}

		for (RenderPlugin* plugin : m_renderer.getPlugins()) plugin->renderEnd(m_output, *this);

		endBlock();

		m_renderer.waitForCommandSetup();

		if (m_type == PipelineType::GAME_VIEW && !only_2d) m_renderer.saveScreenshotIfRequested(getOutput(), m_display_size);

		m_views.clear();

		return true;
	}

	void renderDebugTriangles() {
		const Array<DebugTriangle>& tris = m_module->getDebugTriangles();
		if (tris.empty() || !m_debug_shape_shader->isReady()) return;

		m_renderer.pushJob("debug triangles", [this](DrawStream& stream){
			struct BaseVertex {
				Vec3 pos;
				u32 color;
			};
			const Array<DebugTriangle>& tris = m_module->getDebugTriangles();
			const gpu::StateFlags state = gpu::StateFlags::DEPTH_FN_GREATER | gpu::StateFlags::DEPTH_WRITE | gpu::StateFlags::CULL_BACK;
			const gpu::ProgramHandle program = m_debug_shape_shader->getProgram(state, gpu::PrimitiveType::TRIANGLES, 0, "");
			UniformPool& uniform_pool = m_renderer.getUniformPool();
			TransientPool& transient_pool = m_renderer.getTransientPool();
			const TransientSlice vb = alloc(transient_pool, sizeof(BaseVertex) * tris.size() * 3);
			struct {
				Matrix mtx;
				u32 vertices; // bindless
				u32 vertices_offset;
			} ub_data = { Matrix::IDENTITY, gpu::getBindlessHandle(vb.buffer).value, vb.offset };
			const TransientSlice ub = alloc(uniform_pool, &ub_data, sizeof(ub_data));
			BaseVertex* vertices = (BaseVertex*)vb.ptr;
			for (u32 i = 0, c = tris.size(); i < c; ++i) {
				vertices[3 * i + 0].color = tris[i].color.abgr();
				vertices[3 * i + 0].pos = Vec3(tris[i].p0 - m_viewport.pos);
				vertices[3 * i + 1].color = tris[i].color.abgr();
				vertices[3 * i + 1].pos = Vec3(tris[i].p1 - m_viewport.pos);
				vertices[3 * i + 2].color = tris[i].color.abgr();
				vertices[3 * i + 2].pos = Vec3(tris[i].p2 - m_viewport.pos);
			}
			m_module->clearDebugTriangles();

			stream.bindUniformBuffer(UniformBuffer::DRAWCALL, ub.buffer, ub.offset, ub.size);
			stream.useProgram(program);
			stream.bindIndexBuffer(gpu::INVALID_BUFFER);
			stream.drawArrays(0, vb.size / sizeof(BaseVertex));
		});
	}

	void renderDebugLines()	{
		const Array<DebugLine>& lines = m_module->getDebugLines();
		if (lines.empty() || !m_debug_shape_shader->isReady()) return;

		m_renderer.pushJob("debug lines", [this](DrawStream& stream){
			struct BaseVertex {
				Vec3 pos;
				u32 color;
			};
			const Array<DebugLine>& lines = m_module->getDebugLines();
			const gpu::StateFlags state = gpu::StateFlags::DEPTH_FN_GREATER | gpu::StateFlags::DEPTH_WRITE;
			const gpu::ProgramHandle program = m_debug_shape_shader->getProgram(state, gpu::PrimitiveType::LINES, 0, "");
			UniformPool& uniform_pool = m_renderer.getUniformPool();
			TransientPool& transient_pool = m_renderer.getTransientPool();
			const TransientSlice vb = alloc(transient_pool, sizeof(BaseVertex) * lines.size() * 2);
			struct {
				Matrix mtx;
				u32 vertices; // bindless
				u32 vertices_offset;
			} ub_data = { Matrix::IDENTITY, gpu::getBindlessHandle(vb.buffer).value, vb.offset };
			const TransientSlice ub = alloc(uniform_pool, &ub_data, sizeof(ub_data));
			BaseVertex* vertices = (BaseVertex*)vb.ptr;
			for (u32 i = 0, c = lines.size(); i < c; ++i) {
				vertices[2 * i + 0].color = lines[i].color.abgr();
				vertices[2 * i + 0].pos = Vec3(lines[i].from - m_viewport.pos);
				vertices[2 * i + 1].color = lines[i].color.abgr();
				vertices[2 * i + 1].pos = Vec3(lines[i].to - m_viewport.pos);
			}
			m_module->clearDebugLines();

			stream.bindUniformBuffer(UniformBuffer::DRAWCALL, ub.buffer, ub.offset, ub.size);
			stream.useProgram(program);
			stream.bindIndexBuffer(gpu::INVALID_BUFFER);
			stream.drawArrays(0, vb.size / sizeof(BaseVertex));
		});
	}

	void renderDebugShapes(RenderBufferHandle output, RenderBufferHandle depth) override {
		if (m_debug_shape_shader->isReady() && (!m_module->getDebugTriangles().empty() || !m_module->getDebugLines().empty())) {
			m_renderer.setRenderTargets(Span(&output, 1), depth);
		}
		renderDebugTriangles();
		renderDebugLines();
		//renderDebugPoints();
	}

	void render2D(RenderBufferHandle input) override {
		const IVec2 display_size = getDisplaySize();
		Matrix matrix;
		matrix.setOrtho(0, (float)display_size.x, (float)display_size.y, 0, 0, 1, false);
		m_renderer.setRenderTargets(Span(&input, 1));
		renderUIHelper(m_draw2d, false, matrix, display_size);
		m_draw2d.clear();
	}

	void renderUIHelper(const Draw2D& data, bool is_3d, const Matrix& matrix, const IVec2& size) {
		if (!m_draw2d_shader->isReady()) return;
		if (data.getIndices().empty()) return;

		const Texture* atlas_texture = m_renderer.getFontManager().getAtlasTexture();

		DrawStream& stream = m_renderer.getDrawStream();
		UniformPool& uniform_pool = m_renderer.getUniformPool();
		TransientPool& transient_pool = m_renderer.getTransientPool();
		
		const TransientSlice idx_buffer_mem = alloc(transient_pool, data.getIndices().byte_size());
		const TransientSlice vtx_buffer_mem = alloc(transient_pool, data.getVertices().byte_size());
		memcpy(idx_buffer_mem.ptr, data.getIndices().begin(), data.getIndices().byte_size());
		memcpy(vtx_buffer_mem.ptr, data.getVertices().begin(), data.getVertices().byte_size());

		gpu::StateFlags state = gpu::getBlendStateBits(gpu::BlendFactors::SRC_ALPHA, gpu::BlendFactors::ONE_MINUS_SRC_ALPHA, gpu::BlendFactors::ONE, gpu::BlendFactors::ONE);
		if (is_3d) state = state | gpu::StateFlags::DEPTH_FN_GREATER; 
		const gpu::ProgramHandle program = m_draw2d_shader->getProgram(state, gpu::PrimitiveType::TRIANGLES, 0, "");

		stream.pushDebugGroup("draw2d");
		// vertices are pulled by the vertex shader
		struct {
			Matrix mtx;
			gpu::BindlessHandle texture;
			u32 vertices;
			u32 vertices_offset;
		} ubdata = {
			matrix,
			gpu::BindlessHandle(),
			gpu::getBindlessHandle(vtx_buffer_mem.buffer).value,
			vtx_buffer_mem.offset
		};
		u32 elem_offset = 0;
		stream.useProgram(program);
		stream.bindIndexBuffer(idx_buffer_mem.buffer);

		for (Draw2D::Cmd& cmd : data.getCmds()) {
			if(cmd.clip_size.x < 0) {
				stream.scissor(0, 0, size.x, size.y);
			}
			else {
				const u32 h = u32(clamp(cmd.clip_size.y, 0.f, 65535.f));
				if (gpu::isOriginBottomLeft()) {
					stream.scissor(u32(maximum(cmd.clip_pos.x, 0.0f)),
						size.y - u32(maximum(cmd.clip_pos.y, 0.0f)) - h,
						u32(minimum(cmd.clip_size.x, 65535.0f)),
						u32(minimum(cmd.clip_size.y, 65535.0f)));
				}
				else {
					stream.scissor(u32(maximum(cmd.clip_pos.x, 0.0f)),
						u32(maximum(cmd.clip_pos.y, 0.0f)),
						u32(minimum(cmd.clip_size.x, 65535.0f)),
						u32(minimum(cmd.clip_size.y, 65535.0f)));
				}
			}
			
			gpu::TextureHandle texture_id = atlas_texture->handle;
			if (cmd.texture != gpu::INVALID_TEXTURE) texture_id = cmd.texture;
			if (!texture_id) texture_id = atlas_texture->handle;
			if (cmd.texture != gpu::INVALID_TEXTURE) stream.barrier(texture_id, gpu::BarrierType::READ);

			ubdata.texture = gpu::getBindlessHandle(texture_id);
			setUniform(ubdata);
			stream.drawIndexed(idx_buffer_mem.offset + elem_offset * sizeof(u32), cmd.indices_count, gpu::DataType::U32);

			elem_offset += cmd.indices_count;
		}
		stream.popDebugGroup();
	}

	void setWorld(World* world) override {
		RenderModule* module = world ? (RenderModule*)world->getModule("renderer") : nullptr;
		if (m_module == module) return;
		m_module = module;
		m_shadow_atlas.clear();
	}
	
	Renderer& getRenderer() const override { return m_renderer; }

	RenderModule* getModule() const override { return m_module; }

	void renderTerrains(const CameraParams& cp, gpu::StateFlags state, const char* define) override {
		const u64 define_mask = define ? 1ull << m_renderer.getShaderDefineIdx(define) : 0;
		m_renderer.pushJob("terrain", [this, cp, state, define_mask](DrawStream& stream){
			UniformPool& uniform_pool = m_renderer.getUniformPool();
			TransientPool& transient_pool = m_renderer.getTransientPool();
			const HashMap<EntityRef, Terrain*>& terrains = m_module->getTerrains();
			if(terrains.empty()) return;

			World& world = m_module->getWorld();
			for (const Terrain* terrain : terrains) {
				if (!terrain->m_heightmap) continue;
				if (!terrain->m_heightmap->isReady()) continue;
				if (!terrain->m_material || !terrain->m_material->isReady()) continue;

				const Transform& tr = world.getTransform(terrain->m_entity);
				const Vec3 pos = Vec3(tr.pos- cp.pos);
				Vec3 ref_pos = Vec3(tr.pos - m_viewport.pos);
				const Quat rot = tr.rot;
				const Vec3 scale = terrain->getScale();
				const Vec2 hm_size = terrain->getSize();
				Shader* shader = terrain->m_material->getShader();
				const gpu::ProgramHandle program = shader->getProgram(state | terrain->m_material->m_render_states, gpu::PrimitiveType::TRIANGLE_STRIP, define_mask | terrain->m_material->getDefineMask(), "");
				const Material* material = terrain->m_material;
				if (isinf(pos.x) || isinf(pos.y) || isinf(pos.z)) continue;

				struct Quad {
					IVec4 from_to;
					IVec4 from_to_sup;
					Vec4 pos;
					Vec4 lpos;
					Vec4 terrain_scale;
					Vec2 hm_size;
					float cell_size;
					MaterialIndex material_index;
				};

				Quad quad;
				quad.pos = Vec4(pos, 0);
				quad.lpos = Vec4(rot.conjugated().rotate(-pos), 0);
				quad.hm_size = hm_size;
				quad.material_index = material->getIndex();

				ref_pos = rot.conjugated().rotate(-ref_pos);
				IVec4 prev_from_to;
				float s = scale.x / terrain->m_tesselation;
				bool first = true;
				
				stream.useProgram(program);
				// TODO indexed rendering 
				stream.bindIndexBuffer(gpu::INVALID_BUFFER);

				for (;;) {
					// round 
					IVec2 from = IVec2((ref_pos.xz() + Vec2(0.5f * s)) / float(s)) - IVec2(terrain->m_base_grid_res / 2);
					from.x = from.x & ~1;
					from.y = from.y & ~1;
					IVec2 to = from + IVec2(terrain->m_base_grid_res);

					// clamp
					quad.from_to_sup = IVec4(from, to);
					
					from.x = clamp(from.x, 0, (int)ceil(hm_size.x / s));
					from.y = clamp(from.y, 0, (int)ceil(hm_size.y / s));
					to.x = clamp(to.x, 0, (int)ceil(hm_size.x / s));
					to.y = clamp(to.y, 0, (int)ceil(hm_size.y / s));

					auto draw_rect = [&](const IVec2& subfrom, const IVec2& subto){
						if (subfrom.x >= subto.x || subfrom.y >= subto.y) return;
						quad.from_to = IVec4(subfrom, subto);
						quad.terrain_scale = Vec4(scale, 0);
						quad.cell_size = s;
					
						const TransientSlice ub = alloc(uniform_pool, &quad, sizeof(quad));

						stream.bindUniformBuffer(UniformBuffer::DRAWCALL, ub.buffer, ub.offset, ub.size);
						stream.drawArraysInstanced((subto.x - subfrom.x) * 2 + 2, subto.y - subfrom.y);
					};

					if (first) {
						draw_rect(from, to);
						first = false;
					}
					else {
						draw_rect(from, IVec2(to.x, prev_from_to.y));
						draw_rect(IVec2(from.x, prev_from_to.w), to);
						
						draw_rect(IVec2(prev_from_to.z, prev_from_to.y), IVec2(to.x, prev_from_to.w));
						draw_rect(IVec2(from.x, prev_from_to.y), IVec2(prev_from_to.x, prev_from_to.w));
					}
					
					if (from.x <= 0 && from.y <= 0 && to.x * s >= hm_size.x && to.y * s >= hm_size.y) break;

					s *= 2;
					prev_from_to = IVec4(from / 2, to / 2);
				}
			}
		});
	}
	
	// Draws the meshes of the given entities like the main view draws them (the GPU scene culls them, selects the clusters and draws), with the state and the define of the call.
	// Entities that the GPU scene does not draw (no model instance, a model that is not ready) are skipped.
	void renderEntities(Span<const EntityRef> entities, gpu::StateFlags state, const char* define) override {
		PROFILE_FUNCTION();
		if (entities.size() == 0) return;
		const u64 define_mask = define ? 1ull << m_renderer.getShaderDefineIdx(define) : 0;
		const u32 count = entities.size();
		// the job runs later, so it gets its own copy of the list
		EntityRef* list = (EntityRef*)m_renderer.getCurrentFrameAllocator().allocate(sizeof(EntityRef) * count, alignof(EntityRef));
		for (u32 i = 0; i < count; ++i) list[i] = entities[i];
		const CameraParams cp = getMainCamera();

		m_renderer.pushJob("render entities", [this, list, count, state, define_mask, cp](DrawStream& stream){
			GPUScene& scene = m_module->getGPUScene();
			const World& world = m_module->getWorld();
			const u32 words = (scene.capacity + 31) / 32;
			if (words == 0) return;
			SceneEntityDraw draw;
			draw.cp = cp;
			draw.define_mask = define_mask;
			draw.state = state;
			draw.filter = alloc(m_renderer.getTransientPool(), words * sizeof(u32));
			u32* bits = (u32*)draw.filter.ptr;
			memset(bits, 0, words * sizeof(u32));
			bool any = false;
			for (u32 i = 0; i < count; ++i) {
				if (!world.hasComponent(list[i], types::model_instance)) continue;
				const u32 slot = m_module->getModelInstance(list[i])->gpu_slot;
				if (slot >= scene.capacity) continue;
				bits[slot >> 5] |= 1u << (slot & 31);
				any = true;
			}
			if (any) runGPUSceneCulling(stream, nullptr, false, &draw);
		});
	}

	void renderGrass(CameraParams cp, gpu::StateFlags state = gpu::StateFlags::NONE, u64 define_mask = 0) override {
		PROFILE_FUNCTION();
		if (!cp.is_shadow) {
			for (Terrain* terrain : m_module->getTerrains()) {
				const Transform tr = m_module->getWorld().getTransform(terrain->m_entity);
				Transform rel_tr = tr;
				rel_tr.pos = tr.pos - cp.pos;
				terrain->createGrass(Vec2(-(float)rel_tr.pos.x, -(float)rel_tr.pos.z), m_renderer.frameNumber());
			}
		}

		define_mask |= 1ull << m_renderer.getShaderDefineIdx("GRASS");

		m_renderer.pushJob("grass", [this, cp, define_mask, state](DrawStream& stream){
			// instances are pulled by vertex shaders
			const HashMap<EntityRef, Terrain*>& terrains = m_module->getTerrains();
			const World& world = m_module->getWorld();
			const float global_lod_multiplier = m_renderer.getLODMultiplier();

			u32 quad_count = 0;
			u32 culled_count = 0;
			u32 total_instance_count = 0;

			for (const Terrain* terrain : terrains) {
				const Transform tr = world.getTransform(terrain->m_entity);
				Transform rel_tr = tr;
				rel_tr.pos = tr.pos - cp.pos;
				const Vec3 rel_pos(rel_tr.pos);
				const Vec3 ref_lod_pos = Vec3(m_viewport.pos - tr.pos);
				const Frustum frustum = cp.frustum.getRelative(tr.pos);

				for (const Terrain::GrassType& type : terrain->m_grass_types) {
					if (!type.m_grass_model || !type.m_grass_model->isReady()) continue;

					const i32 to_mesh = type.m_grass_model->getLODIndices()[0].to;
					const HashMap<u64, Terrain::GrassQuad>& quads = type.m_quads;
					if (quads.empty()) continue;

					for (i32 i = 0; i <= to_mesh; ++i) {
						const Mesh& mesh = type.m_grass_model->getMesh(i);
						const MeshMaterial& mesh_mat = type.m_grass_model->getMeshMaterial(i);

						const Material* material = mesh_mat.material;
						Shader* shader = material->getShader();
						ASSERT(shader->isReady());

 
						gpu::ProgramHandle program = shader->getProgram(state | material->m_render_states, mesh.primitive_type, define_mask | material->getDefineMask(), mesh.semantics_defines);
						stream.useProgram(program);
						stream.bindIndexBuffer(mesh.index_buffer_handle);
						
						for (const Terrain::GrassQuad& quad : quads) {
							if (quad.instances_count == 0) continue;
							if (!frustum.intersectAABB(quad.aabb)) {
								++culled_count;
								continue;
							}

							const Vec2 quad_size(type.m_spacing * 32);
							const Vec2 quad_center = Vec2(quad.ij) * quad_size + quad_size * 0.5f;
							const float distance = length(quad_center - ref_lod_pos.xz());

							const float half_range = type.m_distance * 0.5f * global_lod_multiplier;
							float count_scale = 1 - clamp(distance - half_range, 0.f, half_range) / half_range; 
							count_scale *= count_scale;
							count_scale *= count_scale;

							const u32 instance_count = u32(quad.instances_count * count_scale);
							if (instance_count == 0) {
								++culled_count;
								continue;
							}

							struct {
								Vec3 rel_pos;
								float dist;
								MaterialIndex material_index;
							} drawcall_data = {
								rel_pos,
								distance,
								material->getIndex()
							};
							UniformPool& uniform_pool = m_renderer.getUniformPool();

							const TransientSlice drawcall_ub = alloc(uniform_pool, &drawcall_data, sizeof(drawcall_data));
							stream.bindUniformBuffer(UniformBuffer::DRAWCALL, drawcall_ub.buffer, drawcall_ub.offset, drawcall_ub.size);
							bindPulledBuffers(stream, mesh.vertex_buffer_handle, quad.instances, 0);
							stream.drawIndexedInstanced(mesh.indices_count, instance_count, mesh.index_type);
							++quad_count;
							total_instance_count += instance_count;
						}
					}
				}
			}
			profiler::pushInt("Quad count", quad_count);
			profiler::pushInt("Culled", culled_count);
			profiler::pushInt("Instances", total_instance_count);

		});
	}

	void setupParticles(View& view) {
		PROFILE_FUNCTION();

		if (view.cp.is_shadow) return;

		const auto& particle_systems = m_module->getParticleEmitters();
		if (particle_systems.size() == 0) return;
			
		Sorter::Inserter inserter(view.sorter);
		// TODO culling

		TransientPool& transient_pool = m_renderer.getTransientPool();
		jobs::forEach(particle_systems.capacity(), 1, [&](i32 idx, i32){
			const ParticleSystem* system = particle_systems.getFromIndex(idx);
			if (!system) return;
			
			PROFILE_BLOCK("setup particles");
			for (ParticleSystem::Emitter& emitter : system->getEmitters()) {
				const Material* material = emitter.resource_emitter.material;
				const Model* model = emitter.resource_emitter.model; 

				if (material) {
					const u8 bucket_idx = view.layer_to_bucket[material->getLayer()];
					if (bucket_idx == 0xff) continue;
				}
				else if (model) {
					if (model->getMeshCount() < 1) continue;
					const u8 layer = model->getMeshMaterial(0).material->getLayer();
					const u8 bucket_idx = view.layer_to_bucket[layer];
					if (bucket_idx == 0xff) continue;
				}
				else {
					continue;
				}

				const u32 size = emitter.getParticlesDataSizeBytes();
				if (size == 0) continue;

				emitter.slice = alloc(transient_pool, size);
				emitter.fillInstanceData((float*)emitter.slice.ptr, m_renderer.getEngine().getPageAllocator());
			}
		});

		for (const ParticleSystem& system : particle_systems) {
			for (ParticleSystem::Emitter& emitter : system.getEmitters()) {
				const Material* material = emitter.resource_emitter.material;
				const Model* model = emitter.resource_emitter.model; 

				u8 bucket_idx;
				if (material) {
					bucket_idx = view.layer_to_bucket[material->getLayer()];
				}
				else if (model) {
					if (model->getMeshCount() < 1) continue;
					const u8 layer = model->getMeshMaterial(0).material->getLayer();
					bucket_idx = view.layer_to_bucket[layer];
				}
				else {
					continue;
				}
				if (bucket_idx == 0xff) continue;

				const u32 size = emitter.getParticlesDataSizeBytes();
				if (size == 0) continue;
				
				ASSERT(emitter.particles_count > 0);

				const u32 emitter_idx = u32(&emitter - system.getEmitters().begin());
				
				if (material) {
					if (emitter.resource_emitter.max_ribbons) {
						if (emitter.resource_emitter.tube_segments > 0) {
							SortValue value = makeRibbonTubesSortValue(system.m_entity, emitter_idx);
							SortKey key = makeParticleSortKey(material, bucket_idx);
							inserter.push(key, value);
						}
						else {
							SortValue value = makeRibbonsSortValue(system.m_entity, emitter_idx);
							SortKey key = makeParticleSortKey(material, bucket_idx);
							inserter.push(key, value);
						}
					}
					else {
						SortValue value = makeParticleSortValue(system.m_entity, emitter_idx);
						SortKey key = makeParticleSortKey(material, bucket_idx);
						inserter.push(key, value);
					}
				}
				else if (model) {
					Material* mesh_mat = model->getMeshMaterial(0).material;
					SortValue value = makeMeshParticleSortValue(system.m_entity, emitter_idx);
					SortKey key = makeParticleSortKey(mesh_mat, bucket_idx);
					inserter.push(key, value);
				}
			}
		}
	}

	static void toPlanes(const CameraParams& cp, Span<Vec4> planes) {
		ASSERT(planes.length() >= 6);
		for (int i = 0; i < 6; ++i) {
			planes[i].x = cp.frustum.xs[i];
			planes[i].y = cp.frustum.ys[i];
			planes[i].z = cp.frustum.zs[i];
			planes[i].w = cp.frustum.ds[i];
		}
	}

	static void findExtraShadowcasterPlanes(const Vec3& light_forward
		, const Frustum& camera_frustum
		, ShiftedFrustum* shadow_camera_frustum)
	{
		static const Frustum::Planes planes[] = {
			Frustum::Planes::LEFT, Frustum::Planes::TOP, Frustum::Planes::RIGHT, Frustum::Planes::BOTTOM };
		bool prev_side = dot(light_forward, camera_frustum.getNormal(planes[lengthOf(planes) - 1])) < 0;
		int out_plane = (int)Frustum::Planes::EXTRA0;
		Vec3 camera_frustum_center = camera_frustum.computeBoundingSphere().position;
		for (u32 i = 0; i < lengthOf(planes); ++i)
		{
			bool side = dot(light_forward, camera_frustum.getNormal(planes[i])) < 0;
			if (prev_side != side)
			{
				Vec3 n0 = camera_frustum.getNormal(planes[i]);
				Vec3 n1 = camera_frustum.getNormal(planes[(i + lengthOf(planes) - 1) % lengthOf(planes)]);
				Vec3 line_dir = cross(n1, n0);
				Vec3 n = normalize(cross(light_forward, line_dir));
				if (dot(camera_frustum_center, n) < 0) n = -n;
				shadow_camera_frustum->setPlane((Frustum::Planes)out_plane, n, Vec3::ZERO);
				++out_plane;
				if (out_plane >(int)Frustum::Planes::EXTRA1) break;
			}
			prev_side = side;
		}
	}

	void enablePixelJitter(bool enable) override {
		m_is_pixel_jitter_enabled = enable;
	}

	Matrix getShadowMatrix(const PointLight& light, u32 atlas_idx) {
		Matrix prj;
		prj.setPerspective(light.fov, 1, 0.1f);
		const Quat rot = -m_module->getWorld().getRotation(light.entity);
		
		const float ymul = gpu::isOriginBottomLeft() ? 0.5f : -0.5f;
		const Matrix bias_matrix(
				Vec4(0.5, 0.0, 0.0, 0.0),
				Vec4(0.0, ymul, 0.0, 0.0),
				Vec4(0.0, 0.0, 1.0, 0.0),
				Vec4(0.5, 0.5, 0.0, 1.0));

		const Vec4 uv = ShadowAtlas::getUV(atlas_idx);

		const Matrix to_tile(
				Vec4(uv.z, 0.0, 0.0, 0.0),
				Vec4(0.0, uv.w, 0.0, 0.0),
				Vec4(0.0, 0.0, 1.0, 0.0),
				Vec4(uv.x, uv.y, 0.0, 1.0));

		Matrix view = rot.toMatrix();
		return to_tile * bias_matrix * prj * view;
	}

	struct AtlasSorter {
		void push(u32 light_idx, float priority, EntityRef e) {
			u32 idx = 0;
			while (idx < count) {
				if (lights[idx].priority < priority) break;
				++idx;
			}

			if (idx == lengthOf(lights)) return;

			if (count == lengthOf(lights)) --count;
			
			memmove(&lights[idx + 1], &lights[idx], sizeof(lights[0]) * (count - idx));
			lights[idx].idx = light_idx;
			lights[idx].priority = priority;
			lights[idx].entity = e;
			++count;
		}

		struct Light {
			u32 idx;
			float priority;
			EntityRef entity;
		};
		u32 count = 0;
		Light lights[64];
	};

	void encodeProceduralGeometry(View& view) {
		const World& world = m_module->getWorld();
		const HashMap<EntityRef, ProceduralGeometry>& geometries = m_module->getProceduralGeometries();
		const DVec3 camera_pos = view.cp.pos;
		UniformPool& uniform_pool = m_renderer.getUniformPool();
		for (auto iter = geometries.begin(), end = geometries.end(); iter != end; ++iter) {
			const ProceduralGeometry& pg = iter.value();
			if (!pg.vertex_buffer) continue;
			if (!pg.material || !pg.material->isReady()) continue;

			u8 bucket_idx = view.layer_to_bucket[pg.material->getLayer()];
			if (bucket_idx == 0xff) continue;

			Bucket& bucket = view.buckets[bucket_idx];
			const gpu::StateFlags render_state = bucket.state;
			struct {
				Matrix mtx;
				MaterialIndex material_index;
				u32 vertices; // bindless, vertices are pulled by the vertex shader
			} ub_data = {
				world.getRelativeMatrix(iter.key(), camera_pos),
				pg.material->getIndex(),
				gpu::getBindlessHandle(pg.vertex_buffer).value
			};
			const TransientSlice ub = alloc(uniform_pool, &ub_data, sizeof(ub_data));

			bucket.stream.bindUniformBuffer(UniformBuffer::DRAWCALL, ub.buffer, ub.offset, ub.size);
			const gpu::StateFlags state = pg.material->m_render_states | render_state;
			const gpu::ProgramHandle program = pg.material->getShader()->getProgram(state, pg.primitive_type, bucket.define_mask | pg.material->getDefineMask(), "");

			const u32 stride = pg.vertex_decl.getStride();
			
			bucket.stream.useProgram(program);
			bucket.stream.bindIndexBuffer(pg.index_buffer);

			if (pg.index_buffer) {
				const u32 count = (u32)pg.index_data.size() / (pg.index_type == gpu::DataType::U16 ? 2 : 4);
				bucket.stream.drawIndexed(0, count, pg.index_type);
			}
			else {
				const u32 vertex_count = (u32)pg.vertex_data.size() / stride;
				bucket.stream.drawArrays(0, vertex_count);
			}
		}	
	}

	void createClusterBuffers() {
		// shared buffers owned by the cluster streamer, made now if this is the first pipeline (must be made when the frame is set up)
		ClusterStreamer& streamer = m_renderer.getClusterStreamer();
		streamer.getScratchBuffer();

		// the counters of the work items and of the group cull (COUNTER_COUNT u32s of scene_layout.hlsli)
		const Renderer::MemRef counter_mem = { 64, nullptr, false };
		m_scene_cull_counter = m_renderer.createBuffer(counter_mem, gpu::BufferFlags::SHADER_BUFFER, "gpu scene cull counter");
		// the groups of the indirect dispatches: model instances (0), flat items (16), variants (48), instances of chunks (64), candidate clusters (80), ranges of groups (96)
		const Renderer::MemRef args_mem = { 112, nullptr, false };
		m_scene_cull_args = m_renderer.createBuffer(args_mem, gpu::BufferFlags::SHADER_BUFFER, "gpu scene cull args");
	}

	// Lists of the work of clusters that the culling of instances generates, 16 bytes each. Buffers are created into the draw stream of the renderer
	// in the order of calls, so this must be called when the frame is set up, not from a job (the job would use the buffers before they exist).
	void ensureSceneWorkBuffers() {
		if (m_scene_tree_items) return;
		const bool large = m_type == PipelineType::SCENE_VIEW || m_type == PipelineType::GAME_VIEW;	// previews show one model
		m_scene_work_items = large ? SCENE_WORK_ITEMS : SCENE_WORK_ITEMS_SMALL;
		m_scene_selected_capacity = large ? SCENE_SELECTED : SCENE_SELECTED_SMALL;
		m_scene_draw_slots = large ? SCENE_DRAW_SLOTS : SCENE_DRAW_SLOTS_SMALL;
		const Renderer::MemRef items_mem = { m_scene_work_items * 8, nullptr, false };
		m_scene_tree_items = m_renderer.createBuffer(items_mem, gpu::BufferFlags::SHADER_BUFFER, "gpu scene tree items");
		m_scene_chunk_capacity = large ? SCENE_CHUNK_ITEMS : SCENE_CHUNK_ITEMS_SMALL;
		const Renderer::MemRef chunk_items_mem = { m_scene_chunk_capacity * 16, nullptr, false };
		m_scene_chunk_items = m_renderer.createBuffer(chunk_items_mem, gpu::BufferFlags::SHADER_BUFFER, "gpu scene chunk items");
		// padded by one group (64 entries of cluster_cull.hlsl GROUP_SIZE) so POST_OCCLUDED can read the entry of every thread before checking the count
		const Renderer::MemRef selected_mem = { 16 + (m_scene_selected_capacity + 64) * 16, nullptr, false };
		m_scene_selected = m_renderer.createBuffer(selected_mem, gpu::BufferFlags::SHADER_BUFFER, "gpu scene selected clusters");
		m_scene_occluded = m_renderer.createBuffer(selected_mem, gpu::BufferFlags::SHADER_BUFFER, "gpu scene occluded clusters");
		const Renderer::MemRef counters_mem = { 64 + GPUSceneConst::MAX_VARIANTS * 12 + 256 * 32 * 12, nullptr, false };
		m_scene_counters = m_renderer.createBuffer(counters_mem, gpu::BufferFlags::SHADER_BUFFER, "gpu scene variant counters");
		const Renderer::MemRef commands_mem = { SCENE_VIEWS * GPUSceneConst::MAX_VARIANTS * 24, nullptr, false };
		m_scene_commands = m_renderer.createBuffer(commands_mem, gpu::BufferFlags::SHADER_BUFFER, "gpu scene commands");
		m_scene_cluster_cmd_slice = large ? SCENE_CLUSTER_CMD_SLICE : SCENE_CLUSTER_CMD_SLICE_SMALL;
		const Renderer::MemRef cluster_cmds_mem = { SCENE_CLUSTER_CMD_SLICES * m_scene_cluster_cmd_slice * 24, nullptr, false };
		m_scene_cluster_commands = m_renderer.createBuffer(cluster_cmds_mem, gpu::BufferFlags::SHADER_BUFFER, "gpu scene cluster commands");
		const Renderer::MemRef out_mem = { m_scene_draw_slots * 32, nullptr, false };
		m_scene_out = m_renderer.createBuffer(out_mem, gpu::BufferFlags::SHADER_BUFFER, "gpu scene draw instances");
		// the bricks of voxel clusters of the views of a frame (voxel_bricks.hlsl), the views take their parts of the pool one after another, the counters have the end of the used part
		// and the range and the command of each view
		m_voxel_brick_capacity = large ? VOXEL_BRICKS : VOXEL_BRICKS_SMALL;
		const Renderer::MemRef bricks_mem = { m_voxel_brick_capacity * 16, nullptr, false };
		m_voxel_bricks = m_renderer.createBuffer(bricks_mem, gpu::BufferFlags::SHADER_BUFFER, "voxel bricks");
		m_voxel_quads = m_renderer.createBuffer(bricks_mem, gpu::BufferFlags::SHADER_BUFFER, "voxel brick quads");
		const Renderer::MemRef voxel_counters_mem = { 64 + SCENE_VIEWS * 64, nullptr, false };
		m_voxel_counters = m_renderer.createBuffer(voxel_counters_mem, gpu::BufferFlags::SHADER_BUFFER, "voxel brick counters");
		m_voxel_occluded_capacity = large ? VOXEL_OCCLUDED : VOXEL_OCCLUDED_SMALL;
		const Renderer::MemRef voxel_occluded_mem = { m_voxel_occluded_capacity * 16, nullptr, false };
		m_voxel_occluded = m_renderer.createBuffer(voxel_occluded_mem, gpu::BufferFlags::SHADER_BUFFER, "voxel occluded bricks");
		m_voxel_clusters = m_renderer.createBuffer(selected_mem, gpu::BufferFlags::SHADER_BUFFER, "voxel selected clusters");
		const Renderer::MemRef voxel_args_mem = { 32, nullptr, false };
		m_voxel_args = m_renderer.createBuffer(voxel_args_mem, gpu::BufferFlags::SHADER_BUFFER, "voxel dispatch args");
	}

	// the uniforms of voxel_bricks.hlsl
	struct VoxelBrickUniforms {
		Vec4 planes[6];
		HZBUniforms hzb;
		i32 cam_p[3];
		u32 selected_capacity;
		float cam_frac[3];
		u32 brick_capacity;
		u32 view_slot;
		gpu::BindlessHandle selected;
		gpu::BindlessHandle models;
		gpu::BindlessHandle cluster_data;
		gpu::RWBindlessHandle bricks;
		gpu::RWBindlessHandle counters;
		gpu::BindlessHandle instances;
		gpu::BindlessHandle chunks;
		gpu::RWBindlessHandle occluded;
		u32 occluded_capacity;
		gpu::RWBindlessHandle args;
		gpu::RWBindlessHandle quads;
		Vec4 draw_vp[4];
		Vec4 draw_delta;
	};
	static_assert(sizeof(VoxelBrickUniforms) == 432);


	struct SceneVariantsUniforms {
		u32 selected_capacity;
		u32 out_capacity;
		gpu::RWBindlessHandle selected;
		gpu::BindlessHandle instances;
		gpu::RWBindlessHandle counters;
		gpu::RWBindlessHandle commands;
		gpu::BindlessHandle models;
		gpu::BindlessHandle variants;
		u32 variant_count;
		gpu::BindlessHandle group_base;
		u32 group_base_offset;
		gpu::RWBindlessHandle out;
		gpu::RWBindlessHandle args;
		gpu::BindlessHandle bone_table;
		gpu::BindlessHandle material_sets;
		gpu::BindlessHandle lod_models;	// GPULodModel[]
		u32 command_base;
		u32 bone_table_offset;
		gpu::BindlessHandle chunks;	// the chunks of instanced models
		gpu::BindlessHandle cluster_data;
		u32 cluster_cmd_capacity;
		u32 depth_bin_groups;
		gpu::RWBindlessHandle scratch;
		gpu::RWBindlessHandle cluster_commands;
		u32 cluster_cmd_first_slice;
		u32 cluster_cmd_slice_mask;
		u32 padding0;
		u32 padding1;
	};
	static_assert(sizeof(SceneVariantsUniforms) == 112);

	// At the start of a frame all the instances of the draws of the GPU scene are free, the views of the frame take them one after another.
	void pushSceneDrawClear() {
		if (!m_scene_counters || !m_scene_variants_shader) return;
		m_renderer.pushJob("clear scene draws", [this](DrawStream& stream) {
			if (!m_scene_variants_shader->isReady()) return;
			SceneVariantsUniforms ub;
			memset(&ub, 0, sizeof(ub));
			ub.counters = gpu::getRWBindlessHandle(m_scene_counters);
			const TransientSlice ub_slice = alloc(m_renderer.getUniformPool(), &ub, sizeof(ub));
			stream.barrier(m_scene_counters, gpu::BarrierType::WRITE);
			stream.bindUniformBuffer(UniformBuffer::DRAWCALL, ub_slice.buffer, ub_slice.offset, sizeof(ub));
			stream.useProgram(m_scene_variants_shader->getProgram(1ull << m_renderer.getShaderDefineIdx("FRAME_CLEAR")));
			stream.dispatch(1, 1, 1);
			stream.memoryBarrier(m_scene_counters);
			// the pool of bricks of voxel clusters is empty too
			if (m_voxel_bricks && m_voxel_counters && m_voxel_bricks_shader->isReady()) {
				VoxelBrickUniforms voxel_ub;
				memset(&voxel_ub, 0, sizeof(voxel_ub));
				voxel_ub.counters = gpu::getRWBindlessHandle(m_voxel_counters);
				voxel_ub.args = gpu::getRWBindlessHandle(m_voxel_args);
				const TransientSlice voxel_ub_slice = alloc(m_renderer.getUniformPool(), &voxel_ub, sizeof(voxel_ub));
				stream.barrier(m_voxel_counters, gpu::BarrierType::WRITE);
				stream.barrier(m_voxel_args, gpu::BarrierType::WRITE);
				stream.bindUniformBuffer(UniformBuffer::DRAWCALL, voxel_ub_slice.buffer, voxel_ub_slice.offset, sizeof(voxel_ub));
				stream.useProgram(m_voxel_bricks_shader->getProgram(1ull << m_renderer.getShaderDefineIdx("FRAME_CLEAR")));
				stream.dispatch(1, 1, 1);
				stream.memoryBarrier(m_voxel_counters);
				stream.memoryBarrier(m_voxel_args);
			}
		});
	}

	struct SceneEntityDraw {
		CameraParams cp;
		TransientSlice filter;	// a bit for each slot
		u64 define_mask;
		gpu::StateFlags state;
	};

	// Says which draw groups of the scene the view draws (the ones with a layer that has a bucket in the view) and where their commands are: the commands of the
	// groups that are drawn follow each other. For cluster groups, bit 31 is set and bits 16..30 hold the sequential cluster group index in this view.
	TransientSlice makeSceneViewGroups(const View* view, const GPUSceneRegistry& res, u32& out_cluster_group_count) {
		out_cluster_group_count = 0;
		const u32 group_count = res.draw_groups.size();
		if (!m_scene_variants_shader->isReady() || group_count == 0 || res.variants.size() == 0) return {};

		const TransientSlice slice = alloc(m_renderer.getTransientPool(), group_count * sizeof(u32));
		u32* group_base = (u32*)slice.ptr;
		u32 commands = 0;
		for (u32 g = 0; g < group_count; ++g) {
			const GPUDrawGroup& group = res.draw_groups[g];
			// a free group has no variants
			if (group.variant_count == 0 || (view && view->layer_to_bucket[group.layer] == 0xff)) {
				group_base[g] = 0xffFFffFF;
				continue;
			}
			u32 info = commands;
			if (!group.lod) info |= (out_cluster_group_count++ << 16) | 0x80000000u;
			group_base[g] = info;
			commands += group.variant_count;
		}
		return slice;
	}

	// Converts the poses of all the skinned instances of the GPU scene into dual quaternions once in a frame (all views draw from them): one buffer of bones
	// and a table with the offset of the bones of each slot, see GPUSceneFrameBones. Animation is evaluated by the CPU, the GPU only skins.
	void prepareSkinnedPoses() {
		PROFILE_FUNCTION();
		GPUScene& scene = m_module->getGPUScene();
		GPUSceneFrameBones& frame_bones = scene.frame_bones;
		const u32 frame = m_renderer.frameNumber();
		if (frame_bones.frame == frame) return;
		frame_bones.frame = frame;
		frame_bones.bones = frame_bones.table = gpu::INVALID_BUFFER;

		struct Item {
			const ModelInstance* mi;
			u32 slot;
			u32 offset;
		};
		Array<Item> items(m_allocator);
		u32 total = 0;
		const Span<const ModelInstance> instances = m_module->getModelInstances();
		for (u32 i = 0, c = instances.length(); i < c; ++i) {
			const ModelInstance& mi = instances[i];
			if (mi.gpu_slot == GPUSceneConst::INVALID_SLOT || !mi.model || !mi.model->isReady() || !mi.pose || mi.pose->count == 0) continue;
			if (!mi.model->hasSkinnedMeshes()) continue;
			items.push({ &mi, mi.gpu_slot, total * (u32)sizeof(DualQuat) });
			total += mi.pose->count;
		}
		if (items.empty()) return;

		TransientPool& pool = m_renderer.getTransientPool();
		const TransientSlice bones = alloc(pool, total * sizeof(DualQuat));
		const u32 table_bytes = maximum(scene.capacity, 1u) * 4;
		const TransientSlice table = alloc(pool, table_bytes);
		memset(table.ptr, 0, table_bytes);
		for (const Item& item : items) {
			if (item.slot < scene.capacity) ((u32*)table.ptr)[item.slot] = bones.offset + item.offset;
		}
		jobs::forEach(items.size(), 1, [&](u32 i, u32){
			PROFILE_BLOCK("compute gpu pose");
			computeSkeletonDualQuats(items[i].mi, (DualQuat*)(bones.ptr + items[i].offset));
		});
		frame_bones.bones = bones.buffer;
		frame_bones.bones_offset = bones.offset;
		frame_bones.table = table.buffer;
		frame_bones.table_offset = table.offset;
	}

	struct SceneCullContext {
		DrawStream& stream;
		View* view_ptr;
		const SceneEntityDraw* entities;
		GPUScene& scene;
		const GPUSceneChunks& scene_chunks;
		const GPUSceneRegistry& res;
		ClusterStreamer& streamer;
		const CameraParams& view_cp;
		const CameraParams& cull_cp;
		GPUSceneView scene_view;
		GPUSceneView cull_view;
		gpu::BufferHandle model_table;
		gpu::BufferHandle lod_table;
		gpu::BufferHandle set_table;
		gpu::BufferHandle variant_table;
		gpu::BufferHandle cluster_scratch;
		TransientSlice group_base;
		u32 cluster_group_count;
		u32 cluster_cmd_first_slice;
		u32 view_slot;
		u32 command_base;
		bool post;
		bool frozen;
		bool is_shadow;
		bool occlusion_view;
		bool clear_occluded;
	};

	StaticString<64> makeSceneScopeName(const SceneCullContext& ctx, const char* name) const {
		if (ctx.post) return StaticString<64>(name, " (post)");
		if (!ctx.is_shadow) return StaticString<64>(name);
		if (ctx.view_cp.shadow_slice < 0) return StaticString<64>(name, " (shadow)");
		return StaticString<64>(name, " (shadow ", ctx.view_cp.shadow_slice, ")");
	}

	u64 sceneDefine(const char* name) const {
		return 1ull << m_renderer.getShaderDefineIdx(name);
	}

	// the HZB block of the uniforms of the culling: mode 1 in the main view (the HZB of the previous frame), 2 in the post pass (the one of this frame), 0 without occlusion culling
	void fillHZBUniforms(const SceneCullContext& ctx, HZBUniforms& hzb) {
		if (!ctx.occlusion_view || (!ctx.post && ctx.view_cp.is_shadow)) return;
		DrawStream& stream = ctx.stream;
		View& view = *ctx.view_ptr;
		hzb.mode = ctx.post ? 2 : 1;
		const Matrix cur_vp = ctx.cull_cp.projection * ctx.cull_cp.view;
		setMatrixRows(cur_vp, hzb.cur_vp);
		for (u32 i = 0; i < 4; ++i) hzb.prev_vp[i] = view.hzb_prev_vp[i];
		hzb.prev_delta = Vec4(Vec3(ctx.cull_cp.pos - view.hzb_prev_pos), 0);
		hzb.prev = gpu::getBindlessHandle(view.hzb_prev);
		hzb.cur = gpu::getBindlessHandle(view.hzb_cur);
		hzb.mips = view.hzb_mips;
		hzb.size[0] = (float)view.hzb_size.x;
		hzb.size[1] = (float)view.hzb_size.y;
		if (!ctx.post) stream.barrier(view.hzb_prev, gpu::BarrierType::READ);
		if (ctx.post) stream.barrier(view.hzb_cur, gpu::BarrierType::READ);
	}

	void cullSceneInstances(const SceneCullContext& ctx) {
		DrawStream& stream = ctx.stream;
		if (ctx.post) {
			stream.beginProfileBlock(makeSceneScopeName(ctx, "cluster cull"), 0, false);
			stream.barrier(ctx.scene.instances, gpu::BarrierType::READ);
			stream.barrier(ctx.scene_chunks.chunks.buffer, gpu::BarrierType::READ);
			for (const GPUSceneInstanceBuffer& b : ctx.scene_chunks.instance_buffers) stream.barrier(b.buffer, gpu::BarrierType::READ);
			stream.barrier(ctx.model_table, gpu::BarrierType::READ);
			stream.barrier(m_scene_cull_args, gpu::BarrierType::WRITE);
			stream.barrier(m_scene_cull_counter, gpu::BarrierType::WRITE);
			stream.barrier(m_scene_selected, gpu::BarrierType::WRITE);
			if (!ctx.entities && m_voxel_clusters) stream.barrier(m_voxel_clusters, gpu::BarrierType::WRITE);
			stream.barrier(m_scene_occluded, gpu::BarrierType::WRITE);
			stream.barrier(ctx.scene.bounds, gpu::BarrierType::READ);
			return;
		}

		struct Uniforms {
			Vec4 planes[6];
			i32 cam_p[3];
			float unit;
			float cam_frac[3];
			u32 capacity;
			gpu::BindlessHandle bounds;
			gpu::RWBindlessHandle counter;
			gpu::RWBindlessHandle args;
			u32 selected_capacity;
			gpu::BindlessHandle instances;
			gpu::BindlessHandle models;			// GPUClusterModel[]
			gpu::RWBindlessHandle tree_items;
			u32 item_capacity;
			u32 clear_occluded;
			gpu::RWBindlessHandle selected;
			gpu::RWBindlessHandle chunk_items;
			u32 chunk_capacity;
			gpu::BindlessHandle lod_models;		// GPULodModel[]
			float lod_ref[3];					// where the LODs of models without clusters are chosen from, relative to the camera of the culling
			float lod_scale;
			gpu::BindlessHandle filter;			// bit for each slot, FILTER variant only
			u32 filter_offset;
			gpu::RWBindlessHandle occluded;
			gpu::BindlessHandle chunk_bounds;	// GPUSceneBounds[], the chunks of instanced models (gpu_scene_chunks.h)
			gpu::BindlessHandle chunks;			// GPUSceneChunk[]
			u32 chunk_slots;
			gpu::RWBindlessHandle voxel_clusters;
			float lod_k;
			u32 is_ortho;
			gpu::BindlessHandle cluster_data;
			gpu::RWBindlessHandle scratch;
			HZBUniforms hzb;
		};
		static_assert(sizeof(Uniforms) == 416);
		Uniforms ub;
		memset(&ub, 0, sizeof(ub));
		toPlanes(ctx.cull_cp, Span(ub.planes));
		memcpy(ub.cam_p, ctx.cull_view.cam_p, sizeof(ub.cam_p));
		memcpy(ub.cam_frac, ctx.cull_view.cam_frac, sizeof(ub.cam_frac));
		ub.unit = ctx.cull_view.unit;
		ub.capacity = ctx.scene.capacity;
		ub.bounds = gpu::getBindlessHandle(ctx.scene.bounds);
		ub.counter = gpu::getRWBindlessHandle(m_scene_cull_counter);
		ub.args = gpu::getRWBindlessHandle(m_scene_cull_args);
		ub.instances = gpu::getBindlessHandle(ctx.scene.instances);
		ub.models = gpu::getBindlessHandle(ctx.model_table);
		ub.lod_models = gpu::getBindlessHandle(ctx.lod_table);
		ub.chunk_bounds = gpu::getBindlessHandle(ctx.scene_chunks.bounds.buffer);
		ub.chunks = gpu::getBindlessHandle(ctx.scene_chunks.chunks.buffer);
		ub.chunk_slots = ctx.scene_chunks.next_slot;
		ub.tree_items = gpu::getRWBindlessHandle(m_scene_tree_items);
		ub.item_capacity = m_scene_work_items;
		ub.clear_occluded = ctx.clear_occluded ? 1 : 0;
		ub.occluded = gpu::getRWBindlessHandle(m_scene_occluded);
		ub.selected = gpu::getRWBindlessHandle(m_scene_selected);
		if (!ctx.entities && m_voxel_clusters) ub.voxel_clusters = gpu::getRWBindlessHandle(m_voxel_clusters);
		ub.chunk_items = gpu::getRWBindlessHandle(m_scene_chunk_items);
		ub.chunk_capacity = m_scene_chunk_capacity;
		ub.selected_capacity = m_scene_selected_capacity;
		ub.lod_k = clusterLodK(ctx);
		ub.is_ortho = ctx.cull_cp.projection.columns[3].w == 1.f ? 1 : 0;
		ub.cluster_data = gpu::getBindlessHandle(ctx.streamer.getDataBuffer());
		ub.scratch = gpu::getRWBindlessHandle(ctx.cluster_scratch);
		fillHZBUniforms(ctx, ub.hzb);
		if (ctx.entities) {
			ub.filter = gpu::getBindlessHandle(ctx.entities->filter.buffer);
			ub.filter_offset = ctx.entities->filter.offset;
			stream.barrier(ctx.entities->filter.buffer, gpu::BarrierType::READ);
		}
		{
			const Vec3 lod_ref = Vec3(m_viewport.pos - ctx.cull_cp.pos);
			ub.lod_ref[0] = lod_ref.x;
			ub.lod_ref[1] = lod_ref.y;
			ub.lod_ref[2] = lod_ref.z;
			ub.lod_scale = 1.f / maximum(m_renderer.getLODMultiplier(), 0.01f);
		}
		const TransientSlice ub_slice = alloc(m_renderer.getUniformPool(), &ub, sizeof(ub));

		stream.beginProfileBlock(makeSceneScopeName(ctx, "scene instance cull"), 0, false);
		stream.barrier(ctx.scene.bounds, gpu::BarrierType::READ);
		stream.barrier(ctx.scene.instances, gpu::BarrierType::READ);
		stream.barrier(ctx.scene_chunks.bounds.buffer, gpu::BarrierType::READ);
		stream.barrier(ctx.scene_chunks.chunks.buffer, gpu::BarrierType::READ);
		stream.barrier(ctx.model_table, gpu::BarrierType::READ);
		stream.barrier(ctx.lod_table, gpu::BarrierType::READ);
		stream.barrier(m_scene_tree_items, gpu::BarrierType::WRITE);
		stream.barrier(m_scene_chunk_items, gpu::BarrierType::WRITE);
		stream.barrier(m_scene_cull_counter, gpu::BarrierType::WRITE);
		stream.barrier(ctx.cluster_scratch, gpu::BarrierType::WRITE);
		stream.barrier(ctx.streamer.getDataBuffer(), gpu::BarrierType::READ);
		stream.barrier(m_scene_cull_args, gpu::BarrierType::WRITE);
		stream.barrier(m_scene_selected, gpu::BarrierType::WRITE);
		if (!ctx.entities && m_voxel_clusters) stream.barrier(m_voxel_clusters, gpu::BarrierType::WRITE);
		if (ctx.clear_occluded) stream.barrier(m_scene_occluded, gpu::BarrierType::WRITE);
		stream.bindUniformBuffer(UniformBuffer::DRAWCALL, ub_slice.buffer, ub_slice.offset, sizeof(ub));
		stream.useProgram(m_scene_cull_shader->getProgram(sceneDefine("PASS0")));
		stream.dispatch(1, 1, 1);
		stream.memoryBarrier(m_scene_cull_counter);
		stream.memoryBarrier(m_scene_cull_args);
		stream.memoryBarrier(m_scene_selected);
		if (!ctx.entities && m_voxel_clusters) stream.memoryBarrier(m_voxel_clusters);
		if (ctx.clear_occluded) stream.memoryBarrier(m_scene_occluded);
		const u64 occlusion_define = ctx.clear_occluded ? sceneDefine("INSTANCE_OCCLUSION") : 0;
		stream.useProgram(m_scene_cull_shader->getProgram(occlusion_define | (ctx.entities ? sceneDefine("FILTER") : 0)));
		stream.bindIndirectBuffer(m_scene_cull_args);
		stream.dispatchIndirect(ARGS_MODEL_INSTANCES);
		stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
		stream.memoryBarrier(m_scene_cull_counter);
		stream.memoryBarrier(m_scene_tree_items);
		stream.memoryBarrier(m_scene_chunk_items);
		stream.memoryBarrier(m_scene_selected);
		if (ctx.clear_occluded) stream.memoryBarrier(m_scene_occluded);
		stream.memoryBarrier(ctx.cluster_scratch);

		if (!ctx.entities && ctx.scene_chunks.next_slot > 0) {
			stream.useProgram(m_scene_cull_shader->getProgram(sceneDefine("CHUNK_CULL")));
			const u32 chunk_groups = (ctx.scene_chunks.next_slot + 63) / 64;
			stream.dispatch(minimum(chunk_groups, 65535u), (chunk_groups + 65534) / 65535, 1);
			stream.memoryBarrier(m_scene_cull_counter);
			stream.memoryBarrier(m_scene_chunk_items);
		}
		if (!ctx.entities && !ctx.scene_chunks.instance_buffers.empty()) {
			for (const GPUSceneInstanceBuffer& b : ctx.scene_chunks.instance_buffers) stream.barrier(b.buffer, gpu::BarrierType::READ);
			stream.barrier(m_scene_cull_args, gpu::BarrierType::WRITE);
			stream.useProgram(m_scene_cull_shader->getProgram(sceneDefine("CHUNK_INSTANCE_ARGS")));
			stream.dispatch(1, 1, 1);
			stream.memoryBarrier(m_scene_cull_args);
			stream.useProgram(m_scene_cull_shader->getProgram(sceneDefine("CHUNK_INSTANCE_CULL") | occlusion_define));
			stream.bindIndirectBuffer(m_scene_cull_args);
			stream.dispatchIndirect(ARGS_CHUNK_INSTANCES);
			stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
			stream.memoryBarrier(m_scene_cull_counter);
			stream.memoryBarrier(m_scene_tree_items);
			stream.memoryBarrier(m_scene_selected);
			if (ctx.clear_occluded) stream.memoryBarrier(m_scene_occluded);
			stream.memoryBarrier(ctx.cluster_scratch);
		}

		stream.endProfileBlock();	// scene instance cull

		stream.beginProfileBlock(makeSceneScopeName(ctx, "cluster cull"), 0, false);
		stream.barrier(m_scene_cull_args, gpu::BarrierType::WRITE);
		stream.barrier(m_scene_selected, gpu::BarrierType::WRITE);
	}

	// the camera of the culling - the camera of the drawing, added to the positions that the culling of clusters tests (cluster_cull.hlsl, cluster_tree.hlsli)
	Vec4 clusterCullOffset(const SceneCullContext& ctx) const {
		return ctx.frozen ? Vec4(Vec3(ctx.view_cp.pos - m_cluster_frozen_cp.pos), 0) : Vec4(0, 0, 0, 0);
	}

	// a cluster is accurate enough if its error <= lod_k * distance
	float clusterLodK(const SceneCullContext& ctx) const {
		const Matrix& projection = ctx.cull_cp.projection;
		const float lod_multiplier = maximum(m_renderer.getLODMultiplier(), 0.01f);
		const float view_height = ctx.cull_cp.viewport_height > 0 ? (float)ctx.cull_cp.viewport_height : (m_viewport.h > 1 ? (float)m_viewport.h : 1.f);
		const float viewport_height = ctx.frozen ? m_cluster_frozen_height : view_height;
		return 2.f * maximum(m_cluster_error_pixels * (ctx.view_cp.is_shadow ? m_cluster_shadow_error_scale : 1.f), 0.01f) / (viewport_height * maximum(fabsf(projection.columns[1].y), 1e-6f) * lod_multiplier);
	}

	void cullClusters(const SceneCullContext& ctx, ClusterViewUniforms& cu) {
		DrawStream& stream = ctx.stream;
		memset(&cu, 0, sizeof(cu));
		toPlanes(ctx.cull_cp, Span(cu.planes));
		cu.cull_offset = clusterCullOffset(ctx);
		cu.lod_k = clusterLodK(ctx);
		cu.is_ortho = ctx.cull_cp.projection.columns[3].w == 1.f ? 1 : 0;
		cu.scratch = gpu::getRWBindlessHandle(ctx.cluster_scratch);
		const bool has_clusters = hasClusterModels(ctx.res.clusters);
		memcpy(cu.cam_p, ctx.cull_view.cam_p, sizeof(cu.cam_p));
		memcpy(cu.cam_frac, ctx.cull_view.cam_frac, sizeof(cu.cam_frac));
		cu.selected_capacity = m_scene_selected_capacity;
		cu.models = gpu::getBindlessHandle(ctx.model_table);
		cu.instances = gpu::getBindlessHandle(ctx.scene.instances);
		cu.chunks = gpu::getBindlessHandle(ctx.scene_chunks.chunks.buffer);
		cu.selected = gpu::getRWBindlessHandle(m_scene_selected);
		if (!ctx.entities && m_voxel_clusters) cu.voxel_clusters = gpu::getRWBindlessHandle(m_voxel_clusters);
		cu.occluded = gpu::getRWBindlessHandle(m_scene_occluded);
		cu.occluded_ro = gpu::getBindlessHandle(m_scene_occluded);
		cu.occluded_capacity = m_scene_selected_capacity;
		cu.bounds = gpu::getBindlessHandle(ctx.scene.bounds);
		cu.args = gpu::getRWBindlessHandle(m_scene_cull_args);
		cu.counts = gpu::getRWBindlessHandle(m_scene_cull_counter);
		cu.cluster_data = gpu::getBindlessHandle(ctx.streamer.getDataBuffer());
		const gpu::BufferHandle feedback = ctx.streamer.getFeedbackBuffer();
		if (feedback) {
			cu.feedback = gpu::getRWBindlessHandle(feedback);
			cu.feedback_capacity = ctx.streamer.getFeedbackCapacity();
			stream.barrier(feedback, gpu::BarrierType::WRITE);
		}

		fillHZBUniforms(ctx, cu.hzb);

		stream.barrier(ctx.streamer.getDataBuffer(), gpu::BarrierType::READ);
		if (ctx.post) {
			TransientSlice cu_slice = alloc(m_renderer.getUniformPool(), &cu, sizeof(cu));
			stream.bindUniformBuffer(UniformBuffer::DRAWCALL, cu_slice.buffer, cu_slice.offset, sizeof(cu));
			stream.useProgram(m_cluster_shader->getProgram(sceneDefine("POST_ARGS")));
			stream.dispatch(1, 1, 1);
			stream.memoryBarrier(m_scene_selected);
			if (!ctx.entities && m_voxel_clusters) stream.memoryBarrier(m_voxel_clusters);
			stream.memoryBarrier(m_scene_cull_counter);
			stream.memoryBarrier(m_scene_cull_args);

			stream.barrier(ctx.cluster_scratch, gpu::BarrierType::WRITE);
			stream.barrier(m_scene_occluded, gpu::BarrierType::READ);
			stream.bindIndirectBuffer(m_scene_cull_args);
			stream.useProgram(m_cluster_shader->getProgram(sceneDefine("POST_OCCLUDED")));
			stream.dispatchIndirect(ARGS_POST);
			stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
			stream.memoryBarrier(m_scene_selected);
			if (!ctx.entities && m_voxel_clusters) stream.memoryBarrier(m_voxel_clusters);

			if (has_clusters) {
				// the instances that pass 1 found hidden and POST_OCCLUDED found visible added the ranges of the groups of their levels, the groups are tested with the HZB of this frame
				stream.memoryBarrier(m_scene_cull_counter);
				stream.memoryBarrier(ctx.cluster_scratch);
				stream.barrier(m_scene_cull_args, gpu::BarrierType::WRITE);
				stream.useProgram(m_cluster_shader->getProgram(sceneDefine("GROUP_ARGS")));
				stream.dispatch(1, 1, 1);
				stream.memoryBarrier(m_scene_cull_args);
				stream.useProgram(m_cluster_shader->getProgram(sceneDefine("GROUP_CULL_POST")));
				stream.bindIndirectBuffer(m_scene_cull_args);
				stream.dispatchIndirect(ARGS_GROUPS);
				stream.bindIndirectBuffer(gpu::INVALID_BUFFER);

				// the clusters of the groups that pass 1 found hidden and POST_OCCLUDED found visible, and of the groups above, tested with the HZB of this frame
				stream.memoryBarrier(m_scene_cull_counter);
				stream.memoryBarrier(ctx.cluster_scratch);
				stream.barrier(m_scene_cull_args, gpu::BarrierType::WRITE);
				stream.useProgram(m_cluster_shader->getProgram(sceneDefine("LEAF_ARGS")));
				stream.dispatch(1, 1, 1);
				stream.memoryBarrier(m_scene_cull_args);
				stream.useProgram(m_cluster_shader->getProgram(sceneDefine("LEAF_CULL_POST")));
				stream.bindIndirectBuffer(m_scene_cull_args);
				stream.dispatchIndirect(ARGS_LEAVES);
				stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
				stream.memoryBarrier(m_scene_selected);
				if (!ctx.entities && m_voxel_clusters) stream.memoryBarrier(m_voxel_clusters);
			}
		}
		else {
			stream.barrier(m_scene_tree_items, gpu::BarrierType::READ);
			stream.barrier(m_scene_cull_counter, gpu::BarrierType::WRITE);
			stream.barrier(ctx.cluster_scratch, gpu::BarrierType::WRITE);
			stream.bindIndirectBuffer(m_scene_cull_args);

			cu.items = gpu::getBindlessHandle(m_scene_tree_items);
			const TransientSlice cu_slice = alloc(m_renderer.getUniformPool(), &cu, sizeof(cu));

			if (has_clusters) {
				// the instance cull appended the ranges of groups of the needed levels, a thread group tests the groups of a range
				// the args buffer is in the indirect state while it is bound, it is written as a UAV by GROUP_ARGS and LEAF_ARGS
				stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
				stream.bindUniformBuffer(UniformBuffer::DRAWCALL, cu_slice.buffer, cu_slice.offset, sizeof(cu));
				stream.barrier(m_scene_cull_args, gpu::BarrierType::WRITE);
				stream.useProgram(m_cluster_shader->getProgram(sceneDefine("GROUP_ARGS")));
				stream.dispatch(1, 1, 1);
				stream.memoryBarrier(m_scene_cull_args);
				stream.bindIndirectBuffer(m_scene_cull_args);
				// the HZB of the previous frame is tested (hzb.mode == 1) exactly when the occluded list is cleared and filled
				const u64 hzb_define = ctx.clear_occluded ? sceneDefine("HZB_OCCLUSION") : 0;
				stream.useProgram(m_cluster_shader->getProgram(sceneDefine("GROUP_CULL") | hzb_define));
				stream.beginProfileBlock(makeSceneScopeName(ctx, "group cull"), 0, false);
				stream.dispatchIndirect(ARGS_GROUPS);
				stream.endProfileBlock();
				stream.memoryBarrier(m_scene_cull_counter);
				if (ctx.clear_occluded) stream.memoryBarrier(m_scene_occluded);
				stream.memoryBarrier(ctx.cluster_scratch);

				// the clusters of the groups that were found, 1 thread each
				stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
				stream.barrier(m_scene_cull_args, gpu::BarrierType::WRITE);
				stream.useProgram(m_cluster_shader->getProgram(sceneDefine("LEAF_ARGS")));
				stream.dispatch(1, 1, 1);
				stream.memoryBarrier(m_scene_cull_args);
				stream.useProgram(m_cluster_shader->getProgram(sceneDefine("LEAF_CULL") | hzb_define));
				stream.bindIndirectBuffer(m_scene_cull_args);
				stream.beginProfileBlock(makeSceneScopeName(ctx, "leaf cull"), 0, false);
				stream.dispatchIndirect(ARGS_LEAVES);
				stream.endProfileBlock();
			}

			stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
			stream.memoryBarrier(m_scene_selected);
			if (!ctx.entities && m_voxel_clusters) stream.memoryBarrier(m_voxel_clusters);
			if (ctx.clear_occluded) stream.memoryBarrier(m_scene_occluded);
			stream.memoryBarrier(ctx.cluster_scratch);
		}
		stream.endProfileBlock();	// cluster cull
	}

	void recordSceneStats(const SceneCullContext& ctx) {
		const SceneStatsRead::View stats_view = SceneStatsRead::getView(ctx.post, ctx.is_shadow, ctx.view_cp.shadow_slice);
		auto read_stat = [&](SceneStatsRead::Kind kind, gpu::BufferHandle buffer, u32 words, u32 capacity0, u32 capacity1) {
			SceneStatsRead* r = LUMIX_NEW(m_allocator, SceneStatsRead);
			r->allocator = &m_allocator;
			r->kind = kind;
			r->view = stats_view;
			r->capacity0 = capacity0;
			r->capacity1 = capacity1;
			ctx.stream.readBuffer(buffer, 0, words * sizeof(u32), makeDelegate<&SceneStatsRead::onRead>(r));
		};
		read_stat(SceneStatsRead::SELECTED, m_scene_selected, 1, m_scene_selected_capacity, 0);
		if (!ctx.post) read_stat(SceneStatsRead::CULL, m_scene_cull_counter, SceneStatsRead::CULL_WORDS, m_scene_work_items, m_scene_chunk_capacity);
		if (ctx.clear_occluded) read_stat(SceneStatsRead::OCCLUDED, m_scene_occluded, 1, m_scene_selected_capacity, 0);
	}

	void binAndEmitSceneDraws(const SceneCullContext& ctx) {
		DrawStream& stream = ctx.stream;
		const gpu::BufferHandle cluster_data = ctx.streamer.getDataBuffer();

		SceneVariantsUniforms draw_ub;
		memset(&draw_ub, 0, sizeof(draw_ub));
		draw_ub.selected_capacity = m_scene_selected_capacity;
		draw_ub.out_capacity = m_scene_draw_slots;
		draw_ub.selected = gpu::getRWBindlessHandle(m_scene_selected);
		draw_ub.instances = gpu::getBindlessHandle(ctx.scene.instances);
		draw_ub.chunks = gpu::getBindlessHandle(ctx.scene_chunks.chunks.buffer);
		draw_ub.cluster_data = gpu::getBindlessHandle(cluster_data);
		draw_ub.cluster_cmd_capacity = m_scene_cluster_cmd_slice;
		draw_ub.depth_bin_groups = !ctx.is_shadow ? ctx.cluster_group_count : 0;
		draw_ub.scratch = gpu::getRWBindlessHandle(ctx.cluster_scratch);
		draw_ub.cluster_commands = gpu::getRWBindlessHandle(m_scene_cluster_commands);
		draw_ub.cluster_cmd_first_slice = ctx.cluster_cmd_first_slice;
		draw_ub.cluster_cmd_slice_mask = SCENE_CLUSTER_CMD_SLICES - 1;
		draw_ub.counters = gpu::getRWBindlessHandle(m_scene_counters);
		draw_ub.commands = gpu::getRWBindlessHandle(m_scene_commands);
		draw_ub.models = gpu::getBindlessHandle(ctx.model_table);
		draw_ub.variants = gpu::getBindlessHandle(ctx.variant_table);
		draw_ub.variant_count = ctx.res.variants.size();
		draw_ub.group_base = gpu::getBindlessHandle(ctx.group_base.buffer);
		draw_ub.group_base_offset = ctx.group_base.offset;
		draw_ub.out = gpu::getRWBindlessHandle(m_scene_out);
		draw_ub.args = gpu::getRWBindlessHandle(m_scene_cull_args);
		draw_ub.material_sets = gpu::getBindlessHandle(ctx.set_table);
		draw_ub.lod_models = gpu::getBindlessHandle(ctx.lod_table);
		draw_ub.command_base = ctx.command_base;
		const GPUSceneFrameBones& frame_bones = ctx.scene.frame_bones;
		if (frame_bones.table && frame_bones.bones) {
			draw_ub.bone_table = gpu::getBindlessHandle(frame_bones.table);
			draw_ub.bone_table_offset = frame_bones.table_offset;
		}
		const TransientSlice draw_ub_slice = alloc(m_renderer.getUniformPool(), &draw_ub, sizeof(draw_ub));

		auto program = [&](const char* name) { return m_scene_variants_shader->getProgram(sceneDefine(name)); };
		stream.beginProfileBlock(makeSceneScopeName(ctx, "scene variants"), 0, false);
		stream.barrier(ctx.group_base.buffer, gpu::BarrierType::READ);
		stream.barrier(ctx.variant_table, gpu::BarrierType::READ);
		stream.barrier(ctx.model_table, gpu::BarrierType::READ);
		stream.barrier(ctx.lod_table, gpu::BarrierType::READ);
		stream.barrier(ctx.set_table, gpu::BarrierType::READ);
		if (frame_bones.table) stream.barrier(frame_bones.table, gpu::BarrierType::READ);
		stream.barrier(ctx.scene.instances, gpu::BarrierType::READ);
		stream.barrier(ctx.scene_chunks.chunks.buffer, gpu::BarrierType::READ);
		stream.barrier(m_scene_selected, gpu::BarrierType::WRITE);
		stream.barrier(m_scene_counters, gpu::BarrierType::WRITE);
		stream.barrier(ctx.cluster_scratch, gpu::BarrierType::WRITE);
		stream.barrier(m_scene_commands, gpu::BarrierType::WRITE);
		stream.barrier(m_scene_cluster_commands, gpu::BarrierType::WRITE);
		stream.barrier(m_scene_out, gpu::BarrierType::WRITE);
		stream.barrier(m_scene_cull_args, gpu::BarrierType::WRITE);
		stream.bindUniformBuffer(UniformBuffer::DRAWCALL, draw_ub_slice.buffer, draw_ub_slice.offset, sizeof(draw_ub));

		stream.useProgram(program("CLEAR"));
		stream.dispatch(1, 1, 1);	// also the dispatch args of COUNT and SCATTER
		stream.memoryBarrier(m_scene_counters);
		stream.memoryBarrier(m_scene_cull_args);

		stream.useProgram(program("COUNT"));
		stream.bindIndirectBuffer(m_scene_cull_args);
		stream.dispatchIndirect(ARGS_BIN);
		stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
		stream.memoryBarrier(m_scene_counters);
		stream.memoryBarrier(ctx.cluster_scratch);

		stream.useProgram(program("SCAN"));
		stream.dispatch((draw_ub.variant_count + 63) / 64, 1, 1);	// a thread for each variant, GROUP_SIZE of scene_variants.hlsl
		stream.memoryBarrier(m_scene_counters);
		stream.memoryBarrier(m_scene_commands);

		stream.useProgram(program("SCATTER"));
		stream.bindIndirectBuffer(m_scene_cull_args);
		stream.dispatchIndirect(ARGS_BIN);
		stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
		stream.memoryBarrier(m_scene_out);
		stream.memoryBarrier(m_scene_cluster_commands);
		stream.memoryBarrier(m_scene_counters);
		stream.endProfileBlock();	// scene variants

		u64 mesh_instance_define = (1ull << m_mesh_instance_define_idx) | sceneDefine("INDIRECT_INSTANCE") | sceneDefine("CLUSTER_MESH");
		if (m_debug_show == DebugShow::MESH_CLUSTERS) mesh_instance_define |= sceneDefine("CLUSTER_DEBUG");
		if (m_debug_show == DebugShow::MESH_TRIANGLES) mesh_instance_define |= sceneDefine("CLUSTER_DEBUG") | sceneDefine("CLUSTER_DEBUG_TRIANGLES");

		const u64 indirect_define = sceneDefine("INDIRECT_INSTANCE");
		const u64 pooled_define = sceneDefine("POOLED_VERTICES");
		const u64 lod_mesh_define = (1ull << m_mesh_instance_define_idx) | indirect_define | pooled_define;

		struct SceneVertexBufferBinding {
			Mesh::VertexBufferBinding binding;
			u32 padding0;
			u32 scene_instances;
			u32 scene_chunks;
			u32 frame;
			i32 cam_p[3];
			u32 padding;
			float cam_frac[3];
			u32 padding2;
		};
		static_assert(sizeof(SceneVertexBufferBinding) == 64);
		SceneVertexBufferBinding vertex_buffer_binding = {};
		vertex_buffer_binding.binding = { gpu::getBindlessHandle(cluster_data).value, gpu::getBindlessHandle(m_scene_out).value, 0, 0 };
		vertex_buffer_binding.scene_instances = gpu::getBindlessHandle(ctx.scene.instances).value;
		vertex_buffer_binding.scene_chunks = gpu::getBindlessHandle(ctx.scene_chunks.chunks.buffer).value;
		vertex_buffer_binding.frame = m_renderer.frameNumber();
		memcpy(vertex_buffer_binding.cam_p, ctx.scene_view.cam_p, sizeof(vertex_buffer_binding.cam_p));
		memcpy(vertex_buffer_binding.cam_frac, ctx.scene_view.cam_frac, sizeof(vertex_buffer_binding.cam_frac));

		const u32* group_bases = (const u32*)ctx.group_base.ptr;
		UniformPool& uniform_pool = m_renderer.getUniformPool();
		for (u32 g = 0, c = ctx.res.draw_groups.size(); g < c; ++g) {
			if (group_bases[g] == 0xffFFffFF) continue;
			const GPUDrawGroup& group = ctx.res.draw_groups[g];
			Bucket* bucket = ctx.entities ? nullptr : ctx.view_ptr->buckets.begin() + ctx.view_ptr->layer_to_bucket[group.layer];
			DrawStream& draw = (ctx.post || ctx.entities) ? stream : bucket->stream;
			const u64 define_mask = group.define_mask | (ctx.entities ? ctx.entities->define_mask : bucket->define_mask);
			const gpu::StateFlags state = group.state | (ctx.entities ? ctx.entities->state : bucket->state);
			const u32 command_offset = ctx.command_base + (group_bases[g] & 0xffffu) * 24;
			if (group.lod) {
				const bool skinned = (group.define_mask & (1ull << m_skinned_define_idx)) != 0;
				const gpu::ProgramHandle lod_program = group.shader->getProgram(state, group.primitive_type, define_mask | (skinned ? (indirect_define | pooled_define) : lod_mesh_define), group.semantics_defines);
				SceneVertexBufferBinding lod_binding = vertex_buffer_binding;
				lod_binding.binding.bones_buffer = frame_bones.bones ? gpu::getBindlessHandle(frame_bones.bones).value : 0;
				const TransientSlice layout_ub = alloc(uniform_pool, &lod_binding, sizeof(lod_binding));
				draw.useProgram(lod_program);
				draw.bindIndexBuffer(cluster_data);
				draw.bindUniformBuffer(UniformBuffer::VERTEX_BUFFER, layout_ub.buffer, layout_ub.offset, layout_ub.size);
				draw.barrier(m_scene_out, gpu::BarrierType::READ);
				draw.barrier(ctx.scene.instances, gpu::BarrierType::READ);
				draw.barrier(ctx.scene_chunks.chunks.buffer, gpu::BarrierType::READ);
				for (const GPUSceneInstanceBuffer& b : ctx.scene_chunks.instance_buffers) draw.barrier(b.buffer, gpu::BarrierType::READ);
				draw.barrier(cluster_data, gpu::BarrierType::READ);
				if (skinned && frame_bones.bones) draw.barrier(frame_bones.bones, gpu::BarrierType::READ);
				draw.bindIndirectBuffer(m_scene_commands);
				draw.drawIndirect(group.index_type, command_offset, group.variant_count);
				draw.bindIndirectBuffer(gpu::INVALID_BUFFER);
				draw.bindIndexBuffer(gpu::INVALID_BUFFER);
				continue;
			}
			const u32 cluster_group_idx = (group_bases[g] >> 16) & 0x7fffu;
			const u32 cmd_slice = (ctx.cluster_cmd_first_slice + cluster_group_idx) & (SCENE_CLUSTER_CMD_SLICES - 1);
			const u32 cmd_byte_offset = cmd_slice * m_scene_cluster_cmd_slice * 24;

			const gpu::ProgramHandle cluster_program = group.shader->getProgram(state, group.primitive_type, define_mask | mesh_instance_define, group.semantics_defines);
			const TransientSlice layout_ub = alloc(uniform_pool, &vertex_buffer_binding, sizeof(vertex_buffer_binding));
			draw.useProgram(cluster_program);
			draw.bindIndexBuffer(cluster_data);
			draw.bindUniformBuffer(UniformBuffer::VERTEX_BUFFER, layout_ub.buffer, layout_ub.offset, layout_ub.size);
			draw.barrier(m_scene_out, gpu::BarrierType::READ);
			draw.barrier(m_scene_commands, gpu::BarrierType::READ);
			draw.barrier(m_scene_cluster_commands, gpu::BarrierType::READ);
			draw.barrier(ctx.scene.instances, gpu::BarrierType::READ);
			draw.barrier(ctx.scene_chunks.chunks.buffer, gpu::BarrierType::READ);
			for (const GPUSceneInstanceBuffer& b : ctx.scene_chunks.instance_buffers) draw.barrier(b.buffer, gpu::BarrierType::READ);
			draw.barrier(cluster_data, gpu::BarrierType::READ);
			draw.bindIndirectBuffer(m_scene_cluster_commands);
			draw.drawIndirectCount(gpu::DataType::U16, cmd_byte_offset, m_scene_commands, command_offset, m_scene_cluster_cmd_slice);
			draw.bindIndirectBuffer(gpu::INVALID_BUFFER);
			draw.bindIndexBuffer(gpu::INVALID_BUFFER);
		}
	}

	void expandAndDrawVoxels(const SceneCullContext& ctx, const ClusterViewUniforms& cu) {
		if (ctx.entities || !ctx.view_ptr || !m_voxel_bricks || !m_voxel_bricks_shader->isReady() || !m_voxel_shader->isReady()) return;
		const u8 voxel_bucket_idx = ctx.view_ptr->layer_to_bucket[m_renderer.getLayerIdx("default")];
		const u64 voxel_pass_defines = sceneDefine("DEPTH") | sceneDefine("DEFERRED");
		if (voxel_bucket_idx == 0xff || (ctx.view_ptr->buckets[voxel_bucket_idx].define_mask & voxel_pass_defines) == 0) return;

		DrawStream& stream = ctx.stream;
		const gpu::BufferHandle cluster_data = ctx.streamer.getDataBuffer();
		UniformPool& uniform_pool = m_renderer.getUniformPool();
		Bucket& voxel_bucket = ctx.view_ptr->buckets[voxel_bucket_idx];

		VoxelBrickUniforms brick_ub;
		memset(&brick_ub, 0, sizeof(brick_ub));
		memcpy(brick_ub.planes, cu.planes, sizeof(brick_ub.planes));
		brick_ub.hzb = cu.hzb;
		brick_ub.occluded = gpu::getRWBindlessHandle(m_voxel_occluded);
		brick_ub.occluded_capacity = m_voxel_occluded_capacity;
		memcpy(brick_ub.cam_p, ctx.cull_view.cam_p, sizeof(brick_ub.cam_p));
		memcpy(brick_ub.cam_frac, ctx.cull_view.cam_frac, sizeof(brick_ub.cam_frac));
		brick_ub.instances = gpu::getBindlessHandle(ctx.scene.instances);
		brick_ub.chunks = gpu::getBindlessHandle(ctx.scene_chunks.chunks.buffer);
		brick_ub.selected_capacity = m_scene_selected_capacity;
		brick_ub.brick_capacity = m_voxel_brick_capacity;
		brick_ub.view_slot = ctx.view_slot;
		brick_ub.selected = gpu::getBindlessHandle(m_voxel_clusters);
		brick_ub.models = gpu::getBindlessHandle(ctx.model_table);
		brick_ub.cluster_data = gpu::getBindlessHandle(cluster_data);
		brick_ub.bricks = gpu::getRWBindlessHandle(m_voxel_bricks);
		brick_ub.counters = gpu::getRWBindlessHandle(m_voxel_counters);
		brick_ub.args = gpu::getRWBindlessHandle(m_voxel_args);
		brick_ub.quads = gpu::getRWBindlessHandle(m_voxel_quads);
		setMatrixRows(ctx.view_cp.projection * ctx.view_cp.view, brick_ub.draw_vp);
		brick_ub.draw_delta = Vec4(ctx.frozen ? Vec3(m_cluster_frozen_cp.pos - ctx.view_cp.pos) : Vec3(0, 0, 0), ctx.view_cp.projection.columns[3].w == 1.f ? 1.f : 0.f);
		const TransientSlice brick_ub_slice = alloc(uniform_pool, &brick_ub, sizeof(brick_ub));

		static const bool voxel_stats = CommandLineParser::isOn("-voxel_stats");
		auto brick_program = [&](const char* name) { return m_voxel_bricks_shader->getProgram(sceneDefine(name) | (voxel_stats ? sceneDefine("VOXEL_STATS") : 0)); };
		stream.beginProfileBlock(makeSceneScopeName(ctx, "voxel bricks"), 0, false);
		stream.barrier(m_voxel_clusters, gpu::BarrierType::READ);
		stream.barrier(m_voxel_bricks, gpu::BarrierType::WRITE);
		stream.barrier(m_voxel_quads, gpu::BarrierType::WRITE);
		stream.barrier(m_voxel_counters, gpu::BarrierType::WRITE);
		stream.barrier(m_voxel_occluded, gpu::BarrierType::WRITE);
		stream.barrier(m_voxel_args, gpu::BarrierType::WRITE);
		stream.barrier(ctx.scene.instances, gpu::BarrierType::READ);
		stream.barrier(ctx.scene_chunks.chunks.buffer, gpu::BarrierType::READ);
		for (const GPUSceneInstanceBuffer& b : ctx.scene_chunks.instance_buffers) stream.barrier(b.buffer, gpu::BarrierType::READ);
		if (cu.hzb.mode == 1) stream.barrier(ctx.view_ptr->hzb_prev, gpu::BarrierType::READ);
		if (cu.hzb.mode == 2) stream.barrier(ctx.view_ptr->hzb_cur, gpu::BarrierType::READ);
		stream.barrier(ctx.model_table, gpu::BarrierType::READ);
		stream.barrier(cluster_data, gpu::BarrierType::READ);
		stream.bindUniformBuffer(UniformBuffer::DRAWCALL, brick_ub_slice.buffer, brick_ub_slice.offset, sizeof(brick_ub));

		stream.useProgram(brick_program("CLEAR"));
		stream.dispatch(1, 1, 1);
		stream.memoryBarrier(m_voxel_counters);
		stream.memoryBarrier(m_voxel_args);

		stream.barrier(m_voxel_args, gpu::BarrierType::READ);
		stream.beginProfileBlock(makeSceneScopeName(ctx, "voxel expand"), 0, false);
		stream.useProgram(brick_program("EXPAND"));
		stream.bindIndirectBuffer(m_voxel_args);
		stream.dispatchIndirect(VOXEL_ARGS_EXPAND);
		stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
		stream.memoryBarrier(m_voxel_counters);
		stream.memoryBarrier(m_voxel_bricks);
		stream.memoryBarrier(m_voxel_quads);
		stream.memoryBarrier(m_voxel_occluded);
		stream.endProfileBlock();	// voxel expand
		if (ctx.post) {
			stream.beginProfileBlock(makeSceneScopeName(ctx, "voxel retest"), 0, false);
			stream.useProgram(brick_program("RETEST"));
			stream.bindIndirectBuffer(m_voxel_args);
			stream.dispatchIndirect(VOXEL_ARGS_RETEST);
			stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
			stream.memoryBarrier(m_voxel_counters);
			stream.memoryBarrier(m_voxel_bricks);
			stream.memoryBarrier(m_voxel_quads);
			stream.endProfileBlock();	// voxel retest
		}
		if (cu.hzb.mode == 1) stream.barrier(m_voxel_args, gpu::BarrierType::WRITE);
		stream.useProgram(brick_program("ARGS"));
		stream.dispatch(1, 1, 1);
		stream.memoryBarrier(m_voxel_counters);
		if (cu.hzb.mode == 1) stream.memoryBarrier(m_voxel_args);
		stream.endProfileBlock();	// voxel bricks

		const u32 view_counters_at = 64 + ctx.view_slot * 64;
		{
			SceneStatsRead* r = LUMIX_NEW(m_allocator, SceneStatsRead);
			r->allocator = &m_allocator;
			r->kind = SceneStatsRead::VOXELS;
			r->view = SceneStatsRead::getView(ctx.post, ctx.is_shadow, ctx.view_cp.shadow_slice);
			r->capacity0 = m_voxel_brick_capacity;
			r->capacity1 = 0;
			stream.readBuffer(m_voxel_counters, view_counters_at + 16 + 8, sizeof(u32), makeDelegate<&SceneStatsRead::onRead>(r));
			if (voxel_stats) {
				SceneStatsRead* cull = LUMIX_NEW(m_allocator, SceneStatsRead);
				cull->allocator = &m_allocator;
				cull->kind = SceneStatsRead::VOXEL_CULL;
				cull->view = r->view;
				cull->capacity0 = 0;
				cull->capacity1 = 0;
				stream.readBuffer(m_voxel_counters, view_counters_at + 40, 3 * sizeof(u32), makeDelegate<&SceneStatsRead::onRead>(cull));
			}
			SceneStatsRead* pool = LUMIX_NEW(m_allocator, SceneStatsRead);
			pool->allocator = &m_allocator;
			pool->kind = SceneStatsRead::VOXEL_POOL;
			pool->view = r->view;
			pool->capacity0 = m_voxel_brick_capacity;
			pool->capacity1 = m_voxel_occluded_capacity;
			stream.readBuffer(m_voxel_counters, 0, 5 * sizeof(u32), makeDelegate<&SceneStatsRead::onRead>(pool));
		}

		struct VoxelDrawUniforms {
			gpu::BindlessHandle bricks;
			gpu::BindlessHandle cluster_data;
			gpu::BindlessHandle instances;
			gpu::BindlessHandle chunks;
			i32 cam_p[3];
			gpu::BindlessHandle quads;
			float cam_frac[3];
			u32 padding2;
		};
		static_assert(sizeof(VoxelDrawUniforms) == 48);
		VoxelDrawUniforms voxel_ub;
		memset(&voxel_ub, 0, sizeof(voxel_ub));
		voxel_ub.bricks = gpu::getBindlessHandle(m_voxel_bricks);
		voxel_ub.quads = gpu::getBindlessHandle(m_voxel_quads);
		voxel_ub.cluster_data = gpu::getBindlessHandle(cluster_data);
		voxel_ub.instances = gpu::getBindlessHandle(ctx.scene.instances);
		voxel_ub.chunks = gpu::getBindlessHandle(ctx.scene_chunks.chunks.buffer);
		memcpy(voxel_ub.cam_p, ctx.scene_view.cam_p, sizeof(voxel_ub.cam_p));
		memcpy(voxel_ub.cam_frac, ctx.scene_view.cam_frac, sizeof(voxel_ub.cam_frac));
		const TransientSlice voxel_ub_slice = alloc(uniform_pool, &voxel_ub, sizeof(voxel_ub));

		u64 voxel_debug_define = 0;
		if (m_debug_show == DebugShow::MESH_CLUSTERS) voxel_debug_define = sceneDefine("CLUSTER_DEBUG");
		if (m_debug_show == DebugShow::MESH_TRIANGLES) voxel_debug_define = sceneDefine("CLUSTER_DEBUG") | sceneDefine("CLUSTER_DEBUG_TRIANGLES");
		if (m_debug_show == DebugShow::VOXEL_BRICKS) voxel_debug_define = sceneDefine("CLUSTER_DEBUG") | sceneDefine("VOXEL_DEBUG_BRICKS");

		DrawStream& voxel_draw = ctx.post ? stream : voxel_bucket.stream;
		const u64 voxel_defines = voxel_bucket.define_mask | voxel_debug_define | (ctx.is_shadow && m_voxel_solid_shadow_depth ? sceneDefine("SOLID_DEPTH") : 0);
		voxel_draw.beginProfileBlock(makeSceneScopeName(ctx, "voxel draw"), 0, false);
		voxel_draw.useProgram(m_voxel_shader->getProgram(voxel_bucket.state | gpu::StateFlags::CULL_BACK, gpu::PrimitiveType::TRIANGLES, voxel_defines, ""));
		voxel_draw.bindIndexBuffer(m_voxel_quad_ib);
		voxel_draw.bindUniformBuffer(UniformBuffer::DRAWCALL, voxel_ub_slice.buffer, voxel_ub_slice.offset, sizeof(voxel_ub));
		voxel_draw.barrier(m_voxel_bricks, gpu::BarrierType::READ);
		voxel_draw.barrier(m_voxel_quads, gpu::BarrierType::READ);
		voxel_draw.barrier(cluster_data, gpu::BarrierType::READ);
		voxel_draw.barrier(ctx.scene.instances, gpu::BarrierType::READ);
		voxel_draw.barrier(ctx.scene_chunks.chunks.buffer, gpu::BarrierType::READ);
		for (const GPUSceneInstanceBuffer& b : ctx.scene_chunks.instance_buffers) voxel_draw.barrier(b.buffer, gpu::BarrierType::READ);
		voxel_draw.barrier(m_voxel_counters, gpu::BarrierType::READ);
		voxel_draw.bindIndirectBuffer(m_voxel_counters);
		voxel_draw.drawIndirect(gpu::DataType::U16, view_counters_at + 16, 1);
		voxel_draw.bindIndirectBuffer(gpu::INVALID_BUFFER);
		voxel_draw.bindIndexBuffer(gpu::INVALID_BUFFER);
		voxel_draw.endProfileBlock();	// voxel draw
	}

	// Culls the instances of the GPU scene for a view, selects their clusters and sorts them into variants on the GPU, and records the draws of the groups.
	void runGPUSceneCulling(DrawStream& stream, View* view_ptr, bool post = false, const SceneEntityDraw* entities = nullptr) {
		GPUScene& scene = m_module->getGPUScene();
		const GPUSceneChunks& scene_chunks = m_module->getGPUSceneChunks();
		const GPUSceneRegistry& res = scene.registry;
		ClusterStreamer& streamer = m_renderer.getClusterStreamer();
		if (post && (!view_ptr || !view_ptr->occlusion || !view_ptr->hzb_prev_valid)) return;
		if (m_cluster_shader->isFailure() && !m_cluster_shader_failure_logged) {
			m_cluster_shader_failure_logged = true;
			logError("Cluster shader cluster_cull.hlsl failed to load, models with clusters are not drawn");
		}
		if (!m_scene_cull_shader->isReady() || !m_scene_variants_shader->isReady() || !m_cluster_shader->isReady()) return;
		if (!m_scene_cull_counter || !m_scene_cull_args || !isGPUSceneUploaded(scene) || !isGPUSceneChunksUploaded(scene_chunks)) return;

		const gpu::BufferHandle model_table = res.clusters.model_table.buffer;
		const gpu::BufferHandle lod_table = res.lod.model_table.buffer;
		const gpu::BufferHandle set_table = res.set_table.buffer;
		const gpu::BufferHandle variant_table = res.variant_table.buffer;
		if (!model_table || !lod_table || !set_table || !variant_table) return;
		if (!m_scene_tree_items || !m_scene_chunk_items || !m_scene_selected || !m_scene_occluded || !m_scene_counters || !m_scene_commands || !m_scene_cluster_commands || !m_scene_out) return;

		const gpu::BufferHandle cluster_scratch = streamer.getScratchBuffer();
		if (!cluster_scratch) return;

		u32 cluster_group_count = 0;
		const TransientSlice group_base = makeSceneViewGroups(view_ptr, res, cluster_group_count);
		if (!group_base.buffer) return;

		const i32 view_slot = m_scene_view_count.inc();
		if (view_slot >= SCENE_VIEWS) {
			static bool reported = false;
			if (!reported) logError("GPU scene: more than ", (u32)SCENE_VIEWS, " views in a frame, the model instances of the GPU scene are not drawn in the others");
			reported = true;
			return;
		}
		const u32 cluster_cmd_first_slice = (u32)m_scene_cluster_cmd_cursor.add((i32)cluster_group_count);

		const CameraParams& view_cp = entities ? entities->cp : view_ptr->cp;
		const bool frozen = !entities && !view_cp.is_shadow && m_cluster_frozen;
		const CameraParams& cull_cp = frozen ? m_cluster_frozen_cp : view_cp;
		const GPUSceneView scene_view = makeGPUSceneView(view_cp.pos);
		const bool occlusion_view = view_ptr && view_ptr->occlusion && view_ptr->hzb_prev_valid && view_ptr->hzb_prev && view_ptr->hzb_cur;
		const SceneCullContext ctx = {
			stream,
			view_ptr,
			entities,
			scene,
			scene_chunks,
			res,
			streamer,
			view_cp,
			cull_cp,
			scene_view,
			frozen ? makeGPUSceneView(cull_cp.pos) : scene_view,
			model_table,
			lod_table,
			set_table,
			variant_table,
			cluster_scratch,
			group_base,
			cluster_group_count,
			cluster_cmd_first_slice,
			(u32)view_slot,
			(u32)view_slot * GPUSceneConst::MAX_VARIANTS * 24,
			post,
			frozen,
			view_cp.is_shadow,
			occlusion_view,
			occlusion_view && !post && !view_cp.is_shadow
		};

		ClusterViewUniforms cu;
		cullSceneInstances(ctx);
		cullClusters(ctx, cu);
		recordSceneStats(ctx);
		binAndEmitSceneDraws(ctx);
		expandAndDrawVoxels(ctx, cu);
	}

	// the only per draw data of vertex pulling are buffers
	// `instances` is pulled instance data of the draw (from the offset in bytes), if there is any
	void bindPulledBuffers(DrawStream& stream, gpu::BufferHandle vertices, gpu::BufferHandle instances, u32 instances_offset, gpu::BufferHandle bones = gpu::INVALID_BUFFER) {
		Lumix::bindPulledBuffers(stream, m_renderer.getUniformPool(), vertices, instances, instances_offset, bones);
	}

	// Remembers the camera of the main view when the freezing of the camera of the clusters is turned on, forgets it when it is turned off.
	void updateClusterFreeze(const View& view) {
		if (view.cp.is_shadow) return;
		if (!m_cluster_freeze_camera) {
			m_cluster_frozen = false;
			return;
		}
		if (m_cluster_frozen) return;
		m_cluster_frozen_cp = view.cp;
		m_cluster_frozen_height = m_viewport.h > 1 ? (float)m_viewport.h : 1.f;
		m_cluster_frozen = true;
	}

	void computeSkeletonDualQuats(const ModelInstance* mi, DualQuat* output) {
		ASSERT((uintptr)output % 16 == 0); // we store with f4Stream, which needs aligned memory

		const Quat* rotations = mi->pose->rotations;
		ASSERT((uintptr)rotations % 16 == 0); // we load with f4Load, which needs aligned memory
		const Vec3* positions = mi->pose->positions;
		Model& model = *mi->model;

		#if 1 // SIMD
			const u32 num_batches = mi->pose->count / 4;
		#else 
			const u32 num_batches = 0;
		#endif
		SOATransform inv_bind = model.getInverseBindPose();
		for (u32 batch = 0; batch < num_batches; ++batch) {
			SIMDLocalRigidTransform tmp;

			// load pose transforms
			const u32 base = 4 * batch;
			tmp.pos.x = f4Init(positions[base].x, positions[base + 1].x, positions[base + 2].x, positions[base + 3].x);
			tmp.pos.y = f4Init(positions[base].y, positions[base + 1].y, positions[base + 2].y, positions[base + 3].y);
			tmp.pos.z = f4Init(positions[base].z, positions[base + 1].z, positions[base + 2].z, positions[base + 3].z);
			
			tmp.rot.x = f4Load(&rotations[base + 0].x);
			tmp.rot.y = f4Load(&rotations[base + 1].x);
			tmp.rot.z = f4Load(&rotations[base + 2].x);
			tmp.rot.w = f4Load(&rotations[base + 3].x);
			f4Transpose(tmp.rot.x, tmp.rot.y, tmp.rot.z, tmp.rot.w);

			// load inverse bind transform
			SIMDLocalRigidTransform inv_bind_tr;
			inv_bind_tr.pos.x =	f4Load(inv_bind.px + base);
			inv_bind_tr.pos.y =	f4Load(inv_bind.py + base);
			inv_bind_tr.pos.z =	f4Load(inv_bind.pz + base);

			inv_bind_tr.rot.x =	f4Load(inv_bind.rx + base);
			inv_bind_tr.rot.y =	f4Load(inv_bind.ry + base);
			inv_bind_tr.rot.z =	f4Load(inv_bind.rz + base);
			inv_bind_tr.rot.w =	f4Load(inv_bind.rw + base);

			// convert
			SIMDDualQuat out_dual = toDualQuat(tmp * inv_bind_tr);

			// store output
			f4Transpose(out_dual.r.x, out_dual.r.y, out_dual.r.z, out_dual.r.w);

			f4Stream(&output[base].r.x, out_dual.r.x);
			f4Stream(&output[base + 1].r.x, out_dual.r.y);
			f4Stream(&output[base + 2].r.x, out_dual.r.z);
			f4Stream(&output[base + 3].r.x, out_dual.r.w);

			f4Transpose(out_dual.d.x, out_dual.d.y, out_dual.d.z, out_dual.d.w);

			f4Stream(&output[base].d.x, out_dual.d.x);
			f4Stream(&output[base + 1].d.x, out_dual.d.y);
			f4Stream(&output[base + 2].d.x, out_dual.d.z);
			f4Stream(&output[base + 3].d.x, out_dual.d.w);
		}

		for (int j = 4 * num_batches, c = mi->pose->count; j < c; ++j) {
			const Model::Bone& bone = model.getBone(j);
			const LocalRigidTransform tmp = {positions[j], rotations[j]};
			output[j] = (tmp * model.getInverseBindTransform(j)).toDualQuat();
		}
	}

	void createCommands(View& view)
	{
		PROFILE_FUNCTION();
		const u32 keys_count = (u32)view.sorter.keys.size();
		profiler::pushInt("Count", keys_count);
		if (keys_count == 0) return;
		
		const u64* LUMIX_RESTRICT renderables = view.sorter.values.begin();
		const u64* LUMIX_RESTRICT sort_keys = view.sorter.keys.begin();

		const World& world = m_module->getWorld();
		const ShiftedFrustum frustum = view.cp.frustum;
		const Transform* LUMIX_RESTRICT transforms = world.getTransforms(); 
		const DVec3 camera_pos = view.cp.pos;
		
		// instances are pulled by vertex shaders too

		UniformPool& uniform_pool = m_renderer.getUniformPool();
		TransientPool& transient_pool = m_renderer.getTransientPool();

		const u32 num_batches = lengthOf(view.buckets[0].substreams);
		jobs::forEach(num_batches, 1, [&](u32 batch_idx, u32){
			PROFILE_BLOCK("create commands");
			const u32 step = (keys_count + num_batches - 1) / num_batches;
			const u32 from = batch_idx * step;
			u32 to = from + step;
			if (from >= keys_count) return;
			if (to > keys_count) to = keys_count;

			u64 define_mask;
			u64 mesh_particle_define_mask;
			gpu::StateFlags render_state;
			DrawStream* stream = nullptr;
			u8 prev_bucket = (sort_keys[from] >> SORT_KEY_BUCKET_SHIFT) + 1; // make sure it's different from the first bucket, so first iteration is properly initialized

			for (u32 i = from; i < to; ++i) {
				const EntityRef entity {int(renderables[i] & 0xFFffFFff)};
				const DrawCommandTypes type = DrawCommandTypes((renderables[i] >> SORT_VALUE_TYPE_SHIFT) & SORT_VALUE_TYPE_MASK);
				const u8 bucket = sort_keys[i] >> SORT_KEY_BUCKET_SHIFT;

				if (bucket != prev_bucket) {
					prev_bucket = bucket;
					stream = view.buckets[bucket].substreams[batch_idx];
					define_mask = view.buckets[bucket].define_mask;
					mesh_particle_define_mask = define_mask | (1ull << m_mesh_particle_define_idx);
					render_state = view.buckets[bucket].state;
				}

				switch(type) {
					case DrawCommandTypes::RIBBONS: {
						const u32 emitter_idx = u32(renderables[i] >> SORT_VALUE_EMITTER_SHIFT);
						const ParticleSystem& particle_system = m_module->getParticleEmitter(entity);
						const ParticleSystem::Emitter& emitter = particle_system.getEmitter(emitter_idx);
						const Material* material = emitter.resource_emitter.material;

						const Transform tr = world.getTransform(*particle_system.m_entity);
						const Vec3 lpos = Vec3(tr.pos - camera_pos);
						const gpu::StateFlags state = material->m_render_states | render_state;
						gpu::ProgramHandle program = material->getShader()->getProgram(state, gpu::PrimitiveType::TRIANGLE_STRIP, define_mask | material->getDefineMask(), "");
						const TransientSlice point_slice = emitter.slice;
						const Matrix mtx(lpos, tr.rot);

						stream->useProgram(program);
						stream->bindIndexBuffer(gpu::INVALID_BUFFER);

						// points are pulled by the vertex shader, see ribbon.hlsl
						u32 points_offset = 0;
						const u32 vertex_stride = emitter.resource_emitter.vertex_stride;
						for (const auto& ribbon : emitter.ribbons) {
							if (ribbon.length > 1) {
								struct {
									Matrix mtx;
									MaterialIndex material_index;
									u32 points_buffer;
									u32 points_offset;
									u32 ribbon_offset;
									u32 ribbon_max_length;
								} ub_data = {
									mtx,
									material->getIndex(),
									gpu::getBindlessHandle(point_slice.buffer).value,
									point_slice.offset + points_offset,
									ribbon.offset,
									ribbon.length
								};
								const TransientSlice ub = alloc(uniform_pool, &ub_data, sizeof(ub_data));
								stream->bindUniformBuffer(UniformBuffer::DRAWCALL, ub.buffer, ub.offset, ub.size);
								// TODO instanced draw / indirect instanced
								stream->drawArraysInstanced(2 * ribbon.length, 1);
							}
							points_offset += ribbon.length * vertex_stride;
						}
						break;
					}
					case DrawCommandTypes::RIBBON_TUBES: {
						const u32 emitter_idx = u32(renderables[i] >> SORT_VALUE_EMITTER_SHIFT);
						const ParticleSystem& particle_system = m_module->getParticleEmitter(entity);
						const ParticleSystem::Emitter& emitter = particle_system.getEmitter(emitter_idx);
						const Material* material = emitter.resource_emitter.material;
						const u32 tube_segments = emitter.resource_emitter.tube_segments;

						const Transform tr = world.getTransform(*particle_system.m_entity);
						const Vec3 lpos = Vec3(tr.pos - camera_pos);
						const gpu::StateFlags state = material->m_render_states | render_state;
						gpu::ProgramHandle program = material->getShader()->getProgram(state, gpu::PrimitiveType::TRIANGLE_STRIP, define_mask | material->getDefineMask(), "");
						const TransientSlice point_slice = emitter.slice;
						const Matrix mtx(lpos, tr.rot);

						stream->useProgram(program);
						stream->bindIndexBuffer(gpu::INVALID_BUFFER);

						// points are pulled by the vertex shader
						u32 points_offset = 0;
						const u32 vertex_stride = emitter.resource_emitter.vertex_stride;
						for (const auto& ribbon : emitter.ribbons) {
							if (ribbon.length > 1) {
								struct {
									Matrix mtx;
									MaterialIndex material_index;
									u32 tube_segments;
									u32 points_buffer;
									u32 points_offset;
									u32 ribbon_offset;
									u32 ribbon_max_length;
								} ub_data = {
									mtx,
									material->getIndex(),
									tube_segments,
									gpu::getBindlessHandle(point_slice.buffer).value,
									point_slice.offset + points_offset,
									ribbon.offset,
									emitter.resource_emitter.max_ribbon_length
								};
								const TransientSlice ub = alloc(uniform_pool, &ub_data, sizeof(ub_data));
								stream->bindUniformBuffer(UniformBuffer::DRAWCALL, ub.buffer, ub.offset, ub.size);
								// For tube: each ring transition needs (tube_segments + 1) * 2 vertices
								const u32 ring_transitions = ribbon.length - 1;
								const u32 vertex_count = ring_transitions * (tube_segments + 1) * 2;
								stream->drawArraysInstanced(vertex_count, 1);
							}
							points_offset += ribbon.length * vertex_stride;
						}
						break;
					}
					case DrawCommandTypes::MESH_PARTICLES: {
						const u32 emitter_idx = u32(renderables[i] >> SORT_VALUE_EMITTER_SHIFT);
						const ParticleSystem& particle_system = m_module->getParticleEmitter(entity);
						const ParticleSystem::Emitter& emitter = particle_system.getEmitter(emitter_idx);
						const Model* model = emitter.resource_emitter.model;
						const u32 particles_count = emitter.particles_count;
						const MeshMaterial& mesh_mat = model->getMeshMaterial(0);
						const Material* material = mesh_mat.material;
						const Mesh& mesh = model->getMesh(0);

						const Transform tr = world.getTransform(*particle_system.m_entity);
						const Vec3 lpos = Vec3(tr.pos - camera_pos);
						const gpu::StateFlags state = material->m_render_states | render_state;
						const u64 defines = mesh_particle_define_mask | material->getDefineMask();
						Shader* shader = material->getShader();
						gpu::ProgramHandle program = shader->getProgram(state, mesh.primitive_type, defines, mesh.semantics_defines);

						struct UBData {
							Vec3 pos;
							MaterialIndex material_index;
							u32 particle_stride;
						} ub_data = {
							lpos,
							material->getIndex(),
							emitter.resource_emitter.vertex_stride
						};

						TransientSlice ub = alloc(uniform_pool, &ub_data, sizeof(ub_data));

						stream->bindUniformBuffer(UniformBuffer::DRAWCALL, ub.buffer, ub.offset, ub.size);
						stream->useProgram(program);
						stream->bindIndexBuffer(mesh.index_buffer_handle);
						// particles are pulled instances
						bindPulledBuffers(*stream, mesh.vertex_buffer_handle, emitter.slice.buffer, emitter.slice.offset);
						stream->drawIndexedInstanced(mesh.indices_count, particles_count, mesh.index_type);
						break;
					}
					case DrawCommandTypes::PARTICLES: {
						const u32 emitter_idx = u32(renderables[i] >> SORT_VALUE_EMITTER_SHIFT);
						const ParticleSystem& particle_system = m_module->getParticleEmitter(entity);
						const ParticleSystem::Emitter& emitter = particle_system.getEmitter(emitter_idx);
						const Material* material = emitter.resource_emitter.material;
						const u32 particles_count = emitter.particles_count;

						const Transform tr = world.getTransform(*particle_system.m_entity);
						const Vec3 lpos = Vec3(tr.pos - camera_pos);
						const gpu::StateFlags state = material->m_render_states | render_state;
						gpu::ProgramHandle program = material->getShader()->getProgram(state, gpu::PrimitiveType::TRIANGLE_STRIP, define_mask | material->getDefineMask(), "");
						const TransientSlice slice = emitter.slice;
						const Matrix mtx(lpos, tr.rot);

						// particles are pulled by the vertex shader, see particles.hlsl
						struct {
							Matrix mtx;
							MaterialIndex material_index;
							u32 particles_buffer;
							u32 particles_offset;
							u32 particles_stride;
						} ub_data = {
							mtx,
							material->getIndex(),
							gpu::getBindlessHandle(slice.buffer).value,
							slice.offset,
							emitter.resource_emitter.vertex_stride
						};

						const TransientSlice ub = alloc(uniform_pool, &ub_data, sizeof(ub_data));
						stream->bindUniformBuffer(UniformBuffer::DRAWCALL, ub.buffer, ub.offset, ub.size);
						stream->useProgram(program);
						stream->bindIndexBuffer(gpu::INVALID_BUFFER);
						stream->drawArraysInstanced(4, particles_count);
						break;
					}
					case DrawCommandTypes::DECAL: {
						const Material* material = m_module->getDecal(entity).material;

						int start_i = i;
						const u64 key = sort_keys[i];
						while (i < to && sort_keys[i] == key) {
							++i;
						}
						const u32 count = i - start_i;
						struct DecalData {
							Vec3 pos;
							Quat rot;
							Vec3 half_extents;
							Vec2 uv_scale;
							MaterialIndex material_index;
						};
						const TransientSlice slice = alloc(transient_pool, count * (sizeof(DecalData)));

						DecalData* beg = (DecalData*)slice.ptr;
						DecalData* end = (DecalData*)(slice.ptr + (count - 1) * sizeof(DecalData));
						for(u32 j = start_i; j < i; ++j) {
							const EntityRef e {int(renderables[j] & 0x00ffFFff)};
							const Transform& tr = transforms[e.index];
							const Vec3 lpos = Vec3(tr.pos - camera_pos);
							const Decal& decal = m_module->getDecal(e);
							const float m = maximum(decal.half_extents.x, decal.half_extents.y, decal.half_extents.z);
							const bool intersecting = frustum.intersectNearPlane(tr.pos, m * SQRT3);
						
							DecalData* iter = intersecting ? end : beg;
							iter->pos = lpos;
							iter->rot = tr.rot;
							iter->half_extents = decal.half_extents;
							iter->uv_scale = decal.uv_scale;
							iter->material_index = material->getIndex();
							intersecting ? --end : ++beg;
						}

						stream->bindIndexBuffer(m_cube_ib);

						gpu::StateFlags state = material->m_render_states | render_state;
						state = state & ~gpu::StateFlags::CULL_FRONT | gpu::StateFlags::CULL_BACK;
						const u32 nonintersecting_count = u32(beg - (DecalData*)slice.ptr);
						if (nonintersecting_count) {
							stream->useProgram(material->getShader()->getProgram(state, gpu::PrimitiveType::TRIANGLES, define_mask | material->getDefineMask(), m_cube_pulling_defines));
							bindPulledBuffers(*stream, m_cube_vb, slice.buffer, slice.offset);
							stream->drawIndexedInstanced(36, nonintersecting_count, gpu::DataType::U16);
						}

						if (count - nonintersecting_count) {
							state = state & ~gpu::StateFlags::DEPTH_FUNCTION;
							state = state & ~gpu::StateFlags::CULL_BACK;
							state = state | gpu::StateFlags::CULL_FRONT;
							stream->useProgram(material->getShader()->getProgram(state, gpu::PrimitiveType::TRIANGLES, define_mask | material->getDefineMask(), m_cube_pulling_defines));
							const u32 offs = slice.offset + sizeof(DecalData) * nonintersecting_count;
							bindPulledBuffers(*stream, m_cube_vb, slice.buffer, offs);
							stream->drawIndexedInstanced(36, count - nonintersecting_count, gpu::DataType::U16);
						}
						--i;
						break;
					}
					case DrawCommandTypes::CURVE_DECAL: {
						const Material* material = m_module->getCurveDecal(entity).material;

						int start_i = i;
						const u64 key = sort_keys[i];
						while (i < to && sort_keys[i] == key) {
							++i;
						}
						const u32 count = i - start_i;
						struct DecalData {
							Vec3 pos;
							Quat rot;
							Vec3 half_extents;
							Vec2 uv_scale;
							Vec4 bezier;
							MaterialIndex material_index;
						};
						const TransientSlice slice = alloc(transient_pool, count * (sizeof(DecalData)));

						DecalData* beg = (DecalData*)slice.ptr;
						DecalData* end = (DecalData*)(slice.ptr + (count - 1) * sizeof(DecalData));
						for(u32 j = start_i; j < i; ++j) {
							const EntityRef e {int(renderables[j] & 0x00ffFFff)};
							const Transform& tr = transforms[e.index];
							const Vec3 lpos = Vec3(tr.pos - camera_pos);
							const CurveDecal& decal = m_module->getCurveDecal(e);
							const float m = maximum(decal.half_extents.x, decal.half_extents.y, decal.half_extents.z);
							const bool intersecting = frustum.intersectNearPlane(tr.pos, m * SQRT3);
						
							DecalData* iter = intersecting ? end : beg;
							iter->pos = lpos;
							iter->rot = tr.rot;
							iter->half_extents = decal.half_extents;
							iter->uv_scale = decal.uv_scale;
							iter->bezier = Vec4(decal.bezier_p0, decal.bezier_p2);
							iter->material_index = material->getIndex();
							intersecting ? --end : ++beg;
						}

						stream->bindIndexBuffer(m_cube_ib);

						gpu::StateFlags state = material->m_render_states | render_state;
						state = state & ~gpu::StateFlags::CULL_FRONT | gpu::StateFlags::CULL_BACK;
						const u32 nonintersecting_count = u32(beg - (DecalData*)slice.ptr);
						if (nonintersecting_count) {
							stream->useProgram(material->getShader()->getProgram(state, gpu::PrimitiveType::TRIANGLES, define_mask | material->getDefineMask(), m_cube_pulling_defines));
							bindPulledBuffers(*stream, m_cube_vb, slice.buffer, slice.offset);
							stream->drawIndexedInstanced(36, nonintersecting_count, gpu::DataType::U16);
						}

						if (count - nonintersecting_count) {
							state = state & ~gpu::StateFlags::DEPTH_FUNCTION;
							state = state & ~gpu::StateFlags::CULL_BACK;
							state = state | gpu::StateFlags::CULL_FRONT;
							stream->useProgram(material->getShader()->getProgram(state, gpu::PrimitiveType::TRIANGLES, define_mask | material->getDefineMask(), m_cube_pulling_defines));
							const u32 offs = slice.offset + sizeof(DecalData) * nonintersecting_count;
							bindPulledBuffers(*stream, m_cube_vb, slice.buffer, offs);
							stream->drawIndexedInstanced(36, count - nonintersecting_count, gpu::DataType::U16);
						}
						--i;
						break;
					}
				}
			}
		});
	}

	static float computeShadowPriority(float fov, float light_radius, const DVec3& light_pos, const DVec3& cam_pos) {
		float lr3 = light_radius * light_radius * light_radius;
		return float(fov * lr3 / length(cam_pos - light_pos));
	};

	void fillClusters(DrawStream& stream, const CameraParams& cp) {
		PROFILE_FUNCTION();
		ASSERT(cp.frustum.xs[0] == cp.frustum.xs[0]);
		ASSERT(cp.pos.x == cp.pos.x);
		struct ClusterLight {
			Vec3 pos;
			float radius;
			Quat rot;
			Vec3 color;
			float attenuation_param;
			u32 atlas_idx;
			float fov;
			Vec2 padding;
		};

		struct Cluster {
			u32 offset;
			u32 lights_count;
			u32 env_probes_count;
			u32 refl_probes_count;
		};

		struct ClusterEnvProbe {
			Vec3 pos;
			float pad0;
			Quat rot;
			Vec3 inner_range;
			float pad1;
			Vec3 outer_range;
			float pad2;
			Vec4 sh_coefs[9];
		};

		struct ClusterReflProbe {
			Vec3 pos;
			u32 layer;
			Quat rot;
			Vec3 half_extents;
			float pad1;
		};

		ArenaAllocator& frame_allocator = m_renderer.getCurrentFrameAllocator();
		const IVec3 size(
			(m_viewport.w + 63) / 64,
			(m_viewport.h + 63) / 64,
			16);

		const u32 clusters_count = size.x * size.y * size.z;
		Cluster* clusters = (Cluster*)frame_allocator.allocate(sizeof(Cluster) * clusters_count, alignof(Cluster));
		memset(clusters, 0, sizeof(Cluster) * clusters_count);

		const DVec3 cam_pos = cp.pos;
		const World& world = m_module->getWorld();
		CullResult* light_entities = m_module->getRenderables(cp.frustum, RenderableTypes::LOCAL_LIGHT);
		const u32 lights_count = light_entities ? light_entities->count() : 0;
		ClusterLight* lights = (ClusterLight*)frame_allocator.allocate(sizeof(ClusterLight) * lights_count, alignof(ClusterLight));

		AtlasSorter atlas_sorter;
		if (light_entities) {
			u32 i = 0;
			light_entities->forEach([&](EntityRef e){
				PointLight& pl = m_module->getPointLight(e);
				ClusterLight& light = lights[i];
				light.radius = pl.range;
				const DVec3 light_pos = world.getPosition(e);
				light.pos = Vec3(light_pos - cam_pos);
				light.rot = world.getRotation(e);
				light.fov = pl.fov;
				light.color = pl.color * pl.intensity;
				light.attenuation_param = pl.attenuation_param;

				auto iter = m_shadow_atlas.map.find(e);
				if (pl.flags & PointLight::CAST_SHADOWS) {
					light.atlas_idx = iter.isValid() ? iter.value() : -1;
					atlas_sorter.push(i, computeShadowPriority(light.fov, light.radius, light_pos, cam_pos), e);
				}
				else {
					light.atlas_idx = -1;
					if(iter.isValid()) {
						m_shadow_atlas.remove(e);
					}
				}
				++i;
			});
			light_entities->free(m_renderer.getEngine().getPageAllocator());
		}

		// release every slot whose light is not ranked into the same group this frame
		// this includes lights that are not in the sorter at all (outside of the frustum, destroyed, shadows turned off, ...),
		// otherwise their slots would never be freed
		for (u32 slot = 0; slot < ShadowAtlas::SLOTS; ++slot) {
			if (!m_shadow_atlas.inv_map[slot].isValid()) continue;

			const EntityRef slot_entity = EntityRef(m_shadow_atlas.inv_map[slot]);
			bool keep = false;
			for (u32 i = 0; i < atlas_sorter.count && i < ShadowAtlas::SLOTS; ++i) {
				if (atlas_sorter.lights[i].entity != slot_entity) continue;

				keep = ShadowAtlas::getGroup(i) == ShadowAtlas::getGroup(slot);
				break;
			}
			if (!keep) m_shadow_atlas.remove(slot_entity);
		}
		for (u32 i = 0; i < atlas_sorter.count; ++i) {
			auto iter = m_shadow_atlas.map.find(atlas_sorter.lights[i].entity);
			lights[atlas_sorter.lights[i].idx].atlas_idx = iter.isValid() ? iter.value() : -1;
		}

		if (!m_shadow_atlas.texture && atlas_sorter.count > 0) {
			m_shadow_atlas.texture = m_renderer.createTexture(ShadowAtlas::SIZE, ShadowAtlas::SIZE, 1, gpu::TextureFormat::D32, gpu::TextureFlags::NO_MIPS | gpu::TextureFlags::COMPUTE_WRITE, Renderer::MemRef(), "shadow_atlas");
		}
		Matrix shadow_atlas_matrices[128];
		for (u32 i = 0; i < atlas_sorter.count && i < ShadowAtlas::SLOTS; ++i) {
			ClusterLight& light = lights[atlas_sorter.lights[i].idx];
			EntityRef e = atlas_sorter.lights[i].entity;
			PointLight& pl = m_module->getPointLight(e);
			if (light.atlas_idx == -1) {
				light.atlas_idx = m_shadow_atlas.add(ShadowAtlas::getGroup(i), e);
				if (light.atlas_idx == -1) continue;

				bakeShadow(pl, light.atlas_idx);
			}
			else if (pl.flags & PointLight::DYNAMIC) {
				bakeShadow(pl, light.atlas_idx);
			}
			shadow_atlas_matrices[light.atlas_idx] = getShadowMatrix(pl, light.atlas_idx);
		}
		UniformPool& uniform_pool = m_renderer.getUniformPool();

		const TransientSlice shadow_matrices_ub = alloc(uniform_pool, &shadow_atlas_matrices, sizeof(shadow_atlas_matrices));
		stream.bindUniformBuffer(UniformBuffer::SHADOW, shadow_matrices_ub.buffer, shadow_matrices_ub.offset, shadow_matrices_ub.size);

		m_renderer.pushJob("fill clusters", [clusters_count, clusters, lights, lights_count, cam_pos, &world, size, cp, this, &frame_allocator](DrawStream& stream){
			auto bind = [](auto& buffer, const void* data, u32 size, DrawStream& stream, const char* debug_name){
				if (!size) return;
				const u32 capacity = (size + 15) & ~15;
				if (buffer.capacity < capacity) {
					if (buffer.buffer) stream.destroy(buffer.buffer);
					buffer.buffer = gpu::allocBufferHandle();
					stream.createBuffer(buffer.buffer, gpu::BufferFlags::SHADER_BUFFER, capacity, nullptr, debug_name);
					buffer.capacity = capacity;
				}
				stream.update(buffer.buffer, data, size);
				stream.barrier(buffer.buffer, gpu::BarrierType::READ);
			};
			const Span<const ReflectionProbe> module_refl_probes = m_module->getReflectionProbes();
			const Span<const EnvironmentProbe> module_env_probes = m_module->getEnvironmentProbes();
	
			ClusterEnvProbe* env_probes = (ClusterEnvProbe*)frame_allocator.allocate(sizeof(ClusterEnvProbe) * module_env_probes.length(), alignof(ClusterEnvProbe));
			ClusterReflProbe* refl_probes = (ClusterReflProbe*)frame_allocator.allocate(sizeof(ClusterReflProbe) * module_refl_probes.length(), alignof(ClusterReflProbe));
	
			const ShiftedFrustum& frustum = cp.frustum;
			Vec4 xplanes[65];
			Vec4 yplanes[65];
			Vec4 zplanes[17];
	
			const Vec3 cam_dir = normalize(cross(frustum.points[2] - frustum.points[0], frustum.points[1] - frustum.points[0]));
		
			for (i32 i = 0; i < size.z + 1; ++i) {
				// TODO do not hardcode constants
				float znear = 0.1f;
				float zfar = 10000.0f;
				const float z = znear * powf(zfar / znear, i / (float)size.z);
				const Vec3 p = cam_dir * z;
				zplanes[i] = makePlane(cam_dir, p);
			}
	
			for (i32 i = 0; i < size.y + 1; ++i) {
				const float t = i / (float)size.y;
				const Vec3 a = lerp(frustum.points[0], frustum.points[3], t);
				const Vec3 b = lerp(frustum.points[1], frustum.points[2], t);
				const Vec3 c = lerp(frustum.points[4], frustum.points[7], t);
				const Vec3 n = normalize(cross(b - a, c - a));
				yplanes[i] = makePlane(n, a);
			}
	
			for (i32 i = 0; i < size.x + 1; ++i) {
				const float t = i / (float)size.x;
				const Vec3 a = lerp(frustum.points[1], frustum.points[0], t);
				const Vec3 b = lerp(frustum.points[2], frustum.points[3], t);
				const Vec3 c = lerp(frustum.points[5], frustum.points[4], t);
				const Vec3 n = normalize(cross(b - a, c - a));
				xplanes[i] = makePlane(n, a);
			}
	
			ASSERT(lengthOf(xplanes) >= (u32)size.x);
			ASSERT(lengthOf(yplanes) >= (u32)size.y);
	
			const Span<EntityRef> refl_probe_entities = m_module->getReflectionProbesEntities();
			for (u32 i = 0, c = module_refl_probes.length(); i < c; ++i) {
				const ReflectionProbe& refl_probe = module_refl_probes[i];
				if (!isFlagSet(refl_probe.flags, ReflectionProbe::ENABLED)) continue;
				const EntityRef e = refl_probe_entities[i];
				ClusterReflProbe& probe =  refl_probes[i];
				probe.pos = Vec3(world.getPosition(e) - cam_pos);
				probe.rot = world.getRotation(e).conjugated();
				probe.half_extents = refl_probe.half_extents;
				probe.layer = refl_probe.texture_id;
			}
	
			sort(refl_probes, refl_probes + module_refl_probes.length(), [](const ClusterReflProbe& a, const ClusterReflProbe& b){
				const float a3 = a.half_extents.x * a.half_extents.y * a.half_extents.z;
				const float b3 = b.half_extents.x * b.half_extents.y * b.half_extents.z;
				return a3 < b3;
			});

			const Span<EntityRef> env_probe_entities = m_module->getEnvironmentProbesEntities();
			for (u32 probe_idx = 0, c = module_env_probes.length(); probe_idx < c; ++probe_idx) {
				const EnvironmentProbe& env_probe = module_env_probes[probe_idx];
				if (!isFlagSet(env_probe.flags, EnvironmentProbe::ENABLED)) continue;
	
				const EntityRef e = env_probe_entities[probe_idx];
				ClusterEnvProbe& probe =  env_probes[probe_idx];
				probe.pos = Vec3(world.getPosition(e) - cam_pos);
				probe.rot = world.getRotation(e).conjugated();
				probe.inner_range = env_probe.inner_range;
				probe.outer_range = env_probe.outer_range;
				for (u32 i = 0; i < 9; ++i) {
					probe.sh_coefs[i] = Vec4(env_probe.sh_coefs[i], 0);
				}
			}
	
			sort(env_probes, env_probes + module_env_probes.length(), [](const ClusterEnvProbe& a, const ClusterEnvProbe& b){
				const float a3 = a.outer_range.x * a.outer_range.y * a.outer_range.z;
				const float b3 = b.outer_range.x * b.outer_range.y * b.outer_range.z;
				return a3 < b3;
			});
	
			auto range = [](const Vec3& p, float r, i32 size, const Vec4* planes){
				IVec2 range = { -1, -1 };
				if (planeDist(planes[0], p) < -r) return range;
				
				for (i32 i = 0; i < size; ++i) {
					const float dist = planeDist(planes[i + 1], p);
					if (dist > r) continue;
	
					range.x = i;
					
					for (i32 i2 = i + 1; i2 < size + 1; ++i2) {
						const float d = planeDist(planes[i2], p);
						if (d < -r) {
							range.y = i2;
							return range;
						}
					}
					range.y = size;
					return range;
				}
				return range;
			};
	
			// TODO tighter fit
			auto for_each_light_pair = [&](auto f){
				for (i32 i = 0, c = lights_count; i < c; ++i) {
					ClusterLight& light = lights[i];
					const float r = light.radius;
					const Vec3 p = light.pos;
	
					const IVec2 xrange = range(p, r, size.x, xplanes);
					const IVec2 yrange = range(p, r, size.y, yplanes);
					const IVec2 zrange = range(p, r, size.z, zplanes);
	
					for (i32 z = zrange.x; z < zrange.y; ++z) {
						for (i32 y = yrange.x; y < yrange.y; ++y) {
							for (i32 x = xrange.x; x < xrange.y; ++x) {
								const u32 idx = x + y * size.x + z * size.x * size.y;
								Cluster& cluster = clusters[idx];
								f(cluster, i);
							}
						}
					}
				}
			};
		
			auto for_each_env_probe_pair = [&](auto f){
				for (i32 i = 0, c = module_env_probes.length(); i < c; ++i) {
					const Vec3 p = env_probes[i].pos;
					const float r = length(env_probes[i].outer_range);
			
					const IVec2 xrange = range(p, r, size.x, xplanes);
					const IVec2 yrange = range(p, r, size.y, yplanes);
					const IVec2 zrange = range(p, r, size.z, zplanes);
	
					for (i32 z = zrange.x; z < zrange.y; ++z) {
						for (i32 y = yrange.x; y < yrange.y; ++y) {
							for (i32 x = xrange.x; x < xrange.y; ++x) {
								const u32 idx = x + y * size.x + z * size.x * size.y;
								Cluster& cluster = clusters[idx];
								f(cluster, i);
							}
						}
					}
				}
			};
	
			auto for_each_refl_probe_pair = [&](auto f){
				for (i32 i = 0, c = module_refl_probes.length(); i < c; ++i) {
					const Vec3 p = refl_probes[i].pos;
					const float r = length(refl_probes[i].half_extents);
			
					const IVec2 xrange = range(p, r, size.x, xplanes);
					const IVec2 yrange = range(p, r, size.y, yplanes);
					const IVec2 zrange = range(p, r, size.z, zplanes);
	
					for (i32 z = zrange.x; z < zrange.y; ++z) {
						for (i32 y = yrange.x; y < yrange.y; ++y) {
							for (i32 x = xrange.x; x < xrange.y; ++x) {
								const u32 idx = x + y * size.x + z * size.x * size.y;
								Cluster& cluster = clusters[idx];
								f(cluster, i);
							}
						}
					}
				}
			};
	
			for_each_light_pair([](Cluster& cluster, i32 light_idx){
				++cluster.lights_count;
			});
	
			for_each_env_probe_pair([](Cluster& cluster, i32){
				++cluster.env_probes_count;
			});
	
			for_each_refl_probe_pair([](Cluster& cluster, i32){
				++cluster.refl_probes_count;
			});
	
			u32 offset = 0;
			for (u32 i = 0; i < clusters_count; ++i) {
				Cluster& cluster = clusters[i];
				cluster.offset = offset;
				offset += cluster.lights_count + cluster.env_probes_count + cluster.refl_probes_count;
			}
		
			i32* map = (i32*)frame_allocator.allocate(offset * sizeof(i32), alignof(i32));
	
			for_each_light_pair([&](Cluster& cluster, i32 light_idx){
				map[cluster.offset] = light_idx;
				++cluster.offset;
			});
	
			for_each_env_probe_pair([&](Cluster& cluster, i32 probe_idx){
				map[cluster.offset] = probe_idx;
				++cluster.offset;
			});
	
			for_each_refl_probe_pair([&](Cluster& cluster, i32 probe_idx){
				map[cluster.offset] = probe_idx;
				++cluster.offset;
			});
	
			for (u32 i = 0; i < clusters_count; ++i) {
				Cluster& cluster = clusters[i];
				cluster.offset -= cluster.lights_count + cluster.env_probes_count + cluster.refl_probes_count;
			}
		
			bind(m_cluster_buffers.lights, lights, lights_count * sizeof(lights[0]), stream, "lights");
			bind(m_cluster_buffers.clusters, clusters, sizeof(clusters[0]) * clusters_count, stream, "clusters");
			bind(m_cluster_buffers.maps, map, offset * sizeof(i32), stream, "cluster_map");
			bind(m_cluster_buffers.env_probes, env_probes, module_env_probes.length() * sizeof(env_probes[0]), stream, "env_probes");
			bind(m_cluster_buffers.refl_probes, refl_probes, module_refl_probes.length() * sizeof(refl_probes[0]), stream, "refl_probes");
			gpu::BufferHandle sbs[] = {
				m_cluster_buffers.lights.buffer,
				m_cluster_buffers.clusters.buffer,
				m_cluster_buffers.maps.buffer,
				m_cluster_buffers.env_probes.buffer,
				m_cluster_buffers.refl_probes.buffer,
				m_renderer.getMaterialUniformBuffer()
			};
			const u32 strides[] = {
				sizeof(ClusterLight),
				sizeof(Cluster),
				sizeof(i32),
				sizeof(ClusterEnvProbe),
				sizeof(ClusterReflProbe),
				0 // material uniform buffer, not a StructuredBuffer
			};
			stream.bindShaderBuffers(sbs, strides);
		});
	}

	void createSortKeys(PipelineImpl::View& view) {
		PagedListIterator<const CullResult> iterator(view.renderables);

		u32 bucket_map[255];
		for (u32 i = 0; i < 255; ++i) {
			bucket_map[i] = view.layer_to_bucket[i];
			if (bucket_map[i] == 0xff) {
				bucket_map[i] = 0xffFFffFF;
			}
			else if (view.buckets[bucket_map[i]].sort == BucketDesc::DEPTH) {
				bucket_map[i] |= 0x100;
			}
		}

		jobs::runOnWorkers([&](){
			PROFILE_BLOCK("create keys");
			
			int total = 0;
			Sorter::Inserter inserter(view.sorter);

			for(;;) {
				const CullResult* page = iterator.next();
				if(!page) break;
				total += page->header.count;
				const EntityRef* LUMIX_RESTRICT renderables = page->entities;
				const RenderableTypes type = (RenderableTypes)page->header.type;
				
				switch(type) {
					case RenderableTypes::LOCAL_LIGHT: break;
					case RenderableTypes::DECAL: {
						for (int i = 0, c = page->header.count; i < c; ++i) {
							const EntityRef e = renderables[i];
							const Material* material = m_module->getDecal(e).material;
							const int layer = material->getLayer();
							const u8 bucket = bucket_map[layer];
							if (bucket < 0xff) {
								SortKey key = makeDecalSortKey(material, bucket);
								SortValue value = makeDecalSortValue(e);
								inserter.push(key, value);
							}
						}
						break;
					}
					case RenderableTypes::CURVE_DECAL: {
						for (int i = 0, c = page->header.count; i < c; ++i) {
							const EntityRef e = renderables[i];
							const Material* material = m_module->getCurveDecal(e).material;
							const int layer = material->getLayer();
							const u8 bucket = bucket_map[layer];
							if (bucket < 0xff) {
								SortKey key = makeDecalSortKey(material, bucket);
								SortValue value = makeCurveDecalSortValue(e);
								inserter.push(key, value);
							}
						}
						break;
					}
					// meshes are drawn by the GPU, see runGPUSceneCulling, they are not in the culling system
					case RenderableTypes::MESH:
					case RenderableTypes::PARTICLES:
					case RenderableTypes::COUNT:
						ASSERT(false);
						break;
				}
			}
			profiler::pushInt("count", total);
		});
	}

	struct Histogram {
		static constexpr u32 BITS = 11;
		static constexpr u32 SIZE = 1 << BITS;
		static constexpr u32 BIT_MASK = SIZE - 1;
		static constexpr i32 STEP = 512;
		static constexpr i32 NUM_PASSES = 6;
		static constexpr u32 SHIFTS[NUM_PASSES] = {
			0, BITS, BITS * 2, BITS * 3, BITS * 4, BITS * 5
		};

		alignas(16) u32 m_histogram[NUM_PASSES][SIZE];
		jobs::Mutex m_mutex[NUM_PASSES];
		Local<AtomicI32> m_merge_idx[NUM_PASSES];

		void compute(const u64* keys, const u64* values, i32 size) {
			AtomicI32 counter = 0;
			for (u32 i = 0; i < lengthOf(m_merge_idx); ++i) {
				m_merge_idx[i].create(0);
			}

			AtomicI32 worker_idx_counter = 0;
			auto work = [&](){
				i32 worker_idx = worker_idx_counter.inc();
				i32 begin = counter.add(STEP);
				if (begin >= size) return; // other jobs were faster than us
				
				alignas(16) u32 histogram[NUM_PASSES][SIZE];
				PROFILE_BLOCK("compute histogram");
				memset(histogram, 0, sizeof(histogram));
				do {
					const i32 end = minimum(size, begin + STEP);

					for (i32 i = begin; i < end; ++i) {
						u64 key = keys[i];
						
						const u16 index0 = (key /*>> SHIFTS[0]*/) & BIT_MASK;
						const u16 index1 = (key >> SHIFTS[1]) & BIT_MASK;
						const u16 index2 = (key >> SHIFTS[2]) & BIT_MASK;
						const u16 index3 = (key >> SHIFTS[3]) & BIT_MASK;
						const u16 index4 = (key >> SHIFTS[4]) & BIT_MASK;
						 // we don't need the & BIT_MASK here, since we shift 64bit number by 55 bits
						const u16 index5 = u16(key >> SHIFTS[5]) /*& BIT_MASK*/;
						++histogram[0][index0];
						++histogram[1][index1];
						++histogram[2][index2];
						++histogram[3][index3];
						++histogram[4][index4];
						++histogram[5][index5];
					}
					begin = counter.add(STEP);
				} while (begin < size);
				
				// each worker starts at different index to limit contention on the mutex
				for (i32 j = worker_idx; j < worker_idx + NUM_PASSES; ++j) {
					i32 pass = j % NUM_PASSES;
					jobs::MutexGuard lock(m_mutex[pass]);
					if (m_merge_idx[pass]->inc() == 0) { 
						memcpy(m_histogram[pass], histogram[pass], sizeof(m_histogram[pass]));
					}
					else {
						for (u32 i = 0; i < SIZE; i += 4) {
							int4 a = i4Load(&m_histogram[pass][i]);
							int4 b = i4Load(&histogram[pass][i]);
							int4 c = i4Add(a, b);
							i4Store(&m_histogram[pass][i], c);
						}
					}
				}
			};

			if (size < STEP) {
				work();
			}
			else {
				jobs::runOnWorkers(work);
			}
		}
	};


	void radixSort(u64* _keys, u64* _values, int size) {
		PROFILE_FUNCTION();
		profiler::pushInt("count", size);
		if (size == 0) return;

		Array<u64> tmp_mem(m_allocator);
		tmp_mem.resize(size * 2);

		u64* keys = _keys;
		u64* values = _values;
		u64* tmp_keys = tmp_mem.begin();
		u64* tmp_values = &tmp_mem[size];

		Histogram histogram;
		u16 shift = 0;
		histogram.compute(keys, values, size);

		for (int pass = 0; pass < 6; ++pass) {
			u32 offset = 0;
			for (int i = 0; i < Histogram::SIZE; ++i) {
				const u32 count = histogram.m_histogram[pass][i];
				histogram.m_histogram[pass][i] = offset;
				offset += count;
			}

			if (histogram.m_histogram[pass][1] != size) {
				for (int i = 0; i < size; ++i) {
					const u64 key = keys[i];
					const u16 index = (key >> shift) & Histogram::BIT_MASK;
					const u32 dest = histogram.m_histogram[pass][index]++;
					tmp_keys[dest] = key;
					tmp_values[dest] = values[i];
				}
				swap(tmp_keys, keys);
				swap(tmp_values, values);
			}

			shift += Histogram::BITS;
		}

		// the result is in the temporary memory if an odd number of passes was done (passes in which all keys have the same digit are skipped)
		if (keys != _keys) {
			memcpy(_keys, keys, size * sizeof(u64));
			memcpy(_values, values, size * sizeof(u64));
		}
	}

	void viewport(int x, int y, int w, int h) override {
		DrawStream& stream = m_renderer.getDrawStream();
		stream.viewport(x, y, w, h);
	}

	PipelineType getType() const override {
		return m_type;
	}

	void beginBlock(const char* name, bool stats = false) override {
		DrawStream& stream = m_renderer.getDrawStream();
		stream.beginProfileBlock(name, 0, stats);
	}

	void endBlock() override {
		DrawStream& stream = m_renderer.getDrawStream();
		stream.endProfileBlock();
	}
	
	bool environmentCastShadows() {
		if (!m_module) return false;
		const EntityPtr env = m_module->getActiveEnvironment();
		if (!env.isValid()) return false;
		return m_module->getEnvironmentCastShadows((EntityRef)env);
	}

	float getRenderToDisplayRatio() const override { return m_render_to_display_scale; }
	void setRenderToDisplayRatio(float scale) override { m_render_to_display_scale = maximum(scale, 1.f); }

	void clearDraw2D() override { m_draw2d.clear(); }
	Draw2D& getDraw2D() override { return m_draw2d; }
	
	gpu::TextureHandle getOutput() override { 
		return m_renderer.toTexture(m_output);
	}
	
	void setIndirectLightMultiplier(float value) override { m_indirect_light_multiplier = value; }
	
	const IVec2& getDisplaySize() const override { return m_display_size; }

	IAllocator& m_allocator;
	Renderer& m_renderer;
	PipelineType m_type;
	Vec3 m_clear_color = Vec3(0, 0, 0);
	Array<gpu::StateFlags> m_render_states;
	RenderModule* m_module;
	Draw2D m_draw2d;
	Shader* m_blit_shader = nullptr;
	Shader* m_draw2d_shader = nullptr;
	Shader* m_downscale_depth_shader = nullptr;
	Shader* m_hzb_shader = nullptr;									// the pyramid of depths of the occlusion culling, see buildHZB

	// Occlusion culling of the main view in two passes (see Pipeline::cull with `occlusion`). Two pyramids of depths: m_hzb[m_hzb_prev] was made by the frame before (at the end of its
	// opaque geometry, with its camera), the other is made after the first pass of this frame and again at the end of the frame, when it becomes the previous one.
	gpu::TextureHandle m_hzb[2] = { gpu::INVALID_TEXTURE, gpu::INVALID_TEXTURE };
	u32 m_hzb_prev = 0;
	u32 m_hzb_mips = 0;
	IVec2 m_hzb_size = IVec2(0, 0);
	bool m_hzb_prev_valid = false;
	Vec4 m_hzb_prev_vp[4];											// rows of projection * view (rotation) of the camera of the previous pyramid
	DVec3 m_hzb_prev_pos = DVec3(0, 0, 0);
	CameraParams m_hzb_frame_cp;									// the camera of the view of this frame that is culled with occlusion
	bool m_hzb_frame_cp_valid = false;
	bool m_hzb_cur_built = false;									// the pyramid after the first pass of this frame is made
	gpu::ProgramHandle m_blit_screen_program = gpu::INVALID_PROGRAM;
	Array<UniquePtr<View>> m_views;
	jobs::Signal m_buckets_ready;
	Viewport m_viewport;
	bool m_is_pixel_jitter_enabled = false;
	Viewport m_prev_viewport;
	IVec2 m_display_size;
	float m_render_to_display_scale = 1;
	float m_indirect_light_multiplier = 1;
	bool m_first_set_viewport = true;
	RenderBufferHandle m_output = INVALID_RENDERBUFFER;
	RenderBufferHandle m_downscaled_depth = INVALID_RENDERBUFFER;
	Shader* m_debug_shape_shader;
	Shader* m_cluster_shader;
	Shader* m_scene_variants_shader;									// sorts the selected clusters and meshes into variants of draws, see scene_variants.hlsl
	Shader* m_scene_cull_shader;									// counts the slots of the GPU scene inside a frustum, see runGPUSceneCulling
	gpu::BufferHandle m_scene_cull_counter = gpu::INVALID_BUFFER;
	gpu::BufferHandle m_scene_cull_args = gpu::INVALID_BUFFER;
	gpu::BufferHandle m_scene_tree_items = gpu::INVALID_BUFFER;		// work items of clusters generated by the culling of instances, see scene_cull.hlsl
	gpu::BufferHandle m_scene_chunk_items = gpu::INVALID_BUFFER;	// visible chunks of instanced models, 64 instances for each item, see scene_cull.hlsl
	u32 m_scene_chunk_capacity = 0;
	gpu::BufferHandle m_scene_counters = gpu::INVALID_BUFFER;			// counters of the variants, see scene_variants.hlsl
	gpu::BufferHandle m_scene_commands = gpu::INVALID_BUFFER;	// a draw command for each variant of a view
	gpu::BufferHandle m_scene_cluster_commands = gpu::INVALID_BUFFER;	// DrawIndexedIndirect commands for cluster draw groups (written directly by SCATTER)
	u32 m_scene_cluster_cmd_slice = 0;
	gpu::BufferHandle m_scene_out = gpu::INVALID_BUFFER;			// instance data of the draws
	u32 m_scene_work_items = 0;										// capacities of the buffers of the GPU scene, set when they are created
	u32 m_scene_selected_capacity = 0;
	u32 m_scene_draw_slots = 0;
	gpu::BufferHandle m_scene_selected = gpu::INVALID_BUFFER;		// clusters selected from the work items: three counters, then 16 bytes each (slot, mesh, cluster)
	gpu::BufferHandle m_scene_occluded = gpu::INVALID_BUFFER;		// clusters hidden by pass 1 HZB, re-tested in pass 2 (POST_OCCLUDED)
	AtomicI32 m_scene_view_count = 0;								// views drawn from the GPU scene in this frame
	AtomicI32 m_scene_cluster_cmd_cursor = 0;						// cluster command slices allocated in this frame
	Shader* m_voxel_bricks_shader;									// expands the selected voxel clusters to bricks, see voxel_bricks.hlsl
	Shader* m_voxel_shader;											// draws the bricks, see voxels.hlsl
	gpu::BufferHandle m_voxel_bricks = gpu::INVALID_BUFFER;			// the bricks of each view (16 bytes each)
	gpu::BufferHandle m_voxel_quads = gpu::INVALID_BUFFER;			// precomputed screen-space quad bounds per brick (16 bytes each)
	gpu::BufferHandle m_voxel_counters = gpu::INVALID_BUFFER;		// counters and draw commands of each view
	gpu::BufferHandle m_voxel_quad_ib = gpu::INVALID_BUFFER;
	u32 m_voxel_brick_capacity = 0;									// bricks of a view
	gpu::BufferHandle m_voxel_occluded = gpu::INVALID_BUFFER;		// the bricks that the pass 1 of the main view found hidden, tested again in pass 2 (RETEST)
	gpu::BufferHandle m_voxel_clusters = gpu::INVALID_BUFFER;		// selected voxel clusters (index_count == 0) written by cluster_cull.hlsl
	gpu::BufferHandle m_voxel_args = gpu::INVALID_BUFFER;			// indirect dispatch args for EXPAND (0) and RETEST (16)
	u32 m_voxel_occluded_capacity = 0;
	Shader* m_flatten_shader;
	Array<gpu::TextureHandle> m_textures;
	Array<gpu::BufferHandle> m_buffers;
	os::Timer m_timer;

	// buffers of the clusters of the GPU scene, see runGPUSceneCulling
	enum : u32 {
		SCENE_TREE_GROUPS = 2048,					// groups of the dispatch of the trees of the clusters at most, each has a slice of the scratch buffer (two lists of the largest mesh)
		SCENE_VIEWS = 32,							// views of a frame that are drawn from the GPU scene, each has its own commands
		SCENE_DRAW_SLOTS = 1 << 20,					// compact entries of these draws (32 bytes each), scene and game views
		SCENE_DRAW_SLOTS_SMALL = 1 << 16,			// the same for previews and other small pipelines
		SCENE_SELECTED = 1 << 20,					// capacity of the list of clusters selected from the lists of work (cluster_cull.hlsl)
		SCENE_SELECTED_SMALL = 1 << 16,
		SCENE_WORK_ITEMS = 1 << 20,					// capacity of each list of work items generated by the culling of instances (scene_cull.hlsl)
		SCENE_WORK_ITEMS_SMALL = 1 << 16,
		SCENE_CHUNK_ITEMS = 1 << 18,				// capacity of the list of visible chunks of instanced models (64 instances each)
		SCENE_CHUNK_ITEMS_SMALL = 1 << 12,
		VOXEL_BRICKS = 1 << 21,						// bricks of voxel clusters that the views of a frame draw at most (16 bytes each)
		VOXEL_BRICKS_SMALL = 1 << 16,
		VOXEL_OCCLUDED = 1 << 20,					// bricks that the main view finds hidden in the first pass, for the second one (16 bytes each)
		VOXEL_OCCLUDED_SMALL = 1 << 14,
		SCENE_CLUSTER_CMD_SLICES = 16,				// ring of per-draw-group slices in m_scene_cluster_commands (power of two)
		SCENE_CLUSTER_CMD_SLICE = 1 << 17,			// 128K DrawIndexedIndirect commands per slice
		SCENE_CLUSTER_CMD_SLICE_SMALL = 1 << 13,	// 8K for previews and small pipelines
	};
	bool m_cluster_shader_failure_logged = false;
	bool m_cluster_frozen = false;									// the camera that chooses the clusters is m_cluster_frozen_cp, see m_cluster_freeze_camera
	CameraParams m_cluster_frozen_cp;
	float m_cluster_frozen_height = 1.f;
	const char* m_cube_pulling_defines = "";
	gpu::BufferHandle m_cube_vb;
	gpu::BufferHandle m_cube_ib;
	ShadowAtlas m_shadow_atlas;
	CameraParams m_custom_camera_params;
	HashMap<u32, void*> m_instance_data;
	JobsGroup m_sort_keys_group;
	u8 m_mesh_instance_define_idx;
	u8 m_skinned_define_idx;
	u8 m_mesh_particle_define_idx;

	struct {
		struct Buffer {
			gpu::BufferHandle buffer = gpu::INVALID_BUFFER;
			u32 capacity = 0;
		};
		Buffer lights;
		Buffer clusters;
		Buffer maps;
		Buffer env_probes;
		Buffer refl_probes;
	} m_cluster_buffers;
	Viewport m_shadow_camera_viewports[4];
	GlobalState m_global_state;
};


UniquePtr<Pipeline> Pipeline::create(Renderer& renderer, PipelineType type)
{
	return UniquePtr<PipelineImpl>::create(renderer.getAllocator(), renderer, type, renderer.getAllocator());
}


} // namespace Lumix

