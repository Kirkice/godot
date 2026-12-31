#[compute]

#version 450

#VERSION_DEFINES

#extension GL_EXT_samplerless_texture_functions : require

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform texture2D color_buffer;
layout(set = 0, binding = 1) uniform texture2D depth_buffer;
layout(set = 0, binding = 2) uniform texture2D motion_buffer;
layout(rgba16f, set = 0, binding = 3) uniform restrict writeonly image2D small_color;
layout(r32f, set = 0, binding = 4) uniform restrict writeonly image2D small_depth;
layout(rg16f, set = 0, binding = 5) uniform restrict writeonly image2D small_motion;

void main() {
	ivec2 pos = ivec2(gl_GlobalInvocationID.xy);
	ivec2 dst_size = imageSize(small_color);
	if (any(greaterThanEqual(pos, dst_size))) {
		return;
	}

	// Intersect pixel boxes on a common integer grid. Even a tiny spurious
	// overlap from rounding a boundary could pick the wrong foreground motion.
	ivec2 src_size = textureSize(color_buffer, 0);
	ivec2 box_min = pos * src_size;
	ivec2 box_max = box_min + src_size;
	ivec2 first = box_min / dst_size;
	ivec2 last = (box_max - 1) / dst_size;

	vec3 color = vec3(0.0);
	float closest_depth = -1.0;
	float closest_area = 0.0;
	ivec2 closest_pos = first;
	for (int y = first.y; y <= last.y; y++) {
		for (int x = first.x; x <= last.x; x++) {
			ivec2 tap = ivec2(x, y);
			ivec2 start = tap * dst_size;
			ivec2 overlap = min(start + dst_size, box_max) - max(start, box_min);
			float area = float(overlap.x * overlap.y);
			vec3 rgb = texelFetch(color_buffer, tap, 0).rgb;
			if (!any(isnan(rgb)) && !any(isinf(rgb))) {
				color += area * clamp(rgb, 0.0, 1.0);
			}

			// Reversed Z: the largest depth is the nearest surface. Keep its
			// vector rather than averaging motion across occlusion boundaries.
			float depth = texelFetch(depth_buffer, tap, 0).r;
			if (depth >= 0.0 && depth <= 1.0 && (depth > closest_depth || (depth == closest_depth && area > closest_area))) {
				closest_depth = depth;
				closest_area = area;
				closest_pos = tap;
			}
		}
	}

	color /= float(src_size.x * src_size.y);
	// Motion is a normalized UV displacement, independent of the work size.
	vec2 motion = texelFetch(motion_buffer, closest_pos, 0).xy;
	if (closest_depth < 0.0 || any(isnan(motion)) || any(isinf(motion))) {
		motion = vec2(0.0);
	}
	imageStore(small_color, pos, vec4(color, 1.0));
	imageStore(small_depth, pos, vec4(max(closest_depth, 0.0)));
	imageStore(small_motion, pos, vec4(clamp(motion, -65504.0, 65504.0), 0.0, 0.0));
}
