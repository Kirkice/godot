#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform texture2D original_buffer;
layout(set = 0, binding = 1) uniform texture2D input_buffer;
layout(set = 0, binding = 2) uniform texture2D nr_buffer;
layout(rgba16f, set = 0, binding = 3) uniform restrict writeonly image2D resolved_buffer;
#ifdef UPSCALE
layout(set = 0, binding = 4) uniform texture2D depth_buffer;
layout(set = 0, binding = 5) uniform texture2D small_depth;
#endif

layout(push_constant, std430) uniform Params {
	float intensity;
	float color_strength;
	float detail_strength;
	int debug_mode;
}
params;

vec3 sdr(vec3 color, vec3 fallback) {
	return any(isnan(color)) || any(isinf(color)) ? fallback : clamp(color, 0.0, 1.0);
}

vec3 resolve(ivec2 pos, ivec2 size, vec3 original) {
	if (params.debug_mode == 1 && pos.x < size.x / 2) {
		return original;
	}

	bool separate_detail = params.color_strength != params.detail_strength;
#ifdef UPSCALE
	ivec2 work_size = textureSize(input_buffer, 0);
	vec2 work_pos = (vec2(pos) + 0.5) * vec2(work_size) / vec2(size) - 0.5;
	float depth = texelFetch(depth_buffer, pos, 0).r;
	if (isnan(depth) || isinf(depth)) {
		depth = 0.0;
	}
#else
	// Native, equal strengths: no spatial filter or extra neighborhood reads.
	if (!separate_detail || params.debug_mode == 3) {
		vec3 base = sdr(texelFetch(input_buffer, pos, 0).rgb, original);
		vec3 nr = sdr(texelFetch(nr_buffer, pos, 0).rgb, base);
		if (params.debug_mode == 3) {
			return nr;
		}
		return original + (nr - base) * (params.intensity * params.detail_strength);
	}
	ivec2 work_size = size;
	vec2 work_pos = vec2(pos);
#endif

	// Reconstruct the *change* in display space, never replace native scene
	// detail with an upsampled frame. A prefilled NR buffer gives zero at every tap.
	bool raw = params.debug_mode == 3;
	bool low_pass = separate_detail && !raw;
	ivec2 first = low_pass ? ivec2(floor(work_pos + 0.5)) - 1 : ivec2(floor(work_pos));
	int taps = low_pass ? 3 : 2;
	vec3 delta_sum = vec3(0.0);
	vec3 low_sum = vec3(0.0);
	vec2 weight_sum = vec2(0.0);
	for (int y = 0; y < taps; y++) {
		for (int x = 0; x < taps; x++) {
			ivec2 tap = first + ivec2(x, y);
			vec2 distance_px = abs(vec2(tap) - work_pos);
			vec2 tent = max(1.0 - distance_px, 0.0);
			float spatial = tent.x * tent.y;
			tap = clamp(tap, ivec2(0), work_size - 1);
			vec3 base = sdr(texelFetch(input_buffer, tap, 0).rgb, original);
			vec3 nr = sdr(texelFetch(nr_buffer, tap, 0).rgb, base);
			if (raw) {
				// Debug view: ordinary bilinear NR, without guidance or blending.
				delta_sum += spatial * nr;
				continue;
			}

			vec3 diff = base - original;
			float edge = 16.0 * dot(diff, diff);
#ifdef UPSCALE
			float z = texelFetch(small_depth, tap, 0).r;
			float relative_z = (z - depth) / max(max(z, depth), 1e-6);
			edge += 64.0 * relative_z * relative_z;
#endif
			float guide = 1.0 / (1.0 + edge);
			vec3 delta = nr - base;
			float weight = spatial * guide;
			delta_sum += weight * delta;
			weight_sum.x += weight;
			if (low_pass) {
				// A quadratic B-spline separates broad color shifts from local detail.
				vec2 tail = 1.5 - distance_px;
				vec2 kernel = mix(0.5 * tail * tail, 0.75 - distance_px * distance_px, lessThan(distance_px, vec2(0.5)));
				float low_weight = kernel.x * kernel.y * guide;
				low_sum += low_weight * delta;
				weight_sum.y += low_weight;
			}
		}
	}
	if (raw) {
		return delta_sum;
	}

	// Fade to the original when no work texel represents this surface, rather
	// than renormalizing a nearly rejected background/foreground sample to 1.
	vec3 delta = delta_sum / max(weight_sum.x, 0.0625);
	vec3 low = low_sum / max(weight_sum.y, 0.0625);
	return original + params.intensity * (params.detail_strength * delta + (params.color_strength - params.detail_strength) * low);
}

void main() {
	ivec2 pos = ivec2(gl_GlobalInvocationID.xy);
	ivec2 size = textureSize(original_buffer, 0);
	if (any(greaterThanEqual(pos, size))) {
		return;
	}

	vec3 original = sdr(texelFetch(original_buffer, pos, 0).rgb, vec3(0.0));
	vec3 color = resolve(pos, size, original);
	imageStore(resolved_buffer, pos, vec4(clamp(color, 0.0, 1.0), 1.0));
}
