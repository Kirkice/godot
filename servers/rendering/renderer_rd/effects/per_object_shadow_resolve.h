/**************************************************************************/
/*  per_object_shadow_resolve.h                                           */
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

#include "core/math/projection.h"
#include "core/math/transform_3d.h"
#include "core/templates/local_vector.h"
#include "servers/rendering/per_object_shadow.h"
#include "servers/rendering/renderer_rd/pipeline_cache_rd.h"
#include "servers/rendering/renderer_rd/shaders/effects/per_object_shadow_resolve.glsl.gen.h"

namespace RendererRD {

class PerObjectShadowResolve {
public:
	static constexpr uint32_t MAX_SLICES = PerObjectShadow::MAX_GROUPS_PER_LIGHT;

	struct Slice {
		Transform3D transform;
		Vector3 size;
		Rect2i rect;
		float bias = 0.0f;
		float opacity = 1.0f;
	};

private:
	struct PushConstant {
		float inv_projection[16];
		float region_offset[2];
		float region_size[2];
	};

	struct SliceData {
		float box_to_clip[16];
		float view_to_shadow[12];
		int32_t rect[4];
		float bias;
		float opacity;
		float pad[2];
	};

	PerObjectShadowResolveShaderRD shader;
	RID shader_version;
	PipelineCacheRD pipeline;
	RID slice_buffer;
	const Vector<Color> clear_colors = { Color(1, 1, 1, 1) };

public:
	PerObjectShadowResolve();
	~PerObjectShadowResolve();

	// Use the corrected, jittered projection that produced p_depth.
	void draw(RID p_atlas, RID p_depth, RID p_dest_fb, const Rect2i &p_region, const Projection &p_camera_projection, const Transform3D &p_camera_transform, const LocalVector<Slice> &p_slices);
};

} // namespace RendererRD
