/**************************************************************************/
/*  render_graph_pool.h                                                   */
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

#include "render_graph.h"

namespace RendererRD::RG {

// The device must outlive the pool and all graphs borrowing it.
class ResourcePool {
	struct Allocation {
		RID rid;
		Kind kind;
		RD::TextureFormat texture;
		BufferDesc buffer;
		uint64_t frame = 0;
		uint32_t available_at = 0;

		bool matches(const Resource &p_desc) const;
	};
	struct View {
		RID texture;
		RID rid;
		uint32_t mip, mips, layer, layers;
		uint64_t frame;
	};
	struct Request {
		uint32_t first, slot;
		bool operator<(const Request &p_other) const {
			return first == p_other.first ? slot < p_other.slot : first < p_other.first;
		}
	};

	RD *rd;
	bool reuse = true;
	LocalVector<Allocation> allocations;
	LocalVector<View> views;
	LocalVector<Request> requests;

public:
	explicit ResourcePool(RD *p_rd) :
			rd(p_rd) {}
	ResourcePool(const ResourcePool &) = delete;
	ResourcePool &operator=(const ResourcePool &) = delete;
	~ResourcePool();

	RD *get_device() const { return rd; }
	uint32_t get_size() const { return allocations.size(); }
	void set_reuse(bool p_enabled) { reuse = p_enabled; }
	Error acquire(const LocalVector<Slot> &p_slots, LocalVector<RID> &r_physical);
	static RD::TextureType view_type(const RD::TextureFormat &p_format, const Range &p_range);
	RID view(RID p_texture, const Range &p_range);
};

} // namespace RendererRD::RG
