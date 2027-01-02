#[vertex]

#version 450

#VERSION_DEFINES

void main() {
	const vec2 positions[3] = vec2[](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
	gl_Position = vec4(positions[gl_VertexIndex], 0.0, 1.0);
}

#[fragment]

#version 450

#VERSION_DEFINES

#include "../oct_inc.glsl"
#include "deferred_surface_model_inc.glsl"

layout(set = 0, binding = 0) uniform sampler2D raw_shadow;
layout(set = 0, binding = 1) uniform sampler2D scene_depth;
layout(set = 0, binding = 2) uniform sampler2D scene_normal;
layout(set = 0, binding = 3) uniform sampler2D previous_shadow;
layout(set = 0, binding = 4) uniform sampler2D scene_surface;

layout(push_constant, std430) uniform Params {
	mat4 inv_projection;
	mat4 prev_clip_from_view;
} params;

layout(location = 0) out vec2 filtered_shadow;

bool is_lit_surface(ivec2 pixel) {
	return is_deferred_lit(surface_model(texelFetch(scene_surface, pixel, 0)));
}

float upsample_shadow(ivec2 pixel, ivec2 raw_pixel, ivec2 raw_size, float linear_depth) {
	// The resolve samples the even pixels, not the centers of 2x2 blocks.
	// On either axis an odd pixel is exactly halfway between two samples.
	ivec2 last = min(raw_pixel + (pixel & ivec2(1)), raw_size - 1);
	if (raw_pixel == last && pixel == raw_pixel * 2) {
		return texelFetch(raw_shadow, raw_pixel, 0).r;
	}

	vec3 normal = oct_to_vec3(texelFetch(scene_normal, pixel, 0).rg);
	float visibility = 0.0;
	float weight_sum = 0.0;
	for (int y = raw_pixel.y; y <= last.y; y++) {
		for (int x = raw_pixel.x; x <= last.x; x++) {
			ivec2 tap = ivec2(x, y);
			ivec2 source = tap * 2;
			float depth = texelFetch(scene_depth, source, 0).r;
			if (depth == 0.0 || !is_lit_surface(source)) {
				continue;
			}
			vec2 zw = params.inv_projection[2].zw * depth + params.inv_projection[3].zw;
			float depth_delta = abs(-zw.x / zw.y - linear_depth) / linear_depth;
			vec3 tap_normal = oct_to_vec3(texelFetch(scene_normal, source, 0).rg);
			float weight = exp2(-128.0 * depth_delta) * smoothstep(0.75, 1.0, dot(normal, tap_normal));
			visibility += texelFetch(raw_shadow, tap, 0).r * weight;
			weight_sum += weight;
		}
	}
	// Don't project another surface's shadow onto subpixel geometry.
	return weight_sum > 0.001 ? visibility / weight_sum : 1.0;
}

float accumulate_shadow(float current, vec3 view_position, ivec2 raw_pixel, ivec2 raw_size, bool half_size) {
	vec4 prev_clip = params.prev_clip_from_view * vec4(view_position, 1.0);
	// A zero matrix disables history. For perspective projections W is the
	// expected positive view depth in the previous frame.
	if (prev_clip.w <= 0.0) {
		return current;
	}
	vec3 ndc = prev_clip.xyz / prev_clip.w;
	vec2 uv = ndc.xy * 0.5 + 0.5;
	if (ndc.z <= 0.0 || ndc.z > 1.0 || any(lessThan(uv, vec2(0.0))) || any(greaterThanEqual(uv, vec2(1.0)))) {
		return current;
	}
	vec2 history = textureLod(previous_shadow, uv, 0.0).rg;
	if (abs(history.g - prev_clip.w) > 0.01 * prev_clip.w) {
		return current;
	}

	// A moving shadow can change visibility without changing receiver depth.
	float confidence = 1.0 - smoothstep(0.05, 0.35, abs(history.r - current));
	if (confidence == 0.0) {
		return current;
	}
	float low = current;
	float high = current;
	const ivec2 offsets[5] = ivec2[](ivec2(0), ivec2(-1, 0), ivec2(1, 0), ivec2(0, -1), ivec2(0, 1));
	for (int i = half_size ? 0 : 1; i < 5; i++) {
		ivec2 tap = clamp(raw_pixel + offsets[i], ivec2(0), raw_size - 1);
		if (!is_lit_surface(half_size ? tap * 2 : tap)) {
			continue;
		}
		float value = texelFetch(raw_shadow, tap, 0).r;
		low = min(low, value);
		high = max(high, value);
	}
	return mix(current, clamp(history.r, low, high), 0.85 * confidence);
}

void main() {
	ivec2 pixel = ivec2(gl_FragCoord.xy);
	float depth = texelFetch(scene_depth, pixel, 0).r;
	if (depth == 0.0 || !is_lit_surface(pixel)) {
		filtered_shadow = vec2(1.0, 0.0);
		return;
	}

	ivec2 full_size = textureSize(scene_depth, 0);
	ivec2 raw_size = textureSize(raw_shadow, 0);
	vec2 uv = gl_FragCoord.xy / vec2(full_size);
	vec4 position = params.inv_projection * vec4(uv * 2.0 - 1.0, depth, 1.0);
	vec3 view_position = position.xyz / position.w;
	float linear_depth = -view_position.z;
	bool half_size = raw_size != full_size;
	ivec2 raw_pixel = half_size ? pixel / 2 : pixel;
	float current = half_size ? upsample_shadow(pixel, raw_pixel, raw_size, linear_depth) : texelFetch(raw_shadow, pixel, 0).r;
	filtered_shadow = vec2(accumulate_shadow(current, view_position, raw_pixel, raw_size, half_size), min(linear_depth, 65504.0));
}
