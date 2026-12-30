/**************************************************************************/
/*  per_object_shadow.h                                                   */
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

#include "core/math/transform_3d.h"
#include "core/templates/local_vector.h"
#include "core/templates/rid.h"
#include "core/templates/vector.h"

class RenderGeometryInstance;

namespace PerObjectShadow {
constexpr uint32_t MAX_GROUPS_PER_LIGHT = 16;

// Scene nodes publish immutable RID snapshots through the render thread queue.
struct Group {
	Vector<RID> casters;
	RID light;
	int max_resolution = 512;
	float padding = 0.05f;
	float shadow_length = 5.0f;
	float bias = 0.005f;
	float max_distance = 50.0f;
	bool exclude_from_csm = true;
};

void set_group(uint64_t p_id, const Group &p_group);
void remove_group(uint64_t p_id);

struct ProjectionData {
	Transform3D transform;
	Vector3 size;
	float bias;
	float opacity;
	float coverage;
	int max_resolution;
	uint32_t light_index;
	uint32_t first;
	uint32_t count;
	bool reverse_cull;
	bool exclude_from_csm;
};

struct Frame {
	LocalVector<ProjectionData> projections;
	LocalVector<RenderGeometryInstance *> instances;
};

const Frame &get_frame();
} // namespace PerObjectShadow
