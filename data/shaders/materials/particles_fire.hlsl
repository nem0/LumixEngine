//@surface
//@uniform "Frames cols", "int", 1
//@uniform "Frames rows", "int", 1
//@texture_slot "Texture", "engine/textures/white.tga"
//@define "WORLD_SPACE"

// Sprites of fire and smoke. The texture has the temperature baked in, e.g. a flipbook of an explosion:
// - R: grayscale relief of the cold soot or smoke
// - G: temperature, 1 white hot; times the particle's heat, mapped through a blackbody-like ramp (red, orange,
//   yellow, white)
// - A: shape
// Each particle also has an erosion: an alpha threshold, raising it eats the sprite away from its thin parts inwards.
// `frame` blends between the atlas frames floor(frame) and floor(frame) + 1 by its fractional part, for smooth flipbook
// animation; keep it whole for a static frame.
// The particle's color is the tint of the cold soot or smoke, its alpha the opacity. Cold parts are lit by the scene
// like a volume, see mainPS.

#include "engine/shaders/common/common.hlsli"

struct VSInput {
	uint vertex_id : SV_VertexID;
	uint instance_id : SV_InstanceID;
};

// a particle, outputs of the emitter in this order (`FireOut` in the particle script), pulled by the vertex shader
struct Particle {
	float3 position;
	float scale;
	float4 color;
	float rot;
	float frame;
	float emission;
	float heat;
	float erosion;
};

struct VSOutput {
	float4 uv : TEXCOORD0; // of the frame and of the next one
	float4 color : TEXCOORD1;
	float emission : TEXCOORD2;
	float4 fire : TEXCOORD3; // heat, erosion, soft distance, blend to the next frame
	float3 pos_ws : TEXCOORD4; // relative to the camera
	float4 position : SV_POSITION;
};

// bound by the transparent pass, see TransparentTextures in core:render/transparent
cbuffer Textures : register(b5) {
	TextureHandle u_shadowmap;
	TextureHandle u_depthbuffer;
	TextureCubeArrayHandle u_reflection_probes;
	TextureHandle u_bg;
};

// distance over which a sprite fades out in front of the geometry behind it, no hard edge where it cuts into it;
// relative to the sprite's size, so small sprites lying on the ground do not fade away
#define SOFT_DISTANCE 0.5
// fraction of the sun's light reaching every part of the smoke, scattered inside it
#define AMBIENT_SCATTERING 0.3
// how much the glowing parts add light instead of covering what is behind them; overlapping sprites of hot fire then
// sum up and show no edges, while soot and smoke still occlude
#define FIRE_ADDITIVE 0.75

cbuffer Model : register(b4) {
	float4x4 u_model;
	uint u_material_index;
	BufferHandle u_particles;			// bindless
	uint u_particles_offset;	// in bytes
	uint u_particles_stride;	// in bytes
}

Particle loadParticle(uint instance_id) {
	ByteAddressBuffer buffer = bindless_buffers[u_particles];
	const uint offset = u_particles_offset + instance_id * u_particles_stride;
	const float4 d0 = asfloat(buffer.Load4(offset));
	const float4 d1 = asfloat(buffer.Load4(offset + 16));
	const float4 d2 = asfloat(buffer.Load4(offset + 32));
	const float d3 = asfloat(buffer.Load(offset + 48));
	Particle p;
	p.position = d0.xyz;
	p.scale = d0.w;
	p.color = d1;
	p.rot = d2.x;
	p.frame = d2.y;
	p.emission = d2.z;
	p.heat = d2.w;
	p.erosion = d3;
	return p;
}

