#pragma once

#include "engine/lumix.h"

#include "core/color.h"
#include "core/array.h"
#include "core/geometry.h"
#include "core/hash_map.h"
#include "core/math.h"
#include "core/stream.h"

#include "engine/plugin.h"
#include "gpu/gpu.h"
#include "gpu_scene.h"
#include "vertex_decl.h"


//@ module RenderModule renderer "Render"
//@ include "core/geometry.h"
//@ include "renderer/model.h"
namespace Lumix
{


struct AABB;
struct Engine;
struct Frustum;
struct IAllocator;
struct Material;
struct Mesh;
struct MeshMaterial;
struct MeshOverride;
struct Model;
struct Path;
struct Pose;
struct RayCastModelHit;
struct Renderer;
struct Shader;
struct ShiftedFrustum;
struct Terrain;
struct Texture;
struct World;
template <typename T> struct Array;
template <typename T> struct Delegate;
template <typename T, typename T2> struct AssociativeArray;
enum class GrassRotationMode : i32;

struct ProceduralGeometry {
	ProceduralGeometry(IAllocator& allocator) 
		: vertex_data(allocator)
		, index_data(allocator)
	{}

	Material* material = nullptr;
	OutputMemoryStream vertex_data;
	OutputMemoryStream index_data;
	VertexDecl vertex_decl;
	gpu::PrimitiveType primitive_type = gpu::PrimitiveType::TRIANGLES;
	gpu::DataType index_type;
	gpu::BufferHandle vertex_buffer = gpu::INVALID_BUFFER;
	gpu::BufferHandle index_buffer = gpu::INVALID_BUFFER;
	AABB aabb;
	
	u32 getVertexCount() const;
	u32 getIndexCount() const;
};

//@ component_struct icon ICON_FA_CAMERA
struct Camera {
	EntityRef entity;
	float fov;									//@ property radians
	float near;									//@ property min 0
	float far;									//@ property min 0
	bool is_ortho;								//@ property label "Orthographic"
	float ortho_size;							//@ property min 0
	
	float screen_width;
	float screen_height;
	
	float film_grain_intensity = 0;				//@ property min 0
	
	bool dof_enabled = false;					//@ property
	float dof_distance = 10;					//@ property min 0
	float dof_range = 20;						//@ property min 0
	float dof_max_blur_size = 10;				//@ property min 0
	float dof_sharp_range = 0;					//@ property min 0

	bool bloom_enabled = false;					//@ property
	bool bloom_tonemap_enabled = false;			//@ property
	float bloom_accomodation_speed = 1;			//@ property
	float bloom_avg_bloom_multiplier = 16.0f;	//@ property
	float bloom_exposure = 1;					//@ property
};
//@ end

//@ component_struct
struct Decal {
	Material* material = nullptr;
	EntityRef entity;
	float radius;
	Vec3 half_extents;
	Vec2 uv_scale;		//@ property min 0
};
//@ end

struct CurveDecal {
	Material* material = nullptr;
	float radius;
	EntityRef entity;
	Vec3 half_extents;
	Vec2 uv_scale;
	Vec2 bezier_p0;
	Vec2 bezier_p2;
};

struct GPUDecalGroup {
	Shader* shader = nullptr;
	gpu::StateFlags render_states = gpu::StateFlags::NONE;
	u64 define_mask = 0;
	bool is_curve = false;
	u32 out_offset0 = 0;	// byte offset in output buffer for non-intersecting (CULL_BACK)
	u32 out_offset1 = 0;	// byte offset in output buffer for near-plane intersecting (CULL_FRONT)
};

struct GPUArrayBuffer {
	gpu::BufferHandle buffer = gpu::INVALID_BUFFER;
	u32 capacity = 0;
	u32 count = 0;
};

struct GPUDecals {
	GPUDecals(IAllocator& allocator) : groups(allocator) {}
	GPUArrayBuffer data;
	u32 total_out_bytes = 0;
	Array<GPUDecalGroup> groups;
};

struct GPUShadowLight {
	EntityRef entity;
	u32 light_index;	// index in GPULightsAndProbes::lights
};

struct GPULightsAndProbes {
	GPULightsAndProbes(IAllocator& allocator) : shadow_lights(allocator) {}
	GPUArrayBuffer lights;
	GPUArrayBuffer env_probes;
	GPUArrayBuffer refl_probes;
	Array<GPUShadowLight> shadow_lights;
};

//@ component_struct icon ICON_FA_GLOBE
struct Environment {
	enum Flags : u32 {
		NONE = 0,
		CAST_SHADOWS = 1 << 0
	};

