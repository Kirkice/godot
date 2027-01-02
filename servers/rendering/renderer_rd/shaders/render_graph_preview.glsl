#[compute]

#version 450

#VERSION_DEFINES

#include "oct_inc.glsl"
#include "forward_clustered/deferred_surface_model_inc.glsl"

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

#if defined(VIEW_INSTANCE) || defined(VIEW_VOXEL_GI)
layout(set = 0, binding = 0) uniform usampler2D source_texture;
#else
layout(set = 0, binding = 0) uniform sampler2D source_texture;
#endif
layout(rgba8, set = 0, binding = 1) uniform restrict writeonly image2D thumbnail;
#if defined(VIEW_ALBEDO) || defined(VIEW_NORMAL) || defined(VIEW_INSTANCE)
layout(set = 0, binding = 2) uniform sampler2D surface_texture;
#endif

vec3 preview_color(ivec2 pixel) {
#if defined(VIEW_ALBEDO) || defined(VIEW_NORMAL) || defined(VIEW_INSTANCE)
	// Other G-buffer attachments use DONT_CARE outside deferred surfaces.
	vec4 surface = texelFetch(surface_texture, pixel, 0);
	if (surface_model(surface) == 0u) {
		return vec3(0.0);
	}
#elif defined(VIEW_INLINE)
	vec4 surface = texelFetch(source_texture, pixel, 0);
	if (surface_model(surface) == 0u) {
		return vec3(0.0);
	}
#endif

#if defined(VIEW_VOXEL_GI)
	return vec3(vec2(texelFetch(source_texture, pixel, 0).rg) / 255.0, 0.0);
#elif defined(VIEW_INSTANCE) || defined(VIEW_INLINE)
	uint index = uint(round(surface.a * 255.0)) >> 2u;
#ifdef VIEW_INSTANCE
	index |= texelFetch(source_texture, pixel, 0).r << 6u;
#endif
	return unpackUnorm4x8((index + 1u) * 2654435769u).rgb;
#else
	vec3 value = texelFetch(source_texture, pixel, 0).rgb;
#if defined(VIEW_NORMAL)
	return oct_to_vec3(value.xy) * 0.5 + 0.5;
#elif defined(VIEW_DEPTH)
	// Expand the distant end of the reverse-Z buffer without assuming a projection.
	return vec3(log2(1.0 + 4095.0 * value.r) / 12.0);
#elif defined(VIEW_MASK)
	return value.rrr;
#elif defined(VIEW_HDR) || defined(VIEW_ALBEDO) || defined(VIEW_SSR_MIPS)
	value = max(value, vec3(0.0));
#ifdef VIEW_HDR
	value /= 1.0 + value;
#endif
	return mix(12.92 * value, 1.055 * pow(value, vec3(1.0 / 2.4)) - 0.055, greaterThan(value, vec3(0.0031308)));
#elif defined(VIEW_VELOCITY)
	return vec3(value.xy * 0.5 + 0.5, 0.0);
#else
	return value; // Surface parameters or encoded prepass normals.
#endif
#endif
}

void main() {
	ivec2 pos = ivec2(gl_GlobalInvocationID.xy);
	ivec2 size = imageSize(thumbnail);
	if (any(greaterThanEqual(pos, size))) {
		return;
	}
	ivec2 pixel = ((2 * pos + 1) * textureSize(source_texture, 0)) / (2 * size);
	imageStore(thumbnail, pos, vec4(preview_color(pixel), 1.0));
}
