/**************************************************************************/
/*  dlss.h                                                                */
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

#include "dlss_nr_compositor.h"

#include "core/templates/paged_allocator.h"
#include "servers/rendering/rendering_device_driver.h"
#include "servers/rendering/rendering_server_types.h"

class RenderDataRD;
struct ID3D12Resource;

namespace RendererRD {

class CopyEffects;
namespace RG {
class RenderGraph;
}

class DLSSEffect {
	struct Dispatch {
		DLSSEffect *owner = nullptr;
		ID3D12Resource *textures[5] = {};
		Vector2 jitter;
		bool reset = false;
		int pass = 0; // Zero is DLAA, positive indices are neural passes.
		RenderingServerTypes::DLSSNRSettings settings;
	};
	PagedAllocator<Dispatch> dispatches{ 4 };
	static void _callback(RDD *p_driver, RDD::CommandBufferID p_command_buffer, void *p_userdata);
	bool _dispatch(const RenderDataRD *p_data, CopyEffects &p_copy, Size2i p_size, RID p_color, RID p_depth, RID p_motion, RID p_output, int p_pass = 0, RID p_mask = RID(), const RenderingServerTypes::DLSSNRSettings &p_settings = {});

	DLSSNRCompositor compositor;
	Size2i last_work_size;

	int mode = 0;
	RID last_color;
	RID last_camera;
	uint64_t last_frame = 0;
	uint64_t last_neural_frame = 0;
	bool reset = true;

public:
	DLSSEffect();
	bool is_enabled() const { return mode != 0; }
	bool process_dlaa(const RenderDataRD *p_data, CopyEffects &p_copy, RG::RenderGraph *p_graph);
	void process_neural_rendering(const RenderDataRD *p_data, CopyEffects &p_copy, RG::RenderGraph *p_graph);
};

} // namespace RendererRD
