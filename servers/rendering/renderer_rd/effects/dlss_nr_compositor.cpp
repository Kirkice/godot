/**************************************************************************/
/*  dlss_nr_compositor.cpp                                                */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#ifdef GODOT_NGX_ENABLED

#include "dlss_nr_compositor.h"

#include "servers/rendering/renderer_rd/shaders/effects/dlss_nr_prepare.glsl.gen.h"
#include "servers/rendering/renderer_rd/shaders/effects/dlss_nr_resolve.glsl.gen.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

namespace RendererRD {

template <typename T>
bool DLSSNRCompositor::Pass::ensure_initialized(const char *p_defines) {
	if (!shader) {
		shader = memnew(T);
		shader->initialize(Vector<String>{ p_defines });
		version = shader->version_create();
		shader_rid = shader->version_get_shader(version, 0);
		if (shader_rid.is_valid()) {
			pipeline = RD::get_singleton()->compute_pipeline_create(shader_rid);
		}
	}
	return pipeline.is_valid();
}

DLSSNRCompositor::Pass::~Pass() {
	if (shader) {
		// Releasing the shader also invalidates its dependent pipeline and uniform sets.
		if (version.is_valid()) {
			shader->version_free(version);
		}
		memdelete(shader);
	}
}

bool DLSSNRCompositor::Pass::dispatch(RID p_set, Size2i p_size, const void *p_constants, uint32_t p_constant_size) const {
	if (p_set.is_null()) {
		return false;
	}
	RD *rd = RD::get_singleton();
	const RD::ComputeListID list = rd->compute_list_begin();
	if (list == RD::INVALID_ID) {
		return false;
	}
	rd->compute_list_bind_compute_pipeline(list, pipeline);
	rd->compute_list_bind_uniform_set(list, p_set, 0);
	if (p_constants) {
		rd->compute_list_set_push_constant(list, p_constants, p_constant_size);
	}
	rd->compute_list_dispatch_threads(list, p_size.width, p_size.height, 1);
	rd->compute_list_end();
	return true;
}

bool DLSSNRCompositor::prepare(RID p_color, RID p_depth, RID p_motion, RID p_small_color, RID p_small_depth, RID p_small_motion, Size2i p_size) {
	guide = {};
	if (!prepare_pass.ensure_initialized<DlssNrPrepareShaderRD>()) {
		return false;
	}

	const RID set = UniformSetCacheRD::get_singleton()->get_cache(prepare_pass.shader_rid, 0,
			RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 0, p_color),
			RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 1, p_depth),
			RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 2, p_motion),
			RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 3, p_small_color),
			RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 4, p_small_depth),
			RD::Uniform(RD::UNIFORM_TYPE_IMAGE, 5, p_small_motion));
	if (!prepare_pass.dispatch(set, p_size)) {
		return false;
	}
	guide = { p_small_color, p_depth, p_small_depth };
	return true;
}

bool DLSSNRCompositor::resolve(RID p_original, RID p_input, RID p_output, RID p_resolved, Size2i p_size, float p_intensity, float p_color_strength, float p_detail_strength, int p_debug) {
	const DepthGuide prepared = guide;
	guide = {};
	const bool upscale = prepared.small_color == p_input;
	Pass &pass = upscale ? upscale_pass : native_pass;
	if (!pass.ensure_initialized<DlssNrResolveShaderRD>(upscale ? "#define UPSCALE\n" : "")) {
		return false;
	}

	UniformSetCacheRD *cache = UniformSetCacheRD::get_singleton();
	const RD::Uniform original(RD::UNIFORM_TYPE_TEXTURE, 0, p_original);
	const RD::Uniform input(RD::UNIFORM_TYPE_TEXTURE, 1, p_input);
	const RD::Uniform output(RD::UNIFORM_TYPE_TEXTURE, 2, p_output);
	const RD::Uniform resolved(RD::UNIFORM_TYPE_IMAGE, 3, p_resolved);
	RID set;
	if (upscale) {
		set = cache->get_cache(pass.shader_rid, 0, original, input, output, resolved,
				RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 4, prepared.depth),
				RD::Uniform(RD::UNIFORM_TYPE_TEXTURE, 5, prepared.small_depth));
	} else {
		set = cache->get_cache(pass.shader_rid, 0, original, input, output, resolved);
	}

	const struct PushConstant {
		float intensity;
		float color_strength;
		float detail_strength;
		int32_t debug;
	} params = { p_intensity, p_color_strength, p_detail_strength, p_debug };
	return pass.dispatch(set, p_size, &params, sizeof(params));
}

} // namespace RendererRD

#endif // GODOT_NGX_ENABLED
