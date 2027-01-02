/**************************************************************************/
/*  test_render_graph_gpu.h                                               */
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

#include "servers/rendering/renderer_rd/render_graph.h"
#include "servers/rendering/renderer_rd/render_graph_pool.h"

#include <cstdlib>
#include <cstring>

namespace TestRenderGraphGPU {

using namespace RendererRD::RG;

class Fixture {
	RD *rd;
	LocalVector<RID> owned;

	RID own(RID p_rid) {
		if (p_rid.is_valid()) {
			owned.push_back(p_rid);
		}
		return p_rid;
	}

	RID shader(const String &p_name, const char *p_source, const char *p_fragment = nullptr) {
		Vector<RD::ShaderStageSPIRVData> stages;
		for (int i = 0; i < (p_fragment ? 2 : 1); i++) {
			RD::ShaderStageSPIRVData stage;
			stage.shader_stage = p_fragment ? (i == 0 ? RD::SHADER_STAGE_VERTEX : RD::SHADER_STAGE_FRAGMENT) : RD::SHADER_STAGE_COMPUTE;
			String error;
			stage.spirv = rd->shader_compile_spirv_from_source(stage.shader_stage, i == 0 ? p_source : p_fragment, RD::SHADER_LANGUAGE_GLSL, &error);
			ERR_FAIL_COND_V_MSG(stage.spirv.is_empty(), RID(), p_name + ": " + error);
			stages.push_back(stage);
		}
		return own(rd->shader_create_from_spirv(stages, p_name));
	}

	static bool execute(RenderGraph &p_graph) {
		ERR_FAIL_COND_V_MSG(p_graph.compile() != OK, false, p_graph.get_error());
		ERR_FAIL_COND_V_MSG(p_graph.execute() != OK, false, p_graph.get_error());
		return true;
	}

public:
	explicit Fixture(RD *p_rd) :
			rd(p_rd) {}
	~Fixture() {
		for (uint32_t i = owned.size(); i > 0; --i) {
			rd->free_rid(owned[i - 1]);
		}
	}

	bool test_sparse_attachment_clear() {
		RD::TextureFormat format;
		format.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
		format.usage_bits = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
		const RID first = own(rd->texture_create(format, RD::TextureView()));
		const RID last = own(rd->texture_create(format, RD::TextureView()));
		const RID framebuffer = own(rd->framebuffer_create({ first, RID(), RID(), last }));
		ERR_FAIL_COND_V(framebuffer.is_null(), false);
		const Vector<Color> colors = { Color(1, 0, 0, 1), Color(0, 1, 0, 0) };
		rd->draw_list_begin(framebuffer, RD::DRAW_CLEAR_COLOR_ALL, colors);
		rd->draw_list_end();
		const Vector<uint8_t> red = { 255, 0, 0, 255 };
		const Vector<uint8_t> green = { 0, 255, 0, 0 };
		ERR_FAIL_COND_V_MSG(rd->texture_get_data(first, 0) != red || rd->texture_get_data(last, 0) != green, false, "Unused framebuffer locations displaced clear values.");
		return true;
	}

	bool test_buffer_versions() {
		const Vector<uint8_t> data = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
		const RID source = own(rd->storage_buffer_create(data.size(), data));
		const RID before = own(rd->storage_buffer_create(data.size()));
		const RID after = own(rd->storage_buffer_create(data.size()));
		ResourcePool pool(rd);
		const BufferDesc desc{ 16 };
		{
			RenderGraph graph(pool);
			const BufferHandle input = graph.import_buffer("Source", source, desc);
			const BufferHandle alias = graph.import_buffer("Alias", source, desc);
			ERR_FAIL_COND_V(input.version != alias.version, false);
			const BufferHandle initial = graph.copy_buffer(input, graph.create_buffer("Scratch", desc));
			const BufferHandle modified = graph.copy_buffer(alias.slice(0, 4), initial.slice(4, 4));
			graph.export_buffer(modified, graph.import_buffer("After", after, desc, false));
			graph.export_buffer(initial, graph.import_buffer("Before", before, desc, false));
			if (!execute(graph)) {
				return false;
			}
		}
		Vector<uint8_t> expected = data;
		memcpy(expected.ptrw() + 4, data.ptr(), 4);
		ERR_FAIL_COND_V_MSG(rd->buffer_get_data(before) != data, false, "The old branch was overwritten.");
		ERR_FAIL_COND_V_MSG(rd->buffer_get_data(after) != expected, false, "Partial copy lost inherited bytes.");
		return true;
	}

