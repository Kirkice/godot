/**************************************************************************/
/*  render_deferred.h                                                     */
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

#pragma once

#include "render_forward_clustered.h"

#include "servers/rendering/renderer_rd/pipeline_cache_rd.h"
#include "servers/rendering/renderer_rd/render_graph_pool.h"
#include "servers/rendering/renderer_rd/shaders/forward_clustered/deferred_shadow_filter.glsl.gen.h"

namespace RendererSceneRenderImplementation {

// Graph scheduler for supported views of the shared clustered renderer.
class RenderDeferred {
	using Clustered = RenderForwardClustered;
	using List = Clustered::RenderListParameters;
	using Buffers = Clustered::RenderBufferDataForwardClustered;

	Clustered &renderer;
	RendererRD::RG::ResourcePool pool;
	PipelineCacheRD shadow_resolve;
	RID shadow_pipeline;
	DeferredShadowFilterShaderRD filter_shader;
	RID filter_version;
	PipelineCacheRD filter_cache;
	RID filter_pipelines[2];
	RID get_filter_pipeline(bool p_accumulate);
	bool half_size = false;
	bool temporal = false;
	PipelineCacheRD lighting[2];
	bool ready[2] = {};
	const char *unsupported = nullptr;
	uint32_t debug_view = 0;
	bool graph_debug = false;
	bool use_compute = false;
	bool indices_8 = false;
	bool indices_16 = false;
	HashSet<StringName> reported_fallbacks;

	RID get_pipeline(RID p_color, RID p_specular);
	void configure_graph(RendererRD::RG::RenderGraph &p_graph, const Ref<RenderSceneBuffersRD> &p_buffers, const Ref<Buffers> &p_data);

public:
	struct ViewPlan {
		const RenderDataRD *view = nullptr;
		uint32_t gbuffer_surfaces = 0;
		uint32_t forward_surfaces = 0;
		bool projectors = false;
		bool soft_shadows = false;
		bool gi_buffers = false;
		bool forward_gi_buffers = false;
		bool active() const { return gbuffer_surfaces != 0; }
	};

	RenderDeferred(Clustered &p_renderer, bool p_vertex_shading);
	~RenderDeferred();
	ViewPlan plan(const RenderDataRD *p_data, RID p_depth_framebuffer);
	bool render_depth(List &p_list, const Ref<RenderSceneBuffersRD> &p_buffers, const Ref<Buffers> &p_data, bool p_precleared);
	template <typename Record>
	auto record_graph(const Ref<RenderSceneBuffersRD> &p_buffers, const Ref<Buffers> &p_data, Record p_record) {
		RendererRD::RG::RenderGraph graph(pool);
		configure_graph(graph, p_buffers, p_data);
		return p_record(&graph);
	}
	template <typename Setup>
	bool submit_effects(const Ref<RenderSceneBuffersRD> &p_buffers, const Ref<Buffers> &p_data, Setup p_setup) {
		RendererRD::RG::RenderGraph graph(pool);
		configure_graph(graph, p_buffers, p_data);
		p_setup(graph);
		if (graph.compile() != OK || graph.execute() != OK) {
			WARN_PRINT_ONCE("Deferred: using the original pass recorder: " + graph.get_error());
			return false;
		}
		return true;
	}
	bool render(const ViewPlan &p_plan, List &p_list, const Ref<RenderSceneBuffersRD> &p_buffers, const Ref<Buffers> &p_data, bool p_load, const Color &p_clear);
	bool merge_specular(const Ref<RenderSceneBuffersRD> &p_buffers, const Ref<Buffers> &p_data, const Projection &p_camera, bool p_sss);
	bool render_motion(const RenderDataRD &p_view, List &p_list, const Ref<Buffers> &p_data);
	bool render_transparent(const RenderDataRD &p_view, List &p_list, const Ref<Buffers> &p_data);
};

} // namespace RendererSceneRenderImplementation
