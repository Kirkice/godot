#[compute]

#version 450

#VERSION_DEFINES

#extension GL_KHR_shader_subgroup_basic : enable

#define MODE_DEFERRED_COMPUTE
#define MODE_DEFERRED_LIGHTING
#define UBERSHADER
#define DIFFUSE_BURLEY
#define SPECULAR_SCHLICK_GGX

#include "../half_inc.glsl"
#include "scene_forward_clustered_inc.glsl"
#include "scene_forward_clustered_gbuffer_inc.glsl"
#include "scene_forward_clustered_object_shadow_inc.glsl"
#include "../scene_forward_lights_inc.glsl"

layout(local_size_x = 8, local_size_y = 4, local_size_z = 1) in;
layout(rgba16f, set = 3, binding = 6) uniform restrict image2D scene_color;
#ifdef MODE_SEPARATE_SPECULAR
layout(rgba16f, set = 3, binding = 7) uniform restrict image2D scene_specular;
#endif

vec3 receiver_position(ivec2 pixel) {
	vec2 uv = (vec2(pixel) + 0.5) * scene_data_block.data.screen_pixel_size;
	float depth = texelFetch(sampler2D(gbuffer_depth, SAMPLER_NEAREST_CLAMP), pixel, 0).r;
	vec4 position = scene_data_block.data.inv_projection_matrix * vec4(uv * 2.0 - 1.0, depth, 1.0);
	return position.xyz / position.w;
}

// Compute-only flags in the unused previous multimesh offset (RenderDeferred::render).
const uint HAS_OMNI = 1u;
const uint HAS_SPOT = 2u;
const uint CAN_PRUNE = 4u;

struct TileBounds {
	vec3 minimum;
	vec3 maximum;
	uint layers;
	bool complete;
};

uint prune_tile_lights(uint merged_mask, uint word, TileBounds tile, bool spot) {
	// Each lane tests one bit, without changing the original light order or depth masks.
	if (!tile.complete || bitCount(merged_mask) < 8) {
		return merged_mask;
	}

	uint lane = gl_SubgroupInvocationID;
	bool reject = false;
	if ((merged_mask & (1u << lane)) != 0u) {
		uint index = word * 32u + lane;
		vec3 position;
		float inv_radius;
		uint layers;
		if (spot) {
			position = spot_lights.data[index].position;
			inv_radius = spot_lights.data[index].inv_radius;
			layers = spot_lights.data[index].mask;
		} else {
			position = omni_lights.data[index].position;
			inv_radius = omni_lights.data[index].inv_radius;
			layers = omni_lights.data[index].mask;
		}
		vec3 lo = tile.minimum - position;
		vec3 hi = tile.maximum - position;
		float min_distance = length(max(max(lo, -hi), vec3(0.0)));
		reject = (layers & tile.layers) == 0u || min_distance * inv_radius > 1.0001;
		if (spot) {
			// The box's furthest projection must reach the cone even at the
			// nearest distance. Leave a margin for half-precision normalization.
			vec3 direction = spot_lights.data[index].direction;
			float max_projection = dot(max(lo * direction, hi * direction), vec3(1.0));
			float cosine = spot_lights.data[index].cone_angle - 0.002;
			reject = reject || (cosine > 0.0 && max_projection < min_distance * cosine);
		}
	}
	return merged_mask & ~subgroupBallot(reject).x;
}

void main() {
	uint local_flags = draw_call.multimesh_motion_vectors_previous_offset;
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	ivec2 extent = imageSize(scene_color);
	// Classify one 32-pixel tile (or smaller hardware subgroups) from the model attachment alone.
	vec4 surface = vec4(0.0);
	if (all(lessThan(pixel, extent))) {
		surface = texelFetch(sampler2D(gbuffer_surface, SAMPLER_NEAREST_CLAMP), pixel, 0);
	}
	uint model = surface_model(surface);
	bool lit = is_deferred_lit(model);
	if (!lit) {
		return;
	}

	uint instance_index;
	vec3 albedo, normal;
	float ao, roughness, metallic, specular;
	decode_surface(pixel, surface, model, albedo, ao, normal, roughness, metallic, specular, instance_index);
	if (ao == 0.0) {
		return;
	}
	vec3 vertex = receiver_position(pixel);
	// Only complete subgroups can assign one active lane to each bit of a mask word.
	// Reduce once per tile, not once per word or per light type.
	TileBounds tile;
	tile.complete = (local_flags & CAN_PRUNE) != 0u && subgroupBallot(true).x == 0xFFFFFFFFu;
	if (tile.complete) {
		tile.minimum = subgroupMin(vertex);
		tile.maximum = subgroupMax(vertex);
		tile.layers = subgroupOr(instances.data[instance_index].layer_mask);
	}
	vec3 vertex_ddx = vec3(0.0);
	vec3 vertex_ddy = vec3(0.0);
	if (sc_use_light_projector() && sc_projector_use_mipmaps()) {
		// Match fragment quad differences even when the adjacent lane isn't shaded.
		ivec2 dx = min(pixel ^ ivec2(1, 0), extent - 1);
		ivec2 dy = min(pixel ^ ivec2(0, 1), extent - 1);
		vertex_ddx = (receiver_position(dx) - vertex) * ((pixel.x & 1) == 0 ? 1.0 : -1.0);
		vertex_ddy = (receiver_position(dy) - vertex) * ((pixel.y & 1) == 0 ? 1.0 : -1.0);
	}

	SceneData scene_data = scene_data_block.data;
	vec2 screen_uv = (vec2(pixel) + 0.5) * scene_data.screen_pixel_size;
	vec3 view = scene_data.projection_matrix[3][3] == 0.0 ? -normalize(vertex) : vec3(0.0, 0.0, 1.0);
	vec3 geo_normal = normal;
	vec3 f0 = F0(metallic, specular, albedo);
	float ndotv = clamp(dot(normal, view), 0.0001, 1.0);
	vec3 energy_compensation = get_energy_compensation(f0, prefiltered_dfg(roughness, ndotv).y);
	vec3 diffuse_light = vec3(0.0);
	vec3 direct_specular_light = vec3(0.0);
	float alpha = 1.0;
	float resolved_shadow = 1.0;
	if (draw_call.instance_index != 0xFFFFFFFFu) {
		resolved_shadow = texelFetch(sampler2D(directional_shadow_mask, SAMPLER_NEAREST_CLAMP), pixel, 0).r;
	}
	uvec2 cluster_pos = gl_GlobalInvocationID.xy >> implementation_data.cluster_shift;
	uint cluster_offset = (implementation_data.cluster_width * cluster_pos.y + cluster_pos.x) * (implementation_data.max_cluster_element_count_div_32 + 32);
	uint cluster_z = uint(clamp((-vertex.z / scene_data.z_far) * 32.0, 0.0, 31.0));
#include "scene_forward_clustered_direct_inc.glsl"

	// Each invocation owns one pixel. Preserve coverage, SSS and metallic in alpha.
	diffuse_light *= albedo;
	diffuse_light *= ao;
	diffuse_light *= 1.0 - metallic;
	direct_specular_light *= ao;
#ifdef MODE_SEPARATE_SPECULAR
	imageStore(scene_specular, pixel, imageLoad(scene_specular, pixel) + vec4(direct_specular_light, 0.0));
#else
	diffuse_light += direct_specular_light;
#endif
	imageStore(scene_color, pixel, imageLoad(scene_color, pixel) + vec4(diffuse_light, 0.0));
}
