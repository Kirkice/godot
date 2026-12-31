/**************************************************************************/
/*  render_deferred.cpp                                                   */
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

#include "render_deferred.h"

#include "core/config/project_settings.h"
#include "servers/rendering/renderer_rd/framebuffer_cache_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"

namespace RendererSceneRenderImplementation {

namespace RG = RendererRD::RG;

namespace {
constexpr RD::DataFormat GBUFFER_FORMATS[] = {
	RD::DATA_FORMAT_R8G8B8A8_SRGB,
	RD::DATA_FORMAT_R16G16_SNORM,
	RD::DATA_FORMAT_R8G8B8A8_UNORM,
	RD::DATA_FORMAT_R32_UINT,
};
constexpr const char *GBUFFER_NAMES[] = { "AlbedoVisibility", "OctNormal", "SurfaceModel", "Instance" };
constexpr uint32_t GBUFFER_COUNT = std::size(GBUFFER_FORMATS);
// Match the fixed color, separate-specular and velocity locations of the scene shader.
constexpr uint32_t GBUFFER_FIRST = 3;

struct SurfaceData {
	RG::TextureHandle targets[GBUFFER_COUNT];
	RG::TextureHandle color;
	RG::TextureHandle specular;
};
} // namespace

RenderDeferred::RenderDeferred(Clustered &p_renderer, bool p_vertex_shading) :
		renderer(p_renderer), pool(RD::get_singleton()) {
	debug_view = CLAMP(int(GLOBAL_GET("rendering/renderer/deferred_debug")), 0, 8);
	RD *rd = pool.get_device();
	if (p_vertex_shading) {
		unsupported = "forced vertex shading";
	} else if (rd->limit_get(RD::LIMIT_MAX_FRAMEBUFFER_COLOR_ATTACHMENTS) < GBUFFER_FIRST + GBUFFER_COUNT) {
		unsupported = "insufficient color attachment locations";
	} else {
		for (RD::DataFormat format : GBUFFER_FORMATS) {
			if (!rd->texture_is_format_supported_for_usage(format, RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT)) {
				unsupported = "unsupported G-buffer attachment format";
				break;
			}
		}
	}
}

RenderDeferred::ViewPlan RenderDeferred::plan(const RenderDataRD *p_data, RID p_depth_framebuffer) {
	// Reject unsupported views before changing any pass state or allocating attachments.
	auto fallback = [this](const char *p_reason) {
		const StringName reason(p_reason);
		if (!reported_fallbacks.has(reason)) {
			reported_fallbacks.insert(reason);
			print_verbose(String("Deferred: Forward+ fallback: ") + p_reason);
		}
		return ViewPlan();
	};
	if (unsupported) {
		return fallback(unsupported);
	}
	if (p_data->reflection_probe.is_valid()) {
		return fallback("reflection probe capture");
	}
	const Ref<RenderSceneBuffersRD> &rb = p_data->render_buffers;
	if (rb->get_msaa_3d() != RSE::VIEWPORT_MSAA_DISABLED) {
		return fallback("3D MSAA");
	}
	if (rb->get_view_count() != 1) {
		return fallback("multiview");
	}
	if (rb->has_texture(RB_SCOPE_VRS, RB_TEXTURE)) {
		return fallback("variable rate shading");
	}
	if (renderer.get_debug_draw_mode() != RSE::VIEWPORT_DEBUG_DRAW_DISABLED) {
		return fallback("viewport debug draw");
	}
	if (renderer.scene_state.used_opaque_stencil) {
		return fallback("ordered stencil operations");
	}
	if (p_data->render_region.has_area() && p_data->render_region != Rect2i(Point2i(), rb->get_internal_size())) {
		return fallback("partial render region");
	}
	RD *rd = pool.get_device();
	RID depth = rb->get_depth_texture();
	if (p_depth_framebuffer.is_null() || depth.is_null() || rd->texture_is_shared(depth)) {
		return fallback("unavailable or shared depth");
	}
	const RD::TextureFormat depth_format = rd->texture_get_format(depth);
	if (depth_format.texture_type != RD::TEXTURE_TYPE_2D || !(depth_format.usage_bits & RD::TEXTURE_USAGE_SAMPLING_BIT)) {
		return fallback("depth cannot be sampled as texture2D");
	}

	ViewPlan result;
	Clustered::RenderList &opaque = renderer.render_list[Clustered::RENDER_LIST_OPAQUE];
	// Classify the already-sorted batches, without copying the list or changing
	// instance indices. Motion-only and alpha-prepass elements are shaded later.
	for (uint32_t i = 0; i < opaque.elements.size();) {
		const auto *surface = opaque.elements[i];
		auto &info = opaque.element_info[i];
		if (!surface->color_pass_inclusion_mask && surface->owner->instance_count) {
			info.deferred = surface->shader->supports_deferred && !info.uses_lightmap;
			if (info.deferred) {
				result.gbuffer_surfaces += info.repeat;
				result.projectors |= info.uses_projector;
				result.soft_shadows |= info.uses_softshadow;
			} else {
				result.forward_surfaces += info.repeat;
			}
		}
		i += info.repeat;
	}
	if (!result.active() && result.forward_surfaces) {
		return fallback("no compatible opaque materials");
	}
	return result;
}

RID RenderDeferred::get_pipeline(RID p_color, RID p_specular) {
	const bool separate = p_specular.is_valid();
	if (!ready[separate]) {
		renderer.scene_shader.enable_deferred_shader_group();
		RID shader = renderer.scene_shader.get_deferred_lighting_shader(separate);
		ERR_FAIL_COND_V(shader.is_null(), RID());
		RD::PipelineColorBlendState blend;
		RD::PipelineColorBlendState::Attachment attachment;
		attachment.enable_blend = debug_view == 0;
		attachment.src_color_blend_factor = RD::BLEND_FACTOR_ONE;
		attachment.dst_color_blend_factor = RD::BLEND_FACTOR_ONE;
		// Preserve geometry coverage, SSS strength and metallic in alpha.
		attachment.write_a = false;
		blend.attachments.push_back(attachment);
		if (separate) {
			blend.attachments.push_back(attachment);
		}
		lighting[separate].setup(shader, RD::RENDER_PRIMITIVE_TRIANGLES, {}, {}, {}, blend);
		ready[separate] = true;
	}
	FramebufferCacheRD *cache = FramebufferCacheRD::get_singleton();
	const RID fb = separate ? cache->get_cache(p_color, p_specular) : cache->get_cache(p_color);
	ERR_FAIL_COND_V(fb.is_null(), RID());
	return lighting[separate].get_render_pipeline(RD::INVALID_ID, pool.get_device()->framebuffer_get_format(fb));
}

bool RenderDeferred::render(const ViewPlan &p_plan, List &p_list, const Ref<RenderSceneBuffersRD> &p_buffers, const Ref<Buffers> &p_data, RID p_forward_fb, bool p_load, const Color &p_clear) {
	const RID color = p_buffers->get_internal_texture();
	const RID specular = p_list.color_pass_flags & Clustered::COLOR_PASS_FLAG_SEPARATE_SPECULAR ? p_data->get_specular() : RID();
	const RID pipeline = get_pipeline(color, specular);
	if (pipeline.is_null()) {
		return false;
	}

	RG::RenderGraph graph(pool);
	const RG::TextureHandle depth = graph.import_texture("Depth", p_buffers->get_depth_texture());
	const Size2i size = p_buffers->get_internal_size();
	List geometry = p_list;
	geometry.subset = List::GBUFFER;
	const SurfaceData surface = graph.add_scene_pass<SurfaceData>("Deferred G-Buffer", [&](RG::RasterPassBuilder &b, SurfaceData &out) {
		b.read_depth(depth);
		out.color = b.write_color(0, graph.import_texture("SceneColor", color, p_load), p_load ? RG::LoadOp::LOAD : RG::LoadOp::CLEAR, p_clear);
		if (specular.is_valid()) {
			out.specular = b.write_color(1, graph.import_texture("Specular", specular, false), RG::LoadOp::CLEAR, Color(0, 0, 0, 0));
		}
		if (p_list.color_pass_flags & Clustered::COLOR_PASS_FLAG_MOTION_VECTORS) {
			b.write_color(2, graph.import_texture("Velocity", p_buffers->get_velocity_buffer(false), false), RG::LoadOp::CLEAR, Color(0, 0, 0, 0));
		}
		RD::TextureFormat format;
		format.width = size.x;
		format.height = size.y;
		for (uint32_t i = 0; i < GBUFFER_COUNT; ++i) {
			format.format = GBUFFER_FORMATS[i];
			// Only the model ID is read on background and forward-only pixels.
			out.targets[i] = b.write_color(GBUFFER_FIRST + i, graph.create_texture(GBUFFER_NAMES[i], format), i == 2 ? RG::LoadOp::CLEAR : RG::LoadOp::DONT_CARE, Color(0, 0, 0, 0));
		} }, [this, &geometry](RG::SceneDrawList &list) { renderer._render_list(list.list, list.format, &geometry, 0, geometry.element_count); });

	using Push = Clustered::SceneState::PushConstant;
	Push push = {};
	// Attribute-only debug views don't need any direct lighting.
	const bool resolve = p_plan.shadow_light != UINT32_MAX && (debug_view == 0 || debug_view >= 7);
	push.base_index = resolve ? p_plan.shadow_light : UINT32_MAX;
	auto &specialization = push.ubershader.specialization;
	specialization = p_list.base_specialization;
	specialization.use_directional_soft_shadows = p_list.use_directional_soft_shadow;
	specialization.use_light_projector = p_plan.projectors;
	specialization.use_light_soft_shadows = p_plan.soft_shadows;
	auto bind_scene = [&](RG::RasterPassBuilder &b) {
		b.import_uniform_set(Clustered::SCENE_UNIFORM_SET, renderer.render_base_uniform_set);
		b.import_uniform_set(Clustered::RENDER_PASS_UNIFORM_SET, p_list.render_pass_uniform_set);
		b.import_uniform_set(Clustered::TRANSFORMS_UNIFORM_SET, renderer.scene_shader.default_vec4_xform_uniform_set);
		for (uint32_t i = 0; i < GBUFFER_COUNT; ++i) {
			b.sampled_texture({ Clustered::MATERIAL_UNIFORM_SET, i }, surface.targets[i]);
		}
		b.sampled_texture({ Clustered::MATERIAL_UNIFORM_SET, GBUFFER_COUNT }, depth);
	};
	auto draw = [](RG::RasterContext &ctx, const Push &data) {
		ctx.push_constant(&data, sizeof(data));
		ctx.draw(3);
	};

	// Keep set 3 stable without allocating a mask when the shader skips its fetch.
	RG::TextureHandle mask = depth;
	if (resolve) {
		if (shadow_pipeline.is_null()) {
			const RID shader = renderer.scene_shader.get_deferred_shadow_shader();
			ERR_FAIL_COND_V(shader.is_null(), false);
			RD::AttachmentFormat attachment;
			attachment.format = RD::DATA_FORMAT_R8_UNORM;
			attachment.usage_flags = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;
			shadow_resolve.setup(shader, RD::RENDER_PRIMITIVE_TRIANGLES, {}, {}, {}, RD::PipelineColorBlendState::create_disabled());
			shadow_pipeline = shadow_resolve.get_render_pipeline(RD::INVALID_ID, pool.get_device()->framebuffer_format_create({ attachment }));
			ERR_FAIL_COND_V(shadow_pipeline.is_null(), false);
		}
		graph.add_raster_pass<Push>("Deferred Directional Shadow Resolve", [&](RG::RasterPassBuilder &b, Push &out) {
			out = push;
			b.set_pipeline(shadow_pipeline);
			bind_scene(b);
			RD::TextureFormat format;
			format.width = size.x;
			format.height = size.y;
			format.format = RD::DATA_FORMAT_R8_UNORM;
			mask = b.write_color(0, graph.create_texture("DirectionalShadowMask", format), RG::LoadOp::CLEAR, Color(1, 1, 1, 1)); }, draw);
	}

	graph.add_raster_pass<Push>("Deferred Clustered Lighting", [&](RG::RasterPassBuilder &b, Push &out) {
		out = push;
		out.uv_offset = debug_view;
		b.set_pipeline(pipeline);
		bind_scene(b);
		b.sampled_texture({ Clustered::MATERIAL_UNIFORM_SET, GBUFFER_COUNT + 1 }, mask);
		b.read_write_color(0, surface.color);
		if (specular.is_valid()) {
			b.read_write_color(1, surface.specular);
		} }, draw);

	if (graph.compile() != OK || graph.execute() != OK) {
		WARN_PRINT_ONCE("Deferred: using Forward+ for this view: " + graph.get_error());
		return false;
	}
	if (p_plan.forward_surfaces) {
		List special = p_list;
		special.subset = List::FORWARD_ONLY;
		renderer._render_list_with_draw_list(&special, p_forward_fb);
	}
	if (!reported_active) {
		print_verbose(vformat("Deferred: G-Buffer + clustered lighting active at %dx%d; %d deferred, %d forward-only opaque surfaces, separate specular: %s, debug: %d.", size.x, size.y, p_plan.gbuffer_surfaces, p_plan.forward_surfaces, specular.is_valid(), debug_view));
		if (resolve) {
			print_verbose(vformat("Deferred: R8 screen-space shadow resolve for directional light %d.", p_plan.shadow_light));
		}
		reported_active = true;
	}
	return true;
}

} // namespace RendererSceneRenderImplementation