	Vec3 light_color;							//@ property color
	float direct_intensity;						//@ property min 0
	float indirect_intensity;					//@ property min 0
	EntityRef entity;
	Vec4 cascades;
	Flags flags = Flags::NONE;
	Texture* cubemap_sky = nullptr;
	float sky_intensity = 1;					//@ property
	Vec3 scatter_rayleigh = {5.802f / 33.1f, 13.558f / 33.1f, 33.1f / 33.1f};	//@ property color
	Vec3 scatter_mie = {1, 1, 1};				//@ property color
	Vec3 absorb_mie = {1, 1, 1};				//@ property color
	Vec3 sunlight_color = {1, 1, 1};			//@ property color
	Vec3 fog_scattering = {1, 1, 1};			//@ property color
	float fog_density = 1.f;					//@ property
	float sunlight_strength = 10;				//@ property
	float height_distribution_rayleigh = 8000;	//@ property
	float height_distribution_mie = 1200;		//@ property
	float ground_r = 6378;						//@ property min 0 label "Ground radius"
	float atmo_r = 6478;						//@ property min 0 label "Atmosphere radius"
	float fog_top = 100;						//@ property
	bool godrays_enabled = false;				//@ property
	bool atmo_enabled = true;					//@ property
	bool clouds_enabled = false;				//@ property
	float clouds_top = 4000;					//@ property
	float clouds_bottom = 2000;					//@ property
};
//@ end

//@ component_struct icon ICON_FA_LIGHTBULB
struct PointLight {
	enum Flags : u32 {
		NONE = 0,
		CAST_SHADOWS = 1 << 0,
		DYNAMIC = 1 << 1
	};

	Vec3 color;						//@ property color
	float intensity;				//@ property min 0
	EntityRef entity;
	float fov;						//@ property radians clamp 0 360
	float attenuation_param;		//@ property clamp 0 100
	float range;
	Flags flags = Flags::NONE;
	u64 guid;
};
//@ end

//@ component_struct
struct ReflectionProbe {
	enum Flags {
		NONE = 0,
		ENABLED = 1 << 2,
	};

	u64 guid;
	Flags flags = Flags::NONE;
	u32 size = 128;								//@ property
	Vec3 half_extents = Vec3(100, 100, 100);	//@ property
	u32 texture_id = 0xffFFffFF;

	struct LoadJob;
	LoadJob* load_job = nullptr;
};
//@ end

//@ component_struct
struct EnvironmentProbe {
	enum Flags {
		NONE = 0,
		ENABLED = 1 << 2,
	};

	Vec3 inner_range;	//@ property
	Vec3 outer_range;	//@ property
	Flags flags = Flags::NONE;
	Vec3 sh_coefs[9];
};
//@ end

struct ModelInstance {
	enum Flags : u8 {
		NONE = 0,
		IS_BONE_ATTACHMENT_PARENT = 1 << 0,
		ENABLED = 1 << 1,
		VALID = 1 << 2,
	};

	Model* model = nullptr;
	MeshOverride* overrides = nullptr;	// per mesh material overrides (null: the material of the model), see RenderModuleImpl::ensureOverride
	Pose* pose = nullptr;
	EntityPtr next_model = INVALID_ENTITY;
	EntityPtr prev_model = INVALID_ENTITY;
	i32 forced_lod = -1;	// the LOD chosen by setModelInstanceLOD (previews), -1: by distance
	Flags flags = Flags::NONE;
	u32 override_count = 0;
	GPUSceneSlot gpu_slot = GPUSceneConst::INVALID_SLOT;	// in the GPU scene, valid while the instance is enabled and its model can be drawn from the GPU scene (Model::canUseGPUScene)
};

struct ModelBatch {
	ModelBatch(IAllocator& allocator) 
		: instances(allocator)
		, chunks(allocator)
		, gpu_slots(allocator)
	{}

	struct InstanceData {
		Vec3 rot_quat;
		float lod;
		Vec3 pos;
		float scale;
	};

