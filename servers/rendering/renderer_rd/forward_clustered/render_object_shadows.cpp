/**************************************************************************/
/*  render_object_shadows.cpp                                             */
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

#include "render_forward_clustered.h"

#include "servers/rendering/per_object_shadow.h"
#include "servers/rendering/renderer_rd/framebuffer_cache_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/light_storage.h"
#include "servers/rendering/rendering_server_default.h"

using namespace RendererSceneRenderImplementation;

namespace {
constexpr int ATLAS_SIZE = 2048;
using Resolve = RendererRD::PerObjectShadowResolve;
using Shadow = PerObjectShadow::ProjectionData;

// Pack the largest projections first. Cap at 512 if the requested rectangles
// don't fit: sixteen 512-square tiles are guaranteed to fit in the atlas.
bool pack_slices(const Shadow *p_shadows, uint32_t p_count, int p_height, int p_cap, LocalVector<Resolve::Slice> &r_slices) {
	r_slices.clear();
	int x = 0;
	int y = 0;
	int row_height = 0;
	for (uint32_t i = 0; i < p_count; i++) {
		const Shadow &s = p_shadows[i];
		int resolution = 128;
		while (resolution < MIN(s.max_resolution, p_cap) && resolution < s.coverage * p_height) {
			resolution *= 2;
		}
		const real_t scale = resolution / MAX(s.size.x, s.size.y);
		const Size2i size(MAX(1, int(Math::round(s.size.x * scale))), MAX(1, int(Math::round(s.size.y * scale))));
		if (x + size.x > ATLAS_SIZE) {
			y += row_height;
			x = 0;
			row_height = 0;
		}
		if (y + size.y > ATLAS_SIZE) {
			return false;
		}
		r_slices.push_back({ s.transform, s.size, Rect2i(Point2i(x, y), size), s.bias, s.opacity });
		x += size.x;
		row_height = MAX(row_height, size.y);
	}
	return true;
}
} // namespace

void RenderForwardClustered::_render_object_shadows(RenderDataRD *p_render_data) {
	const PerObjectShadow::Frame &frame = PerObjectShadow::get_frame();
	const Ref<RenderSceneBuffersRD> &rb = p_render_data->render_buffers;
	const RenderSceneDataRD *scene = p_render_data->scene_data;
	const Size2i size = rb->get_internal_size();
	const Rect2i region = p_render_data->render_region == Rect2i() ? Rect2i(Point2i(), size) : p_render_data->render_region;
	if (!object_shadow_resolve) {
		object_shadow_resolve = memnew(Resolve);
		object_shadow_instances.set_page_pool(&object_shadow_pool);
	}

	// Culling emits contiguous ranges in the same order as the directional light UBO.
	uint32_t light_count = 0;
	for (const Shadow &s : frame.projections) {
		const uint32_t shift = s.light_index * 4;
		if (!(object_shadow_layers & (15u << shift))) {
			object_shadow_layers |= (++light_count) << shift;
		}
	}
	RD::TextureFormat mask;
	mask.texture_type = RD::TEXTURE_TYPE_2D_ARRAY;
	mask.array_layers = light_count * scene->view_count;
	mask.format = RD::DATA_FORMAT_R8_UNORM;
	mask.width = size.x;
	mask.height = size.y;
	mask.usage_bits = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;
	if (rb->has_texture(RB_SCOPE_OBJECT_SHADOW, RB_OBJECT_SHADOW_MASK) && rb->get_texture_format(RB_SCOPE_OBJECT_SHADOW, RB_OBJECT_SHADOW_MASK).array_layers != mask.array_layers) {
		rb->clear_context(RB_SCOPE_OBJECT_SHADOW);
	}
	rb->create_texture_from_format(RB_SCOPE_OBJECT_SHADOW, RB_OBJECT_SHADOW_MASK, mask);
	const RID atlas = rb->create_texture(RB_SCOPE_OBJECT_SHADOW, SNAME("atlas"), RendererRD::LightStorage::get_shadow_atlas_depth_format(true), RendererRD::LightStorage::get_shadow_atlas_depth_usage_bits(), RD::TEXTURE_SAMPLES_1, Size2i(ATLAS_SIZE, ATLAS_SIZE), 1);
	const RID atlas_fb = FramebufferCacheRD::get_singleton()->get_cache(atlas);

	uint32_t cursor = 0;
	for (uint32_t layer = 0; layer < light_count; layer++) {
		const uint32_t light_index = frame.projections[cursor].light_index;
		const uint32_t begin = cursor;
		while (cursor < frame.projections.size() && frame.projections[cursor].light_index == light_index) {
			cursor++;
		}
		const Shadow *selected = frame.projections.ptr() + begin;
		const uint32_t count = cursor - begin;
		if (!pack_slices(selected, count, region.size.y, 1024, object_shadow_slices)) {
			pack_slices(selected, count, region.size.y, 512, object_shadow_slices);
		}

		RENDER_TIMESTAMP("Per-Object Shadow Depth");
		_render_shadow_begin();
		for (uint32_t i = 0; i < count; i++) {
			const Shadow &s = selected[i];
			object_shadow_instances.clear();
			for (uint32_t j = 0; j < s.count; j++) {
				object_shadow_instances.push_back(frame.instances[s.first + j]);
			}
			Projection projection;
			const Vector3 half = s.size * 0.5f;
			projection.set_orthogonal(-half.x, half.x, -half.y, half.y, 0, s.size.z);
			_render_shadow_append(atlas_fb, object_shadow_instances, projection, s.transform, s.size.z, 0, 0, s.reverse_cull, false, false, false, scene->cam_projection.get_lod_multiplier(), scene->screen_mesh_lod_threshold, object_shadow_slices[i].rect, false, true, i == 0, i + 1 == count, p_render_data->render_info, size, scene->cam_transform);
		}
		_render_shadow_process();
		_render_shadow_end();

		RENDER_TIMESTAMP("Per-Object Shadow Resolve");
		for (uint32_t v = 0; v < scene->view_count; v++) {
			const RID target = rb->get_texture_slice(RB_SCOPE_OBJECT_SHADOW, RB_OBJECT_SHADOW_MASK, layer * scene->view_count + v, 0);
			object_shadow_resolve->draw(atlas, rb->get_depth_texture(v), FramebufferCacheRD::get_singleton()->get_cache(target), region, scene->get_view_projection(v), scene->cam_transform, object_shadow_slices);
		}
	}
}
