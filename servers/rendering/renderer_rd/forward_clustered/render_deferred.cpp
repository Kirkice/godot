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
#include "servers/rendering/renderer_rd/storage_rd/light_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"
#include "servers/rendering/rendering_server_default.h"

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
// SurfaceModel.a stores two shading-model bits and the six low instance bits.
constexpr uint32_t INLINE_INDEX_COUNT = 1u << 6;

constexpr uint32_t MASK_USAGE = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;
constexpr RD::DataFormat HISTORY_FORMAT = RD::DATA_FORMAT_R16G16_SFLOAT;

struct FilterPush {
	float inv_projection[16];
	float prev_clip_from_view[16];
};

struct SurfaceData {
	RG::TextureHandle targets[GBUFFER_COUNT];
	RG::TextureHandle color;
	RG::TextureHandle specular;
	RG::TextureHandle velocity;
};

void read_forward_lights(RG::RenderGraph &p_graph, RG::RasterPassBuilder &p_builder, const RenderDataRD &p_view, RG::BufferHandle p_clusters) {
	p_builder.read_scene_buffer(p_clusters);
	RendererRD::LightStorage *lights = RendererRD::LightStorage::get_singleton();
	if (p_view.uses_positional_shadows) {
		p_builder.read_scene_texture(p_graph.import_texture("ShadowAtlas", lights->shadow_atlas_get_texture(p_view.shadow_atlas)));
	}
	if (p_view.directional_shadow_count) {
		p_builder.read_scene_texture(p_graph.import_texture("DirectionalShadowAtlas", lights->directional_shadow_get_texture()));
	}
}
} // namespace

