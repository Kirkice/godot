#[vertex]

#version 450

#VERSION_DEFINES

struct SliceData {
	mat4 box_to_clip;
	mat3x4 view_to_shadow;
	ivec4 rect;
	vec2 bias_opacity;
	vec2 pad;
};

layout(set = 0, binding = 0, std140) uniform Slices {
	SliceData data[MAX_SLICES];
}
slices;

layout(location = 0) flat out mat3x4 view_to_shadow;
layout(location = 3) flat out ivec4 rect;
layout(location = 4) flat out vec2 bias_opacity;

// Corner bits select +X, +Y and the near plane, respectively.
const int corners[36] = int[](
		4, 5, 7, 4, 7, 6,
		0, 2, 3, 0, 3, 1,
		0, 4, 6, 0, 6, 2,
		1, 3, 7, 1, 7, 5,
		2, 6, 7, 2, 7, 3,
		0, 1, 5, 0, 5, 4);

void main() {
	int corner = corners[gl_VertexIndex];
	vec3 position = vec3(corner & 1, (corner >> 1) & 1, corner >> 2) - vec3(0.5, 0.5, 1.0);
	gl_Position = slices.data[gl_InstanceIndex].box_to_clip * vec4(position, 1.0);
	// Keep exit faces beyond the far plane. Only the receiver's depth matters.
	gl_Position.z = 0.5 * gl_Position.w;
	view_to_shadow = slices.data[gl_InstanceIndex].view_to_shadow;
	rect = slices.data[gl_InstanceIndex].rect;
	bias_opacity = slices.data[gl_InstanceIndex].bias_opacity;
}

#[fragment]

#version 450

#VERSION_DEFINES

layout(location = 0) flat in mat3x4 view_to_shadow;
layout(location = 3) flat in ivec4 rect;
layout(location = 4) flat in vec2 bias_opacity;

layout(push_constant, std430) uniform Params {
	mat4 inv_projection;
	vec2 region_offset;
	vec2 region_size;
}
params;

layout(set = 0, binding = 1) uniform sampler2D scene_depth;
layout(set = 0, binding = 2) uniform sampler2D shadow_atlas;

layout(location = 0) out float shadow_mask;

void main() {
	float depth = texelFetch(scene_depth, ivec2(gl_FragCoord.xy), 0).r;
	vec2 uv = (gl_FragCoord.xy - params.region_offset) / params.region_size;
	vec4 view = params.inv_projection * vec4(uv * 2.0 - 1.0, depth, 1.0);
	vec3 shadow = vec4(view.xyz / view.w, 1.0) * view_to_shadow;
	// Compute derivatives before discarding any lanes. On sloping surfaces each
	// PCF tap needs the receiver depth at that texel, not at the pixel center.
	vec3 plane = cross(dFdx(shadow), dFdy(shadow));
	if (depth == 0.0 || any(lessThan(shadow, vec3(0.0))) || any(greaterThan(shadow, vec3(1.0)))) {
		discard;
	}

	// Bilinear PCF with each texel constrained to this slice of the atlas.
	vec2 texel = shadow.xy * vec2(rect.zw) - 0.5;
	ivec2 base = ivec2(floor(texel));
	ivec2 lo = rect.xy + max(base, ivec2(0));
	ivec2 hi = rect.xy + min(base + 1, rect.zw - 1);
	vec4 depths = vec4(
			texelFetch(shadow_atlas, lo, 0).r,
			texelFetch(shadow_atlas, ivec2(hi.x, lo.y), 0).r,
			texelFetch(shadow_atlas, ivec2(lo.x, hi.y), 0).r,
			texelFetch(shadow_atlas, hi, 0).r);
	vec2 slope = abs(plane.z) > 1e-12 ? -plane.xy / plane.z : vec2(0.0);
	// Bound corrections at silhouettes where adjacent pixels may be unrelated.
	vec2 delta = clamp(slope, vec2(-4.0), vec2(4.0)) / vec2(rect.zw);
	vec2 offset_lo = (vec2(lo - rect.xy) - texel) * delta;
	vec2 offset_hi = (vec2(hi - rect.xy) - texel) * delta;
	vec4 correction = vec4(offset_lo.x, offset_hi.x, offset_lo.x, offset_hi.x) + vec4(offset_lo.yy, offset_hi.yy);
	vec4 lit = step(depths, vec4(shadow.z + bias_opacity.x) + max(correction, vec4(0.0)));
	vec2 weight = fract(texel);
	vec2 rows = mix(lit.xz, lit.yw, weight.x);
	float visibility = mix(rows.x, rows.y, weight.y);
	shadow_mask = mix(1.0, visibility, bias_opacity.y);
}