VSOutput mainVS(VSInput input) {
	const Particle particle = loadParticle(input.instance_id);
	MaterialData material = getMaterialData(u_material_index);
	float2 pos = float2(input.vertex_id & 1, (input.vertex_id & 2) * 0.5);
	const uint frame = uint(particle.frame);
	const uint next_frame = frame + 1;
	const float2 frames_count = float2(material.u_frames_cols, material.u_frames_rows);
	VSOutput output;
	output.uv.xy = (pos + float2(frame % material.u_frames_cols, frame / material.u_frames_cols)) / frames_count;
	output.uv.zw = (pos + float2(next_frame % material.u_frames_cols, next_frame / material.u_frames_cols)) / frames_count;

	float c = cos(particle.rot);
	float s = sin(particle.rot);
	float2x2 rotm = float2x2(c, s, -s, c);
	pos = mul(rotm, pos * 2 - 1);
	pos *= particle.scale;

	output.color = particle.color;
	output.emission = particle.emission;
	output.fire = float4(particle.heat, particle.erosion, max(particle.scale * SOFT_DISTANCE, 1e-3), frac(particle.frame));
	#ifdef WORLD_SPACE
		const float3 pos_ws = particle.position - Global_camera_world_pos.xyz;
	#else
		const float3 pos_ws = transformPosition(particle.position, u_model).xyz;
	#endif
	output.pos_ws = pos_ws;
	float4 pos_vs = transformPosition(pos_ws, Pass_ws_to_vs);
	pos_vs += float4(pos.xy, 0, 0);
	output.position = transformPosition(pos_vs, Pass_vs_to_ndc);
	return output;
}

// temperature 0..1 to color: dark red, orange, yellow, white
float3 fireRamp(float t) {
	const float3 c0 = float3(0.35, 0.03, 0.01);
	const float3 c1 = float3(1.0, 0.25, 0.03);
	const float3 c2 = float3(1.0, 0.62, 0.18);
	const float3 c3 = float3(1.0, 0.95, 0.8);
	if (t < 0.33) return lerp(c0, c1, t / 0.33);
	if (t < 0.66) return lerp(c1, c2, (t - 0.33) / 0.33);
	return lerp(c2, c3, (t - 0.66) / 0.34);
}

float4 mainPS(VSOutput input) : SV_TARGET {
	MaterialData material = getMaterialData(u_material_index);
	const float blend = input.fire.w;
	const float4 tex = lerp(sampleBindless(LinearSampler, material.t_texture, input.uv.xy), sampleBindless(LinearSampler, material.t_texture, input.uv.zw), blend);
	const float erosion = input.fire.y;

	const float scene_depth = sampleBindless(LinearSamplerClamp, u_depthbuffer, input.position.xy * Global_rcp_framebuffer_size).x;
	const float soft = saturate((toLinearDepth(scene_depth) - toLinearDepth(input.position.z)) / input.fire.z);
	const float alpha = saturate((tex.a - erosion) / max(1.0 - erosion, 1e-3)) * saturate(input.color.a) * soft;
	const float t = saturate(tex.g * input.fire.x);
	const float glow = smoothstep(0.12, 0.45, t);

	// lit like a volume: facing the camera, and light coming from behind shines through (translucency)
	Surface data;
	data.V = normalize(-input.pos_ws);
	data.N = data.V;
	data.pos_ws = input.pos_ws;
	data.albedo = lerp(saturate(input.color.rgb) * tex.r, fireRamp(t), glow);
	data.alpha = alpha;
	// hotter is much brighter, only the core gets white hot; emission adds emission * albedo
	data.emission = input.emission * glow * (0.1 + t * t * t);
	data.shadow = 1;
	data.ao = 1;
	data.roughness = 1;
	data.metallic = 0;
	data.translucency = 1;

	float linear_depth = dot(data.pos_ws.xyz, Pass_view_dir.xyz);
	Cluster cluster = getClusterLinearDepth(linear_depth, input.position.xy);
	float4 o_color;
	const float3 light = Global_light_color.rgb * Global_light_intensity;
	o_color.rgb = computeLighting(cluster, data, Global_light_dir.xyz, light, Global_shadowmap, Global_shadow_atlas, Global_reflection_probes, input.position.xy);
	// light scattered inside the volume reaches the sides facing away from the sun too
	o_color.rgb += data.albedo / M_PI * light * AMBIENT_SCATTERING;
	// premultiplied blending, emulated with the pass's SRC_ALPHA, ONE_MINUS_SRC_ALPHA:
	// result = rgb * alpha + dst * (1 - alpha * (1 - FIRE_ADDITIVE * glow))
	const float occlusion = 1.0 - FIRE_ADDITIVE * glow;
	o_color.rgb /= occlusion;
	o_color.a = data.alpha * occlusion;
	return o_color;
}