RenderDeferred::RenderDeferred(Clustered &p_renderer, bool p_vertex_shading) :
		renderer(p_renderer), pool(RD::get_singleton()) {
	debug_view = CLAMP(int(GLOBAL_GET("rendering/renderer/deferred_debug")), 0, 10);
	graph_debug = GLOBAL_GET("rendering/renderer/render_graph_debug");
	pool.set_reuse(GLOBAL_GET("rendering/renderer/render_graph_reuse"));
	half_size = GLOBAL_GET("rendering/renderer/deferred_shadow_half_size");
	temporal = GLOBAL_GET("rendering/renderer/deferred_shadow_temporal");
	RD *rd = pool.get_device();
	use_compute = GLOBAL_GET("rendering/renderer/deferred_compute");
	indices_8 = rd->texture_is_format_supported_for_usage(RD::DATA_FORMAT_R8_UINT, MASK_USAGE);
	indices_16 = rd->texture_is_format_supported_for_usage(RD::DATA_FORMAT_R16_UINT, MASK_USAGE);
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

RenderDeferred::~RenderDeferred() {
	if (filter_version.is_valid()) {
		filter_cache.clear();
		filter_shader.version_free(filter_version);
	}
}

RID RenderDeferred::get_filter_pipeline(bool p_accumulate) {
	RID &pipeline = filter_pipelines[p_accumulate];
	if (pipeline.is_valid()) {
		return pipeline;
	}
	if (filter_version.is_null()) {
		filter_shader.initialize(Vector<String>{ "\n" });
		filter_version = filter_shader.version_create();
		const RID shader = filter_shader.version_get_shader(filter_version, 0);
		ERR_FAIL_COND_V(shader.is_null(), RID());
		filter_cache.setup(shader, RD::RENDER_PRIMITIVE_TRIANGLES, {}, {}, {}, RD::PipelineColorBlendState::create_disabled());
	}
	RD::AttachmentFormat attachment;
	attachment.format = p_accumulate ? HISTORY_FORMAT : RD::DATA_FORMAT_R8_UNORM;
	attachment.usage_flags = MASK_USAGE;
	pipeline = filter_cache.get_render_pipeline(RD::INVALID_ID, pool.get_device()->framebuffer_format_create({ attachment }));
	return pipeline;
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
	result.view = p_data;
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
				result.gi_buffers |= (surface->owner->flags_cache & Clustered::INSTANCE_DATA_FLAG_USE_GI_BUFFERS) != 0;
			} else {
				result.forward_surfaces += info.repeat;
				result.forward_gi_buffers |= (surface->owner->flags_cache & Clustered::INSTANCE_DATA_FLAG_USE_GI_BUFFERS) != 0;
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

void RenderDeferred::configure_graph(RG::RenderGraph &p_graph, const Ref<RenderSceneBuffersRD> &p_buffers, const Ref<Buffers> &p_data) {
	p_graph.set_debug(graph_debug && !p_data->graph_reported, RSG::utilities->capturing_timestamps);
#ifdef DEBUG_ENABLED
	p_graph.watch_view(p_buffers->get_render_target(), p_buffers->get_internal_size());
#endif
}

bool RenderDeferred::render_depth(List &p_list, const Ref<RenderSceneBuffersRD> &p_buffers, const Ref<Buffers> &p_data, bool p_precleared) {
	// Submit before pre-opaque effects. These attachments belong to the view,
	// not the transient pool: other renderers consume them between graphs.
	RG::RenderGraph graph(pool);
	configure_graph(graph, p_buffers, p_data);
	const RG::LoadOp load = p_precleared ? RG::LoadOp::LOAD : RG::LoadOp::CLEAR;
	graph.add_scene_pass<RG::TextureHandle>("Depth Prepass", [&](RG::RasterPassBuilder &b, RG::TextureHandle &depth) {
		depth = b.write_depth(graph.import_texture("Depth", p_buffers->get_depth_texture(), p_precleared), load);
		if (p_list.pass_mode != Clustered::PASS_MODE_DEPTH) {
			b.write_color(0, graph.import_texture("NormalRoughness", p_data->get_normal_roughness(), p_precleared), load, Color(0, 0, 0, 0));
		}
		if (p_list.pass_mode == Clustered::PASS_MODE_DEPTH_NORMAL_ROUGHNESS_VOXEL_GI) {
			b.write_color(1, graph.import_texture("VoxelGI", p_data->get_voxelgi(), p_precleared), load, Color(0, 0, 0, 0));
		}
	}, [this, &p_list](RG::SceneDrawList &list) {
		p_list.framebuffer_format = list.format;
		renderer._render_list(list.list, list.format, &p_list, 0, p_list.element_count);
	});
	if (graph.compile() != OK || graph.execute() != OK) {
		WARN_PRINT_ONCE("Deferred: using the original depth prepass: " + graph.get_error());
		return false;
	}
	return true;
}

bool RenderDeferred::merge_specular(const Ref<RenderSceneBuffersRD> &p_buffers, const Ref<Buffers> &p_data, const Projection &p_camera, bool p_sss) {
	const Size2i size = p_buffers->get_internal_size();
	const RID color = p_buffers->get_internal_texture();
	const RID sampler = RendererRD::MaterialStorage::get_singleton()->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_LINEAR, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
	return submit_effects(p_buffers, p_data, [&](RG::RenderGraph &graph) {
		RG::TextureHandle diffuse = graph.import_texture("SceneColor", color);
		if (p_sss && size.x >= 8 && size.y >= 8) {
			const RG::TextureHandle depth = graph.import_texture("Depth", p_buffers->get_depth_texture());
			RD::TextureFormat format;
			format.width = size.x;
			format.height = size.y;
			format.format = RD::DATA_FORMAT_R16G16B16A16_SFLOAT;
			RG::TextureHandle intermediate = graph.create_texture("SSSIntermediate", format);
			using Params = RendererRD::SSEffects::SubSurfaceScatteringPushConstant;
			const Params params = renderer.ss_effects->sss_parameters(p_camera, size);
			const RID pipeline = renderer.ss_effects->sss_pipeline();
			auto scatter = [&](bool p_vertical, RG::TextureHandle p_src, RG::TextureHandle &r_dst) {
				graph.add_compute_pass<Params>(p_vertical ? "SSS Vertical" : "SSS Horizontal", [&](RG::ComputePassBuilder &b, Params &out) {
					out = params;
					out.vertical = p_vertical;
					b.set_pipeline(pipeline);
					b.sampled_texture({ 0, 0 }, p_src, sampler);
					r_dst = b.write_storage_texture({ 1, 0 }, r_dst);
					b.sampled_texture({ 2, 0 }, depth, sampler);
				}, [](RG::ComputeContext &ctx, const Params &data) {
					ctx.push_constant(&data, sizeof(data));
					ctx.dispatch_threads(data.screen_size[0], data.screen_size[1]);
				});
			};
			scatter(false, diffuse, intermediate);
			scatter(true, intermediate, diffuse);
		}
		graph.add_raster_pass<RG::TextureHandle>("Merge Specular", [&](RG::RasterPassBuilder &b, RG::TextureHandle &out) {
			const RID fb = FramebufferCacheRD::get_singleton()->get_cache(color);
			b.set_pipeline(renderer.copy_effects->get_additive_specular_pipeline(pool.get_device()->framebuffer_get_format(fb)));
			b.sampled_texture({ 0, 0 }, graph.import_texture("Specular", p_data->get_specular()), sampler);
			out = b.read_write_color(0, diffuse);
		}, [](RG::RasterContext &ctx, RG::TextureHandle) { ctx.draw(3); });
	});
}

bool RenderDeferred::render(const ViewPlan &p_plan, List &p_list, const Ref<RenderSceneBuffersRD> &p_buffers, const Ref<Buffers> &p_data, bool p_load, const Color &p_clear) {
	const RID color = p_buffers->get_internal_texture();
	const RID specular = p_list.color_pass_flags & Clustered::COLOR_PASS_FLAG_SEPARATE_SPECULAR ? p_data->get_specular() : RID();
	// Non-multimesh repetitions index individual elements; multimeshes share their base.
	const uint64_t end = uint64_t(p_list.element_offset) + p_list.element_count;
	const bool inline_index = end <= INLINE_INDEX_COUNT;
	renderer.scene_shader.enable_deferred_shader_group(inline_index);
	const bool compute = use_compute && debug_view == 0 && p_buffers->get_can_be_storage() && p_buffers->get_base_data_format() == RD::DATA_FORMAT_R16G16B16A16_SFLOAT;
	// The cluster builder has finished by the opaque pass. A geometry-only frame
	// already has its final indirect lighting and emission in the scene targets.
	const uint32_t omni = p_data->cluster_builder->get_cluster_count_by_type(ClusterBuilderRD::ELEMENT_TYPE_OMNI_LIGHT);
	const uint32_t spot = p_data->cluster_builder->get_cluster_count_by_type(ClusterBuilderRD::ELEMENT_TYPE_SPOT_LIGHT);
	const bool lighting_needed = debug_view || p_plan.view->directional_light_count || omni || spot || p_list.base_specialization.cluster_has_area_light;
	RID pipeline;
	if (lighting_needed) {
		pipeline = compute ? renderer.scene_shader.get_deferred_compute_pipeline(specular.is_valid()) : get_pipeline(color, specular);
		if (pipeline.is_null()) {
			return false;
		}
	}

	RG::RenderGraph graph(pool);
	configure_graph(graph, p_buffers, p_data);
	const RG::TextureHandle depth = graph.import_texture("Depth", p_buffers->get_depth_texture());
	const RG::BufferHandle clusters = graph.import_buffer("Clusters", p_plan.view->cluster_buffer, { p_data->cluster_builder->get_cluster_buffer_size() });
	const Size2i size = p_buffers->get_internal_size();
	List geometry = p_list;
	geometry.subset = List::GBUFFER;
	geometry.gbuffer_inline_index = inline_index;
	// Both opaque material paths fold indirect lighting into the scene targets.
	auto read_indirect = [&](RG::RasterPassBuilder &b, bool p_gi) {
		if (p_gi) {
			b.read_scene_texture(graph.import_texture("GIAmbient", p_buffers->get_texture(RB_SCOPE_GI, RB_TEX_AMBIENT)));
			b.read_scene_texture(graph.import_texture("GIReflection", p_buffers->get_texture(RB_SCOPE_GI, RB_TEX_REFLECTION)));
		}
		const uint32_t flags = renderer.scene_state.ubo.ss_effects_flags;
		if (flags & Clustered::SCREEN_SPACE_EFFECTS_FLAGS_USE_SSAO) {
			b.read_scene_texture(graph.import_texture("SSAO", p_buffers->get_texture(RB_SCOPE_SSAO, RB_FINAL)));
		}
		if (flags & Clustered::SCREEN_SPACE_EFFECTS_FLAGS_USE_SSIL) {
			b.read_scene_texture(graph.import_texture("SSIL", p_buffers->get_texture(RB_SCOPE_SSIL, RB_FINAL)));
		}
		if ((flags & Clustered::SCREEN_SPACE_EFFECTS_FLAGS_USE_SSR) && !p_plan.view->transparent_bg) {
			const bool half = p_data->ss_effects_data.ssr.half_size;
			b.read_scene_texture(graph.import_texture("SSR", p_buffers->get_texture(RB_SCOPE_SSR, half ? RB_FINAL : RB_SSR)));
			if (!half) {
				b.read_scene_texture(graph.import_texture("SSRMipLevel", p_buffers->get_texture(RB_SCOPE_SSR, RB_MIP_LEVEL)));
			}
		}
	};
	SurfaceData surface = graph.add_scene_pass<SurfaceData>("Deferred G-Buffer", [&](RG::RasterPassBuilder &b, SurfaceData &out) {
		b.read_depth(depth);
		b.read_scene_buffer(clusters); // Decals and reflection probes.
		read_indirect(b, p_plan.gi_buffers);
		out.color = b.write_color(0, graph.import_texture("SceneColor", color, p_load), p_load ? RG::LoadOp::LOAD : RG::LoadOp::CLEAR, p_clear);
		if (specular.is_valid()) {
			out.specular = b.write_color(1, graph.import_texture("Specular", specular, false), RG::LoadOp::CLEAR, Color(0, 0, 0, 0));
		}
		if (p_list.color_pass_flags & Clustered::COLOR_PASS_FLAG_MOTION_VECTORS) {
			out.velocity = b.write_color(2, graph.import_texture("Velocity", p_buffers->get_velocity_buffer(false), false), RG::LoadOp::CLEAR, Color(0, 0, 0, 0));
		}
		RD::TextureFormat format;
		format.width = size.x;
		format.height = size.y;
		// Keep the same allocation when lights enter or leave the view.
		format.usage_bits = MASK_USAGE;
		for (uint32_t i = 0; i < GBUFFER_COUNT; ++i) {
			format.format = GBUFFER_FORMATS[i];
			if (i == 3) {
				if (inline_index) {
					// Preserve the lighting descriptor layout without allocating a fourth attachment.
					out.targets[i] = graph.import_texture("InlineIndexDefault", RendererRD::TextureStorage::get_singleton()->texture_rd_get_default(RendererRD::TextureStorage::DEFAULT_RD_TEXTURE_2D_UINT));
					break;
				}
				if (indices_8 && end <= (INLINE_INDEX_COUNT << 8)) {
					format.format = RD::DATA_FORMAT_R8_UINT;
				} else if (indices_16 && end <= (INLINE_INDEX_COUNT << 16)) {
					format.format = RD::DATA_FORMAT_R16_UINT;
				}
			}
			// Only the model ID is read on background and forward-only pixels.
			out.targets[i] = b.write_color(GBUFFER_FIRST + i, graph.create_texture(GBUFFER_NAMES[i], format), i == 2 ? RG::LoadOp::CLEAR : RG::LoadOp::DONT_CARE, Color(0, 0, 0, 0));
		} }, [this, &geometry](RG::SceneDrawList &list) { renderer._render_list(list.list, list.format, &geometry, 0, geometry.element_count); });

	using Push = Clustered::SceneState::PushConstant;
	Push push = {};
	// Fullscreen flags: bit 0 is the shadow downsample shift, bit 1 skips the high index fetch.
	push.multimesh_motion_vectors_current_offset = inline_index ? 2u : 0u;
	// Attribute-only debug views don't need any direct lighting.
	const RenderDataRD &view = *p_plan.view;
	const RenderSceneDataRD &scene = *view.scene_data;
	const bool resolve = view.shadow_light_instance.is_valid() && (debug_view == 0 || debug_view >= 7);
	RendererRD::LightStorage *lights = RendererRD::LightStorage::get_singleton();
	RG::TextureHandle directional_atlas;
	if (resolve) {
		directional_atlas = graph.import_texture("DirectionalShadowAtlas", lights->directional_shadow_get_texture());
	}
	auto &history = p_data->shadow_history;
	RG::HistoryRegistry::Access access;
	RG::PassID history_writer = RG::INVALID;
	const uint64_t frame = RSG::rasterizer->get_frame_number();
	if (resolve && temporal && !scene.cam_orthogonal && debug_view != 9) {
		RD::TextureFormat format;
		format.width = size.x;
		format.height = size.y;
		format.format = HISTORY_FORMAT;
		format.usage_bits = MASK_USAGE;
		const bool cut = history.camera_id != scene.camera ||
				history.direction.dot(view.shadow_light_direction) <= 0.999f ||
				history.camera.origin.distance_squared_to(scene.cam_transform.origin) >= 25.0f ||
				history.camera.basis.get_column(2).dot(scene.cam_transform.basis.get_column(2)) <= 0.8f;
		access = p_data->histories.acquire(SNAME("DirectionalShadow"), 0, view.shadow_light_instance, frame, format, cut);
	}
	const bool accumulate = access.current.is_valid();
	push.base_index = resolve ? view.shadow_light_index : UINT32_MAX;
	auto &specialization = push.ubershader.specialization;
	specialization = p_list.base_specialization;
	specialization.use_directional_soft_shadows = p_list.use_directional_soft_shadow;
	specialization.use_light_projector = p_plan.projectors;
	specialization.use_light_soft_shadows = p_plan.soft_shadows;
	auto bind_scene = [&](RG::PassBuilder &b, RID p_compute_shader = RID()) {
		auto bind_set = [&](uint32_t p_index, RID p_set) {
			// Stage visibility is part of the descriptor layout. Reuse the resources, not the raster set.
			if (p_compute_shader.is_valid()) {
				const LocalVector<RD::Uniform> *bindings = pool.get_device()->uniform_set_get_bindings(p_set);
				ERR_FAIL_NULL(bindings);
				p_set = UniformSetCacheRD::get_singleton()->get_cache_vec(p_compute_shader, p_index, *bindings);
			}
			b.import_uniform_set(p_index, p_set);
		};
		bind_set(Clustered::SCENE_UNIFORM_SET, renderer.render_base_uniform_set);
		bind_set(Clustered::RENDER_PASS_UNIFORM_SET, p_list.render_pass_uniform_set);
		bind_set(Clustered::TRANSFORMS_UNIFORM_SET, renderer.scene_shader.default_vec4_xform_uniform_set);
		for (uint32_t i = 0; i < GBUFFER_COUNT; ++i) {
			b.sampled_texture({ Clustered::MATERIAL_UNIFORM_SET, i }, surface.targets[i]);
		}
		b.sampled_texture({ Clustered::MATERIAL_UNIFORM_SET, GBUFFER_COUNT }, depth);
	};
	auto draw = [](RG::RasterContext &ctx, const auto &data) {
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
			attachment.usage_flags = MASK_USAGE;
			shadow_resolve.setup(shader, RD::RENDER_PRIMITIVE_TRIANGLES, {}, {}, {}, RD::PipelineColorBlendState::create_disabled());
			shadow_pipeline = shadow_resolve.get_render_pipeline(RD::INVALID_ID, pool.get_device()->framebuffer_format_create({ attachment }));
			ERR_FAIL_COND_V(shadow_pipeline.is_null(), false);
		}
		graph.add_raster_pass<Push>("Deferred Directional Shadow Resolve", [&](RG::RasterPassBuilder &b, Push &out) {
			out = push;
			// Fullscreen draws repurpose the unused multimesh offsets for scale and disk phase.
			out.multimesh_motion_vectors_current_offset |= uint32_t(half_size);
			out.multimesh_motion_vectors_previous_offset = accumulate ? (frame % 16) + 1 : 0;
			b.set_pipeline(shadow_pipeline);
			bind_scene(b);
			b.read_imported({ Clustered::RENDER_PASS_UNIFORM_SET, 6 }, directional_atlas);
			RD::TextureFormat format;
			format.width = half_size ? (size.x + 1) / 2 : size.x;
			format.height = half_size ? (size.y + 1) / 2 : size.y;
			format.format = RD::DATA_FORMAT_R8_UNORM;
			mask = b.write_color(0, graph.create_texture("DirectionalShadowMask", format), RG::LoadOp::CLEAR, Color(1, 1, 1, 1)); }, draw);
	}

	RG::TextureHandle previous_mask;
	Projection projection;
	if (resolve && debug_view != 9 && (half_size || accumulate)) {
		const RID filter = get_filter_pipeline(accumulate);
		ERR_FAIL_COND_V(filter.is_null(), false);
		Projection correction;
		correction.set_depth_correction(scene.flip_y);
		correction.add_jitter_offset(scene.taa_jitter);
		projection = correction * scene.cam_projection;
		const RID sampler = RendererRD::MaterialStorage::get_singleton()->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
		graph.add_raster_pass<FilterPush>("Deferred Shadow Reconstruction", [&](RG::RasterPassBuilder &b, FilterPush &out) {
			b.set_pipeline(filter);
			RendererRD::MaterialStorage::store_camera(projection.inverse(), out.inv_projection);
			RG::TextureHandle previous = depth; // Zero reprojection disables the history fetch.
			RG::TextureHandle target;
			if (accumulate) {
				history_writer = b.get_id();
				target = graph.import_texture("ShadowHistoryNext", access.current, false);
				if (debug_view == 10) {
					b.side_effect(); // The preview reads the old frame, but the next frame needs this write.
				}
				if (access.previous.is_valid() && Math::is_equal_approx(history.projection[1][1], projection[1][1])) {
					previous = graph.import_texture("ShadowHistory", access.previous);
					previous_mask = previous;
					const Projection reprojection = history.projection * Projection(history.camera.affine_inverse() * scene.cam_transform);
					RendererRD::MaterialStorage::store_camera(reprojection, out.prev_clip_from_view);
				}
			} else {
				RD::TextureFormat format;
				format.width = size.x;
				format.height = size.y;
				format.format = RD::DATA_FORMAT_R8_UNORM;
				target = graph.create_texture("UpsampledShadow", format);
			}
			b.sampled_texture({ 0, 0 }, mask, sampler);
			b.sampled_texture({ 0, 1 }, depth, sampler);
			b.sampled_texture({ 0, 2 }, surface.targets[1], sampler);
			b.sampled_texture({ 0, 3 }, previous, sampler);
			b.sampled_texture({ 0, 4 }, surface.targets[2], sampler);
			mask = b.write_color(0, target, RG::LoadOp::DONT_CARE); }, draw);
	}

	auto bind_lighting = [&](RG::PassBuilder &b, Push &out) {
		out = push;
		out.uv_offset = debug_view;
		if (debug_view == 10) {
			mask = previous_mask.is_valid() ? previous_mask : depth;
			if (!previous_mask.is_valid()) {
				out.base_index = UINT32_MAX;
			}
		}
		b.set_pipeline(pipeline);
		bind_scene(b, compute ? pool.get_device()->pipeline_get_info(pipeline, RD::PIPELINE_TYPE_COMPUTE).shader : RID());
		if (debug_view == 0) {
			if (!compute || omni || spot || p_list.base_specialization.cluster_has_area_light) {
				b.read_imported({ Clustered::RENDER_PASS_UNIFORM_SET, 9 }, clusters);
			}
			if (view.uses_positional_shadows) {
				b.read_imported({ Clustered::RENDER_PASS_UNIFORM_SET, 5 }, graph.import_texture("ShadowAtlas", lights->shadow_atlas_get_texture(view.shadow_atlas)));
			}
			// The first shadowed sun uses the resolved mask; others sample the atlas.
			if (view.directional_shadow_count > 1) {
				b.read_imported({ Clustered::RENDER_PASS_UNIFORM_SET, 6 }, directional_atlas);
			}
		}
		b.sampled_texture({ Clustered::MATERIAL_UNIFORM_SET, GBUFFER_COUNT + 1 }, mask);
	};
	if (lighting_needed && compute) {
		graph.add_compute_pass<Push>("Deferred Compute Lighting", [&](RG::ComputePassBuilder &b, Push &out) {
			bind_lighting(b, out);
			out.multimesh_motion_vectors_previous_offset = (omni ? 1u : 0u) | (spot ? 2u : 0u) | (MAX(omni, spot) >= 8 ? 4u : 0u);
			surface.color = b.read_write_storage_texture({ Clustered::MATERIAL_UNIFORM_SET, GBUFFER_COUNT + 2 }, surface.color);
			if (specular.is_valid()) {
				surface.specular = b.read_write_storage_texture({ Clustered::MATERIAL_UNIFORM_SET, GBUFFER_COUNT + 3 }, surface.specular);
			} }, [size](RG::ComputeContext &ctx, const Push &data) {
			ctx.push_constant(&data, sizeof(data));
			ctx.dispatch_threads(size.x, size.y, 1); });
	} else if (lighting_needed) {
		graph.add_raster_pass<Push>(debug_view && debug_view != 7 ? "Deferred Resource Preview" : "Deferred Clustered Lighting", [&](RG::RasterPassBuilder &b, Push &out) {
			bind_lighting(b, out);
			surface.color = b.read_write_color(0, surface.color);
			if (specular.is_valid()) {
				surface.specular = b.read_write_color(1, surface.specular);
			} }, draw);
	}

	if (p_plan.forward_surfaces) {
		// SSS strength is written by the forward-only materials, not the G-buffer.
		graph.add_scene_pass<RG::TextureHandle>("Forward Opaque", [&](RG::RasterPassBuilder &b, RG::TextureHandle &out) {
			read_forward_lights(graph, b, view, clusters);
			read_indirect(b, p_plan.forward_gi_buffers);
			if (renderer.scene_shader.depth_prepass_enabled) {
				b.read_depth(depth);
			} else {
				b.read_write_depth(depth);
			}
			out = b.read_write_color(0, surface.color);
			if (surface.specular.is_valid()) {
				b.read_write_color(1, surface.specular);
			}
			if (surface.velocity.is_valid()) {
				b.read_write_color(2, surface.velocity);
			}
		}, [this, &p_list](RG::SceneDrawList &list) {
			List special = p_list;
			special.subset = List::FORWARD_ONLY;
			special.framebuffer_format = list.format;
			renderer._render_list(list.list, list.format, &special, 0, special.element_count);
		}, GBUFFER_FIRST);
	}

	const bool submitted = graph.compile() == OK && graph.execute() == OK;
	if (accumulate && p_data->histories.commit(access, graph.get_order().has(history_writer), submitted)) {
		history.camera_id = scene.camera;
		history.direction = view.shadow_light_direction;
		history.camera = scene.cam_transform;
		history.projection = projection;
	}
	if (!submitted) {
		WARN_PRINT_ONCE("Deferred: using Forward+ for this view: " + graph.get_error());
		return false;
	}
	if (!p_data->graph_reported) {
		print_verbose(vformat("Deferred: G-Buffer + clustered lighting active at %dx%d; %d deferred, %d forward-only opaque surfaces, separate specular: %s, debug: %d.", size.x, size.y, p_plan.gbuffer_surfaces, p_plan.forward_surfaces, specular.is_valid(), debug_view));
		if (resolve) {
			print_verbose(vformat("Deferred: R8 screen-space shadow resolve for directional light %d, half size: %s, temporal: %s.", view.shadow_light_index, half_size, accumulate));
		}
	}
	return true;
}

bool RenderDeferred::render_motion(const RenderDataRD &p_view, List &p_list, const Ref<Buffers> &p_data) {
	const Ref<RenderSceneBuffersRD> &rb = p_view.render_buffers;
	return submit_effects(rb, p_data, [&](RG::RenderGraph &graph) {
		graph.add_scene_pass<RG::TextureHandle>("Motion Vectors", [&](RG::RasterPassBuilder &b, RG::TextureHandle &out) {
			read_forward_lights(graph, b, p_view, graph.import_buffer("Clusters", p_view.cluster_buffer, { p_data->cluster_builder->get_cluster_buffer_size() }));
			const auto depth = graph.import_texture("Depth", rb->get_depth_texture());
			if (renderer.scene_shader.depth_prepass_enabled) {
				b.read_depth(depth);
			} else {
				b.read_write_depth(depth);
			}
			b.read_write_color(0, graph.import_texture("SceneColor", rb->get_internal_texture()));
			if (p_list.color_pass_flags & Clustered::COLOR_PASS_FLAG_SEPARATE_SPECULAR) {
				b.read_write_color(1, graph.import_texture("Specular", p_data->get_specular()));
			}
			out = b.read_write_color(2, graph.import_texture("Velocity", rb->get_velocity_buffer(false)));
		}, [this, &p_list](RG::SceneDrawList &list) {
			p_list.framebuffer_format = list.format;
			renderer._render_list(list.list, list.format, &p_list, 0, p_list.element_count);
		}, GBUFFER_FIRST);
	});
}

bool RenderDeferred::render_transparent(const RenderDataRD &p_view, List &p_list, const Ref<Buffers> &p_data) {
	const Ref<RenderSceneBuffersRD> &rb = p_view.render_buffers;
	return submit_effects(rb, p_data, [&](RG::RenderGraph &graph) {
		graph.add_scene_pass<RG::TextureHandle>("Transparent", [&](RG::RasterPassBuilder &b, RG::TextureHandle &out) {
			read_forward_lights(graph, b, p_view, graph.import_buffer("Clusters", p_view.cluster_buffer, { p_data->cluster_builder->get_cluster_buffer_size() }));
			if (renderer.scene_state.used_screen_texture) {
				b.read_scene_texture(graph.import_texture("ScreenCopy", rb->get_back_buffer_texture()));
			}
			if (renderer.scene_state.used_depth_texture) {
				b.read_scene_texture(graph.import_texture("DepthCopy", rb->get_texture(RB_SCOPE_BUFFERS, RB_TEX_BACK_DEPTH)));
			}
			if (renderer.scene_state.used_normal_texture) {
				b.read_scene_texture(graph.import_texture("NormalRoughness", p_data->get_normal_roughness()));
			}
			const RG::TextureHandle depth = graph.import_texture("Depth", rb->get_depth_texture());
			if (renderer.scene_state.alpha_writes_depth_stencil) {
				b.read_write_depth(depth);
			} else {
				b.read_depth(depth);
			}
			out = b.read_write_color(0, graph.import_texture("SceneColor", rb->get_internal_texture()));
		}, [this, &p_list](RG::SceneDrawList &list) {
			p_list.framebuffer_format = list.format;
			renderer._render_list(list.list, list.format, &p_list, 0, p_list.element_count);
		}, GBUFFER_FIRST);
	});
}

} // namespace RendererSceneRenderImplementation