	bool test_imported_cluster_binding() {
		const RID program = shader("RG cluster reader", R"GLSL(#version 450
layout(local_size_x = 1) in;
layout(set = 0, binding = 9, std430) readonly buffer Clusters { uint masks[]; } clusters;
layout(set = 1, binding = 0, std430) writeonly buffer Result { uint words[]; } result;
void main() { result.words[0] = clusters.masks[0] + 1u; }
)GLSL");
		ERR_FAIL_COND_V(program.is_null(), false);
		const RID pipeline = own(rd->compute_pipeline_create(program));
		const Vector<uint8_t> initial = { 7, 0, 0, 0 };
		const RID masks = own(rd->storage_buffer_create(4, initial));
		const RID other = own(rd->storage_buffer_create(4, initial));
		const RID result = own(rd->storage_buffer_create(4));
		const Vector<RD::Uniform> bindings = { RD::Uniform(RD::UNIFORM_TYPE_STORAGE_BUFFER, 9, masks) };
		const RID set = own(rd->uniform_set_create(bindings, program, 0));
		ERR_FAIL_COND_V(set.is_null() || pipeline.is_null(), false);
		ResourcePool pool(rd);
		for (RID source : { other, masks }) {
			RenderGraph graph(pool);
			BufferHandle input = graph.import_buffer("Clusters", source, { 4 }, false);
			graph.add_effect_pass("Build", [&](EffectPassBuilder &b) {
				input = b.write(input);
			}, [&]() { rd->buffer_clear(source, 0, 4); }, PassType::MIXED);
			graph.add_compute_pass<BufferHandle>("Light", [&](ComputePassBuilder &b, BufferHandle &out) {
				b.set_pipeline(pipeline);
				b.import_uniform_set(0, set);
				b.read_imported({ 0, 9 }, input);
				out = b.write_buffer({ 1, 0 }, graph.import_buffer("Result", result, { 4 }, false));
			}, [](ComputeContext &ctx, const BufferHandle &) { ctx.dispatch_threads(1); });
			if (source == other) {
				ERR_FAIL_COND_V_MSG(graph.compile() == OK || !graph.get_error().contains("does not reference Clusters"), false, graph.get_error());
				ERR_FAIL_COND_V(rd->buffer_get_data(other) != initial, false);
			} else if (!execute(graph)) {
				return false;
			}
		}
		const Vector<uint8_t> expected = { 1, 0, 0, 0 };
		ERR_FAIL_COND_V_MSG(rd->buffer_get_data(result) != expected, false, "Lighting did not see the cleared cluster buffer.");
		return true;
	}

