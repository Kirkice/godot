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

bool DLSSEffect::process_dlaa(const RenderDataRD *p_data, CopyEffects &p_copy) {
	if (!mode) {
		return false;
	}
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
	if (!_dispatch(p_data, p_copy, size, color, rb->get_depth_texture(), rb->get_velocity_buffer(false), output)) {
		return false;
	}
	p_copy.copy_to_rect(output, color, Rect2i(Point2i(), size));
	last_color = color;
	last_camera = main_view->camera;
	last_frame = frame;
	return true;
}

void DLSSEffect::process_neural_rendering(const RenderDataRD *p_data, CopyEffects &p_copy) {
	RS *rs = RS::get_singleton();
	if (!rs->is_dlss_neural_rendering_enabled()) {
		return;
	}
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
		if (!compositor.prepare(original, depth, motion, input, small_depth, small_motion, work_size)) {
			return;
		}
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
	RID source = input;
	for (int pass = 1; pass <= settings.passes; pass++) {
		const RID destination = (settings.passes - pass) % 2 == 0 ? output : scratch;
		if (!_dispatch(p_data, p_copy, work_size, source, depth, motion, destination, pass, mask, settings)) {
			return;
		}
		source = destination;
	}
	last_neural_frame = last_frame;
	if (debug == 2 || (debug != 3 && (intensity == 0 || (color == 0 && detail == 0)))) {
		return; // Keep evaluating history for a live comparison, but leave the original intact.
	}
	if (!direct && !compositor.resolve(original, input, output, resolved, native_size, intensity, color, detail, debug)) {
		return;
	}
	const RID framebuffer = storage->render_target_get_rd_framebuffer(target);
	p_copy.copy_to_fb_rect(resolved, framebuffer, Rect2i(Point2i(), native_size), false, false, false, false, RID(), false, true);
	RENDER_TIMESTAMP("DLSS Neural Rendering End");
}

} // namespace RendererRD

#endif // GODOT_NGX_ENABLED
