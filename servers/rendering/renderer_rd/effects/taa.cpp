/**************************************************************************/
/*  taa.cpp                                                               */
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

#include "taa.h"

#include "servers/rendering/renderer_rd/render_graph.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

using namespace RendererRD;

TAA::TAA() {
	Vector<String> taa_modes;
	taa_modes.push_back("\n#define MODE_TAA_RESOLVE");
	taa_modes.push_back("\n#define MODE_TAA_STORE\n#define TAA_SEED");
	taa_modes.push_back("\n#define MODE_TAA_STORE");
	taa_shader.initialize(taa_modes);
	shader_version = taa_shader.version_create();
	for (int i = 0; i < MODE_COUNT; i++) {
		pipelines[i] = RD::get_singleton()->compute_pipeline_create(taa_shader.version_get_shader(shader_version, i));
	}
}

TAA::~TAA() {
	taa_shader.version_free(shader_version);
}

void TAA::process(const Ref<RenderSceneBuffersRD> &p_buffers, bool p_reset, RG::RenderGraph *p_graph) {
	const Size2i size = p_buffers->get_internal_size();
	const StringName &scope = SNAME("taa");
	const bool seed = p_reset || !p_buffers->has_texture(scope, SNAME("history"));
	const Mode store = seed ? SEED : STORE;
	const uint32_t usage = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT;
	const RID history = p_buffers->create_texture(scope, SNAME("history"), p_buffers->get_base_data_format(), usage);
	const RID previous = p_buffers->create_texture(scope, SNAME("prev_velocity"), RD::DATA_FORMAT_R16G16_SFLOAT, usage);
	const RID sampler = MaterialStorage::get_singleton()->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
	const TAAResolvePushConstant params = { float(size.x), float(size.y), 2.5f, CLAMP(1.1f * (1080.0f / size.y), 0.75f, 1.0f) };

	if (p_graph) {
		RG::RenderGraph &graph = *p_graph;
		const auto color = graph.import_texture("SceneColor", p_buffers->get_internal_texture());
		const auto motion = graph.import_texture("Velocity", p_buffers->get_velocity_buffer(false));
		const auto last_color = graph.import_texture("TAAHistory", history, !seed);
		const auto last_motion = graph.import_texture("TAAPreviousVelocity", previous, !seed);
		RG::TextureHandle source = color;
		if (!seed) {
			RD::TextureFormat format;
			format.format = p_buffers->get_base_data_format();
			format.width = size.x;
			format.height = size.y;
			format.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT;
			source = graph.add_compute_pass<RG::TextureHandle>("TAA Resolve", [&](RG::ComputePassBuilder &b, RG::TextureHandle &out) {
				b.set_pipeline(pipelines[RESOLVE]);
				b.read_storage_texture({ 0, 0 }, color);
				b.sampled_texture({ 0, 1 }, graph.import_texture("Depth", p_buffers->get_depth_texture()), sampler);
				b.read_storage_texture({ 0, 2 }, motion);
				b.read_storage_texture({ 0, 3 }, last_motion);
				b.sampled_texture({ 0, 4 }, last_color, sampler);
				out = b.write_storage_texture({ 0, 5 }, graph.create_texture("TAAResolved", format));
			}, [params, size](RG::ComputeContext &ctx, RG::TextureHandle) {
				ctx.push_constant(&params, sizeof(params));
				ctx.dispatch_threads(size.x, size.y);
			});
		}
		(void)graph.add_compute_pass<Size2i>(seed ? "TAA Seed History" : "TAA Store History", [&](RG::ComputePassBuilder &b, Size2i &out) {
			out = size;
			b.set_pipeline(pipelines[store]);
			b.read_storage_texture({ 0, 0 }, source);
			b.read_storage_texture({ 0, 1 }, motion);
			b.write_storage_texture({ 0, 2 }, last_color);
			b.write_storage_texture({ 0, 3 }, last_motion);
			if (!seed) {
				b.write_storage_texture({ 0, 4 }, color);
			}
		}, [](RG::ComputeContext &ctx, Size2i p_size) { ctx.dispatch_threads(p_size.x, p_size.y); });
		if (graph.compile() == OK && graph.execute() == OK) {
			return;
		}
		WARN_PRINT_ONCE("TAA: using direct recording: " + graph.get_error());
	}

	// Forward+, multiview and unsupported graph imports use the same shader variants.
	if (!seed) {
		p_buffers->create_texture(scope, SNAME("temp"), p_buffers->get_base_data_format(), usage);
	}
	RD *rd = RD::get_singleton();
	UniformSetCacheRD *cache = UniformSetCacheRD::get_singleton();
	auto image = [](uint32_t p_binding, RID p_texture) { return RD::Uniform(RD::UNIFORM_TYPE_IMAGE, p_binding, { p_texture }); };
	auto sample = [sampler](uint32_t p_binding, RID p_texture) { return RD::Uniform(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, p_binding, { sampler, p_texture }); };
	for (uint32_t v = 0; v < p_buffers->get_view_count(); v++) {
		const RID color = p_buffers->get_internal_texture(v);
		const RID motion = p_buffers->get_velocity_buffer(false, v);
		const RID last_color = p_buffers->get_texture_slice(scope, SNAME("history"), v, 0);
		const RID last_motion = p_buffers->get_texture_slice(scope, SNAME("prev_velocity"), v, 0);
		const RID shader = taa_shader.version_get_shader(shader_version, store);
		RID store_set;
		if (seed) {
			store_set = cache->get_cache(shader, 0, image(0, color), image(1, motion), image(2, last_color), image(3, last_motion));
		} else {
			const RID temp = p_buffers->get_texture_slice(scope, SNAME("temp"), v, 0);
			const RID resolve_set = cache->get_cache(taa_shader.version_get_shader(shader_version, RESOLVE), 0, image(0, color), sample(1, p_buffers->get_depth_texture(v)), image(2, motion), image(3, last_motion), sample(4, last_color), image(5, temp));
			const RD::ComputeListID list = rd->compute_list_begin();
			rd->compute_list_bind_compute_pipeline(list, pipelines[RESOLVE]);
			rd->compute_list_bind_uniform_set(list, resolve_set, 0);
			rd->compute_list_set_push_constant(list, &params, sizeof(params));
			rd->compute_list_dispatch_threads(list, size.x, size.y, 1);
			rd->compute_list_end();
			store_set = cache->get_cache(shader, 0, image(0, temp), image(1, motion), image(2, last_color), image(3, last_motion), image(4, color));
		}
		const RD::ComputeListID list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, pipelines[store]);
		rd->compute_list_bind_uniform_set(list, store_set, 0);
		rd->compute_list_dispatch_threads(list, size.x, size.y, 1);
		rd->compute_list_end();
	}
}
