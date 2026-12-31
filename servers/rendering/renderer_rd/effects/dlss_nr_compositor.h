/**************************************************************************/
/*  dlss_nr_compositor.h                                                  */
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

#ifdef GODOT_NGX_ENABLED

#include "core/math/vector2i.h"
#include "core/templates/rid.h"

class ShaderRD;

namespace RendererRD {

class DLSSNRCompositor {
	struct Pass {
		ShaderRD *shader = nullptr;
		RID version;
		RID shader_rid;
		RID pipeline;

		template <typename T>
		bool ensure_initialized(const char *p_defines = "");
		bool dispatch(RID p_set, Size2i p_size, const void *p_constants = nullptr, uint32_t p_constant_size = 0) const;

		Pass() = default;
		Pass(const Pass &) = delete;
		Pass &operator=(const Pass &) = delete;
		~Pass();
	};

	Pass prepare_pass;
	Pass native_pass;
	Pass upscale_pass;

	// Borrowed from the last successful prepare, consumed by its matching resolve.
	struct DepthGuide {
		RID small_color;
		RID depth;
		RID small_depth;
	} guide;

public:
	bool prepare(RID p_color, RID p_depth, RID p_motion, RID p_small_color, RID p_small_depth, RID p_small_motion, Size2i p_size);
	bool resolve(RID p_original, RID p_input, RID p_output, RID p_resolved, Size2i p_size, float p_intensity, float p_color_strength, float p_detail_strength, int p_debug);
};

} // namespace RendererRD

#endif // GODOT_NGX_ENABLED
