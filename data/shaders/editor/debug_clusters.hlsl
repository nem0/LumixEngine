#include "engine/shaders/common/common.hlsli"

#define GLYPH_WIDTH 4
#define GLYPH_HEIGHT 6

// https://www.shadertoy.com/view/MfsBWf
// mask for single digit
int getGlyphMask(int2 pos, int glyph) {
	if (pos.x >= 0 && pos.x < GLYPH_WIDTH && pos.y >= 0 && pos.y < GLYPH_HEIGHT) {
		glyph >>= GLYPH_WIDTH * (GLYPH_HEIGHT - 1 - pos.y) + GLYPH_WIDTH - 1 - pos.x;
		return glyph & 1;
	}
	return 0;
}

// mask for whole number
int getNumberMask(int2 pos, uint number) {
	static const int char_spacing = 1;
	static const int glyphs[] = { 6920598, 2499111, 6885967, 6889878, 1268209, 16310678, 6875542, 15803460, 6908310, 6919958 };
	uint num_digits = uint(log10(number)) + 1;
	uint index = pos.x / (GLYPH_WIDTH + char_spacing);
	pos.x -= index * (GLYPH_WIDTH + char_spacing);

	if (index >= num_digits) return 0;
	int glyph = (number / pow(10, num_digits - index - 1)) % 10;
	if (index == 0 && glyph == 0) return 0;
	return getGlyphMask(pos, glyphs[glyph]);
}

// use this to print numbers in a shader
// usage: color = computeColor(frag_coord); print(color, frag_coord - number_origin, number_to_print);
void print(in out float3 color, int2 pos_glyph_space, uint number) {
	if (getNumberMask(pos_glyph_space, number)) color = 1;
}

cbuffer Data : register(b4) {
	TextureHandle u_deptbuffer;
	RWTextureHandle u_output;
};

float3 countToDebugColor(int c, uint2 thread_id) {
	float3 res;
	if (c == 0)
		res.rgb = bindless_rw_textures[u_output][thread_id].rgb;
	else if ((thread_id.x + thread_id.y) % 2)
		res.rgb = bindless_rw_textures[u_output][thread_id].rgb;
	else {
		res.rgb = lerp(0, float3(0, 0, 1), saturate(c / 5.0));
		res.rgb = lerp(res.rgb, float3(0, 1, 0), saturate((c - 5) / 10.0));
		res.rgb = lerp(res.rgb, float3(1, 0, 0), saturate((c - 15) / 20.0));
	}
	print(res.rgb, thread_id.xy % 64 - int2(28, 16), c);
	return res;
}

[numthreads(16, 16, 1)]
void main(uint3 thread_id : SV_DispatchThreadID) {
	float2 screen_uv = thread_id.xy * Global_rcp_framebuffer_size;
	float depth_ndc;
	float3 pos_ws = getPositionWS(u_deptbuffer, screen_uv, depth_ndc);

	uint3 cluster_coord;
	Cluster cluster = getCluster(depth_ndc, thread_id.xy, cluster_coord);

	float4 o_color = 1;
	#ifdef LIGHTS
		o_color.rgb = countToDebugColor(cluster.lights_count, thread_id.xy);
	#else
		o_color.rgb = countToDebugColor(cluster.env_probes_count, thread_id.xy);
		// debug z binning
		// int mask = 1 << (cluster_coord.z % 3);
		// o_color.rgb = float3(mask >> 2, (mask >> 1) & 1, mask & 1);
	#endif
	bindless_rw_textures[u_output][thread_id.xy] = o_color;
}
