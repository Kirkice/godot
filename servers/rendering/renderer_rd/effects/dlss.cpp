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
	static_cast<RenderingDeviceDriverD3D12 *>(p_driver)->dlss_evaluate(p_command_buffer, textures[0], textures[1], textures[2], textures[3], args->jitter, args->reset, textures[4]);
	args->owner->dispatches.free(args);
}

bool DLSSEffect::_dispatch(const RenderDataRD *p_data, CopyEffects &p_copy, RID p_color, RID p_mask) {
	RD *rd = RD::get_singleton();
	RenderSceneBuffersRD *rb = p_data->render_buffers.ptr();
	const Size2i size = rb->get_internal_size();
	const Rect2i rect(Point2i(), size);
	const bool neural = p_mask.is_valid();
	const RID output = rb->create_texture(SNAME("DLSS"), SNAME("output"), RD::DATA_FORMAT_R16G16B16A16_SFLOAT, RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT);
	ERR_FAIL_COND_V(output.is_null(), false);

	RD::CallbackResource resources[] = {
		{ p_color, RD::CALLBACK_RESOURCE_TYPE_TEXTURE, RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE },
		{ rb->get_depth_texture(), RD::CALLBACK_RESOURCE_TYPE_TEXTURE, RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE },
		{ rb->get_velocity_buffer(false), RD::CALLBACK_RESOURCE_TYPE_TEXTURE, RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE },
		{ output, RD::CALLBACK_RESOURCE_TYPE_TEXTURE, RD::CALLBACK_RESOURCE_USAGE_STORAGE_IMAGE_READ_WRITE },
		{ p_mask, RD::CALLBACK_RESOURCE_TYPE_TEXTURE, RD::CALLBACK_RESOURCE_USAGE_TEXTURE_SAMPLE },
	};
	const uint32_t count = neural ? 5 : 4;
	Dispatch *args = dispatches.alloc();
	args->owner = this;
	args->reset = reset || (neural && last_neural_frame + 1 != last_frame);
	args->jitter = p_data->scene_data->taa_jitter * Vector2(size) * 0.5f;
	for (uint32_t i = 0; i < count; i++) {
		args->textures[i] = reinterpret_cast<ID3D12Resource *>(rd->get_driver_resource(RD::DRIVER_RESOURCE_TEXTURE, resources[i].rid));
	}

	// Callback execution is deferred. If NGX declines the frame, copy back this frame, never stale history.
	rd->draw_command_begin_label(neural ? Span<char>("DLSS 5 Neural Rendering") : Span<char>("NVIDIA DLAA"));
	p_copy.copy_to_rect(p_color, output, rect);
	const Error err = rd->driver_callback_add(_callback, args, VectorView<RD::CallbackResource>(resources, count));
	if (err != OK) {
		dispatches.free(args);
	} else if (neural) {
		const RID framebuffer = TextureStorage::get_singleton()->render_target_get_rd_framebuffer(rb->get_render_target());
		p_copy.copy_to_fb_rect(output, framebuffer, rect, false, false, false, false, RID(), false, true);
	} else {
		p_copy.copy_to_rect(output, p_color, rect);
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
	if (!_dispatch(p_data, p_copy, color)) {
		return false;
	}
	last_color = color;
	last_camera = main_view->camera;
	last_frame = frame;
	return true;
}

void DLSSEffect::process_neural_rendering(const RenderDataRD *p_data, CopyEffects &p_copy) {
	if (mode != 2) {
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
	if (!static_cast<RenderingDeviceDriverD3D12 *>(RD::get_singleton()->get_device_driver())->dlss_nr_available()) {
		return;
	}

	const bool init_mask = !rb->has_texture(SNAME("DLSS"), SNAME("control_mask"));
	const RID mask = rb->create_texture(SNAME("DLSS"), SNAME("control_mask"), RD::DATA_FORMAT_R8G8B8A8_UNORM, RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT);
	ERR_FAIL_COND(mask.is_null());
	if (init_mask) {
		const Error err = RD::get_singleton()->texture_clear(mask, Color(1, 1, 1, 1), 0, 1, 0, 1);
		if (err != OK) {
			rb->clear_context(SNAME("DLSS"));
			return;
		}
	}
	if (_dispatch(p_data, p_copy, storage->render_target_get_rd_texture(target), mask)) {
		last_neural_frame = last_frame;
	}
}

} // namespace RendererRD

#endif // GODOT_NGX_ENABLED