	bool test_hzb_copy_and_reuse(bool p_reuse) {
		const RID seed = shader("RG seed", R"GLSL(#version 450
layout(local_size_x = 8, local_size_y = 4) in;
layout(set = 0, binding = 0, r32f) uniform writeonly image2D dst;
layout(push_constant, std430) uniform Params { vec4 base; } params;
void main() {
	ivec2 p = ivec2(gl_GlobalInvocationID.xy);
	ivec2 size = imageSize(dst);
	if (any(greaterThanEqual(p, size))) return;
	float depth = (params.base.x + float(p.y * size.x + p.x + 1)) / 512.0;
	imageStore(dst, p, vec4(depth));
}
)GLSL");
		const RID reduce = shader("RG reduce", R"GLSL(#version 450
layout(local_size_x = 4, local_size_y = 4) in;
layout(set = 0, binding = 0) uniform sampler2D src;
layout(set = 0, binding = 1, r32f) uniform writeonly image2D dst;
void main() {
	ivec2 p = ivec2(gl_GlobalInvocationID.xy);
	ivec2 size = imageSize(dst);
	if (any(greaterThanEqual(p, size))) return;
	// Include the final row and column when the source extent is odd.
	ivec2 end = (p + 1) * textureSize(src, 0) / size;
	float closest = 0.0;
	for (int y = p.y * 2; y < end.y; ++y) {
		for (int x = p.x * 2; x < end.x; ++x) {
			closest = max(closest, texelFetch(src, ivec2(x, y), 0).r);
		}
	}
	imageStore(dst, p, vec4(closest));
}
)GLSL");
		ERR_FAIL_COND_V(seed.is_null() || reduce.is_null(), false);
		const RID seed_pipeline = own(rd->compute_pipeline_create(seed));
		const RID reduce_pipeline = own(rd->compute_pipeline_create(reduce));
		const RID sampler = own(rd->sampler_create(RD::SamplerState()));
		ERR_FAIL_COND_V(seed_pipeline.is_null() || reduce_pipeline.is_null() || sampler.is_null(), false);

		RD::TextureFormat format;
		format.format = RD::DATA_FORMAT_R32_SFLOAT;
		format.width = 17;
		format.height = 11;
		format.mipmaps = 5;
		RD::TextureFormat output_format = format;
		output_format.usage_bits = RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
		ResourcePool pool(rd);
		pool.set_reuse(p_reuse);
		RenderGraph graph(pool);
		RID outputs[2];
		for (int i = 0; i < 2; ++i) {
			outputs[i] = own(rd->texture_create(output_format, RD::TextureView()));
			ERR_FAIL_COND_V(outputs[i].is_null(), false);
			TextureHandle pyramid = graph.create_texture(vformat("HZB %d", i), format);
			pyramid = graph.add_compute_pass<TextureHandle>("Seed", [&](ComputePassBuilder &b, TextureHandle &out) {
				b.set_pipeline(seed_pipeline);
				out = b.write_storage_texture({ 0, 0 }, pyramid.mip(0)); }, [i](ComputeContext &ctx, const TextureHandle &out) {
				const float base[4] = { float(i * 256), 0, 0, 0 };
				ctx.push_constant(base, sizeof(base));
				ctx.dispatch_threads(out.mip(0)); });
			for (uint32_t mip = 1; mip < format.mipmaps; ++mip) {
				pyramid = graph.add_compute_pass<TextureHandle>(vformat("Reduce %d", mip), [&](ComputePassBuilder &b, TextureHandle &out) {
					b.set_pipeline(reduce_pipeline);
					b.sampled_texture({ 0, 0 }, pyramid.mip(mip - 1), sampler);
					out = b.write_storage_texture({ 0, 1 }, pyramid.mip(mip)); }, [mip](ComputeContext &ctx, const TextureHandle &out) { ctx.dispatch_threads(out.mip(mip)); });
			}
			graph.copy_texture(pyramid, graph.import_texture(vformat("Snapshot %d", i), outputs[i], false));
		}
		if (!execute(graph)) {
			return false;
		}
		ERR_FAIL_COND_V_MSG(pool.get_size() != (p_reuse ? 1u : 2u), false, "Non-overlapping HZB pyramids should share a texture only when reuse is enabled.");
		for (int i = 0; i < 2; ++i) {
			const Vector<uint8_t> bytes = rd->texture_get_data(outputs[i], 0);
			uint32_t offset = 0;
			for (uint32_t mip = 0; mip < format.mipmaps; ++mip) {
				const uint32_t width = MAX(1u, format.width >> mip);
				const uint32_t height = MAX(1u, format.height >> mip);
				ERR_FAIL_COND_V(offset + width * height * sizeof(float) > uint64_t(bytes.size()), false);
				// The increasing ramp puts the maximum in the bottom-right of each footprint.
				for (uint32_t y = 0; y < height; ++y) {
					const uint32_t last_y = y + 1 == height ? format.height - 1 : ((y + 1) << mip) - 1;
					for (uint32_t x = 0; x < width; ++x) {
						const uint32_t last_x = x + 1 == width ? format.width - 1 : ((x + 1) << mip) - 1;
						const float expected = float(i * 256 + last_y * format.width + last_x + 1) / 512.0f;
						float actual;
						std::memcpy(&actual, bytes.ptr() + offset, sizeof(actual));
						ERR_FAIL_COND_V_MSG(actual != expected, false, vformat("HZB %d mip %d (%d,%d): got %f, expected %f.", i, mip, x, y, actual, expected));
						offset += sizeof(actual);
					}
				}
			}
		}
		return true;
	}

