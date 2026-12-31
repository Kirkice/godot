// Model zero is reserved for cleared pixels and forward-only surfaces.
const uint GBUFFER_UNLIT = 1u;
const uint GBUFFER_DEFAULT_LIT = 2u;
const uint GBUFFER_LAMBERT = 3u;

#ifdef MODE_GBUFFER
layout(location = 3) out vec4 gbuffer_albedo_ao;
layout(location = 4) out vec2 gbuffer_normal;
layout(location = 5) out vec4 gbuffer_surface;
layout(location = 6) out uint gbuffer_instance;

void encode_surface(vec3 albedo, float direct_visibility, vec3 normal, float roughness, float metallic, float specular, uint instance_index) {
#ifdef MODE_UNSHADED
	const uint model = GBUFFER_UNLIT;
#elif defined(DIFFUSE_BURLEY)
	const uint model = GBUFFER_DEFAULT_LIT;
#else
	const uint model = GBUFFER_LAMBERT;
#endif
	// The sRGB attachment converts RGB only. Visibility already includes direct AO and fog transmittance.
	gbuffer_albedo_ao = vec4(albedo, direct_visibility);
	gbuffer_normal = vec3_to_oct(normal) * 2.0 - 1.0;
	gbuffer_surface = vec4(roughness, metallic, specular, float(model) / 255.0);
	gbuffer_instance = instance_index;
}
#endif // MODE_GBUFFER

#ifdef MODE_DEFERRED_LIGHTING
layout(set = 3, binding = 0) uniform texture2D gbuffer_albedo_ao;
layout(set = 3, binding = 1) uniform texture2D gbuffer_normal;
layout(set = 3, binding = 2) uniform texture2D gbuffer_surface;
layout(set = 3, binding = 3) uniform utexture2D gbuffer_instance;
layout(set = 3, binding = 4) uniform texture2D gbuffer_depth;
#ifndef MODE_SHADOW_RESOLVE
layout(set = 3, binding = 5) uniform texture2D directional_shadow_mask;
#endif

bool deferred_use_lambert;

uint decode_surface(ivec2 pixel, out vec3 albedo, out float direct_visibility, out vec3 normal, out float roughness, out float metallic, out float specular, out uint instance_index) {
	vec4 surface = texelFetch(sampler2D(gbuffer_surface, SAMPLER_NEAREST_CLAMP), pixel, 0);
	uint model = uint(round(surface.a * 255.0));
	bool debug_attributes = draw_call.uv_offset > 0u && draw_call.uv_offset < 7u;
	if (model == 0u || (!debug_attributes && model != GBUFFER_DEFAULT_LIT && model != GBUFFER_LAMBERT)) {
		discard;
	}
	deferred_use_lambert = model == GBUFFER_LAMBERT;
	roughness = surface.r;
	metallic = surface.g;
	specular = surface.b;
	vec4 albedo_ao = texelFetch(sampler2D(gbuffer_albedo_ao, SAMPLER_NEAREST_CLAMP), pixel, 0);
	albedo = albedo_ao.rgb;
	direct_visibility = albedo_ao.a;
	normal = oct_to_vec3(texelFetch(sampler2D(gbuffer_normal, SAMPLER_NEAREST_CLAMP), pixel, 0).rg);
	instance_index = texelFetch(usampler2D(gbuffer_instance, SAMPLER_NEAREST_CLAMP), pixel, 0).r;
	return model;
}

// The fullscreen draw reuses the unused UV offset for the debug view selector.
void debug_surface(uint mode, uint model, vec3 albedo, vec3 normal, float visibility, float roughness, float metallic, uint instance_index, float linear_depth) {
	vec3 color;
	switch (mode) {
		case 1u:
			color = albedo;
			break;
		case 2u:
			color = normal * 0.5 + 0.5;
			break;
		case 3u:
			color = vec3(visibility, roughness, metallic);
			break;
		case 4u:
			color = vec3(1.0, 0.0, 1.0);
			if (model == GBUFFER_UNLIT) {
				color = vec3(0.0, 0.25, 1.0);
			} else if (model == GBUFFER_DEFAULT_LIT) {
				color = vec3(0.0, 1.0, 0.0);
			} else if (model == GBUFFER_LAMBERT) {
				color = vec3(1.0, 0.5, 0.0);
			}
			break;
		case 8u:
			color = vec3(visibility);
			break;
		case 5u: {
			uint hash = (instance_index + 1u) * 2654435769u;
			color = unpackUnorm4x8(hash).rgb;
		} break;
		default:
			color = vec3(linear_depth);
			break;
	}
#ifdef MODE_SEPARATE_SPECULAR
	diffuse_buffer = vec4(color, 1.0);
	specular_buffer = vec4(0.0);
#else
	frag_color = vec4(color, 1.0);
#endif
}
#endif // MODE_DEFERRED_LIGHTING
