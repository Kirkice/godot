/**************************************************************************/
/*  per_object_shadow_resolve.cpp                                         */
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

#include "per_object_shadow_resolve.h"

#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

using namespace RendererRD;

PerObjectShadowResolve::PerObjectShadowResolve() {
	shader.initialize(Vector<String>{ "\n" }, "\n#define MAX_SLICES " + itos(MAX_SLICES) + "\n");
	shader_version = shader.version_create();

	// Draw only the exit surface, including when the camera is inside the box.
	RD::PipelineRasterizationState rasterization;
	rasterization.front_face = RD::POLYGON_FRONT_FACE_COUNTER_CLOCKWISE;
	rasterization.cull_mode = RD::POLYGON_CULL_FRONT;

	RD::PipelineColorBlendState blend;
	RD::PipelineColorBlendState::Attachment attachment;
	attachment.enable_blend = true;
	attachment.src_color_blend_factor = RD::BLEND_FACTOR_ONE;
	attachment.dst_color_blend_factor = RD::BLEND_FACTOR_ONE;
	attachment.color_blend_op = RD::BLEND_OP_MINIMUM;
	blend.attachments.push_back(attachment);
	pipeline.setup(shader.version_get_shader(shader_version, 0), RD::RENDER_PRIMITIVE_TRIANGLES, rasterization, RD::PipelineMultisampleState(), RD::PipelineDepthStencilState(), blend, 0);

	slice_buffer = RD::get_singleton()->uniform_buffer_create(sizeof(SliceData) * MAX_SLICES);
}

PerObjectShadowResolve::~PerObjectShadowResolve() {
	RD::get_singleton()->free_rid(slice_buffer);
	shader.version_free(shader_version);
}

void PerObjectShadowResolve::draw(RID p_atlas, RID p_depth, RID p_dest_fb, const Rect2i &p_region, const Projection &p_camera_projection, const Transform3D &p_camera_transform, const LocalVector<Slice> &p_slices) {
	ERR_FAIL_COND(p_slices.size() > MAX_SLICES);
	RD *rd = RD::get_singleton();
	if (p_slices.is_empty()) {
		rd->draw_list_begin(p_dest_fb, RD::DRAW_CLEAR_COLOR_0, clear_colors, 0.0f, 0u, p_region);
		rd->draw_list_end();
		return;
	}

	const Basis world_to_view = p_camera_transform.basis.inverse();
	SliceData data[MAX_SLICES];
	for (uint32_t i = 0; i < p_slices.size(); i++) {
		const Slice &slice = p_slices[i];
		const Transform3D light_to_view(world_to_view * slice.transform.basis, world_to_view.xform(slice.transform.origin - p_camera_transform.origin));
		Vector3 box_size = slice.size;
		if (light_to_view.basis.determinant() < 0) {
			box_size.x = -box_size.x; // Preserve winding for mirrored views.
		}
		MaterialStorage::store_camera(p_camera_projection * Projection(light_to_view.scaled_local(box_size)), data[i].box_to_clip);

		// Orthographic UV and reverse depth: the near plane is at local Z = 0.
		Transform3D view_to_shadow = light_to_view.affine_inverse().scaled(Vector3(1, -1, 1) / slice.size);
		view_to_shadow.origin += Vector3(0.5, 0.5, 1);
		MaterialStorage::store_transform_transposed_3x4(view_to_shadow, data[i].view_to_shadow);
		data[i].rect[0] = slice.rect.position.x;
		data[i].rect[1] = slice.rect.position.y;
		data[i].rect[2] = slice.rect.size.x;
		data[i].rect[3] = slice.rect.size.y;
		data[i].bias = slice.bias / slice.size.z;
		data[i].opacity = slice.opacity;
		data[i].pad[0] = 0;
		data[i].pad[1] = 0;
	}
	rd->buffer_update(slice_buffer, 0, sizeof(SliceData) * p_slices.size(), data);

	PushConstant push_constant;
	MaterialStorage::store_camera(p_camera_projection.inverse(), push_constant.inv_projection);
	push_constant.region_offset[0] = p_region.position.x;
	push_constant.region_offset[1] = p_region.position.y;
	push_constant.region_size[0] = p_region.size.x;
	push_constant.region_size[1] = p_region.size.y;
	RID sampler = MaterialStorage::get_singleton()->sampler_rd_get_default(RSE::CANVAS_ITEM_TEXTURE_FILTER_NEAREST, RSE::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
	RD::Uniform u_slices(RD::UNIFORM_TYPE_UNIFORM_BUFFER, 0, slice_buffer);
	RD::Uniform u_depth;
	u_depth.uniform_type = RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE;
	u_depth.binding = 1;
	u_depth.append_id(sampler);
	u_depth.append_id(p_depth);
	RD::Uniform u_atlas;
	u_atlas.uniform_type = RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE;
	u_atlas.binding = 2;
	u_atlas.append_id(sampler);
	u_atlas.append_id(p_atlas);
	RID uniform_set = UniformSetCacheRD::get_singleton()->get_cache(shader.version_get_shader(shader_version, 0), 0, u_slices, u_depth, u_atlas);

	RD::DrawListID draw_list = rd->draw_list_begin(p_dest_fb, RD::DRAW_CLEAR_COLOR_0, clear_colors, 0.0f, 0u, p_region);
	rd->draw_list_bind_render_pipeline(draw_list, pipeline.get_render_pipeline(RD::INVALID_ID, rd->framebuffer_get_format(p_dest_fb)));
	rd->draw_list_bind_uniform_set(draw_list, uniform_set, 0);
	rd->draw_list_set_push_constant(draw_list, &push_constant, sizeof(push_constant));
	rd->draw_list_draw(draw_list, false, p_slices.size(), 36);
	rd->draw_list_end();
}
