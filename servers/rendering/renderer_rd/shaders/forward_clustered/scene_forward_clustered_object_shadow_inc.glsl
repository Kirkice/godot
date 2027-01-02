#if !defined(MODE_RENDER_DEPTH) && !defined(MODE_UNSHADED) && !defined(SHADOWS_DISABLED)
float object_shadow_visibility(uint light_index) {
	// Four bits per directional light. Zero means no object shadows for this light.
	uint object_layer = (implementation_data.object_shadow_layers >> (4u * light_index)) & 15u;
	if (object_layer == 0u) {
		return 1.0;
	}
	uint layer = object_layer - 1u;
#ifdef USE_MULTIVIEW
	layer = layer * 2u + uint(ViewIndex);
#endif
#ifdef MODE_SHADOW_RESOLVE
	ivec2 receiver = shadow_receiver_pixel();
#elif defined(MODE_DEFERRED_COMPUTE)
	ivec2 receiver = ivec2(gl_GlobalInvocationID.xy);
#else
	ivec2 receiver = ivec2(gl_FragCoord.xy);
#endif
	return texelFetch(sampler2DArray(object_shadow_mask, SAMPLER_NEAREST_CLAMP), ivec3(receiver, layer), 0).r;
}
#endif
