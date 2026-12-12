#include "core/command_line_parser.h"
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
#include "core/stack_array.h"
#include "cluster_streaming.h"
#include "draw_stream.h"
#include "draw2d.h"
#include "engine/component_types.h"
#include "engine/engine.h"
#include "engine/resource_manager.h"
#include "engine/world.h"
#include "evox_render.h"
#include "font.h"
#include "gpu_scene.h"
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
	gpu::BindlessHandle lights_bindless;
	gpu::BindlessHandle clusters_bindless;
	gpu::BindlessHandle cluster_map_bindless;
	gpu::BindlessHandle env_probes_bindless;
	gpu::BindlessHandle refl_probes_bindless;
	gpu::BindlessHandle light_atlas_indices_bindless;
	u32 light_atlas_indices_offset;
	u32 pad_cluster;
	i32 cam_p[3];
	u32 pad_cam0;
	float cam_frac[3];
	u32 pad_cam1;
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

	struct HZBState {
		OcclusionMode mode = OcclusionMode::NONE;
		bool valid = false;
		gpu::TextureHandle prev = gpu::INVALID_TEXTURE;
		gpu::TextureHandle cur = gpu::INVALID_TEXTURE;
		Vec4 prev_vp[4] = {};
		DVec3 prev_pos = DVec3(0, 0, 0);
		IVec2 size = IVec2(0, 0);
		u32 mips = 0;
	};

	struct PostCullState {
		bool active = false;
		CameraParams cp;
		u8 layer = 0;
		u64 define_mask = 0;
		gpu::StateFlags state = gpu::StateFlags::NONE;
		HZBState hzb;
	};

	struct ScenePassDesc {
		CameraParams cp;
		u8 layer = 0xff;	// 0xff: all layers (used by renderEntities)
		u64 define_mask = 0;
		gpu::StateFlags state = gpu::StateFlags::NONE;
		HZBState hzb;
		bool post = false;
		bool has_filter = false;
		TransientSlice filter = {};
	};

	PipelineImpl(Renderer& renderer, PipelineType type, IAllocator& allocator)
		: m_allocator(allocator)
		, m_renderer(renderer)
		, m_type(type)
		, m_module(nullptr)
		, m_draw2d(m_allocator, &renderer.getFontManager())
		, m_output(INVALID_RENDERBUFFER)
		, m_shadow_atlas(m_allocator)
		, m_instance_data(m_allocator)
	{
		m_viewport.w = m_viewport.h = 800;
		ResourceManagerHub& rm = renderer.getEngine().getResourceManager();
		m_blit_shader = rm.load<Shader>(Path("engine/shaders/common/blit.hlsl"));
		m_draw2d_shader = rm.load<Shader>(Path("engine/shaders/editor/draw2d.hlsl"));
		m_debug_shape_shader = rm.load<Shader>(Path("engine/shaders/editor/debug_shape.hlsl"));
		m_cluster_shader = rm.load<Shader>(Path("engine/shaders/gpu_scene/cluster_cull.hlsl"));
		m_scene_cull_shader = rm.load<Shader>(Path("engine/shaders/gpu_scene/scene_cull.hlsl"));
		m_hzb_shader = rm.load<Shader>(Path("engine/shaders/gpu_scene/hzb.hlsl"));
		m_scene_variants_shader = rm.load<Shader>(Path("engine/shaders/gpu_scene/scene_variants.hlsl"));
		m_flatten_shader = rm.load<Shader>(Path("engine/shaders/common/flatten_cube.hlsl"));
		m_voxel_bricks_shader = rm.load<Shader>(Path("engine/shaders/voxels/voxel_bricks.hlsl"));
		m_voxel_shader = rm.load<Shader>(Path("engine/shaders/voxels/voxels.hlsl"));
		m_decal_cull_shader = rm.load<Shader>(Path("engine/shaders/gpu_scene/decal_cull.hlsl"));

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

		// shared scratch buffer owned by the cluster streamer, made now if this is the first pipeline
		m_renderer.getClusterStreamer().getScratchBuffer();
		// the counters of the work items and of the group cull (COUNTER_COUNT u32s of scene_layout.hlsli)
		m_scene_cull_counter = m_renderer.createBuffer({ 64, nullptr, false }, gpu::BufferFlags::SHADER_BUFFER, "gpu scene cull counter");
		// indirect dispatch args: model instances (0), flat items (16), variants (48), instances of chunks (64), candidate clusters (80), ranges of groups (96)
		m_scene_cull_args = m_renderer.createBuffer({ 112, nullptr, false }, gpu::BufferFlags::SHADER_BUFFER, "gpu scene cull args");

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

		m_blit_shader->decRefCount();
		m_draw2d_shader->decRefCount();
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
		m_decal_cull_shader->decRefCount();

		stream.destroy(m_cube_ib);
		stream.destroy(m_cube_vb);
		stream.destroy(m_voxel_quad_ib);
		if (m_voxel_bricks) stream.destroy(m_voxel_bricks);
		if (m_voxel_quads) stream.destroy(m_voxel_quads);
		if (m_voxel_counters) stream.destroy(m_voxel_counters);
		if (m_voxel_occluded) stream.destroy(m_voxel_occluded);
		if (m_voxel_clusters) stream.destroy(m_voxel_clusters);
		if (m_voxel_args) stream.destroy(m_voxel_args);
		if (m_decal_out.buffer) stream.destroy(m_decal_out.buffer);
		if (m_decal_commands.buffer) stream.destroy(m_decal_commands.buffer);
		if (m_scene_cull_counter) stream.destroy(m_scene_cull_counter);
		if (m_scene_cull_args) stream.destroy(m_scene_cull_args);
		if (m_scene_tree_items) stream.destroy(m_scene_tree_items);
		if (m_scene_chunk_items) stream.destroy(m_scene_chunk_items);
		if (m_scene_selected) stream.destroy(m_scene_selected);
		if (m_scene_occluded) stream.destroy(m_scene_occluded);
		if (m_scene_counters) stream.destroy(m_scene_counters);
		if (m_scene_commands) stream.destroy(m_scene_commands);
		if (m_scene_draw_commands) stream.destroy(m_scene_draw_commands);
		if (m_scene_out) stream.destroy(m_scene_out);
		stream.destroy(m_shadow_atlas.texture);
		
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

		UniformPool& uniform_pool = m_renderer.getUniformPool();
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
		
		RenderBufferHandle depthbuf = m_renderer.createRenderbuffer({
			.size = {m_viewport.w, m_viewport.h},
			.format = gpu::TextureFormat::D32,
			.debug_name = "bake_shadow_depth",
		});

		// we treat every light with fov > PI as omnidirectional
		if (light.fov > PI) {
			DrawStream& stream = m_renderer.getDrawStream();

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
				cp.is_shadow = true;
				pass(cp);

				renderScene(cp, "default", "DEPTH");
				renderTerrains(cp, gpu::StateFlags::NONE, "DEPTH");

				// copy into atlas
				const gpu::TextureHandle dst = m_shadow_atlas.texture;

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
					.dst = stream.write(dst)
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
		}
		else {
			m_viewport.fov = light.fov;
			m_viewport.rot = world.getRotation(light.entity);
			m_renderer.setRenderTargets({}, depthbuf);
			clear(gpu::ClearFlags::ALL, 0, 0, 0, 1, 0);
			CameraParams cp = getMainCamera();
			cp.is_shadow = true;
			pass(cp);

			renderScene(cp, "default", "DEPTH");
			renderTerrains(cp, gpu::StateFlags::NONE, "DEPTH");
			
			const gpu::TextureHandle src = m_renderer.toTexture(depthbuf);
			const gpu::TextureHandle dst = m_shadow_atlas.texture;
			const u32 x = u32(ShadowAtlas::SIZE * uv.x + 0.5f);
			const u32 y = u32(ShadowAtlas::SIZE * uv.y + 0.5f);
			m_renderer.getDrawStream().copy(dst, src, x, y);
		}
		m_renderer.releaseRenderbuffer(depthbuf);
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

	HZBState snapshotHZB(const CameraParams& cp, OcclusionMode occlusion) {
		HZBState hzb;
		if (occlusion == OcclusionMode::NONE || cp.is_shadow || cp.projection.columns[3].w == 1.f) return hzb;

		const bool hzb_frozen = m_cluster_frozen && m_cluster_freeze_camera;
		if (occlusion == OcclusionMode::TWO_PASS) {
			if (!ensureOcclusionPyramids()) return hzb;
			hzb.mode = OcclusionMode::TWO_PASS;
			hzb.valid = m_hzb_prev_valid;
			hzb.prev = m_hzb[m_hzb_prev];
			hzb.cur = m_hzb[1 - m_hzb_prev];
			hzb.prev_pos = m_hzb_prev_pos;
			for (u32 i = 0; i < 4; ++i) hzb.prev_vp[i] = m_hzb_prev_vp[i];
			hzb.size = m_hzb_size;
			hzb.mips = m_hzb_mips;
			if (!hzb_frozen) {
				m_hzb_frame_cp = cp;
				m_hzb_frame_cp_valid = true;
				m_hzb_cur_built = false;
			}
			return hzb;
		}

		// CURRENT_HZB: tests against this frame's final opaque pyramid (which buildHZB(..., true) placed at m_hzb[m_hzb_prev]).
		if (!hzb_frozen && m_hzb_prev_valid && m_hzb[m_hzb_prev] && m_hzb_size == IVec2(m_viewport.w, m_viewport.h)) {
			hzb.mode = OcclusionMode::CURRENT_HZB;
			hzb.valid = true;
			hzb.cur = m_hzb[m_hzb_prev];
			hzb.size = m_hzb_size;
			hzb.mips = m_hzb_mips;
		}
		return hzb;
	}

	void renderScene(const CameraParams& cp, const char* layer, const char* define = nullptr, gpu::StateFlags state = gpu::StateFlags::DEPTH_WRITE | gpu::StateFlags::DEPTH_FUNCTION, OcclusionMode occlusion = OcclusionMode::NONE) override {
		PROFILE_FUNCTION();
		const u8 layer_idx = m_renderer.getLayerIdx(layer);
		const u64 define_mask = define && define[0] ? (1ull << m_renderer.getShaderDefineIdx(define)) : 0;
		const HZBState hzb = snapshotHZB(cp, occlusion);

		if (occlusion == OcclusionMode::TWO_PASS) {
			m_post_cull.active = hzb.mode == OcclusionMode::TWO_PASS && hzb.valid;
			m_post_cull.cp = cp;
			m_post_cull.layer = layer_idx;
			m_post_cull.define_mask = define_mask;
			m_post_cull.state = state;
			m_post_cull.hzb = hzb;
		}

		DrawStream& stream = m_renderer.getDrawStream();
		beginBlock("render scene");
		// remember the camera of the main view when cluster camera freezing is turned on, forget it when it's turned off
		if (!cp.is_shadow) {
			if (!m_cluster_freeze_camera) {
				m_cluster_frozen = false;
			}
			else if (!m_cluster_frozen) {
				m_cluster_frozen_cp = cp;
				m_cluster_frozen_height = m_viewport.h > 1 ? (float)m_viewport.h : 1.f;
				m_cluster_frozen = true;
			}
		}

		ScenePassDesc pass;
		pass.cp = cp;
		pass.layer = layer_idx;
		pass.define_mask = define_mask;
		pass.state = state;
		pass.hzb = hzb;
		runGPUSceneCulling(stream, pass);

		drawProceduralGeometry(stream, cp, layer_idx, define_mask, state);
		if (!cp.is_shadow) drawParticles(stream, cp, layer_idx, define_mask, state);
		endBlock();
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
			if (s > 0) stream.uavBarrier();	// the mip s - 1 is written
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

	void renderPostCull() override {
		// without the pyramids nothing was skipped by the first pass
		if (!m_post_cull.active || !m_hzb_cur_built) return;
		PROFILE_FUNCTION();
		beginBlock("cull post pass");
		ScenePassDesc pass;
		pass.cp = m_post_cull.cp;
		pass.layer = m_post_cull.layer;
		pass.define_mask = m_post_cull.define_mask;
		pass.state = m_post_cull.state;
		pass.hzb = m_post_cull.hzb;
		pass.post = true;
		runGPUSceneCulling(m_renderer.getDrawStream(), pass);
		endBlock();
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
		DrawStream& stream = m_renderer.getDrawStream();
		gpu::BufferHandle sbs[] = {
			gpu::INVALID_BUFFER,
			gpu::INVALID_BUFFER,
			gpu::INVALID_BUFFER,
			gpu::INVALID_BUFFER,
			gpu::INVALID_BUFFER,
			m_renderer.getMaterialUniformBuffer()
		};
		const u32 strides[] = { 0, 0, 0, 0, 0, 0 };
		stream.bindShaderBuffers(sbs, strides);
		m_renderer.releaseRenderbuffer(m_output);
		m_output = INVALID_RENDERBUFFER;
	}

	void setClusterBuffers(gpu::BindlessHandle clusters, gpu::BindlessHandle map) override {
		m_global_state.clusters_bindless = clusters;
		m_global_state.cluster_map_bindless = map;
	}

	void bindGlobalState(RenderBufferHandle shadowmap) override {
		DrawStream& stream = m_renderer.getDrawStream();
		m_global_state.shadowmap_bindless = toBindless(shadowmap, stream);
		m_global_state.shadow_atlas_bindless = m_shadow_atlas.texture ? gpu::getBindlessHandle(m_shadow_atlas.texture) : gpu::INVALID_BINDLESS_HANDLE;
		TransientSlice gsb = alloc(m_renderer.getUniformPool(), &m_global_state, sizeof(GlobalState));
		stream.bindUniformBuffer(UniformBuffer::GLOBAL, gsb.buffer, gsb.offset, sizeof(GlobalState));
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

		m_module->flushGPUScene();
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
		const GPUSceneView cam_view = makeGPUSceneView(m_viewport.pos);
		memcpy(global_state.cam_p, cam_view.cam_p, sizeof(global_state.cam_p));
		memcpy(global_state.cam_frac, cam_view.cam_frac, sizeof(global_state.cam_frac));
		global_state.view_dir = Vec4(m_viewport.rot * Vec3(0, 0, -1), 0);
		global_state.to_prev_frame_camera_translation = Vec4(Vec3(m_viewport.pos - m_prev_viewport.pos), 1);
		m_prev_viewport = m_viewport;
		m_scene_view_count = 0;
		m_scene_draw_cmd_cursor = 0;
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

		m_post_cull.active = false;
		
		if (only_2d) {
			render2DOnly();
		}
		else {
			renderMain();
		}

		for (RenderPlugin* plugin : m_renderer.getPlugins()) plugin->renderEnd(m_output, *this);

		endBlock();

		if (m_type == PipelineType::GAME_VIEW && !only_2d) m_renderer.saveScreenshotIfRequested(getOutput(), m_display_size);

		return true;
	}

	void renderDebugShapes(RenderBufferHandle output, RenderBufferHandle depth) override {
		PROFILE_FUNCTION();
		if (!m_debug_shape_shader->isReady()) return;
		const bool has_tris = !m_module->getDebugTriangles().empty();
		const bool has_lines = !m_module->getDebugLines().empty();
		if (!has_tris && !has_lines) return;

		m_renderer.setRenderTargets(Span(&output, 1), depth);
		DrawStream& stream = m_renderer.getDrawStream();
		beginBlock("debug shapes");
		struct DebugVertex {
			Vec3 pos;
			u32 color;
		};
		UniformPool& uniform_pool = m_renderer.getUniformPool();
		TransientPool& transient_pool = m_renderer.getTransientPool();
		auto emit = [&](u32 vertex_count, gpu::StateFlags state, gpu::PrimitiveType primitive, auto fill) {
			const TransientSlice vb = alloc(transient_pool, sizeof(DebugVertex) * vertex_count);
			fill((DebugVertex*)vb.ptr);
			struct {
				Matrix mtx;
				u32 vertices; // bindless
				u32 vertices_offset;
			} ub_data = { Matrix::IDENTITY, gpu::getBindlessHandle(vb.buffer).value, vb.offset };
			const TransientSlice ub = alloc(uniform_pool, &ub_data, sizeof(ub_data));
			stream.bindUniformBuffer(UniformBuffer::DRAWCALL, ub.buffer, ub.offset, ub.size);
			stream.useProgram(m_debug_shape_shader->getProgram(state, primitive, 0, ""));
			stream.bindIndexBuffer(gpu::INVALID_BUFFER);
			stream.drawArrays(0, vertex_count);
		};

		if (has_tris) {
			const Array<DebugTriangle>& tris = m_module->getDebugTriangles();
			const gpu::StateFlags state = gpu::StateFlags::DEPTH_FN_GREATER | gpu::StateFlags::DEPTH_WRITE | gpu::StateFlags::CULL_BACK;
			emit(tris.size() * 3, state, gpu::PrimitiveType::TRIANGLES, [&](DebugVertex* v) {
				for (u32 i = 0, c = tris.size(); i < c; ++i) {
					const u32 col = tris[i].color.abgr();
					v[3 * i + 0] = { Vec3(tris[i].p0 - m_viewport.pos), col };
					v[3 * i + 1] = { Vec3(tris[i].p1 - m_viewport.pos), col };
					v[3 * i + 2] = { Vec3(tris[i].p2 - m_viewport.pos), col };
				}
			});
			m_module->clearDebugTriangles();
		}

		if (has_lines) {
			const Array<DebugLine>& lines = m_module->getDebugLines();
			const gpu::StateFlags state = gpu::StateFlags::DEPTH_FN_GREATER | gpu::StateFlags::DEPTH_WRITE;
			emit(lines.size() * 2, state, gpu::PrimitiveType::LINES, [&](DebugVertex* v) {
				for (u32 i = 0, c = lines.size(); i < c; ++i) {
					const u32 col = lines[i].color.abgr();
					v[2 * i + 0] = { Vec3(lines[i].from - m_viewport.pos), col };
					v[2 * i + 1] = { Vec3(lines[i].to - m_viewport.pos), col };
				}
			});
			m_module->clearDebugLines();
		}
		endBlock();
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
		PROFILE_FUNCTION();
		const HashMap<EntityRef, Terrain*>& terrains = m_module->getTerrains();
		if (terrains.empty()) return;

		const u64 define_mask = define ? 1ull << m_renderer.getShaderDefineIdx(define) : 0;
		DrawStream& stream = m_renderer.getDrawStream();
		UniformPool& uniform_pool = m_renderer.getUniformPool();
		beginBlock("terrain");
		{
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
		}
		endBlock();
	}
	
	// Draws the meshes of the given entities like the main view draws them (the GPU scene culls them, selects the clusters and draws), with the state and the define of the call.
	// Entities that the GPU scene does not draw (no model instance, a model that is not ready) are skipped.
	void renderEntities(Span<const EntityRef> entities, gpu::StateFlags state, const char* define) override {
		PROFILE_FUNCTION();
		if (entities.size() == 0) return;
		GPUScene& scene = m_module->getGPUScene();
		const u32 words = (getSceneCapacity(scene) + 31) / 32;
		if (words == 0) return;

		const u64 define_mask = define ? 1ull << m_renderer.getShaderDefineIdx(define) : 0;
		const World& world = m_module->getWorld();
		ScenePassDesc pass;
		pass.cp = getMainCamera();
		pass.define_mask = define_mask;
		pass.state = state;
		pass.has_filter = true;
		pass.filter = alloc(m_renderer.getTransientPool(), words * sizeof(u32));
		u32* bits = (u32*)pass.filter.ptr;
		memset(bits, 0, words * sizeof(u32));
		bool any = false;
		for (EntityRef e : entities) {
			if (!world.hasComponent(e, types::model_instance)) continue;
			const u32 slot = (u32)m_module->getModelInstance(e)->gpu_slot;
			if (slot >= getSceneCapacity(scene)) continue;
			bits[slot >> 5] |= 1u << (slot & 31);
			any = true;
		}
		if (any) {
			beginBlock("render entities");
			runGPUSceneCulling(m_renderer.getDrawStream(), pass);
			endBlock();
		}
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

		DrawStream& stream = m_renderer.getDrawStream();
		beginBlock("grass");
		{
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
		}
		endBlock();
	}

	void drawParticles(DrawStream& stream, const CameraParams& cp, u8 layer, u64 define_mask, gpu::StateFlags render_state) {
		PROFILE_FUNCTION();

		const auto& particle_systems = m_module->getParticleEmitters();
		if (particle_systems.size() == 0) return;

		auto resolveEmitterMaterial = [&](const ParticleSystem::Emitter& emitter) -> const Material* {
			const Material* mat = emitter.resource_emitter.material;
			if (!mat) {
				const Model* model = emitter.resource_emitter.model;
				if (!model || model->getMeshCount() < 1) return nullptr;
				// mesh particles pull the vertices of the mesh, a mesh of clusters has no vertex buffer
				if (!model->getMesh(0).vertex_buffer_handle) return nullptr;
				mat = model->getMeshMaterial(0).material;
				if (!mat) return nullptr;
			}
			if (emitter.getParticlesDataSizeBytes() == 0) return nullptr;
			if (mat->getLayer() != layer) return nullptr;
			return mat;
		};

		TransientPool& transient_pool = m_renderer.getTransientPool();
		jobs::forEach(particle_systems.capacity(), 1, [&](i32 idx, i32){
			const ParticleSystem* system = particle_systems.getFromIndex(idx);
			if (!system) return;

			PROFILE_BLOCK("setup particles");
			for (ParticleSystem::Emitter& emitter : system->getEmitters()) {
				if (!resolveEmitterMaterial(emitter)) continue;

				emitter.slice = alloc(transient_pool, emitter.getParticlesDataSizeBytes());
				emitter.fillInstanceData((float*)emitter.slice.ptr, m_renderer.getEngine().getPageAllocator());
			}
		});

		const World& world = m_module->getWorld();
		const DVec3 camera_pos = cp.pos;
		UniformPool& uniform_pool = m_renderer.getUniformPool();
		const u64 mesh_particle_define_mask = define_mask | (1ull << m_mesh_particle_define_idx);

		for (const ParticleSystem& system : particle_systems) {
			for (const ParticleSystem::Emitter& emitter : system.getEmitters()) {
				const Material* material = resolveEmitterMaterial(emitter);
				if (!material) continue;

				ASSERT(emitter.particles_count > 0);
				const Transform tr = world.getTransform(*system.m_entity);
				const Vec3 lpos = Vec3(tr.pos - camera_pos);
				const gpu::StateFlags state = material->m_render_states | render_state;

				if (!emitter.resource_emitter.material) {
					const Model* model = emitter.resource_emitter.model;
					const Mesh& mesh = model->getMesh(0);
					const u64 defines = mesh_particle_define_mask | material->getDefineMask();
					gpu::ProgramHandle program = material->getShader()->getProgram(state, mesh.primitive_type, defines, mesh.semantics_defines);

					struct UBData {
						Vec3 pos;
						MaterialIndex material_index;
						u32 particle_stride;
					} ub_data = {
						lpos,
						material->getIndex(),
						emitter.resource_emitter.vertex_stride
					};

					const TransientSlice ub = alloc(uniform_pool, &ub_data, sizeof(ub_data));
					stream.bindUniformBuffer(UniformBuffer::DRAWCALL, ub.buffer, ub.offset, ub.size);
					stream.useProgram(program);
					stream.bindIndexBuffer(mesh.index_buffer_handle);
					bindPulledBuffers(stream, mesh.vertex_buffer_handle, emitter.slice.buffer, emitter.slice.offset);
					stream.drawIndexedInstanced(mesh.indices_count, emitter.particles_count, mesh.index_type);
				}
				else if (emitter.resource_emitter.max_ribbons) {
					gpu::ProgramHandle program = material->getShader()->getProgram(state, gpu::PrimitiveType::TRIANGLE_STRIP, define_mask | material->getDefineMask(), "");
					const TransientSlice point_slice = emitter.slice;
					const Matrix mtx(lpos, tr.rot);

					stream.useProgram(program);
					stream.bindIndexBuffer(gpu::INVALID_BUFFER);

					// the points of each ribbon, oldest first, after the points of the previous ribbon (fillInstanceData)
					u32 points_offset = 0;
					const u32 vertex_stride = emitter.resource_emitter.vertex_stride;
					const u32 tube_segments = emitter.resource_emitter.tube_segments;
					for (const auto& ribbon : emitter.ribbons) {
						if (ribbon.length > 1 && tube_segments > 0) {
							// the material's shader builds the tube
							struct {
								Matrix mtx;
								MaterialIndex material_index;
								u32 tube_segments;
								u32 points_buffer;
								u32 points_offset;
								u32 ribbon_offset; // of the first point, the points are in order
								u32 ribbon_max_length;
							} ub_data = {
								mtx,
								material->getIndex(),
								tube_segments,
								gpu::getBindlessHandle(point_slice.buffer).value,
								point_slice.offset + points_offset,
								0,
								emitter.resource_emitter.max_ribbon_length
							};
							const TransientSlice ub = alloc(uniform_pool, &ub_data, sizeof(ub_data));
							stream.bindUniformBuffer(UniformBuffer::DRAWCALL, ub.buffer, ub.offset, ub.size);
							stream.drawArraysInstanced((ribbon.length - 1) * (tube_segments + 1) * 2, 1);
						}
						else if (ribbon.length > 1) {
							struct {
								Matrix mtx;
								MaterialIndex material_index;
								u32 points_buffer;
								u32 points_offset;
								u32 ribbon_offset; // of the first point, the points are in order
								u32 ribbon_max_length;
							} ub_data = {
								mtx,
								material->getIndex(),
								gpu::getBindlessHandle(point_slice.buffer).value,
								point_slice.offset + points_offset,
								0,
								ribbon.length
							};
							const TransientSlice ub = alloc(uniform_pool, &ub_data, sizeof(ub_data));
							stream.bindUniformBuffer(UniformBuffer::DRAWCALL, ub.buffer, ub.offset, ub.size);
							stream.drawArraysInstanced(2 * ribbon.length, 1);
						}
						points_offset += ribbon.length * vertex_stride;
					}
				}
				else {
					gpu::ProgramHandle program = material->getShader()->getProgram(state, gpu::PrimitiveType::TRIANGLE_STRIP, define_mask | material->getDefineMask(), "");
					const TransientSlice slice = emitter.slice;
					const Matrix mtx(lpos, tr.rot);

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
					stream.bindUniformBuffer(UniformBuffer::DRAWCALL, ub.buffer, ub.offset, ub.size);
					stream.useProgram(program);
					stream.bindIndexBuffer(gpu::INVALID_BUFFER);
					stream.drawArraysInstanced(4, emitter.particles_count);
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

	void drawProceduralGeometry(DrawStream& stream, const CameraParams& cp, u8 layer, u64 define_mask, gpu::StateFlags render_state) {
		const World& world = m_module->getWorld();
		const HashMap<EntityRef, ProceduralGeometry>& geometries = m_module->getProceduralGeometries();
		const DVec3 camera_pos = cp.pos;
		UniformPool& uniform_pool = m_renderer.getUniformPool();
		for (auto iter = geometries.begin(), end = geometries.end(); iter != end; ++iter) {
			const ProceduralGeometry& pg = iter.value();
			if (!pg.vertex_buffer) continue;
			if (!pg.material || !pg.material->isReady()) continue;
			if (pg.material->getLayer() != layer) continue;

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

			stream.bindUniformBuffer(UniformBuffer::DRAWCALL, ub.buffer, ub.offset, ub.size);
			const gpu::StateFlags state = pg.material->m_render_states | render_state;
			const gpu::ProgramHandle program = pg.material->getShader()->getProgram(state, pg.primitive_type, define_mask | pg.material->getDefineMask(), "");

			const u32 stride = pg.vertex_decl.getStride();
			
			stream.useProgram(program);
			stream.bindIndexBuffer(pg.index_buffer);

			if (pg.index_buffer) {
				const u32 count = (u32)pg.index_data.size() / (pg.index_type == gpu::DataType::U16 ? 2 : 4);
				stream.drawIndexed(0, count, pg.index_type);
			}
			else {
				const u32 vertex_count = (u32)pg.vertex_data.size() / stride;
				stream.drawArrays(0, vertex_count);
			}
		}	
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
		const Renderer::MemRef counters_mem = { 64 + GPUSceneConst::MAX_DRAW_GROUPS * 12 + 256 * 32 * 12, nullptr, false };
		m_scene_counters = m_renderer.createBuffer(counters_mem, gpu::BufferFlags::SHADER_BUFFER, "gpu scene group counters");
		const Renderer::MemRef commands_mem = { SCENE_VIEWS * GPUSceneConst::MAX_DRAW_GROUPS * 4, nullptr, false };
		m_scene_commands = m_renderer.createBuffer(commands_mem, gpu::BufferFlags::SHADER_BUFFER, "gpu scene command counts");
		m_scene_draw_cmd_slice = large ? SCENE_DRAW_CMD_SLICE : SCENE_DRAW_CMD_SLICE_SMALL;
		m_scene_draw_cmd_slices = SCENE_DRAW_CMD_SLICES;
		const Renderer::MemRef draw_cmds_mem = { m_scene_draw_cmd_slices * m_scene_draw_cmd_slice * 24, nullptr, false };
		m_scene_draw_commands = m_renderer.createBuffer(draw_cmds_mem, gpu::BufferFlags::SHADER_BUFFER, "gpu scene draw commands");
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
		gpu::BindlessHandle lod_meshes;
		u32 group_count;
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
		u32 draw_cmd_capacity;
		u32 depth_bin_groups;
		gpu::RWBindlessHandle scratch;
		gpu::RWBindlessHandle draw_commands;
		u32 draw_cmd_first_slice;
		u32 draw_cmd_slice_mask;
		u32 padding0;
		u32 padding1;
	};
	static_assert(sizeof(SceneVariantsUniforms) == 112);

	// At the start of a frame all the instances of the draws of the GPU scene are free, the views of the frame take them one after another.
	void pushSceneDrawClear() {
		if (!m_scene_counters || !m_scene_variants_shader || !m_scene_variants_shader->isReady()) return;
		DrawStream& stream = m_renderer.getDrawStream();
		beginBlock("clear scene draws");
		SceneVariantsUniforms ub;
		memset(&ub, 0, sizeof(ub));
		ub.counters = stream.write(m_scene_counters);
		const TransientSlice ub_slice = alloc(m_renderer.getUniformPool(), &ub, sizeof(ub));
		stream.bindUniformBuffer(UniformBuffer::DRAWCALL, ub_slice.buffer, ub_slice.offset, sizeof(ub));
		stream.useProgram(m_scene_variants_shader->getProgram(1ull << m_renderer.getShaderDefineIdx("FRAME_CLEAR")));
		stream.dispatch(1, 1, 1);
		stream.uavBarrier();
		// the pool of bricks of voxel clusters is empty too
		if (m_voxel_bricks && m_voxel_counters && m_voxel_bricks_shader->isReady()) {
			VoxelBrickUniforms voxel_ub;
			memset(&voxel_ub, 0, sizeof(voxel_ub));
			voxel_ub.counters = stream.write(m_voxel_counters);
			voxel_ub.args = stream.write(m_voxel_args);
			const TransientSlice voxel_ub_slice = alloc(m_renderer.getUniformPool(), &voxel_ub, sizeof(voxel_ub));
			stream.bindUniformBuffer(UniformBuffer::DRAWCALL, voxel_ub_slice.buffer, voxel_ub_slice.offset, sizeof(voxel_ub));
			stream.useProgram(m_voxel_bricks_shader->getProgram(1ull << m_renderer.getShaderDefineIdx("FRAME_CLEAR")));
			stream.dispatch(1, 1, 1);
			stream.uavBarrier();
		}
		endBlock();
	}

	// Converts the poses of all the skinned instances of the GPU scene into dual quaternions once in a frame (all views draw from them): one buffer of bones
	// and a table with the offset of the bones of each slot, see GPUSceneFrameBones. Animation is evaluated by the CPU, the GPU only skins.
	void prepareSkinnedPoses() {
		PROFILE_FUNCTION();
		GPUScene& scene = m_module->getGPUScene();
		GPUSceneFrameBones& frame_bones = getSceneFrameBones(scene);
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
			items.push({ &mi, (u32)mi.gpu_slot, total * (u32)sizeof(DualQuat) });
			total += mi.pose->count;
		}
		if (items.empty()) return;

		TransientPool& pool = m_renderer.getTransientPool();
		const TransientSlice bones = alloc(pool, total * sizeof(DualQuat));
		const u32 table_bytes = maximum(getSceneCapacity(scene), 1u) * 4;
		const TransientSlice table = alloc(pool, table_bytes);
		memset(table.ptr, 0, table_bytes);
		for (const Item& item : items) {
			if (item.slot < getSceneCapacity(scene)) ((u32*)table.ptr)[item.slot] = bones.offset + item.offset;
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
		const ScenePassDesc& pass;
		GPUScene& scene;
		const GPUSceneRegistry& res;
		ClusterStreamer& streamer;
		const CameraParams& view_cp;
		const CameraParams& cull_cp;
		GPUSceneView scene_view;
		GPUSceneView cull_view;
		gpu::BufferHandle model_table;
		gpu::BufferHandle lod_table;
		gpu::BufferHandle lod_mesh_table;
		gpu::BufferHandle set_table;
		gpu::BufferHandle cluster_scratch;
		TransientSlice group_base;
		u32 draw_group_count;
		u32 draw_cmd_first_slice;
		u32 view_slot;
		u32 command_base;
		bool post;
		bool frozen;
		bool is_shadow;
		bool current_hzb;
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

	// the HZB block of the uniforms of the culling: mode 1 in pass 1 of TWO_PASS (prev frame HZB), mode 2 in pass 2 or CURRENT_HZB (this frame's HZB), 0 without occlusion culling
	void fillHZBUniforms(const SceneCullContext& ctx, HZBUniforms& hzb) {
		const HZBState& state = ctx.pass.hzb;
		if (!state.valid || state.mode == OcclusionMode::NONE) return;
		DrawStream& stream = ctx.stream;
		const bool use_cur = ctx.post || ctx.current_hzb;
		hzb.mode = use_cur ? 2 : 1;
		const Matrix cur_vp = ctx.cull_cp.projection * ctx.cull_cp.view;
		setMatrixRows(cur_vp, hzb.cur_vp);
		for (u32 i = 0; i < 4; ++i) hzb.prev_vp[i] = state.prev_vp[i];
		hzb.prev_delta = Vec4(Vec3(ctx.cull_cp.pos - state.prev_pos), 0);
		hzb.prev = use_cur ? (state.prev ? gpu::getBindlessHandle(state.prev) : gpu::INVALID_BINDLESS_HANDLE) : stream.read(state.prev);
		hzb.cur = use_cur ? stream.read(state.cur) : (state.cur ? gpu::getBindlessHandle(state.cur) : gpu::INVALID_BINDLESS_HANDLE);
		hzb.mips = state.mips;
		hzb.size[0] = (float)state.size.x;
		hzb.size[1] = (float)state.size.y;
	}

	void cullSceneInstances(const SceneCullContext& ctx) {
		DrawStream& stream = ctx.stream;
		if (ctx.post) {
			stream.beginProfileBlock(makeSceneScopeName(ctx, "cluster cull"), 0, false);
			for (const GPUSceneInstanceBuffer& b : getSceneChunkInstanceBuffers(ctx.scene)) stream.barrier(b.buffer, gpu::BarrierType::READ);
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
			gpu::BindlessHandle chunk_bounds;	// GPUSceneBounds[], the chunks of model batches (GPUScene, gpu_scene.h)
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
		ub.capacity = getSceneCapacity(ctx.scene);
		ub.bounds = stream.read(getSceneBounds(ctx.scene));
		ub.counter = stream.write(m_scene_cull_counter);
		ub.args = stream.write(m_scene_cull_args);
		ub.instances = stream.read(getSceneInstances(ctx.scene));
		ub.models = stream.read(ctx.model_table);
		ub.lod_models = stream.read(ctx.lod_table);
		ub.chunk_bounds = stream.read(getSceneChunkBounds(ctx.scene));
		ub.chunks = stream.read(getSceneChunkTable(ctx.scene));
		ub.chunk_slots = getSceneChunkSlotCount(ctx.scene);
		ub.tree_items = stream.write(m_scene_tree_items);
		ub.item_capacity = m_scene_work_items;
		ub.clear_occluded = ctx.clear_occluded ? 1 : 0;
		ub.occluded = ctx.clear_occluded ? stream.write(m_scene_occluded) : gpu::getRWBindlessHandle(m_scene_occluded);
		ub.selected = stream.write(m_scene_selected);
		if (!ctx.pass.has_filter && m_voxel_clusters) ub.voxel_clusters = stream.write(m_voxel_clusters);
		ub.chunk_items = stream.write(m_scene_chunk_items);
		ub.chunk_capacity = m_scene_chunk_capacity;
		ub.selected_capacity = m_scene_selected_capacity;
		ub.lod_k = clusterLodK(ctx);
		ub.is_ortho = ctx.cull_cp.projection.columns[3].w == 1.f ? 1 : 0;
		ub.cluster_data = stream.read(ctx.streamer.getDataBuffer());
		ub.scratch = stream.write(ctx.cluster_scratch);
		fillHZBUniforms(ctx, ub.hzb);
		if (ctx.pass.has_filter) {
			ub.filter = stream.read(ctx.pass.filter.buffer);
			ub.filter_offset = ctx.pass.filter.offset;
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
		stream.bindUniformBuffer(UniformBuffer::DRAWCALL, ub_slice.buffer, ub_slice.offset, sizeof(ub));
		stream.useProgram(m_scene_cull_shader->getProgram(sceneDefine("PASS0")));
		stream.dispatch(1, 1, 1);
		stream.uavBarrier();

		const u64 occlusion_define = ctx.clear_occluded ? sceneDefine("INSTANCE_OCCLUSION") : 0;
		stream.useProgram(m_scene_cull_shader->getProgram(occlusion_define | (ctx.pass.has_filter ? sceneDefine("FILTER") : 0)));
		stream.bindIndirectBuffer(m_scene_cull_args);
		stream.dispatchIndirect(ARGS_MODEL_INSTANCES);
		stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
		stream.uavBarrier();

		if (!ctx.pass.has_filter && getSceneChunkSlotCount(ctx.scene) > 0) {
			stream.useProgram(m_scene_cull_shader->getProgram(sceneDefine("CHUNK_CULL")));
			const u32 chunk_groups = (getSceneChunkSlotCount(ctx.scene) + 63) / 64;
			stream.dispatch(minimum(chunk_groups, 65535u), (chunk_groups + 65534) / 65535, 1);
			stream.uavBarrier();
		}
		if (!ctx.pass.has_filter && getSceneChunkInstanceBuffers(ctx.scene).length() > 0) {
			for (const GPUSceneInstanceBuffer& b : getSceneChunkInstanceBuffers(ctx.scene)) stream.barrier(b.buffer, gpu::BarrierType::READ);
			stream.barrier(m_scene_cull_args, gpu::BarrierType::WRITE);
			stream.useProgram(m_scene_cull_shader->getProgram(sceneDefine("CHUNK_INSTANCE_ARGS")));
			stream.dispatch(1, 1, 1);
			stream.uavBarrier();
			stream.useProgram(m_scene_cull_shader->getProgram(sceneDefine("CHUNK_INSTANCE_CULL") | occlusion_define));
			stream.bindIndirectBuffer(m_scene_cull_args);
			stream.dispatchIndirect(ARGS_CHUNK_INSTANCES);
			stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
			stream.uavBarrier();
		}

		stream.endProfileBlock();	// scene instance cull

		stream.beginProfileBlock(makeSceneScopeName(ctx, "cluster cull"), 0, false);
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
		cu.scratch = stream.write(ctx.cluster_scratch);
		const bool has_clusters = hasClusterModels(ctx.res);
		memcpy(cu.cam_p, ctx.cull_view.cam_p, sizeof(cu.cam_p));
		memcpy(cu.cam_frac, ctx.cull_view.cam_frac, sizeof(cu.cam_frac));
		cu.selected_capacity = m_scene_selected_capacity;
		cu.models = stream.read(ctx.model_table);
		cu.instances = stream.read(getSceneInstances(ctx.scene));
		cu.chunks = stream.read(getSceneChunkTable(ctx.scene));
		cu.selected = stream.write(m_scene_selected);
		if (!ctx.pass.has_filter && m_voxel_clusters) cu.voxel_clusters = stream.write(m_voxel_clusters);
		cu.occluded = ctx.post ? gpu::getRWBindlessHandle(m_scene_occluded) : (ctx.clear_occluded ? stream.write(m_scene_occluded) : gpu::getRWBindlessHandle(m_scene_occluded));
		cu.occluded_ro = ctx.post ? stream.read(m_scene_occluded) : gpu::getBindlessHandle(m_scene_occluded);
		cu.occluded_capacity = m_scene_selected_capacity;
		cu.bounds = stream.read(getSceneBounds(ctx.scene));
		cu.args = stream.write(m_scene_cull_args);
		cu.counts = stream.write(m_scene_cull_counter);
		cu.cluster_data = stream.read(ctx.streamer.getDataBuffer());
		const gpu::BufferHandle feedback = ctx.streamer.getFeedbackBuffer();
		if (feedback) {
			cu.feedback = stream.write(feedback);
			cu.feedback_capacity = ctx.streamer.getFeedbackCapacity();
		}

		fillHZBUniforms(ctx, cu.hzb);

		if (ctx.post) {
			const TransientSlice cu_slice = alloc(m_renderer.getUniformPool(), &cu, sizeof(cu));
			stream.bindUniformBuffer(UniformBuffer::DRAWCALL, cu_slice.buffer, cu_slice.offset, sizeof(cu));
			stream.useProgram(m_cluster_shader->getProgram(sceneDefine("POST_ARGS")));
			stream.dispatch(1, 1, 1);
			stream.uavBarrier();

			stream.bindIndirectBuffer(m_scene_cull_args);
			stream.useProgram(m_cluster_shader->getProgram(sceneDefine("POST_OCCLUDED")));
			stream.dispatchIndirect(ARGS_POST);
			stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
		}
		else {
			cu.items = stream.read(m_scene_tree_items);
			const TransientSlice cu_slice = alloc(m_renderer.getUniformPool(), &cu, sizeof(cu));
			stream.bindUniformBuffer(UniformBuffer::DRAWCALL, cu_slice.buffer, cu_slice.offset, sizeof(cu));
		}

		if (has_clusters) {
			if (ctx.post) stream.uavBarrier();
			const u64 hzb_define = ctx.clear_occluded ? sceneDefine("HZB_OCCLUSION") : (ctx.current_hzb ? sceneDefine("HZB_CURRENT") : 0);
			const u64 group_define = ctx.post ? sceneDefine("GROUP_CULL_POST") : (sceneDefine("GROUP_CULL") | hzb_define);
			const u64 leaf_define = ctx.post ? sceneDefine("LEAF_CULL_POST") : (sceneDefine("LEAF_CULL") | hzb_define);

			// the instance cull (or POST_OCCLUDED) appended the ranges of groups of the needed levels, a thread group tests the groups of a range
			stream.barrier(m_scene_cull_args, gpu::BarrierType::WRITE);
			stream.useProgram(m_cluster_shader->getProgram(sceneDefine("GROUP_ARGS")));
			stream.dispatch(1, 1, 1);
			stream.uavBarrier();
			stream.useProgram(m_cluster_shader->getProgram(group_define));
			stream.bindIndirectBuffer(m_scene_cull_args);
			if (!ctx.post) stream.beginProfileBlock(makeSceneScopeName(ctx, "group cull"), 0, false);
			stream.dispatchIndirect(ARGS_GROUPS);
			if (!ctx.post) stream.endProfileBlock();
			stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
			stream.uavBarrier();

			// the clusters of the visible groups, 1 thread each
			stream.barrier(m_scene_cull_args, gpu::BarrierType::WRITE);
			stream.useProgram(m_cluster_shader->getProgram(sceneDefine("LEAF_ARGS")));
			stream.dispatch(1, 1, 1);
			stream.uavBarrier();
			stream.useProgram(m_cluster_shader->getProgram(leaf_define));
			stream.bindIndirectBuffer(m_scene_cull_args);
			if (!ctx.post) stream.beginProfileBlock(makeSceneScopeName(ctx, "leaf cull"), 0, false);
			stream.dispatchIndirect(ARGS_LEAVES);
			if (!ctx.post) stream.endProfileBlock();
			stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
		}

		stream.uavBarrier();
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
		draw_ub.selected = stream.write(m_scene_selected);
		draw_ub.instances = stream.read(getSceneInstances(ctx.scene));
		draw_ub.chunks = stream.read(getSceneChunkTable(ctx.scene));
		draw_ub.cluster_data = stream.read(cluster_data);
		draw_ub.draw_cmd_capacity = m_scene_draw_cmd_slice;
		draw_ub.depth_bin_groups = !ctx.is_shadow ? ctx.draw_group_count : 0;
		draw_ub.scratch = stream.write(ctx.cluster_scratch);
		draw_ub.draw_commands = stream.write(m_scene_draw_commands);
		draw_ub.draw_cmd_first_slice = ctx.draw_cmd_first_slice;
		draw_ub.draw_cmd_slice_mask = m_scene_draw_cmd_slices - 1;
		draw_ub.counters = stream.write(m_scene_counters);
		draw_ub.commands = stream.write(m_scene_commands);
		draw_ub.models = stream.read(ctx.model_table);
		draw_ub.lod_meshes = stream.read(ctx.lod_mesh_table);
		draw_ub.group_count = getDrawGroups(ctx.res).length();
		draw_ub.group_base = stream.read(ctx.group_base.buffer);
		draw_ub.group_base_offset = ctx.group_base.offset;
		draw_ub.out = stream.write(m_scene_out);
		draw_ub.args = stream.write(m_scene_cull_args);
		draw_ub.material_sets = stream.read(ctx.set_table);
		draw_ub.lod_models = stream.read(ctx.lod_table);
		draw_ub.command_base = ctx.command_base;
		const GPUSceneFrameBones& frame_bones = getSceneFrameBones(ctx.scene);
		if (frame_bones.table && frame_bones.bones) {
			draw_ub.bone_table = stream.read(frame_bones.table);
			draw_ub.bone_table_offset = frame_bones.table_offset;
		}
		const TransientSlice draw_ub_slice = alloc(m_renderer.getUniformPool(), &draw_ub, sizeof(draw_ub));

		auto program = [&](const char* name) { return m_scene_variants_shader->getProgram(sceneDefine(name)); };
		stream.beginProfileBlock(makeSceneScopeName(ctx, "scene variants"), 0, false);
		stream.bindUniformBuffer(UniformBuffer::DRAWCALL, draw_ub_slice.buffer, draw_ub_slice.offset, sizeof(draw_ub));

		stream.useProgram(program("CLEAR"));
		stream.dispatch(1, 1, 1);	// also the dispatch args of COUNT and SCATTER
		stream.uavBarrier();

		stream.useProgram(program("COUNT"));
		stream.bindIndirectBuffer(m_scene_cull_args);
		stream.dispatchIndirect(ARGS_BIN);
		stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
		stream.uavBarrier();

		stream.useProgram(program("SCAN"));
		stream.dispatch((draw_ub.group_count + 63) / 64, 1, 1);	// a thread for each draw group, GROUP_SIZE of scene_variants.hlsl
		stream.uavBarrier();

		stream.useProgram(program("SCATTER"));
		stream.bindIndirectBuffer(m_scene_cull_args);
		stream.dispatchIndirect(ARGS_BIN);
		stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
		stream.uavBarrier();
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
		vertex_buffer_binding.binding = { stream.read(cluster_data).value, stream.read(m_scene_out).value, 0, 0 };
		vertex_buffer_binding.scene_instances = stream.read(getSceneInstances(ctx.scene)).value;
		vertex_buffer_binding.scene_chunks = stream.read(getSceneChunkTable(ctx.scene)).value;
		vertex_buffer_binding.frame = m_renderer.frameNumber();
		memcpy(vertex_buffer_binding.cam_p, ctx.scene_view.cam_p, sizeof(vertex_buffer_binding.cam_p));
		memcpy(vertex_buffer_binding.cam_frac, ctx.scene_view.cam_frac, sizeof(vertex_buffer_binding.cam_frac));
		for (const GPUSceneInstanceBuffer& b : getSceneChunkInstanceBuffers(ctx.scene)) stream.barrier(b.buffer, gpu::BarrierType::READ);
		if (frame_bones.bones) stream.barrier(frame_bones.bones, gpu::BarrierType::READ);

		const u32* group_bases = (const u32*)ctx.group_base.ptr;
		UniformPool& uniform_pool = m_renderer.getUniformPool();
		for (u32 g = 0, c = getDrawGroups(ctx.res).length(); g < c; ++g) {
			if (group_bases[g] == 0xffFFffFF) continue;
			const GPUDrawGroup& group = getDrawGroups(ctx.res)[g];
			const u64 define_mask = group.define_mask | ctx.pass.define_mask;
			const gpu::StateFlags state = group.state | ctx.pass.state;
			const u32 view_group_idx = group_bases[g] & 0x7fffFFffu;
			const u32 count_offset = ctx.command_base + view_group_idx * 4;
			const u32 cmd_slice = (ctx.draw_cmd_first_slice + view_group_idx) & (m_scene_draw_cmd_slices - 1);
			const u32 cmd_byte_offset = cmd_slice * m_scene_draw_cmd_slice * 24;

			const bool skinned = group.lod && (group.define_mask & (1ull << m_skinned_define_idx)) != 0;
			const u64 extra_defines = group.lod ? (skinned ? (indirect_define | pooled_define) : lod_mesh_define) : mesh_instance_define;
			const gpu::ProgramHandle prog = group.shader->getProgram(state, group.primitive_type, define_mask | extra_defines, group.semantics_defines);
			SceneVertexBufferBinding binding = vertex_buffer_binding;
			if (group.lod) binding.binding.bones_buffer = frame_bones.bones ? gpu::getBindlessHandle(frame_bones.bones).value : 0;
			const TransientSlice layout_ub = alloc(uniform_pool, &binding, sizeof(binding));

			stream.useProgram(prog);
			stream.bindIndexBuffer(cluster_data);
			stream.bindUniformBuffer(UniformBuffer::VERTEX_BUFFER, layout_ub.buffer, layout_ub.offset, layout_ub.size);
			stream.bindIndirectBuffer(m_scene_draw_commands);
			stream.drawIndirectCount(group.index_type, cmd_byte_offset, m_scene_commands, count_offset, m_scene_draw_cmd_slice);
			stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
			stream.bindIndexBuffer(gpu::INVALID_BUFFER);
		}
	}

	void expandAndDrawVoxels(const SceneCullContext& ctx, const ClusterViewUniforms& cu) {
		if (ctx.pass.has_filter || !m_voxel_bricks || !m_voxel_bricks_shader->isReady() || !m_voxel_shader->isReady()) return;
		const u64 voxel_pass_defines = sceneDefine("DEPTH") | sceneDefine("DEFERRED");
		if (ctx.pass.layer != m_renderer.getLayerIdx("default") || (ctx.pass.define_mask & voxel_pass_defines) == 0) return;

		DrawStream& stream = ctx.stream;
		const gpu::BufferHandle cluster_data = ctx.streamer.getDataBuffer();
		UniformPool& uniform_pool = m_renderer.getUniformPool();

		VoxelBrickUniforms brick_ub;
		memset(&brick_ub, 0, sizeof(brick_ub));
		memcpy(brick_ub.planes, cu.planes, sizeof(brick_ub.planes));
		brick_ub.hzb = cu.hzb;
		brick_ub.occluded = stream.write(m_voxel_occluded);
		brick_ub.occluded_capacity = m_voxel_occluded_capacity;
		memcpy(brick_ub.cam_p, ctx.cull_view.cam_p, sizeof(brick_ub.cam_p));
		memcpy(brick_ub.cam_frac, ctx.cull_view.cam_frac, sizeof(brick_ub.cam_frac));
		brick_ub.instances = stream.read(getSceneInstances(ctx.scene));
		brick_ub.chunks = stream.read(getSceneChunkTable(ctx.scene));
		brick_ub.selected_capacity = m_scene_selected_capacity;
		brick_ub.brick_capacity = m_voxel_brick_capacity;
		brick_ub.view_slot = ctx.view_slot;
		brick_ub.selected = stream.read(m_voxel_clusters);
		brick_ub.models = stream.read(ctx.model_table);
		brick_ub.cluster_data = stream.read(cluster_data);
		brick_ub.bricks = stream.write(m_voxel_bricks);
		brick_ub.counters = stream.write(m_voxel_counters);
		brick_ub.args = stream.write(m_voxel_args);
		brick_ub.quads = stream.write(m_voxel_quads);
		setMatrixRows(ctx.view_cp.projection * ctx.view_cp.view, brick_ub.draw_vp);
		brick_ub.draw_delta = Vec4(ctx.frozen ? Vec3(m_cluster_frozen_cp.pos - ctx.view_cp.pos) : Vec3(0, 0, 0), ctx.view_cp.projection.columns[3].w == 1.f ? 1.f : 0.f);
		const TransientSlice brick_ub_slice = alloc(uniform_pool, &brick_ub, sizeof(brick_ub));

		static const bool voxel_stats = CommandLineParser::isOn("-voxel_stats");
		auto brick_program = [&](const char* name) { return m_voxel_bricks_shader->getProgram(sceneDefine(name) | (voxel_stats ? sceneDefine("VOXEL_STATS") : 0)); };
		stream.beginProfileBlock(makeSceneScopeName(ctx, "voxel bricks"), 0, false);
		for (const GPUSceneInstanceBuffer& b : getSceneChunkInstanceBuffers(ctx.scene)) stream.barrier(b.buffer, gpu::BarrierType::READ);
		if (cu.hzb.mode == 1) stream.barrier(ctx.pass.hzb.prev, gpu::BarrierType::READ);
		if (cu.hzb.mode == 2) stream.barrier(ctx.pass.hzb.cur, gpu::BarrierType::READ);
		stream.bindUniformBuffer(UniformBuffer::DRAWCALL, brick_ub_slice.buffer, brick_ub_slice.offset, sizeof(brick_ub));

		stream.useProgram(brick_program("CLEAR"));
		stream.dispatch(1, 1, 1);
		stream.uavBarrier();

		stream.beginProfileBlock(makeSceneScopeName(ctx, "voxel expand"), 0, false);
		stream.useProgram(brick_program("EXPAND"));
		stream.bindIndirectBuffer(m_voxel_args);
		stream.dispatchIndirect(VOXEL_ARGS_EXPAND);
		stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
		stream.uavBarrier();
		stream.endProfileBlock();	// voxel expand
		if (ctx.post) {
			stream.beginProfileBlock(makeSceneScopeName(ctx, "voxel retest"), 0, false);
			stream.useProgram(brick_program("RETEST"));
			stream.bindIndirectBuffer(m_voxel_args);
			stream.dispatchIndirect(VOXEL_ARGS_RETEST);
			stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
			stream.uavBarrier();
			stream.endProfileBlock();	// voxel retest
		}
		if (cu.hzb.mode == 1) stream.barrier(m_voxel_args, gpu::BarrierType::WRITE);
		stream.useProgram(brick_program("ARGS"));
		stream.dispatch(1, 1, 1);
		stream.uavBarrier();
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
		voxel_ub.bricks = stream.read(m_voxel_bricks);
		voxel_ub.quads = stream.read(m_voxel_quads);
		voxel_ub.cluster_data = stream.read(cluster_data);
		voxel_ub.instances = stream.read(getSceneInstances(ctx.scene));
		voxel_ub.chunks = stream.read(getSceneChunkTable(ctx.scene));
		memcpy(voxel_ub.cam_p, ctx.scene_view.cam_p, sizeof(voxel_ub.cam_p));
		memcpy(voxel_ub.cam_frac, ctx.scene_view.cam_frac, sizeof(voxel_ub.cam_frac));
		const TransientSlice voxel_ub_slice = alloc(uniform_pool, &voxel_ub, sizeof(voxel_ub));

		u64 voxel_debug_define = 0;
		if (m_debug_show == DebugShow::MESH_CLUSTERS) voxel_debug_define = sceneDefine("CLUSTER_DEBUG");
		if (m_debug_show == DebugShow::MESH_TRIANGLES) voxel_debug_define = sceneDefine("CLUSTER_DEBUG") | sceneDefine("CLUSTER_DEBUG_TRIANGLES");
		if (m_debug_show == DebugShow::VOXEL_BRICKS) voxel_debug_define = sceneDefine("CLUSTER_DEBUG") | sceneDefine("VOXEL_DEBUG_BRICKS");

		const u64 voxel_defines = ctx.pass.define_mask | voxel_debug_define | (ctx.is_shadow && m_voxel_solid_shadow_depth ? sceneDefine("SOLID_DEPTH") : 0);
		stream.beginProfileBlock(makeSceneScopeName(ctx, "voxel draw"), 0, false);
		stream.useProgram(m_voxel_shader->getProgram(ctx.pass.state | gpu::StateFlags::CULL_BACK, gpu::PrimitiveType::TRIANGLES, voxel_defines, ""));
		stream.bindIndexBuffer(m_voxel_quad_ib);
		stream.bindUniformBuffer(UniformBuffer::DRAWCALL, voxel_ub_slice.buffer, voxel_ub_slice.offset, sizeof(voxel_ub));
		for (const GPUSceneInstanceBuffer& b : getSceneChunkInstanceBuffers(ctx.scene)) stream.barrier(b.buffer, gpu::BarrierType::READ);
		stream.bindIndirectBuffer(m_voxel_counters);
		stream.drawIndirect(gpu::DataType::U16, view_counters_at + 16, 1);
		stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
		stream.bindIndexBuffer(gpu::INVALID_BUFFER);
		stream.endProfileBlock();	// voxel draw
	}

	// Culls the instances of the GPU scene for a pass, selects their clusters and sorts them into variants on the GPU, and records the draws of the matching groups.
	void runGPUSceneCulling(DrawStream& stream, const ScenePassDesc& pass) {
		PROFILE_FUNCTION();
		GPUScene& scene = m_module->getGPUScene();
		const GPUSceneRegistry& res = getSceneRegistry(scene);
		ClusterStreamer& streamer = m_renderer.getClusterStreamer();
		if (pass.post && (pass.hzb.mode != OcclusionMode::TWO_PASS || !pass.hzb.valid)) return;
		if (m_cluster_shader->isFailure() && !m_cluster_shader_failure_logged) {
			m_cluster_shader_failure_logged = true;
			logError("Cluster shader cluster_cull.hlsl failed to load, models with clusters are not drawn");
		}
		if (!m_scene_cull_shader->isReady() || !m_scene_variants_shader->isReady() || !m_cluster_shader->isReady()) return;
		if (!m_scene_cull_counter || !m_scene_cull_args || !isGPUSceneUploaded(scene)) return;

		const gpu::BufferHandle model_table = getClusterModelTable(res);
		const gpu::BufferHandle lod_table = getLodModelTable(res);
		const gpu::BufferHandle lod_mesh_table = getLodMeshTable(res);
		const gpu::BufferHandle set_table = getSetTable(res);
		if (!model_table || !lod_table || !lod_mesh_table || !set_table) return;
		if (!m_scene_tree_items || !m_scene_chunk_items || !m_scene_selected || !m_scene_occluded || !m_scene_counters || !m_scene_commands || !m_scene_draw_commands || !m_scene_out) return;

		const gpu::BufferHandle cluster_scratch = streamer.getScratchBuffer();
		if (!cluster_scratch) return;

		// Says which draw groups of the scene this pass draws (those matching pass.layer, or all active groups when pass.layer == 0xff) and assigns each a sequential index
		// (used as its command count index, command slice offset, and depth bin group index). Bit 31 is set for cluster groups (!group.lod).
		const u32 group_count = getDrawGroups(res).length();
		if (group_count == 0) return;
		const TransientSlice group_base = alloc(m_renderer.getTransientPool(), group_count * sizeof(u32));
		u32* group_base_ptr = (u32*)group_base.ptr;
		u32 draw_group_count = 0;
		for (u32 g = 0; g < group_count; ++g) {
			const GPUDrawGroup& group = getDrawGroups(res)[g];
			if (group.refs == 0 || (pass.layer != 0xff && group.layer != pass.layer)) {
				group_base_ptr[g] = 0xffFFffFF;
				continue;
			}
			u32 info = draw_group_count++;
			if (!group.lod) info |= 0x80000000u;
			group_base_ptr[g] = info;
		}
		if (draw_group_count == 0) return;

		const u32 view_slot = m_scene_view_count++;
		if (view_slot >= SCENE_VIEWS) {
			static bool reported = false;
			if (!reported) logError("GPU scene: more than ", (u32)SCENE_VIEWS, " views in a frame, the model instances of the GPU scene are not drawn in the others");
			reported = true;
			return;
		}
		if (draw_group_count > m_scene_draw_cmd_slices) {
			u32 slices = m_scene_draw_cmd_slices;
			while (slices < draw_group_count) slices *= 2;
			m_renderer.getEndFrameDrawStream().destroy(m_scene_draw_commands);
			const Renderer::MemRef draw_cmds_mem = { slices * m_scene_draw_cmd_slice * 24, nullptr, false };
			m_scene_draw_commands = m_renderer.createBuffer(draw_cmds_mem, gpu::BufferFlags::SHADER_BUFFER, "gpu scene draw commands");
			m_scene_draw_cmd_slices = slices;
			m_scene_draw_cmd_cursor = 0;
		}
		const u32 draw_cmd_first_slice = m_scene_draw_cmd_cursor;
		m_scene_draw_cmd_cursor += draw_group_count;

		const CameraParams& view_cp = pass.cp;
		const bool frozen = !pass.has_filter && !view_cp.is_shadow && m_cluster_frozen;
		const CameraParams& cull_cp = frozen ? m_cluster_frozen_cp : view_cp;
		const GPUSceneView scene_view = makeGPUSceneView(view_cp.pos);
		const bool two_pass_hzb = pass.hzb.mode == OcclusionMode::TWO_PASS && pass.hzb.valid && pass.hzb.prev && pass.hzb.cur;
		const bool current_hzb = !pass.post && pass.hzb.mode == OcclusionMode::CURRENT_HZB && pass.hzb.valid && pass.hzb.cur;
		const SceneCullContext ctx = {
			stream,
			pass,
			scene,
			res,
			streamer,
			view_cp,
			cull_cp,
			scene_view,
			frozen ? makeGPUSceneView(cull_cp.pos) : scene_view,
			model_table,
			lod_table,
			lod_mesh_table,
			set_table,
			cluster_scratch,
			group_base,
			draw_group_count,
			draw_cmd_first_slice,
			(u32)view_slot,
			(u32)view_slot * GPUSceneConst::MAX_DRAW_GROUPS * 4,
			pass.post,
			frozen,
			view_cp.is_shadow,
			current_hzb,
			two_pass_hzb && !pass.post && !view_cp.is_shadow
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

	void renderDecals(const CameraParams& cp, gpu::StateFlags render_state) override {
		PROFILE_FUNCTION();
		const GPUDecals& decals = m_module->getGPUDecals();
		if (decals.data.count == 0 || decals.groups.empty() || !decals.data.buffer || !m_decal_cull_shader->isReady()) return;

		const u32 group_count = decals.groups.size();
		const u32 slot_count = group_count * 2;
		const u32 cmds_bytes = (slot_count * 24u + 15u) & ~15u;
		const u32 out_bytes = (decals.total_out_bytes + 15u) & ~15u;
		if (m_decal_commands.capacity < cmds_bytes) {
			if (m_decal_commands.buffer) m_renderer.getEndFrameDrawStream().destroy(m_decal_commands.buffer);
			const u32 cap = maximum(cmds_bytes, m_decal_commands.capacity * 2);
			m_decal_commands.buffer = m_renderer.createBuffer({ cap, nullptr, false }, gpu::BufferFlags::SHADER_BUFFER, "decal_commands");
			m_decal_commands.capacity = cap;
		}
		if (m_decal_out.capacity < out_bytes) {
			if (m_decal_out.buffer) m_renderer.getEndFrameDrawStream().destroy(m_decal_out.buffer);
			const u32 cap = maximum(out_bytes, m_decal_out.capacity * 2);
			m_decal_out.buffer = m_renderer.createBuffer({ cap, nullptr, false }, gpu::BufferFlags::SHADER_BUFFER, "decal_instances");
			m_decal_out.capacity = cap;
		}

		const HZBState hzb = snapshotHZB(cp, OcclusionMode::CURRENT_HZB);
		const TransientSlice offsets_slice = alloc(m_renderer.getTransientPool(), slot_count * sizeof(u32));
		u32* offsets = (u32*)offsets_slice.ptr;
		for (u32 g = 0; g < group_count; ++g) {
			offsets[g * 2 + 0] = decals.groups[g].out_offset0;
			offsets[g * 2 + 1] = decals.groups[g].out_offset1;
		}

		DrawStream& stream = m_renderer.getDrawStream();
		beginBlock("decals");
		{
			const CameraParams& cull_cp = !cp.is_shadow && m_cluster_frozen ? m_cluster_frozen_cp : cp;
			const GPUSceneView view = makeGPUSceneView(cp.pos);

			struct DecalCullUniforms {
				Vec4 planes[6];
				i32 cam_p[3];
				u32 decal_count;
				float cam_frac[3];
				u32 slot_count;
				gpu::BindlessHandle decals;
				gpu::BindlessHandle out_offsets;
				u32 out_offsets_byte_offset;
				gpu::RWBindlessHandle commands;
				gpu::RWBindlessHandle out_buf;
				float cull_offset[3];
				HZBUniforms hzb;
			};
			static_assert(sizeof(DecalCullUniforms) == 336);

			DecalCullUniforms ub = {};
			toPlanes(cull_cp, Span(ub.planes));
			memcpy(ub.cam_p, view.cam_p, sizeof(ub.cam_p));
			memcpy(ub.cam_frac, view.cam_frac, sizeof(ub.cam_frac));
			const Vec3 cull_offset = Vec3(cp.pos - cull_cp.pos);
			ub.cull_offset[0] = cull_offset.x;
			ub.cull_offset[1] = cull_offset.y;
			ub.cull_offset[2] = cull_offset.z;
			ub.decal_count = decals.data.count;
			ub.slot_count = slot_count;
			ub.decals = stream.read(decals.data.buffer);
			ub.out_offsets = stream.read(offsets_slice.buffer);
			ub.out_offsets_byte_offset = offsets_slice.offset;
			ub.commands = stream.write(m_decal_commands.buffer);
			ub.out_buf = stream.write(m_decal_out.buffer);
			if (hzb.valid && hzb.cur) {
				ub.hzb.mode = 2;
				setMatrixRows(cull_cp.projection * cull_cp.view, ub.hzb.cur_vp);
				ub.hzb.cur = stream.read(hzb.cur);
				ub.hzb.mips = hzb.mips;
				ub.hzb.size[0] = (float)hzb.size.x;
				ub.hzb.size[1] = (float)hzb.size.y;
			}

			const TransientSlice ub_slice = alloc(m_renderer.getUniformPool(), &ub, sizeof(ub));
			stream.bindUniformBuffer(UniformBuffer::DRAWCALL2, ub_slice.buffer, ub_slice.offset, sizeof(ub));

			stream.useProgram(m_decal_cull_shader->getProgram(sceneDefine("CLEAR")));
			stream.dispatch((slot_count + 63) / 64, 1, 1);
			stream.uavBarrier();

			stream.useProgram(m_decal_cull_shader->getProgram(0));
			stream.dispatch((decals.data.count + 63) / 64, 1, 1);
			stream.barrier(m_decal_out.buffer, gpu::BarrierType::READ);

			stream.bindIndexBuffer(m_cube_ib);
			stream.bindIndirectBuffer(m_decal_commands.buffer);

			for (u32 g = 0; g < group_count; ++g) {
				const GPUDecalGroup& group = decals.groups[g];
				const gpu::StateFlags base_state = group.render_states | render_state;

				const gpu::StateFlags state_back = (base_state & ~gpu::StateFlags::CULL_FRONT) | gpu::StateFlags::CULL_BACK;
				stream.useProgram(group.shader->getProgram(state_back, gpu::PrimitiveType::TRIANGLES, group.define_mask, m_cube_pulling_defines));
				bindPulledBuffers(stream, m_cube_vb, m_decal_out.buffer, group.out_offset0);
				stream.drawIndirect(gpu::DataType::U16, (g * 2 + 0) * 24, 1);

				const gpu::StateFlags state_front = (base_state & ~gpu::StateFlags::DEPTH_FUNCTION & ~gpu::StateFlags::CULL_BACK) | gpu::StateFlags::CULL_FRONT;
				stream.useProgram(group.shader->getProgram(state_front, gpu::PrimitiveType::TRIANGLES, group.define_mask, m_cube_pulling_defines));
				bindPulledBuffers(stream, m_cube_vb, m_decal_out.buffer, group.out_offset1);
				stream.drawIndirect(gpu::DataType::U16, (g * 2 + 1) * 24, 1);
			}

			stream.bindIndirectBuffer(gpu::INVALID_BUFFER);
		}
		endBlock();
	}

	static float computeShadowPriority(float fov, float light_radius, const DVec3& light_pos, const DVec3& cam_pos) {
		float lr3 = light_radius * light_radius * light_radius;
		return float(fov * lr3 / length(cam_pos - light_pos));
	};

	ClusterData prepareLightsAndProbes() override {
		PROFILE_FUNCTION();
		const CameraParams cp = getMainCamera();
		ASSERT(cp.frustum.xs[0] == cp.frustum.xs[0]);
		ASSERT(cp.pos.x == cp.pos.x);

		const GPULightsAndProbes& gpu_lp = m_module->getGPULightsAndProbes();
		const DVec3 cam_pos = cp.pos;
		const World& world = m_module->getWorld();

		AtlasSorter atlas_sorter;
		for (const GPUShadowLight& sl : gpu_lp.shadow_lights) {
			const PointLight& pl = m_module->getPointLights()[sl.entity];
			const DVec3 light_pos = world.getPosition(sl.entity);
			if (!cp.frustum.intersectsSphere(light_pos, pl.range)) continue;
			atlas_sorter.push(sl.light_index, computeShadowPriority(pl.fov, pl.range, light_pos, cam_pos), sl.entity);
		}

		// release every slot whose light is not ranked into the same group this frame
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

		if (!m_shadow_atlas.texture && atlas_sorter.count > 0) {
			m_shadow_atlas.texture = m_renderer.createTexture(ShadowAtlas::SIZE, ShadowAtlas::SIZE, 1, gpu::TextureFormat::D32, gpu::TextureFlags::NO_MIPS | gpu::TextureFlags::COMPUTE_WRITE, Renderer::MemRef(), "shadow_atlas");
		}

		DrawStream& stream = m_renderer.getDrawStream();
		m_global_state.light_atlas_indices_bindless = gpu::INVALID_BINDLESS_HANDLE;
		m_global_state.light_atlas_indices_offset = 0;

		Matrix shadow_atlas_matrices[128];
		if (atlas_sorter.count > 0 && gpu_lp.lights.count > 0) {
			const TransientSlice atlas_idx_slice = alloc(m_renderer.getTransientPool(), gpu_lp.lights.count * sizeof(i32));
			i32* atlas_indices = (i32*)atlas_idx_slice.ptr;
			memset(atlas_indices, 0xff, gpu_lp.lights.count * sizeof(i32)); // -1

			for (u32 i = 0; i < atlas_sorter.count && i < ShadowAtlas::SLOTS; ++i) {
				const EntityRef e = atlas_sorter.lights[i].entity;
				const PointLight& pl = m_module->getPointLights()[e];
				auto iter = m_shadow_atlas.map.find(e);
				u32 atlas_idx = iter.isValid() ? iter.value() : 0xffFFffFF;
				if (atlas_idx == 0xffFFffFF) {
					atlas_idx = m_shadow_atlas.add(ShadowAtlas::getGroup(i), e);
					if (atlas_idx == 0xffFFffFF) continue;
					if (!bakeShadow(pl, atlas_idx)) {
						m_shadow_atlas.remove(e);
						continue;
					}
				}
				else if (pl.flags & PointLight::DYNAMIC) {
					if (!bakeShadow(pl, atlas_idx)) continue;
				}
				atlas_indices[atlas_sorter.lights[i].idx] = (i32)atlas_idx;
				shadow_atlas_matrices[atlas_idx] = getShadowMatrix(pl, atlas_idx);
			}
			m_global_state.light_atlas_indices_bindless = stream.read(atlas_idx_slice.buffer);
			m_global_state.light_atlas_indices_offset = atlas_idx_slice.offset;
		}

		UniformPool& uniform_pool = m_renderer.getUniformPool();
		const TransientSlice shadow_matrices_ub = alloc(uniform_pool, &shadow_atlas_matrices, sizeof(shadow_atlas_matrices));
		stream.bindUniformBuffer(UniformBuffer::SHADOW, shadow_matrices_ub.buffer, shadow_matrices_ub.offset, shadow_matrices_ub.size);

		ClusterData res;
		for (u32 i = 0; i < 8; ++i) res.frustum_points[i] = Vec4(cp.frustum.points[i], 0);
		res.cam_dir = Vec4(normalize(cross(cp.frustum.points[2] - cp.frustum.points[0], cp.frustum.points[1] - cp.frustum.points[0])), 0);
		res.lights_count = gpu_lp.lights.count;
		res.env_probes_count = gpu_lp.env_probes.count;
		res.refl_probes_count = gpu_lp.refl_probes.count;
		res.lights_buf = gpu_lp.lights.count ? stream.read(gpu_lp.lights.buffer) : gpu::INVALID_BINDLESS_HANDLE;
		res.env_probes_buf = gpu_lp.env_probes.count ? stream.read(gpu_lp.env_probes.buffer) : gpu::INVALID_BINDLESS_HANDLE;
		res.refl_probes_buf = gpu_lp.refl_probes.count ? stream.read(gpu_lp.refl_probes.buffer) : gpu::INVALID_BINDLESS_HANDLE;

		m_global_state.lights_bindless = res.lights_buf;
		m_global_state.env_probes_bindless = res.env_probes_buf;
		m_global_state.refl_probes_bindless = res.refl_probes_buf;
		m_global_state.clusters_bindless = gpu::INVALID_BINDLESS_HANDLE;
		m_global_state.cluster_map_bindless = gpu::INVALID_BINDLESS_HANDLE;
		return res;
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
	RenderModule* m_module;
	Draw2D m_draw2d;
	Shader* m_blit_shader = nullptr;
	Shader* m_draw2d_shader = nullptr;
	Shader* m_hzb_shader = nullptr;									// the pyramid of depths of the occlusion culling, see buildHZB

	// Occlusion culling of the main view in two passes (see renderScene with OcclusionMode::TWO_PASS). Two pyramids of depths: m_hzb[m_hzb_prev] was made by the frame before (at the end of its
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
	PostCullState m_post_cull;
	Viewport m_viewport;
	bool m_is_pixel_jitter_enabled = false;
	Viewport m_prev_viewport;
	IVec2 m_display_size;
	float m_render_to_display_scale = 1;
	float m_indirect_light_multiplier = 1;
	bool m_first_set_viewport = true;
	RenderBufferHandle m_output = INVALID_RENDERBUFFER;
	Shader* m_debug_shape_shader;
	Shader* m_cluster_shader;
	Shader* m_scene_variants_shader;									// sorts the selected clusters and meshes into variants of draws, see scene_variants.hlsl
	Shader* m_scene_cull_shader;									// counts the slots of the GPU scene inside a frustum, see runGPUSceneCulling
	gpu::BufferHandle m_scene_cull_counter = gpu::INVALID_BUFFER;
	gpu::BufferHandle m_scene_cull_args = gpu::INVALID_BUFFER;
	gpu::BufferHandle m_scene_tree_items = gpu::INVALID_BUFFER;		// work items of clusters generated by the culling of instances, see scene_cull.hlsl
	gpu::BufferHandle m_scene_chunk_items = gpu::INVALID_BUFFER;	// visible chunks of instanced models, 64 instances for each item, see scene_cull.hlsl
	u32 m_scene_chunk_capacity = 0;
	gpu::BufferHandle m_scene_counters = gpu::INVALID_BUFFER;			// counters of the draw groups, see scene_variants.hlsl
	gpu::BufferHandle m_scene_commands = gpu::INVALID_BUFFER;			// draw count for each draw group of a view
	gpu::BufferHandle m_scene_draw_commands = gpu::INVALID_BUFFER;		// DrawIndexedIndirect commands for all draw groups (written directly by SCATTER)
	u32 m_scene_draw_cmd_slice = 0;
	u32 m_scene_draw_cmd_slices = SCENE_DRAW_CMD_SLICES;
	gpu::BufferHandle m_scene_out = gpu::INVALID_BUFFER;			// instance data of the draws
	u32 m_scene_work_items = 0;										// capacities of the buffers of the GPU scene, set when they are created
	u32 m_scene_selected_capacity = 0;
	u32 m_scene_draw_slots = 0;
	gpu::BufferHandle m_scene_selected = gpu::INVALID_BUFFER;		// clusters selected from the work items: three counters, then 16 bytes each (slot, mesh, cluster)
	gpu::BufferHandle m_scene_occluded = gpu::INVALID_BUFFER;		// clusters hidden by pass 1 HZB, re-tested in pass 2 (POST_OCCLUDED)
	u32 m_scene_view_count = 0;										// views drawn from the GPU scene in this frame
	u32 m_scene_draw_cmd_cursor = 0;								// draw command slices allocated in this frame
	Shader* m_voxel_bricks_shader;									// expands the selected voxel clusters to bricks, see voxel_bricks.hlsl
	Shader* m_voxel_shader;											// draws the bricks, see voxels.hlsl
	Shader* m_decal_cull_shader;									// culls and compacts decals on GPU, see decal_cull.hlsl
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
	os::Timer m_timer;

	// buffers of the clusters of the GPU scene, see runGPUSceneCulling
	enum : u32 {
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
		SCENE_DRAW_CMD_SLICES = 32,					// ring of per-draw-group slices in m_scene_draw_commands (power of two)
		SCENE_DRAW_CMD_SLICE = 1 << 17,				// 128K DrawIndexedIndirect commands per slice
		SCENE_DRAW_CMD_SLICE_SMALL = 1 << 13,		// 8K for previews and small pipelines
	};
	bool m_cluster_shader_failure_logged = false;
	bool m_cluster_frozen = false;									// the camera that chooses the clusters is m_cluster_frozen_cp, see m_cluster_freeze_camera
	CameraParams m_cluster_frozen_cp;
	float m_cluster_frozen_height = 1.f;
	const char* m_cube_pulling_defines = "";
	gpu::BufferHandle m_cube_vb;
	gpu::BufferHandle m_cube_ib;
	ShadowAtlas m_shadow_atlas;
	HashMap<u32, void*> m_instance_data;
	u8 m_mesh_instance_define_idx;
	u8 m_skinned_define_idx;
	u8 m_mesh_particle_define_idx;

	struct {
		gpu::BufferHandle buffer = gpu::INVALID_BUFFER;
		u32 capacity = 0;
	} m_decal_out, m_decal_commands;
	Viewport m_shadow_camera_viewports[4];
	GlobalState m_global_state;
};


UniquePtr<Pipeline> Pipeline::create(Renderer& renderer, PipelineType type)
{
	return UniquePtr<PipelineImpl>::create(renderer.getAllocator(), renderer, type, renderer.getAllocator());
}


} // namespace Lumix