	bool test_read_only_depth_and_blend() {
		const RID program = shader("RG transparency", R"GLSL(#version 450
void main() {
	vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
	gl_Position = vec4(p * 2.0 - 1.0, 0.5, 1.0);
}
)GLSL",
				R"GLSL(#version 450
layout(push_constant, std430) uniform Params { vec4 color; } params;
layout(location = 0) out vec4 result;
void main() {
	result = params.color;
	gl_FragDepth = params.color.a < 1.0 ? 0.5 : (gl_FragCoord.x < 4.0 ? 0.75 : 0.25);
}
)GLSL");
		ERR_FAIL_COND_V(program.is_null(), false);
		RD::TextureFormat color;
		color.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
		color.width = 8;
		color.height = 4;
		color.usage_bits = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
		RD::TextureFormat depth = color;
		depth.format = RD::DATA_FORMAT_D32_SFLOAT;
		depth.usage_bits = RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
		const RID color_rid = own(rd->texture_create(color, RD::TextureView()));
		const RID depth_rid = own(rd->texture_create(depth, RD::TextureView()));
		ERR_FAIL_COND_V(color_rid.is_null() || depth_rid.is_null(), false);
		RD::AttachmentFormat color_attachment;
		color_attachment.format = color.format;
		color_attachment.usage_flags = color.usage_bits;
		RD::AttachmentFormat depth_attachment;
		depth_attachment.format = depth.format;
		depth_attachment.usage_flags = depth.usage_bits;
		const RD::FramebufferFormatID fb = rd->framebuffer_format_create({ color_attachment, depth_attachment });
		RD::PipelineDepthStencilState state;
		state.enable_depth_test = true;
		state.depth_compare_operator = RD::COMPARE_OP_GREATER;
		state.enable_depth_write = true;
		const RID opaque = own(rd->render_pipeline_create(program, fb, RD::INVALID_FORMAT_ID, RD::RENDER_PRIMITIVE_TRIANGLES, {}, {}, state, RD::PipelineColorBlendState::create_disabled()));
		state.enable_depth_write = false;
		const RID transparent = own(rd->render_pipeline_create(program, fb, RD::INVALID_FORMAT_ID, RD::RENDER_PRIMITIVE_TRIANGLES, {}, {}, state, RD::PipelineColorBlendState::create_blend()));
		ERR_FAIL_COND_V(opaque.is_null() || transparent.is_null(), false);

		ResourcePool pool(rd);
		RenderGraph graph(pool);
		struct Targets {
			TextureHandle color;
			TextureHandle depth;
		};
		const TextureHandle color_target = graph.import_texture("Color", color_rid, false);
		const TextureHandle depth_target = graph.import_texture("Depth", depth_rid, false);
		const Targets scene = graph.add_raster_pass<Targets>("Opaque", [&](RasterPassBuilder &b, Targets &out) {
			b.set_pipeline(opaque);
			out.color = b.write_color(0, color_target, LoadOp::CLEAR);
			out.depth = b.write_depth(depth_target, LoadOp::CLEAR, 0.0f); }, [](RasterContext &ctx, const Targets &) {
			const float blue[4] = { 0, 0, 1, 1 };
			ctx.push_constant(blue, sizeof(blue));
			ctx.draw(3); });
		graph.add_raster_pass<TextureHandle>("Transparent", [&](RasterPassBuilder &b, TextureHandle &out) {
			b.set_pipeline(transparent);
			b.read_depth(scene.depth);
			out = b.read_write_color(0, scene.color); }, [](RasterContext &ctx, const TextureHandle &) {
			const float red[4] = { 1, 0, 0, 0.5f };
			ctx.push_constant(red, sizeof(red));
			ctx.draw(3); });
		if (!execute(graph)) {
			return false;
		}
		const Vector<uint8_t> rgba = rd->texture_get_data(color_rid, 0);
		const Vector<uint8_t> z = rd->texture_get_data(depth_rid, 0);
		ERR_FAIL_COND_V(rgba.size() != 4 * color.width * color.height || z.size() != rgba.size(), false);
		for (uint32_t i = 0; i < color.width * color.height; ++i) {
			const bool occluded = (i % color.width) < 4;
			float actual_depth;
			std::memcpy(&actual_depth, z.ptr() + i * sizeof(float), sizeof(float));
			ERR_FAIL_COND_V_MSG(actual_depth != (occluded ? 0.75f : 0.25f), false, vformat("Depth changed at pixel %d: %f.", i, actual_depth));
			const uint8_t *pixel = rgba.ptr() + i * 4;
			const bool blue = pixel[0] == 0 && pixel[1] == 0 && pixel[2] == 255;
			const bool purple = std::abs(int(pixel[0]) - 128) <= 1 && pixel[1] == 0 && std::abs(int(pixel[2]) - 128) <= 1;
			ERR_FAIL_COND_V_MSG(!(occluded ? blue : purple), false, vformat("Unexpected RGB at pixel %d: %d %d %d.", i, pixel[0], pixel[1], pixel[2]));
		}
		return true;
	}
};

// Invoke on the render thread with a live RD and initialized renderer caches.
inline bool run(RD *p_rd) {
	ERR_FAIL_NULL_V(p_rd, false);
	Fixture fixture(p_rd);
	const bool hzb_ok = fixture.test_hzb_copy_and_reuse(true) && fixture.test_hzb_copy_and_reuse(false);
	const bool raster_ok = fixture.test_read_only_depth_and_blend();
	const bool buffers_ok = fixture.test_buffer_versions() && fixture.test_imported_cluster_binding();
	const bool sparse_ok = fixture.test_sparse_attachment_clear();
	return hzb_ok && raster_ok && buffers_ok && sparse_ok;
}

} // namespace TestRenderGraphGPU
