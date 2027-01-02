/**************************************************************************/
/*  render_graph_execute.cpp                                              */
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

#include "framebuffer_cache_rd.h"
#include "render_graph.h"
#include "render_graph_capture.h"
#include "render_graph_pool.h"
#include "uniform_set_cache_rd.h"

namespace RendererRD::RG {
namespace {

RD::PipelineInfo pipeline_info(RD *p_rd, const Pass &p_pass) {
	return p_rd->pipeline_get_info(p_pass.pipeline, p_pass.type == PassType::COMPUTE ? RD::PIPELINE_TYPE_COMPUTE : RD::PIPELINE_TYPE_RASTERIZATION);
}

RD::UniformType uniform_type(const Access &p_access) {
	switch (p_access.use) {
		case Use::SAMPLE:
			return p_access.sampler.is_valid() ? RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE : RD::UNIFORM_TYPE_TEXTURE;
		case Use::IMAGE:
			return RD::UNIFORM_TYPE_IMAGE;
		case Use::STORAGE:
			return RD::UNIFORM_TYPE_STORAGE_BUFFER;
		case Use::UNIFORM:
			return RD::UNIFORM_TYPE_UNIFORM_BUFFER;
		default:
			return RD::UNIFORM_TYPE_MAX;
	}
}

bool texture_supported(RD *p_rd, const RD::TextureFormat &p_texture) {
	RD::Limit limit = RD::LIMIT_MAX_TEXTURE_SIZE_2D;
	switch (p_texture.texture_type) {
		case RD::TEXTURE_TYPE_1D:
		case RD::TEXTURE_TYPE_1D_ARRAY:
			limit = RD::LIMIT_MAX_TEXTURE_SIZE_1D;
			break;
		case RD::TEXTURE_TYPE_3D:
			limit = RD::LIMIT_MAX_TEXTURE_SIZE_3D;
			break;
		case RD::TEXTURE_TYPE_CUBE:
		case RD::TEXTURE_TYPE_CUBE_ARRAY:
			limit = RD::LIMIT_MAX_TEXTURE_SIZE_CUBE;
			break;
		default:
			break;
	}
	const uint64_t size = p_rd->limit_get(limit);
	return p_texture.width <= size && p_texture.height <= size && p_texture.depth <= size &&
			p_texture.array_layers <= p_rd->limit_get(RD::LIMIT_MAX_TEXTURE_ARRAY_LAYERS) &&
			(p_texture.shareable_formats.is_empty() || p_texture.shareable_formats.has(p_texture.format)) &&
			!(p_texture.usage_bits & RD::TEXTURE_USAGE_TRANSIENT_BIT) &&
			p_rd->texture_is_format_supported_for_usage(p_texture.format, p_texture.usage_bits) &&
			(p_texture.samples == RD::TEXTURE_SAMPLES_1 || p_rd->texture_get_nearest_supported_samples(p_texture) == p_texture.samples);
}

bool binding_matches(const Access &p_access, const Resource &p_desc, const RD::ShaderUniform &p_uniform) {
	if (p_uniform.type != uniform_type(p_access) || p_uniform.writable != (p_access.mode != Mode::READ)) {
		return false;
	}
	if (p_desc.kind == Kind::BUFFER) {
		// RD binds a complete buffer, never a byte slice. A zero SSBO length denotes a runtime array.
		return p_access.range.bytes == p_desc.buffer.size && (p_desc.buffer.uniform ? p_desc.buffer.size >= p_uniform.length : (p_uniform.length == 0 || p_desc.buffer.size == p_uniform.length));
	}
	return p_uniform.length == 1 && ResourcePool::view_type(p_desc.texture, p_access.range) == p_uniform.texture_type &&
			(p_access.use != Use::IMAGE || (p_access.range.mips == 1 && (p_uniform.texture_format == RD::DATA_FORMAT_MAX || p_uniform.texture_format == p_desc.texture.format)));
}

bool attachment_matches(RD *p_rd, const RD::PipelineInfo &p_info, const Access &p_access, const RD::TextureFormat &p_texture) {
	const RD::FramebufferPass &layout = *p_info.single_pass;
	const bool depth = p_access.use == Use::DEPTH;
	const uint32_t index = depth ? uint32_t(layout.color_attachments.size()) : p_access.binding.binding;
	if (depth ? layout.depth_attachment != int32_t(index) : (index >= uint32_t(layout.color_attachments.size()) || layout.color_attachments[index] != int32_t(index))) {
		return false;
	}
	const RD::TextureType type = ResourcePool::view_type(p_texture, p_access.range);
	const RD::AttachmentFormat &expected = (*p_info.attachments)[index];
	return expected.format == p_texture.format && expected.samples == p_texture.samples &&
			!p_texture.is_resolve_buffer && !(p_texture.usage_bits & (RD::TEXTURE_USAGE_VRS_ATTACHMENT_BIT | RD::TEXTURE_USAGE_DEPTH_RESOLVE_ATTACHMENT_BIT)) &&
			(type == RD::TEXTURE_TYPE_2D || type == RD::TEXTURE_TYPE_2D_ARRAY) &&
			MAX(1u, p_texture.width >> p_access.range.mip) <= p_rd->limit_get(RD::LIMIT_MAX_FRAMEBUFFER_WIDTH) &&
			MAX(1u, p_texture.height >> p_access.range.mip) <= p_rd->limit_get(RD::LIMIT_MAX_FRAMEBUFFER_HEIGHT);
}

struct PreparedPass {
	const RD::ShaderReflection *reflection = nullptr;
	uint32_t primitive_minimum = 0, primitive_divisor = 0;
	uint32_t first_set = 0;
	RID framebuffer;
	BitField<RD::DrawFlags> flags = {};
	LocalVector<Color> colors;
	float depth = 0;
	uint32_t stencil = 0;
};

Error record_transfer(RD *p_rd, const Transfer &p_copy, const Resource &p_desc, const LocalVector<RID> &p_physical) {
	const RID src = p_physical[p_copy.src];
	const RID dst = p_physical[p_copy.dst];
	const Range &from = p_copy.from;
	const Range &to = p_copy.to;
	if (p_desc.kind == Kind::BUFFER) {
		return p_rd->buffer_copy(src, dst, from.offset, to.offset, from.bytes);
	}
	if (p_copy.resolve) {
		return p_rd->texture_resolve_multisample(src, dst);
	}
	for (uint32_t m = 0; m < from.mips; m++) {
		const uint32_t mip = from.mip + m;
		const Vector3 size(MAX(1u, p_desc.texture.width >> mip), MAX(1u, p_desc.texture.height >> mip), MAX(1u, p_desc.texture.depth >> mip));
		for (uint32_t l = 0; l < from.layers; l++) {
			Error err = p_rd->texture_copy(src, dst, Vector3(), Vector3(), size, mip, to.mip + m, from.layer + l, to.layer + l);
			if (err != OK) {
				return err;
			}
		}
	}
	return OK;
}

} // namespace

Error RenderGraph::validate_rd() {
	if (!rd->can_begin_command_list()) {
		return fail("RenderGraph requires the render thread outside a command list.");
	}
	for (const Slot &slot : slots) {
		const Resource &desc = slot.desc;
		if (desc.kind == Kind::TEXTURE && !texture_supported(rd, desc.texture)) {
			return fail(vformat("%s: unsupported texture dimensions, samples, format or usage for %s.", passes[order[slot.first]].name, desc.name));
		}
		if (desc.kind == Kind::BUFFER && desc.buffer.uniform && desc.buffer.size > rd->limit_get(RD::LIMIT_MAX_UNIFORM_BUFFER_SIZE)) {
			return fail(vformat("%s: uniform buffer %s exceeds the device limit.", passes[order[slot.first]].name, desc.name));
		}
	}
	for (PassID id : order) {
		const Pass &pass = passes[id];
		for (const Access &a : pass.accesses) {
			const Resource &desc = slots[versions[a.version].slot].desc;
			if (desc.kind == Kind::BUFFER && desc.external.is_valid() && a.mode != Mode::READ && !rd->buffer_matches(desc.external, desc.buffer.size, desc.buffer.uniform, desc.buffer.usage, true)) {
				return fail(vformat("%s: cannot write imported buffer %s v%d.", pass.name, desc.name, a.version));
			}
			if (desc.kind == Kind::TEXTURE && desc.texture.format >= RD::DATA_FORMAT_D16_UNORM_S8_UINT && desc.texture.format <= RD::DATA_FORMAT_D32_SFLOAT_S8_UINT) {
				// A depth-stencil attachment binds both planes. Only a sampled view or transfer can select depth alone.
				if (a.range.aspects != 6 && !(a.range.aspects == 2 && (a.use == Use::SAMPLE || pass.type == PassType::COPY))) {
					return fail(vformat("%s: cannot bind isolated depth/stencil aspect of %s v%d.", pass.name, desc.name, a.version));
				}
			}
		}
		for (const Transfer &copy : pass.transfers) {
			const Resource &src = slots[copy.src].desc;
			// RD creates UBOs without transfer-source usage and copies only the depth plane of depth-stencil textures.
			if (copy.src == copy.dst || (src.kind == Kind::BUFFER && src.buffer.uniform) || (copy.from.aspects & 4)) {
				return fail(vformat("%s: unsupported RD transfer from %s to %s.", pass.name, src.name, slots[copy.dst].desc.name));
			}
		}
		if (pass.scene) {
			if (pass.scene_color_slots > rd->limit_get(RD::LIMIT_MAX_FRAMEBUFFER_COLOR_ATTACHMENTS)) {
				return fail(pass.name + ": scene color layout exceeds device limit.");
			}
			for (const Access &a : pass.accesses) {
				if (a.use == Use::COLOR && a.binding.binding >= rd->limit_get(RD::LIMIT_MAX_FRAMEBUFFER_COLOR_ATTACHMENTS)) {
					return fail(pass.name + ": scene attachment exceeds device limit.");
				}
			}
			continue;
		}
		if (pass.type == PassType::COPY || pass.effect) {
			continue;
		}
		const RD::PipelineInfo info = pipeline_info(rd, pass);
		if (!info.reflection) {
			return fail(pass.name + ": missing, invalid or wrong-type pipeline.");
		}
		const RD::ShaderReflection &shader = *info.reflection;
		if (shader.has_physical_storage_buffer_addresses) {
			return fail(pass.name + ": physical buffer addresses bypass declared bindings.");
		}
		if (pass.type == PassType::COMPUTE) {
			if (!shader.compute_local_size[0] || !shader.compute_local_size[1] || !shader.compute_local_size[2]) {
				return fail(pass.name + ": missing compute workgroup size.");
			}
		} else {
			const RD::FramebufferPass *layout = info.single_pass;
			if (!layout || info.view_count != 1 || info.uses_vertex_format || !layout->input_attachments.is_empty() || !layout->resolve_attachments.is_empty() || layout->depth_resolve_attachment != RD::ATTACHMENT_UNUSED ||
					uint64_t(layout->color_attachments.size()) > rd->limit_get(RD::LIMIT_MAX_FRAMEBUFFER_COLOR_ATTACHMENTS) || layout->color_attachments.size() > 8) {
				return fail(pass.name + ": expected a single-view procedural raster pipeline without subpasses or resolves.");
			}
		}

		uint32_t attachments = 0;
		uint32_t bindings = 0;
		for (uint32_t set = 0; set < pass.imported_sets.size(); ++set) {
			const RID imported = pass.imported_sets[set];
			if (imported.is_null()) {
				continue;
			}
			if (!rd->uniform_set_matches_shader(imported, info.shader, set)) {
				return fail(vformat("%s: invalid or incompatible imported uniform set %d.", pass.name, set));
			}
			bindings += shader.uniform_sets[set].size();
		}
		for (const Access &a : pass.accesses) {
			const Resource &desc = slots[versions[a.version].slot].desc;
			if (a.use == Use::INDIRECT) {
				if (pass.type != PassType::COMPUTE || desc.buffer.uniform) {
					return fail(vformat("%s: invalid indirect dispatch buffer %s v%d.", pass.name, desc.name, a.version));
				}
				continue;
			}
			if (a.use == Use::COLOR || a.use == Use::DEPTH) {
				if (a.use == Use::DEPTH && a.mode == Mode::READ && info.writes_depth_stencil) {
					return fail(vformat("%s: pipeline writes read-only depth/stencil %s v%d.", pass.name, desc.name, a.version));
				}
				if (!attachment_matches(rd, info, a, desc.texture)) {
					return fail(vformat("%s: incompatible pipeline attachment %s v%d.", pass.name, desc.name, a.version));
				}
				attachments++;
				continue;
			}
			const RD::ShaderUniform *expected = nullptr;
			if (a.binding.set < uint32_t(shader.uniform_sets.size())) {
				for (const RD::ShaderUniform &uniform : shader.uniform_sets[a.binding.set]) {
					if (uniform.binding == a.binding.binding) {
						expected = &uniform;
						break;
					}
				}
			}
			if (!expected || !binding_matches(a, desc, *expected) || (a.sampler.is_valid() && !rd->sampler_is_valid(a.sampler))) {
				return fail(vformat("%s: incompatible set %d binding %d for %s v%d (type, access, range, sampler or array length).", pass.name, a.binding.set, a.binding.binding, desc.name, a.version));
			}
			if (a.imported_binding) {
				const LocalVector<RD::Uniform> *uniforms = rd->uniform_set_get_bindings(pass.imported_sets[a.binding.set]);
				bool matched = false;
				for (const RD::Uniform &u : *uniforms) {
					if (u.binding == a.binding.binding) {
						matched = u.get_id_count() == 1 && u.get_id(0) == desc.external;
						break;
					}
				}
				if (!matched) {
					return fail(vformat("%s: imported set %d binding %d does not reference %s.", pass.name, a.binding.set, a.binding.binding, desc.name));
				}
				continue; // The entire imported set was already counted.
			}
			bindings++;
		}
		if (info.attachments && (!attachments || attachments != uint32_t(info.attachments->size()))) {
			return fail(pass.name + ": attachment count does not match the raster pipeline.");
		}
		// Declaration validation already guarantees distinct (set, binding) pairs.
		uint32_t required = 0;
		for (const Vector<RD::ShaderUniform> &set : shader.uniform_sets) {
			required += set.size();
		}
		if (bindings != required) {
			return fail(pass.name + ": missing shader binding.");
		}
	}
	return OK;
}

Error RenderGraph::execute() {
	if (!compiled || executed || !diagnostic.is_empty() || !rd || !pool) {
		return fail("Execution requires a successfully compiled, unexecuted RD graph.");
	}
	executed = true;
	if (order.is_empty()) {
		if (debug_dump) {
			dump_plan({});
		}
		return OK;
	}
	if (!rd->can_begin_command_list() || rd != RD::get_singleton()) {
		return fail("RenderGraph execution requires the primary rendering device outside a command list.");
	}
	for (const Slot &slot : slots) {
		const Resource &desc = slot.desc;
		if (desc.external.is_valid() && !(desc.kind == Kind::TEXTURE ? rd->texture_is_valid(desc.external) : rd->buffer_matches(desc.external, desc.buffer.size, desc.buffer.uniform, desc.buffer.usage))) {
			return fail(vformat("%s: imported resource %s was freed before execution.", passes[order[slot.first]].name, desc.name));
		}
	}
	LocalVector<RID> physical;
	if (pool->acquire(slots, physical) != OK) {
		return fail("Could not acquire physical render graph resources.");
	}

	// Finish all fallible view, framebuffer and descriptor work before recording any pass.
	LocalVector<PreparedPass> prepared;
	prepared.resize(order.size());
	LocalVector<RID> sets;
	LocalVector<RD::Uniform> uniforms;
	Vector<RID> attachments;
	for (uint32_t i = 0; i < order.size(); i++) {
		const Pass &pass = passes[order[i]];
		if (pass.type == PassType::COPY || pass.effect) {
			continue;
		}
		const RD::PipelineInfo info = pass.scene ? RD::PipelineInfo() : pipeline_info(rd, pass);
		if (!pass.scene && !info.reflection) {
			return fail(pass.name + ": pipeline was freed before execution.");
		}
		PreparedPass &plan = prepared[i];
		plan.reflection = info.reflection;
		plan.primitive_minimum = info.primitive_minimum;
		plan.primitive_divisor = info.primitive_divisor;
		if (pass.type == PassType::RASTER) {
			FramebufferCacheRD *cache = FramebufferCacheRD::get_singleton();
			if (!cache) {
				return fail(pass.name + ": framebuffer cache unavailable.");
			}
			const Access *outputs[9] = {};
			const Access *depth = nullptr;
			uint32_t color_slots = pass.scene_color_slots;
			for (const Access &a : pass.accesses) {
				if (a.use == Use::COLOR) {
					outputs[a.binding.binding] = &a;
					color_slots = MAX(color_slots, a.binding.binding + 1);
				} else if (a.use == Use::DEPTH) {
					depth = &a;
				}
			}
			outputs[color_slots] = depth;
			attachments.resize(color_slots + (depth ? 1 : 0));
			// Framebuffer locations include holes, but RD's clear flags/values count actual colors only.
			uint32_t index = 0;
			for (int location = 0; location < attachments.size(); ++location) {
				if (!outputs[location]) {
					attachments.write[location] = RID();
					continue;
				}
				const Access &a = *outputs[location];
				const RID view = pool->view(physical[versions[a.version].slot], a.range);
				if (view.is_null()) {
					return fail(vformat("%s: failed to resolve attachment v%d.", pass.name, a.version));
				}
				attachments.write[location] = view;
				if (a.use == Use::COLOR) {
					if (a.load == LoadOp::CLEAR) {
						plan.flags.set_flag(RD::DrawFlags(RD::DRAW_CLEAR_COLOR_0 << index));
						if (plan.colors.is_empty()) {
							plan.colors.resize(color_slots);
						}
						plan.colors[index] = a.clear;
					} else if (a.load == LoadOp::DONT_CARE) {
						plan.flags.set_flag(RD::DrawFlags(RD::DRAW_IGNORE_COLOR_0 << index));
					}
					++index;
				} else {
					if (a.load == LoadOp::CLEAR) {
						plan.flags.set_flag(RD::DRAW_CLEAR_DEPTH);
						plan.flags.set_flag(RD::DRAW_CLEAR_STENCIL);
						plan.depth = a.clear_depth;
						plan.stencil = a.clear_stencil;
					} else if (a.load == LoadOp::DONT_CARE) {
						plan.flags.set_flag(RD::DRAW_IGNORE_DEPTH);
						plan.flags.set_flag(RD::DRAW_IGNORE_STENCIL);
					}
				}
			}
			// Scene depth prepasses use the clustered renderer's depth-first framebuffer
			// format. Preserve the color locations and reuse its cached pipelines.
			if (pass.scene && !pass.scene_color_slots && depth && depth->mode != Mode::READ && color_slots) {
				const RID depth_view = attachments[color_slots];
				for (uint32_t j = color_slots; j > 0; --j) {
					attachments.write[j] = attachments[j - 1];
				}
				attachments.write[0] = depth_view;
			}
			plan.framebuffer = cache->get_cache_multipass(attachments, {});
			if (plan.framebuffer.is_null()) {
				return fail(pass.name + ": failed to create framebuffer.");
			}
		}
		if (pass.scene) {
			continue;
		}
		plan.first_set = sets.size();
		const auto &layouts = info.reflection->uniform_sets;
		for (uint32_t set = 0; set < uint32_t(layouts.size()); set++) {
			if (set < pass.imported_sets.size() && pass.imported_sets[set].is_valid()) {
				const RID imported = pass.imported_sets[set];
				if (!rd->uniform_set_is_valid(imported)) {
					return fail(vformat("%s: imported uniform set %d was freed before execution.", pass.name, set));
				}
				sets.push_back(imported);
				continue;
			}
			if (layouts[set].is_empty()) {
				sets.push_back(RID());
				continue;
			}
			UniformSetCacheRD *cache = UniformSetCacheRD::get_singleton();
			if (!cache) {
				return fail(pass.name + ": uniform set cache unavailable.");
			}
			uniforms.clear();
			for (const Access &a : pass.accesses) {
				if (a.binding.set != set) {
					continue;
				}
				RD::Uniform u;
				u.binding = a.binding.binding;
				u.uniform_type = uniform_type(a);
				if (a.sampler.is_valid()) {
					if (!rd->sampler_is_valid(a.sampler)) {
						return fail(pass.name + ": sampler was freed before execution.");
					}
					u.append_id(a.sampler);
				}
				RID rid = physical[versions[a.version].slot];
				if (a.use == Use::IMAGE || a.use == Use::SAMPLE) {
					rid = pool->view(rid, a.range);
					if (rid.is_null()) {
						return fail(vformat("%s: failed to resolve texture view v%d.", pass.name, a.version));
					}
				}
				u.append_id(rid);
				uniforms.push_back(std::move(u));
			}
			RID rid = cache->get_cache_vec(info.shader, set, uniforms);
			if (rid.is_null()) {
				return fail(vformat("%s: failed to create uniform set %d.", pass.name, set));
			}
			sets.push_back(rid);
		}
	}

	RenderingDeviceFrame &frame = rd->get_frame_plan();
	LocalVector<uint32_t> frame_ids;
	frame_ids.resize(passes.size());
	const int64_t epoch = rd->get_recording_epoch();
	const bool labels = rd->get_context_driver()->is_debug_utils_enabled();
	for (uint32_t i = 0; i < order.size(); i++) {
		const Pass &pass = passes[order[i]];
		const PreparedPass &plan = prepared[i];
		if (debug_profile) {
			rd->capture_timestamp(vformat("RG %s #%d", pass.name, order[i]));
		}
		if (labels) {
			rd->draw_command_begin_label(pass.name.utf8().span());
		}
		const uint32_t first_command = rd->get_recorded_command_count();
		for (const Transfer &copy : pass.transfers) {
			if (record_transfer(rd, copy, slots[copy.src].desc, physical) != OK) {
				fail(vformat("%s: transfer from %s to %s failed.", pass.name, slots[copy.src].desc.name, slots[copy.dst].desc.name));
				break;
			}
		}
		if (diagnostic.is_empty() && pass.effect) {
			pass.effect();
			if (!rd->can_begin_command_list()) {
				fail(pass.name + ": effect left a command list open.");
			}
		} else if (diagnostic.is_empty() && pass.type == PassType::COMPUTE) {
			ComputeContext ctx;
			ctx.rd = rd;
			ctx.graph = this;
			ctx.pass = &pass;
			ctx.physical = &physical;
			ctx.reflection = plan.reflection;
			ctx.list = rd->compute_list_begin();
			if (ctx.list == RD::INVALID_ID) {
				fail(pass.name + ": could not begin compute list.");
			} else {
				rd->compute_list_bind_compute_pipeline(ctx.list, pass.pipeline);
				for (uint32_t s = 0; s < uint32_t(plan.reflection->uniform_sets.size()); s++) {
					const RID set = sets[plan.first_set + s];
					if (set.is_valid()) {
						rd->compute_list_bind_uniform_set(ctx.list, set, s);
					}
				}
				pass.compute(ctx);
				rd->compute_list_end();
			}
		} else if (diagnostic.is_empty() && pass.type == PassType::RASTER) {
			RasterContext ctx;
			ctx.rd = rd;
			ctx.graph = this;
			ctx.pass = &pass;
			ctx.reflection = plan.reflection;
			ctx.primitive_minimum = plan.primitive_minimum;
			ctx.primitive_divisor = plan.primitive_divisor;
			ctx.list = rd->draw_list_begin(plan.framebuffer, plan.flags, plan.colors, plan.depth, plan.stencil);
			if (ctx.list == RD::INVALID_ID) {
				fail(pass.name + ": could not begin draw list.");
			} else if (pass.scene) {
				SceneDrawList scene{ ctx.list, rd->framebuffer_get_format(plan.framebuffer) };
				pass.scene(scene);
				rd->draw_list_end();
			} else {
				rd->draw_list_bind_render_pipeline(ctx.list, pass.pipeline);
				for (uint32_t s = 0; s < uint32_t(plan.reflection->uniform_sets.size()); s++) {
					const RID set = sets[plan.first_set + s];
					if (set.is_valid()) {
						rd->draw_list_bind_uniform_set(ctx.list, set, s);
					}
				}
				pass.raster(ctx);
				rd->draw_list_end();
			}
		}
		if (labels) {
			rd->draw_command_end_label();
		}
		if (rd->get_recording_epoch() != epoch) {
			return fail(pass.name + ": synchronous device submission inside a render pass.");
		}
		frame_ids[order[i]] = frame.add_pass(identity, order[i], first_command, rd->get_recorded_command_count(), pass.is_opaque());
		if (debug_dump) {
			frame.name_pass(pass.name);
		}
		for (PassID pred : pass.after) {
			frame.depends_on(frame_ids[pred]);
		}
		for (const Access &a : pass.accesses) {
			frame.access(physical[versions[a.version].slot], a.range, a.mode != Mode::READ);
		}
		// A preservation copy can read a prior physical allocation which
		// is not itself bound by the consuming shader.
		if (pass.type != PassType::COPY) {
			for (const Transfer &copy : pass.transfers) {
				frame.access(physical[copy.src], copy.from, false);
				frame.access(physical[copy.dst], copy.to, true);
			}
		}
		if (!diagnostic.is_empty()) {
			break;
		}
	}
	if (debug_profile) {
		// The profiler attributes time up to the next timestamp to the preceding pass.
#ifdef DEBUG_ENABLED
		if (capture_target.is_valid()) {
			rd->capture_timestamp(vformat("RG End @%d", identity));
		} else
#endif
		{
			rd->capture_timestamp("RG End");
		}
	}
	if (!diagnostic.is_empty()) {
		return ERR_INVALID_DATA;
	}
	if (debug_dump) {
		dump_plan(physical);
	}
#ifdef DEBUG_ENABLED
	if (capture_target.is_valid()) {
		frame.set_observer(&GraphCapture::compiled);
		capture_snapshot(physical);
	}
#endif
	return OK;
}

void ComputeContext::dispatch_threads(TextureHandle p_output) {
	if (p_output.graph == graph->identity) {
		for (const Access &a : pass->accesses) {
			if (a.version == p_output.version && a.use == Use::IMAGE && a.mode != Mode::READ) {
				const RD::TextureFormat &texture = graph->slots[graph->versions[a.version].slot].desc.texture;
				const uint32_t mip = a.range.mip;
				dispatch_threads(MAX(1u, texture.width >> mip), MAX(1u, texture.height >> mip), texture.texture_type == RD::TEXTURE_TYPE_3D ? MAX(1u, texture.depth >> mip) : a.range.layers);
				return;
			}
		}
	}
	graph->fail(pass->name + ": dispatch requires a declared output texture.");
}

void ComputeContext::dispatch_threads(uint32_t p_x, uint32_t p_y, uint32_t p_z) {
	if (!graph->diagnostic.is_empty()) {
		return;
	}
	if (reflection->push_constant_size && !pushed) {
		graph->fail(pass->name + ": missing compute push constant.");
		return;
	}
	const uint32_t *local = reflection->compute_local_size;
	const uint32_t x = p_x ? (p_x - 1) / local[0] + 1 : 0;
	const uint32_t y = p_y ? (p_y - 1) / local[1] + 1 : 0;
	const uint32_t z = p_z ? (p_z - 1) / local[2] + 1 : 0;
	if (!x || !y || !z || x > rd->limit_get(RD::LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_X) ||
			y > rd->limit_get(RD::LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Y) || z > rd->limit_get(RD::LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_Z)) {
		graph->fail(pass->name + ": invalid compute dispatch dimensions.");
		return;
	}
	rd->compute_list_dispatch(list, x, y, z);
}

void ComputeContext::dispatch_indirect(BufferHandle p_buffer) {
	if (!graph->diagnostic.is_empty()) {
		return;
	}
	if (reflection->push_constant_size && !pushed) {
		graph->fail(pass->name + ": missing compute push constant.");
		return;
	}
	if (p_buffer.graph == graph->identity) {
		for (const Access &a : pass->accesses) {
			if (a.use == Use::INDIRECT && a.version == p_buffer.version && a.range.offset == p_buffer.range.offset && (!p_buffer.range.bytes || p_buffer.range.bytes >= 12)) {
				rd->compute_list_dispatch_indirect(list, (*physical)[graph->versions[a.version].slot], a.range.offset);
				return;
			}
		}
	}
	graph->fail(pass->name + ": dispatch requires a declared indirect buffer range.");
}

void ComputeContext::push_constant(const void *p_data, uint32_t p_bytes) {
	if (!p_data || !p_bytes || p_bytes != reflection->push_constant_size) {
		graph->fail(pass->name + ": invalid compute push constant.");
		return;
	}
	rd->compute_list_set_push_constant(list, p_data, p_bytes);
	pushed = true;
}

void RasterContext::draw(uint32_t p_vertices, uint32_t p_instances) {
	if (!graph->diagnostic.is_empty()) {
		return;
	}
	if (reflection->push_constant_size && !pushed) {
		graph->fail(pass->name + ": missing raster push constant.");
		return;
	}
	if (!p_instances || p_vertices < primitive_minimum || p_vertices % primitive_divisor) {
		graph->fail(pass->name + ": invalid procedural draw count.");
		return;
	}
	rd->draw_list_draw(list, false, p_instances, p_vertices);
}

void RasterContext::push_constant(const void *p_data, uint32_t p_bytes) {
	if (!p_data || !p_bytes || p_bytes != reflection->push_constant_size) {
		graph->fail(pass->name + ": invalid raster push constant.");
		return;
	}
	rd->draw_list_set_push_constant(list, p_data, p_bytes);
	pushed = true;
}

} // namespace RendererRD::RG
