// SurfaceModel.a is UNORM8: low two bits identify the model, zero is reserved
// for cleared pixels and forward-only surfaces. The high six bits belong to the instance.
const uint GBUFFER_UNLIT = 1u;
const uint GBUFFER_DEFAULT_LIT = 2u;
const uint GBUFFER_LAMBERT = 3u;

uint surface_model(vec4 surface) {
	return uint(round(surface.a * 255.0)) & 3u;
}

bool is_deferred_lit(uint model) {
	return model == GBUFFER_DEFAULT_LIT || model == GBUFFER_LAMBERT;
}
