#[vertex]

#version 450

#VERSION_DEFINES

#ifdef USE_MULTIVIEW
#extension GL_EXT_multiview : require
layout(location = 1) flat out int view_index;
#endif
layout(location = 0) out vec2 uv;

void main() {
	uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
	gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
#ifdef USE_MULTIVIEW
	view_index = int(gl_ViewIndex);
#endif
}

#[fragment]

#version 450

#VERSION_DEFINES

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 frag_color;

#ifdef USE_MULTIVIEW
layout(location = 1) flat in int view_index;
#define RATE_SAMPLER usampler2DArray
#define DENSITY_SAMPLER sampler2DArray
#define COORD ivec3(pixel, view_index)
#else
#define RATE_SAMPLER usampler2D
#define DENSITY_SAMPLER sampler2D
#define COORD pixel
#endif

#ifdef DENSITY_MAP
layout(set = 0, binding = 0) uniform DENSITY_SAMPLER rates;
#else
layout(set = 0, binding = 0) uniform RATE_SAMPLER rates;
#endif

layout(push_constant, std430) uniform Params {
	vec2 extent;
	float opacity;
	float pad;
}
params;

void main() {
	ivec2 pixel = min(ivec2(uv * params.extent), textureSize(rates, 0).xy - 1);
#ifdef DENSITY_MAP
	// Invert the unified VRS texture conversion in vrs.glsl.
	uvec2 exponents = uvec2(round((1.0 - texelFetch(rates, COORD, 0).rg) * 3.0));
#else
	// The SSR debug image uses the same packed log2 rates as a shading rate attachment.
	uint rate = texelFetch(rates, COORD, 0).r;
	if (rate == 255u) {
		frag_color = vec4(0.0, 0.0, 0.0, params.opacity < 1.0 ? 0.0 : 1.0);
		return;
	}
	uvec2 exponents = uvec2(rate >> 2u, rate & 3u);
#endif
	const vec3 colors[7] = vec3[](
			vec3(0.0, 1.0, 0.0), // 1x1
			vec3(0.0, 0.4, 1.0), // 1x2, 2x1
			vec3(1.0, 1.0, 0.0), // 2x2
			vec3(1.0, 0.45, 0.0), // 2x4, 4x2
			vec3(1.0, 0.0, 0.0), // 4x4
			vec3(1.0, 0.0, 1.0), // 4x8, 8x4
			vec3(0.5, 0.0, 1.0)); // 8x8
	frag_color = vec4(colors[min(exponents.x + exponents.y, 6u)], params.opacity);
}