	// Consecutive instances of gpu_data that are near each other, one chunk of the GPU scene of model batches (GPUScene, gpu_scene.h): the GPU tests the sphere of a chunk before its instances.
	struct Chunk {
		Vec3 center;		// relative to the entity
		float radius;		// the distance of the farthest position of an instance from the center
		float max_scale;	// of its instances
		u32 first;			// in gpu_data
		u32 count;
	};

	Model* model = nullptr;
	Array<InstanceData> instances;
	Array<Chunk> chunks;
	gpu::BufferHandle gpu_data = gpu::INVALID_BUFFER;	// the instances in the order of the chunks
	u32 gpu_capacity = 0;
	u32 gpu_count = 0;			// the number of instances that are in gpu_data
	u32 gpu_version = 0;		// changes with gpu_data and the chunks
	Array<GPUSceneChunkSlot> gpu_slots;		// the slot of each chunk in the chunks of the GPU scene
	const Model* gpu_slots_model = nullptr;
	u32 gpu_slots_version = 0;
	DVec3 gpu_origin = DVec3(0);	// the position the slots have
	bool dirty = false;
	bool warned_skinned = false;
};

struct MeshInstance
{
	EntityRef owner;
	const Mesh* mesh;
	float depth;
};


struct EnvProbeInfo
{
	DVec3 position;
	Vec3 half_extents;
	gpu::TextureHandle reflection;
	gpu::TextureHandle radiance;
	Vec3 sh_coefs[9];
	bool use_irradiance;
};


struct DebugTriangle
{
	DVec3 p0;
	DVec3 p1;
	DVec3 p2;
	Color color;
};


struct DebugLine {
	DVec3 from;
	DVec3 to;
	Color color;
};

enum class RenderModuleVersion : i32 {
	DECAL_UV_SCALE,
	CURVE_DECALS,
	AUTODESTROY_EMITTER,
	SMALLER_MODEL_INSTANCES,
	INSTANCED_MODEL,
	SPLINES,
	SPLINES_VERTEX_COLORS,
	PROCEDURAL_GEOMETRY_PRIMITIVE_TYPE,
	PROCEDURAL_GEOMETRY_INDEX_BUFFER,
	TESSELATED_TERRAIN,
	REMOVED_SPLINE_GEOMETRY,
	EMIT_RATE_REMOVED,
	POSTPROCESS,
	FOG_DENSITY,
	CLOUDS,
	MATERIAL_OVERRIDE,
	REMOVED_FUR,
	BONE_NAME_HASH,

	LATEST
};

struct LUMIX_RENDERER_API RenderModule : IModule
{
	static UniquePtr<RenderModule> createInstance(Renderer& renderer,
		Engine& engine,
		World& world,
		IAllocator& allocator);
	static void reflect();

	virtual void createCamera(EntityRef entity) = 0;
	virtual void createDecal(EntityRef entity) = 0;
	virtual void createCurveDecal(EntityRef entity) = 0;
	virtual void createEnvironment(EntityRef entity) = 0;
	virtual void createEnvironmentProbe(EntityRef entity) = 0;
	virtual void createReflectionProbe(EntityRef entity) = 0;
	virtual void createTerrain(EntityRef entity) = 0;
	virtual void createModelInstance(EntityRef entity) = 0;
	virtual void createModelBatch(EntityRef entity) = 0;
	virtual void createPointLight(EntityRef entity) = 0;
	virtual void createParticleEmitter(EntityRef entity) = 0;
	virtual void createBoneAttachment(EntityRef entity) = 0;
	virtual void createProceduralGeometry(EntityRef entity) = 0;

	virtual void destroyCamera(EntityRef entity) = 0;
	virtual void destroyDecal(EntityRef entity) = 0;
	virtual void destroyCurveDecal(EntityRef entity) = 0;
	virtual void destroyEnvironment(EntityRef entity) = 0;
	virtual void destroyEnvironmentProbe(EntityRef entity) = 0;
	virtual void destroyReflectionProbe(EntityRef entity) = 0;
	virtual void destroyTerrain(EntityRef entity) = 0;
	virtual void destroyModelInstance(EntityRef entity) = 0;
	virtual void destroyModelBatch(EntityRef entity) = 0;
	virtual void destroyPointLight(EntityRef entity) = 0;
	virtual void destroyParticleEmitter(EntityRef entity) = 0;
	virtual void destroyBoneAttachment(EntityRef entity) = 0;
	virtual void destroyProceduralGeometry(EntityRef entity) = 0;

