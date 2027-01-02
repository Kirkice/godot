/**************************************************************************/
/*  render_graph_pool.cpp                                                 */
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

#include "render_graph_pool.h"

namespace RendererRD::RG {

RenderGraph::RenderGraph(ResourcePool &p_pool) :
		RenderGraph() {
	pool = &p_pool;
	rd = pool->get_device();
}

TextureHandle RenderGraph::import_texture(const String &p_name, RID p_rid, bool p_initialized) {
	if (!rd || !rd->texture_is_valid(p_rid)) {
		fail(vformat("Cannot import texture '%s': invalid device or texture RID.", p_name));
		return {};
	}
	if (rd->texture_is_shared(p_rid)) {
		fail(vformat("Cannot import shared texture '%s': import its parent and select the range on the handle.", p_name));
		return {};
	}
	Resource desc;
	desc.name = p_name;
	desc.texture = rd->texture_get_format(p_rid);
	desc.external = p_rid;
	desc.initialized = p_initialized;
	return { identity, add_resource(std::move(desc)), {} };
}

BufferHandle RenderGraph::import_buffer(const String &p_name, RID p_rid, const BufferDesc &p_desc, bool p_initialized) {
	if (!rd || !rd->buffer_matches(p_rid, p_desc.size, p_desc.uniform, p_desc.usage)) {
		fail(vformat("Cannot import buffer '%s': invalid device, buffer RID or descriptor.", p_name));
		return {};
	}
	Resource desc;
	desc.name = p_name;
	desc.kind = Kind::BUFFER;
	desc.buffer = p_desc;
	desc.external = p_rid;
	desc.initialized = p_initialized;
	return { identity, add_resource(std::move(desc)), {} };
}

bool ResourcePool::Allocation::matches(const Resource &p_desc) const {
	if (kind != p_desc.kind) {
		return false;
	}
	if (kind == Kind::TEXTURE) {
		// TextureFormat equality includes usage but not subsampling.
		return texture == p_desc.texture && texture.is_subsampled == p_desc.texture.is_subsampled;
	}
	return buffer.size == p_desc.buffer.size && buffer.uniform == p_desc.buffer.uniform && buffer.usage == p_desc.buffer.usage && buffer.alignment == p_desc.buffer.alignment;
}

Error ResourcePool::acquire(const LocalVector<Slot> &p_slots, LocalVector<RID> &r_physical) {
	if (!rd) {
		return ERR_UNCONFIGURED;
	}
	const uint64_t frame = rd->get_frames_drawn();
	const uint64_t delay = rd->get_frame_delay();
	// Keep an idle allocation for one additional rotation of RD's frame ring.
	for (uint32_t i = allocations.size(); i > 0; --i) {
		Allocation &allocation = allocations[i - 1];
		const uint64_t age = frame - allocation.frame;
		if ((!reuse && age > 0) || age > 2 * delay) {
			rd->free_rid(allocation.rid);
			allocations.remove_at_unordered(i - 1);
		} else {
			// A whole GPU-only attachment can be written again on the next frame:
			// RD tracks the preceding sampling stages and transitions the same RID
			// back to color output on its graphics queue. This is not a CPU fence.
			// Keep the frame ring for other usages, and never compare pass indices
			// across graphs recorded in the same frame.
			const RD::TextureFormat &format = allocation.texture;
			const bool tracked_attachment = allocation.kind == Kind::TEXTURE &&
					format.usage_bits == (RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT) &&
					format.texture_type == RD::TEXTURE_TYPE_2D && format.mipmaps == 1 && format.array_layers == 1;
			allocation.available_at = reuse && age > 0 && (tracked_attachment || age >= delay) ? 0 : INVALID;
		}
	}
	for (uint32_t i = views.size(); i > 0; --i) {
		const View &cached = views[i - 1];
		// RD automatically frees dependent views when their parent is freed.
		if (!rd->texture_is_valid(cached.rid)) {
			views.remove_at_unordered(i - 1);
		} else if (frame - cached.frame > 2 * delay) {
			rd->free_rid(cached.rid);
			views.remove_at_unordered(i - 1);
		}
	}

	requests.clear();
	r_physical.resize(p_slots.size());
	for (uint32_t i = 0; i < p_slots.size(); ++i) {
		const Slot &slot = p_slots[i];
		r_physical[i] = slot.desc.external;
		if (slot.desc.external.is_null() && slot.first != INVALID) {
			requests.push_back({ slot.first, i });
		}
	}
	// Walk lifetimes in start order so each allocation only needs its last use.
	requests.sort();
	for (const Request &request : requests) {
		const Slot &slot = p_slots[request.slot];
		const Resource &desc = slot.desc;
		Allocation *match = nullptr;
		for (Allocation &allocation : allocations) {
			if (allocation.available_at <= slot.first && allocation.matches(desc)) {
				match = &allocation;
				break;
			}
		}
		if (!match) {
			Allocation allocation;
			allocation.kind = desc.kind;
			if (desc.kind == Kind::TEXTURE) {
				allocation.texture = desc.texture;
				allocation.rid = rd->texture_create(desc.texture, RD::TextureView());
			} else if (desc.kind == Kind::BUFFER) {
				allocation.buffer = desc.buffer;
				allocation.rid = desc.buffer.uniform ? rd->uniform_buffer_create(desc.buffer.size) : rd->storage_buffer_create(desc.buffer.size, {}, desc.buffer.usage);
			} else {
				return ERR_UNAVAILABLE;
			}
			if (allocation.rid.is_null()) {
				return ERR_CANT_CREATE;
			}
			allocations.push_back(std::move(allocation));
			match = &allocations[allocations.size() - 1];
		}
		match->frame = frame;
		match->available_at = reuse ? slot.last + 1 : INVALID;
		r_physical[request.slot] = match->rid;
	}
	return OK;
}

RD::TextureType ResourcePool::view_type(const RD::TextureFormat &p_format, const Range &p_range) {
	if (p_range.mip >= p_format.mipmaps || p_range.mips > p_format.mipmaps - p_range.mip || p_range.layer >= p_format.array_layers || p_range.layers > p_format.array_layers - p_range.layer) {
		return RD::TEXTURE_TYPE_MAX;
	}
	const uint32_t layers = p_range.layers ? p_range.layers : p_format.array_layers - p_range.layer;
	if (p_range.mip == 0 && (!p_range.mips || p_range.mips == p_format.mipmaps) && layers == p_format.array_layers) {
		return p_format.texture_type;
	}
	switch (p_format.texture_type) {
		case RD::TEXTURE_TYPE_2D:
		case RD::TEXTURE_TYPE_3D:
			return p_format.texture_type;
		case RD::TEXTURE_TYPE_2D_ARRAY:
			return layers == 1 ? RD::TEXTURE_TYPE_2D : RD::TEXTURE_TYPE_2D_ARRAY;
		case RD::TEXTURE_TYPE_CUBE:
		case RD::TEXTURE_TYPE_CUBE_ARRAY:
			if (layers == 1) {
				return RD::TEXTURE_TYPE_2D;
			}
			if (layers == 6 && p_range.layer % 6 == 0) {
				return RD::TEXTURE_TYPE_CUBE;
			}
			return RD::TEXTURE_TYPE_MAX;
		default:
			return RD::TEXTURE_TYPE_MAX;
	}
}

RID ResourcePool::view(RID p_texture, const Range &p_range) {
	if (!rd || !rd->texture_is_valid(p_texture) || rd->texture_is_shared(p_texture)) {
		return RID();
	}
	const RD::TextureFormat format = rd->texture_get_format(p_texture);
	const RD::TextureType type = view_type(format, p_range);
	if (type == RD::TEXTURE_TYPE_MAX) {
		return RID();
	}
	const uint32_t mips = p_range.mips ? p_range.mips : format.mipmaps - p_range.mip;
	const uint32_t layers = p_range.layers ? p_range.layers : format.array_layers - p_range.layer;
	if (mips == format.mipmaps && layers == format.array_layers) {
		return p_texture;
	}
	const uint64_t frame = rd->get_frames_drawn();
	for (View &cached : views) {
		if (cached.texture == p_texture && cached.mip == p_range.mip && cached.mips == mips && cached.layer == p_range.layer && cached.layers == layers) {
			cached.frame = frame;
			return cached.rid;
		}
	}
	RD::TextureSliceType slice = RD::TEXTURE_SLICE_2D;
	if (type == RD::TEXTURE_TYPE_2D_ARRAY) {
		slice = RD::TEXTURE_SLICE_2D_ARRAY;
	} else if (type == RD::TEXTURE_TYPE_CUBE) {
		slice = RD::TEXTURE_SLICE_CUBEMAP;
	} else if (type == RD::TEXTURE_TYPE_3D) {
		slice = RD::TEXTURE_SLICE_3D;
	}
	const RID rid = rd->texture_create_shared_from_slice(RD::TextureView(), p_texture, p_range.layer, p_range.mip, mips, slice, slice == RD::TEXTURE_SLICE_2D_ARRAY ? layers : 0);
	if (rid.is_valid()) {
		views.push_back({ p_texture, rid, p_range.mip, mips, p_range.layer, layers, frame });
	}
	return rid;
}

ResourcePool::~ResourcePool() {
	for (const View &cached : views) {
		if (rd->texture_is_valid(cached.rid)) {
			rd->free_rid(cached.rid);
		}
	}
	for (const Allocation &allocation : allocations) {
		rd->free_rid(allocation.rid);
	}
}

} // namespace RendererRD::RG
