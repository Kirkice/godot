/**************************************************************************/
/*  dlss.cpp                                                              */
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

#include "dlss.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/os/os.h"
#include "servers/rendering/renderer_rd/effects/copy_effects.h"
#include "servers/rendering/renderer_rd/render_graph.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/renderer_viewport.h"
#include "servers/rendering/rendering_server_default.h"

#include "drivers/d3d12/rendering_device_driver_d3d12.h"

namespace RendererRD {

DLSSEffect::DLSSEffect() {
	if (!Engine::get_singleton()->is_editor_hint() && OS::get_singleton()->get_current_rendering_driver_name() == "d3d12") {
		mode = GLOBAL_GET("rendering/anti_aliasing/quality/nvidia_dlss");
	}
}

void DLSSEffect::_callback(RDD *p_driver, RDD::CommandBufferID p_command_buffer, void *p_userdata) {
	Dispatch *args = static_cast<Dispatch *>(p_userdata);
	ID3D12Resource **textures = args->textures;
	static_cast<RenderingDeviceDriverD3D12 *>(p_driver)->dlss_evaluate(p_command_buffer, textures[0], textures[1], textures[2], textures[3], args->jitter, args->reset, args->pass, textures[4], args->settings);
	args->owner->dispatches.free(args);
}

bool DLSSEffect::_dispatch(const RenderDataRD *p_data, CopyEffects &p_copy, Size2i p_size, RID p_color, RID p_depth, RID p_motion, RID p_output, int p_pass, RID p_mask, const RenderingServerTypes::DLSSNRSettings &p_settings) {
	RD *rd = RD::get_singleton();
	ERR_FAIL_COND_V(p_output.is_null(), false);
	RD::CallbackResource resources[] = {
		{ p_color, RD::CALLBACK_RESOURCE_TYPE_TEXTURE, RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE },
		{ p_depth, RD::CALLBACK_RESOURCE_TYPE_TEXTURE, RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE },
		{ p_motion, RD::CALLBACK_RESOURCE_TYPE_TEXTURE, RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE },
		{ p_output, RD::CALLBACK_RESOURCE_TYPE_TEXTURE, RD::CALLBACK_RESOURCE_USAGE_STORAGE_IMAGE_READ_WRITE },
		{ p_mask, RD::CALLBACK_RESOURCE_TYPE_TEXTURE, RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE },
	};
	const uint32_t count = p_mask.is_valid() ? 5 : 4;
	Dispatch *args = dispatches.alloc();
	args->owner = this;
	args->pass = p_pass;
	args->settings = p_settings;
	args->reset = reset || (p_pass && last_neural_frame + 1 != last_frame);
	args->jitter = p_data->scene_data->taa_jitter * Vector2(p_size) * 0.5f;
	for (uint32_t i = 0; i < count; i++) {
		args->textures[i] = reinterpret_cast<ID3D12Resource *>(rd->get_driver_resource(RD::DRIVER_RESOURCE_TEXTURE, resources[i].rid));
	}

	// Callback execution is deferred. If NGX declines the frame, copy back this frame, never stale history.
	rd->draw_command_begin_label(p_pass ? Span<char>("DLSS 5 Neural Rendering") : Span<char>("NVIDIA DLAA"));
	p_copy.copy_to_rect(p_color, p_output, Rect2i(Point2i(), p_size));
	RENDER_TIMESTAMP(p_pass ? "DLSS Neural Rendering" : "NVIDIA DLAA");
	const Error err = rd->driver_callback_add(_callback, args, VectorView<RD::CallbackResource>(resources, count));
	RENDER_TIMESTAMP(p_pass ? "DLSS Neural Rendering Resolve" : "NVIDIA DLAA Resolve");
	if (err != OK) {
		dispatches.free(args);
	}
	rd->draw_command_end_label();
	return err == OK;
}

bool DLSSEffect::process_dlaa(const RenderDataRD *p_data, CopyEffects &p_copy, RG::RenderGraph *p_graph) {
	RenderSceneBuffersRD *rb = p_data->render_buffers.ptr();
	if (rb->get_view_count() != 1 || rb->get_internal_size() != rb->get_target_size() || rb->get_msaa_3d() != RSE::VIEWPORT_MSAA_DISABLED || p_data->transparent_bg) {
		return false;
	}

	// Never share a device's temporal history with SubViewports, XR or other windows.
	const RendererViewport::Viewport *main_view = nullptr;
	for (const RendererViewport::Viewport *view : RSG::viewport->active_viewports) {
		if (view->viewport_to_screen == DisplayServerEnums::MAIN_WINDOW_ID && view->render_target == rb->get_render_target() && !view->use_xr) {
			main_view = view;
			break;
		}
	}
	if (!main_view || main_view->size != rb->get_internal_size() || !static_cast<RenderingDeviceDriverD3D12 *>(RD::get_singleton()->get_device_driver())->dlss_available()) {
		return false;
	}

	const uint64_t frame = RSG::rasterizer->get_frame_number();
	const RID color = rb->get_internal_texture();
	reset = last_color != color || last_camera != main_view->camera || last_frame + 1 != frame;
	const Size2i size = rb->get_internal_size();
	const RID output = rb->create_texture(SNAME("DLSS"), SNAME("output"), RD::DATA_FORMAT_R16G16B16A16_SFLOAT, RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT);
	const RID depth = rb->get_depth_texture();
	const RID motion = rb->get_velocity_buffer(false);
	bool submitted = false;
	auto evaluate = [&]() { submitted = _dispatch(p_data, p_copy, size, color, depth, motion, output); };
	auto resolve = [&]() {
		if (submitted) {
			p_copy.copy_to_rect(output, color, Rect2i(Point2i(), size));
		}
	};
	if (p_graph) {
		const auto scene = p_graph->import_texture("SceneColor", color);
		RG::TextureHandle result;
		p_graph->add_effect_pass("NVIDIA DLAA", [&](RG::EffectPassBuilder &b) {
			b.read(scene);
			b.read(p_graph->import_texture("Depth", depth));
			b.read(p_graph->import_texture("Velocity", motion));
			result = b.write(p_graph->import_texture("DLAAOutput", output, false));
		}, evaluate);
		p_graph->add_effect_pass("DLAA Resolve", [&](RG::EffectPassBuilder &b) {
			b.read(result);
			b.write(scene);
		}, resolve);
		if (p_graph->compile() != OK || p_graph->execute() != OK) {
			WARN_PRINT_ONCE("DLAA: using direct recording: " + p_graph->get_error());
			p_graph = nullptr;
		}
	}
	if (!p_graph) {
		evaluate();
		resolve();
	}
	if (!submitted) {
		return false;
	}
	last_color = color;
	last_camera = main_view->camera;
	last_frame = frame;
	return true;
}

void DLSSEffect::process_neural_rendering(const RenderDataRD *p_data, CopyEffects &p_copy, RG::RenderGraph *p_graph) {
	RS *rs = RS::get_singleton();
	RenderSceneBuffersRD *rb = p_data->render_buffers.ptr();
	TextureStorage *storage = TextureStorage::get_singleton();
	const RID target = rb->get_render_target();
	// NR consumes display-encoded, HUD-free SDR, not the linear HDR input used by DLAA.
	if (storage->render_target_is_using_hdr(target) || storage->render_target_get_msaa(target) != RSE::VIEWPORT_MSAA_DISABLED) {
		WARN_PRINT_ONCE("DLSS Neural Rendering requires SDR and no 2D MSAA. Keeping DLAA.");
		return;
	}
	const Size2i native_size = rb->get_internal_size();
	Size2i work_size;
	bool needs_mask = false;
	RD *rd = RD::get_singleton();
	RenderingServerTypes::DLSSNRSettings settings = rs->get_dlss_neural_rendering_settings();
	if (!static_cast<RenderingDeviceDriverD3D12 *>(rd->get_device_driver())->dlss_nr_available(native_size, rs->get_dlss_neural_rendering_resolution(), work_size, needs_mask, settings.passes)) {
		return;
	}

	RENDER_TIMESTAMP("DLSS Neural Rendering Prepare");
	const StringName &scope = SNAME("DLSS_NR");
	if (last_work_size != work_size) {
		rb->clear_context(scope);
		last_work_size = work_size;
	}
	const auto work_texture = [&](const StringName &p_name, RD::DataFormat p_format) {
		return rb->create_texture(scope, p_name, p_format, RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT, RD::TEXTURE_SAMPLES_1, work_size);
	};
	const RID original = storage->render_target_get_rd_texture(target);
	RID input = original;
	RID depth = rb->get_depth_texture();
	RID motion = rb->get_velocity_buffer(false);
	const bool scaled = work_size != native_size;
	if (scaled) {
		input = work_texture(SNAME("color"), RD::DATA_FORMAT_R16G16B16A16_SFLOAT);
		const RID small_depth = work_texture(SNAME("depth"), RD::DATA_FORMAT_R32_SFLOAT);
		const RID small_motion = work_texture(SNAME("motion"), RD::DATA_FORMAT_R16G16_SFLOAT);
		ERR_FAIL_COND(input.is_null() || small_depth.is_null() || small_motion.is_null());
		depth = small_depth;
		motion = small_motion;
	}

	RID mask;
	if (needs_mask) {
		const bool init_mask = !rb->has_texture(scope, SNAME("control_mask"));
		mask = rb->create_texture(scope, SNAME("control_mask"), RD::DATA_FORMAT_R8G8B8A8_UNORM, RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT, RD::TEXTURE_SAMPLES_1, work_size);
		ERR_FAIL_COND(mask.is_null());
		if (init_mask && rd->texture_clear(mask, Color(1, 1, 1, 1), 0, 1, 0, 1) != OK) {
			rb->clear_context(scope);
			return;
		}
	}

	const float intensity = rs->get_dlss_neural_rendering_intensity();
	const float color = rs->get_dlss_neural_rendering_color_strength();
	const float detail = rs->get_dlss_neural_rendering_detail_strength();
	const int debug = rs->get_dlss_neural_rendering_debug();
	// DLAA's scratch image is no longer needed after tonemapping. Use it directly
	// for native NR, or as the destination of the full-resolution composite.
	const RID resolved = rb->get_texture(SNAME("DLSS"), SNAME("output"));
	const bool direct = !scaled && (debug == 3 || (debug == 0 && intensity == 1 && color == 1 && detail == 1));
	const RID output = direct ? resolved : work_texture(SNAME("output"), RD::DATA_FORMAT_R16G16B16A16_SFLOAT);
	// Keep the original work image for the final residual. Each RD callback
	// declares the previous pass's output as an SRV, ordering the UAV writes.
	const RID scratch = settings.passes > 1 ? work_texture(SNAME("scratch"), RD::DATA_FORMAT_R16G16B16A16_SFLOAT) : RID();
	const bool present = debug != 2 && (debug == 3 || (intensity != 0 && (color != 0 || detail != 0)));
	const RID native_depth = rb->get_depth_texture();
	const RID native_motion = rb->get_velocity_buffer(false);
	auto prepare = [&]() { return compositor.prepare(original, native_depth, native_motion, input, depth, motion, work_size); };
	auto composite = [&]() { return compositor.resolve(original, input, output, resolved, native_size, intensity, color, detail, debug); };
	auto blit = [&]() {
		const RID framebuffer = storage->render_target_get_rd_framebuffer(target);
		p_copy.copy_to_fb_rect(resolved, framebuffer, Rect2i(Point2i(), native_size), false, false, false, false, RID(), false, true);
		RENDER_TIMESTAMP("DLSS Neural Rendering End");
	};
	auto destination = [&](int p_pass) { return (settings.passes - p_pass) % 2 == 0 ? output : scratch; };
	auto evaluate = [&](int p_pass) {
		const RID source = p_pass == 1 ? input : destination(p_pass - 1);
		if (!_dispatch(p_data, p_copy, work_size, source, depth, motion, destination(p_pass), p_pass, mask, settings)) {
			return false;
		}
		if (p_pass == settings.passes) {
			last_neural_frame = last_frame;
		}
		return true;
	};

	if (p_graph) {
		RG::RenderGraph &graph = *p_graph;
		const auto display = graph.import_texture("DisplayColor", original);
		const auto full_depth = graph.import_texture("Depth", native_depth);
		auto guide = full_depth;
		auto velocity = graph.import_texture("Velocity", native_motion);
		auto prepared = display;
		bool ok = true;
		if (scaled) {
			graph.add_effect_pass("DLSS NR Prepare", [&](RG::EffectPassBuilder &b) {
				b.read(display);
				b.read(full_depth);
				b.read(velocity);
				prepared = b.write(graph.import_texture("NRInput", input, false));
				guide = b.write(graph.import_texture("NRDepth", depth, false));
				velocity = b.write(graph.import_texture("NRVelocity", motion, false));
			}, [&]() { ok = prepare(); });
		}
		auto source = prepared;
		auto result = graph.import_texture("NROutput", output, false);
		RG::TextureHandle ping;
		if (scratch.is_valid()) {
			ping = graph.import_texture("NRScratch", scratch, false);
		}
		for (int pass = 1; pass <= settings.passes; pass++) {
			graph.add_effect_pass("DLSS Neural Rendering " + itos(pass), [&](RG::EffectPassBuilder &b) {
				b.read(source);
				b.read(guide);
				b.read(velocity);
				if (mask.is_valid()) {
					b.read(graph.import_texture("NRControlMask", mask));
				}
				auto &dst = destination(pass) == output ? result : ping;
				dst = b.write(dst);
				source = dst;
			}, [&, pass]() { ok = ok && evaluate(pass); });
		}
		if (present) {
			if (!direct) {
				graph.add_effect_pass("DLSS NR Composite", [&](RG::EffectPassBuilder &b) {
					b.read(display);
					b.read(result);
					if (scaled) {
						b.read(prepared);
						b.read(full_depth);
						b.read(guide);
					}
					source = b.write(graph.import_texture("NRResolved", resolved, false));
				}, [&]() { ok = ok && composite(); });
			}
			graph.add_effect_pass("DLSS NR Present", [&](RG::EffectPassBuilder &b) {
				b.read(source);
				b.write_color(display);
			}, [&]() {
				if (ok) {
					blit();
				}
			}, RG::PassType::RASTER);
		}
		if (graph.compile() == OK && graph.execute() == OK) {
			return;
		}
		WARN_PRINT_ONCE("DLSS NR: using direct recording: " + graph.get_error());
	}

	if (scaled && !prepare()) {
		return;
	}
	for (int pass = 1; pass <= settings.passes; pass++) {
		if (!evaluate(pass)) {
			return;
		}
	}
	if (present && (direct || composite())) {
		blit();
	}
}

} // namespace RendererRD

#endif // GODOT_NGX_ENABLED