	virtual DebugTriangle* addDebugTriangles(int count) = 0;
	virtual DebugLine* addDebugLines(int count) = 0;
	virtual RayCastModelHit castRay(const Ray& ray, const Delegate<bool (const RayCastModelHit&)> filter) = 0;
	virtual RayCastModelHit castRayModelBatches(const Ray& ray, const Delegate<bool (const RayCastModelHit&)>& filter) = 0;

	//@ functions
	virtual Renderer& getRenderer() const = 0;
	virtual RayCastModelHit castRay(const Ray& ray, EntityPtr ignore) = 0;
	virtual RayCastModelHit castRayTerrain(const Ray& ray) = 0;
	// TODO use castRay instead of castRayModelInstance, but evox currently don't now how to export castRay
	virtual float castRayModelInstance(DVec3 origin, Vec3 dir, EntityRef entity) = 0; // distance along the ray to the model instance's triangles, negative if it is not hit
	virtual void addDebugTriangle(const DVec3& p0, const DVec3& p1, const DVec3& p2, Color color) = 0;
	virtual void addDebugLine(DVec3 from, DVec3 to, Color color) = 0; 
	virtual void addDebugCross(DVec3 center, float size, Color color) = 0;
	virtual void addDebugBone(DVec3 pos, Vec3 dir, Vec3 up, Vec3 right, Color color) = 0;
	virtual void addDebugCube(DVec3 pos, Vec3 dir, Vec3 up, Vec3 right, Color color) = 0;
	virtual void addDebugCubeSolid(DVec3 from, DVec3 max, Color color) = 0;
	virtual void setActiveCamera(EntityRef camera) = 0;
	virtual EntityPtr getActiveCamera() const = 0;
	virtual void setActiveEnvironment(EntityRef entity) = 0;
	virtual EntityPtr getActiveEnvironment() = 0;
	//@ end
	virtual void addDebugCube(DVec3 from, DVec3 to, Color color) = 0;
	
	//@ component Camera
	virtual Ray getCameraRay(EntityRef entity, const Vec2& screen_pos) = 0; //@ function alias getRay
	virtual float getCameraScreenWidth(EntityRef entity) = 0;
	virtual float getCameraScreenHeight(EntityRef entity) = 0;
	//@ end

	virtual Camera& getCamera(EntityRef entity) = 0;
	virtual Matrix getCameraProjection(EntityRef entity) = 0;
	virtual void setCameraScreenSize(EntityRef entity, int w, int h) = 0;
	virtual Vec2 getCameraScreenSize(EntityRef entity) = 0;
	
	virtual	struct Viewport getCameraViewport(EntityRef camera) const = 0;
	virtual float getCameraLODMultiplier(float fov, bool is_ortho) const = 0;
	virtual float getCameraLODMultiplier(EntityRef entity) const = 0;
	virtual ShiftedFrustum getCameraFrustum(EntityRef entity) const = 0;
	virtual Engine& getEngine() const = 0;
	virtual IAllocator& getAllocator() = 0;

	virtual Pose* lockPose(EntityRef entity) = 0;
	virtual void unlockPose(EntityRef entity, bool changed) = 0;

	//@ component BoneAttachment icon ICON_FA_BONE
	virtual EntityPtr getBoneAttachmentParent(EntityRef entity) = 0;
	virtual void setBoneAttachmentParent(EntityRef entity, EntityPtr parent) = 0;
	virtual void setBoneAttachmentBone(EntityRef entity, int value) = 0;				//@ dynenum Bone
	virtual int getBoneAttachmentBone(EntityRef entity) = 0;
	virtual Vec3 getBoneAttachmentPosition(EntityRef entity) = 0;						//@ label "Relative position"
	virtual void setBoneAttachmentPosition(EntityRef entity, Vec3 pos) = 0;
	virtual Vec3 getBoneAttachmentRotation(EntityRef entity) = 0;						//@ label "Relative rotation" radians
	virtual void setBoneAttachmentRotation(EntityRef entity, Vec3 rot) = 0;
	virtual void setBoneAttachmentRotationQuat(EntityRef entity, Quat rot) = 0;	//@ function alias setRotation
	// attaches to the bone with this name (hashed, like the dynenum Bone does): works before the model is loaded and keeps the relative transform, unlike setBoneAttachmentBone
	virtual void setBoneAttachmentBoneName(EntityRef entity, const char* name) = 0;	//@ function alias setBoneName
	//@ end

	virtual void clearDebugLines() = 0;
	virtual void clearDebugTriangles() = 0;
	virtual const Array<DebugTriangle>& getDebugTriangles() const = 0;
	virtual const Array<DebugLine>& getDebugLines() const = 0;

	//@ component ParticleEmitter
	virtual void setParticleEmitterPath(EntityRef entity, const Path& path) = 0; //@ label "Source" resource_type ParticleSystemResource::TYPE
	virtual Path getParticleEmitterPath(EntityRef entity) = 0;
	virtual bool getParticleEmitterAutodestroy(EntityRef entity) = 0;
	virtual void setParticleEmitterAutodestroy(EntityRef entity, bool enable) = 0;
	virtual i32 getParticleEmitterGlobalID(EntityRef entity, const char* name) = 0;				//@ function alias getGlobalID
	virtual void setParticleEmitterGlobal(EntityRef entity, i32 id, float value) = 0;			//@ function alias setFloatGlobal
	virtual void setParticleEmitterGlobal(EntityRef entity, i32 id, Vec3 value) = 0;			//@ function alias setVec3Global
	virtual void setParticleEmitterGlobal(EntityRef entity, i32 id, Vec4 value) = 0;			//@ function alias setVec4Global
	virtual void emitRibbons(EntityRef entity, u32 emitter_index, u32 num_ribbons) = 0;			//@ function alias emitRibbons
	virtual void killRibbon(EntityRef entity, u32 emitter_index, u32 ribbon_index) = 0;			//@ function alias killRibbon
	//@ end
	virtual void updateParticleEmitter(EntityRef entity, float dt) = 0;
	virtual const HashMap<EntityRef, struct ParticleSystem>& getParticleEmitters() const = 0;
	virtual ParticleSystem& getParticleEmitter(EntityRef e) = 0;

	//@ component ModelBatch label "Model batch"
	virtual Path getModelBatchPath(EntityRef entity) = 0;  //@ resource_type Model::TYPE label "Model"
	virtual void setModelBatchPath(EntityRef entity, const Path& path) = 0;
	virtual void setModelBatchBlob(EntityRef entity, InputMemoryStream& value) = 0;
	virtual void getModelBatchBlob(EntityRef entity, OutputMemoryStream& value) = 0;
	virtual Model* getModelBatchModel(EntityRef entity) = 0;	//@ function alias getModel
	virtual void addModelBatchInstances(EntityRef entity, u32 count) = 0;	//@ function alias addInstances
	virtual void setModelBatchInstanceTransform(EntityRef entity, u32 idx, Vec3 pos, Quat rot, float scale) = 0;	//@ function alias setInstanceTransform
	//@ end
	virtual const HashMap<EntityRef, ModelBatch>& getModelBatches() const = 0;
	virtual ModelBatch& beginModelBatchEditing(EntityRef entity) = 0;
	virtual void endModelBatchEditing(EntityRef entity) = 0;

	//@ component ModelInstance label "Mesh"
	virtual bool isModelInstanceEnabled(EntityRef entity) = 0;
	virtual void enableModelInstance(EntityRef entity, bool enable) = 0;
	virtual Path getModelInstancePath(EntityRef entity) = 0;  //@ resource_type Model::TYPE label "Source"
	virtual void setModelInstancePath(EntityRef entity, const Path& path) = 0;
	virtual bool overrideMaterialVec4(EntityRef entity, u32 mesh_index, const char* uniform_name, Vec4 value) = 0;
	virtual bool overrideMaterialFloat(EntityRef entity, u32 mesh_index, const char* uniform_name, float value) = 0; // only for a float uniform of the instance's material, false if there is none
	virtual Model* getModelInstanceModel(EntityRef entity) = 0; //@ function alias getModel
	virtual void setModelInstanceMaterialOverride(EntityRef entity, u32 mesh_idx, const Path& path) = 0; //@ function alias setMaterialOverride
	virtual Path getModelInstanceMaterialOverride(EntityRef entity, u32 mesh_idx) = 0; //@ function alias getMaterialOverride
	//@ end
	virtual ModelInstance* getModelInstance(EntityRef entity) = 0;
	virtual Span<const ModelInstance> getModelInstances() const = 0;
	virtual Span<ModelInstance> getModelInstances() = 0;
	// updates the material overrides in the GPU scene (after a material was loaded or reloaded) and uploads its changes (struct GPUScene), call before rendering a pipeline, more than once in a frame is fine
	virtual void flushGPUScene() = 0;
	virtual struct GPUScene& getGPUScene() = 0;
	virtual void setModelInstanceLOD(EntityRef entity, u32 lod) = 0;
	virtual EntityPtr getFirstModelInstance() = 0;
	virtual EntityPtr getNextModelInstance(EntityPtr entity) = 0;

	virtual const HashMap<EntityRef, CurveDecal>& getCurveDecals() const = 0;
	virtual CurveDecal& getCurveDecal(EntityRef entity) = 0;
	//@ component CurveDecal
	virtual void setCurveDecalMaterialPath(EntityRef entity, const Path& path) = 0; //@ label "Material" resource_type Material::TYPE
	virtual Path getCurveDecalMaterialPath(EntityRef entity) = 0;
	virtual void setCurveDecalHalfExtents(EntityRef entity, float value) = 0;	//@ min 0
	virtual float getCurveDecalHalfExtents(EntityRef entity) = 0;
	virtual void setCurveDecalUVScale(EntityRef entity, Vec2 value) = 0; //@ label "UV scale" min 0
	virtual Vec2 getCurveDecalUVScale(EntityRef entity) = 0;
	virtual void setCurveDecalBezierP0(EntityRef entity, Vec2 value) = 0; //@ no_ui
	virtual Vec2 getCurveDecalBezierP0(EntityRef entity) = 0;
	virtual void setCurveDecalBezierP2(EntityRef entity, Vec2 value) = 0; //@ no_ui
	virtual Vec2 getCurveDecalBezierP2(EntityRef entity) = 0;
	//@ end

	virtual const HashMap<EntityRef, Decal>& getDecals() const = 0;
	virtual Decal& getDecal(EntityRef entity) = 0;
	virtual const GPUDecals& getGPUDecals() const = 0;
	//@ component Decal
	virtual void setDecalMaterialPath(EntityRef entity, const Path& path) = 0;  //@ label "Material" resource_type Material::TYPE
	virtual Path getDecalMaterialPath(EntityRef entity) = 0;
	virtual void setDecalHalfExtents(EntityRef entity, Vec3 value) = 0;
	virtual Vec3 getDecalHalfExtents(EntityRef entity) = 0;						//@ min 0
	//@ end

	virtual Terrain* getTerrain(EntityRef entity) = 0;
	virtual const HashMap<EntityRef, Terrain*>& getTerrains() = 0;
	virtual Material* getTerrainMaterial(EntityRef entity) = 0;
	virtual AABB getTerrainAABB(EntityRef entity) = 0;
	virtual IVec2 getTerrainResolution(EntityRef entity) = 0;
	virtual EntityPtr getFirstTerrain() = 0;
	virtual EntityPtr getNextTerrain(EntityRef entity) = 0;
	//@ component Terrain
	virtual Vec2 getTerrainSize(EntityRef entity) = 0;
	virtual float getTerrainHeightAt(EntityRef entity, float x, float z) = 0;	//@ function alias getHeightAt
	virtual Vec3 getTerrainNormalAt(EntityRef entity, float x, float z) = 0;	//@ function alias getNormalAt
	virtual void setTerrainMaterialPath(EntityRef entity, const Path& path) = 0;  //@ label "Material" resource_type Material::TYPE
	virtual Path getTerrainMaterialPath(EntityRef entity) = 0;
	virtual void setTerrainXZScale(EntityRef entity, float scale) = 0;			//@ label "XZ scale" min 0
	virtual float getTerrainXZScale(EntityRef entity) = 0;
	virtual void setTerrainTesselation(EntityRef entity, u32 value) = 0;		//@ min 1
	virtual u32 getTerrainTesselation(EntityRef entity) = 0;
	virtual void setTerrainBaseGridResolution(EntityRef entity, u32 value) = 0;	//@ min 0
	virtual u32 getTerrainBaseGridResolution(EntityRef entity) = 0;
	virtual void setTerrainYScale(EntityRef entity, float scale) = 0;			//@ min 0
	virtual float getTerrainYScale(EntityRef entity) = 0;

	//@ array Grass grass
	virtual int getGrassCount(EntityRef entity) = 0;
	virtual void addGrass(EntityRef entity, int index) = 0;
	virtual void removeGrass(EntityRef entity, int index) = 0;
	
	virtual GrassRotationMode getGrassRotationMode(EntityRef entity, int index) = 0;
	virtual void setGrassRotationMode(EntityRef entity, int index, GrassRotationMode value) = 0;
	virtual float getGrassDistance(EntityRef entity, int index) = 0;				//@ min 1
	virtual void setGrassDistance(EntityRef entity, int index, float value) = 0;
	virtual Path getGrassPath(EntityRef entity, int index) = 0;						//@ label "Mesh" resource_type Model::TYPE
	virtual void setGrassPath(EntityRef entity, int index, const Path& path) = 0;
	virtual void setGrassSpacing(EntityRef entity, int index, float spacing) = 0;
	virtual float getGrassSpacing(EntityRef entity, int index) = 0;
	//@ end
	//@ end

	virtual void setProceduralGeometry(EntityRef entity
		, Span<const u8> vertex_data
		, const VertexDecl& vertex_decl
		, gpu::PrimitiveType primitive_type
		, Span<const u8> index_data
		, gpu::DataType index_type) = 0;
	//@ component ProceduralGeometry id procedural_geom
	virtual void setProceduralGeometryMaterial(EntityRef entity, const Path& path) = 0;	//@ resource_type Material::TYPE
	virtual Path getProceduralGeometryMaterial(EntityRef entity) = 0;
	//@ end
	virtual const HashMap<EntityRef, ProceduralGeometry>& getProceduralGeometries() = 0;
	virtual ProceduralGeometry& getProceduralGeometry(EntityRef e) = 0;


	virtual Environment& getEnvironment(EntityRef entity) = 0;

	//@ component Environment
	virtual bool getEnvironmentCastShadows(EntityRef entity) = 0;
	virtual void setEnvironmentCastShadows(EntityRef entity, bool enable) = 0;
	virtual Path getEnvironmentSkyTexture(EntityRef entity)	const = 0;				 //@ resource_type Texture::TYPE
	virtual void setEnvironmentSkyTexture(EntityRef entity, const Path& path) = 0;
	virtual Vec4 getEnvironmentShadowmapCascades(EntityRef entity) = 0;
	virtual void setEnvironmentShadowmapCascades(EntityRef entity, const Vec4& value) = 0;
	//@ end

	virtual const HashMap<EntityRef, PointLight>& getPointLights() = 0;
	virtual PointLight& getPointLight(EntityRef entity) = 0;
	virtual const GPULightsAndProbes& getGPULightsAndProbes() const = 0;
	//@ component PointLight
	virtual float getPointLightRange(EntityRef entity) = 0;					//@ min 0
	virtual void setPointLightRange(EntityRef entity, float value) = 0;
	virtual bool getPointLightCastShadows(EntityRef entity) = 0;
	virtual void setPointLightCastShadows(EntityRef entity, bool value) = 0;
	virtual bool getPointLightDynamic(EntityRef entity) = 0;
	virtual void setPointLightDynamic(EntityRef entity, bool value) = 0;
	//@ end

	//@ component ReflectionProbe
	virtual void enableReflectionProbe(EntityRef entity, bool enable) = 0;
	virtual bool isReflectionProbeEnabled(EntityRef entity) = 0;
	//@ end
	virtual Span<EntityRef> getReflectionProbesEntities() = 0;
	virtual ReflectionProbe& getReflectionProbe(EntityRef entity) = 0;
	virtual Span<const ReflectionProbe> getReflectionProbes() = 0;
	virtual gpu::TextureHandle getReflectionProbesTexture() = 0;
	virtual void reloadReflectionProbes() = 0;

	//@ component EnvironmentProbe
	virtual void enableEnvironmentProbe(EntityRef entity, bool enable) = 0;
	virtual bool isEnvironmentProbeEnabled(EntityRef entity) = 0;
	//@ end
	virtual Span<EntityRef> getEnvironmentProbesEntities() = 0;
	virtual EnvironmentProbe& getEnvironmentProbe(EntityRef entity) = 0;
	
	virtual Span<const EnvironmentProbe> getEnvironmentProbes() = 0;
};

}