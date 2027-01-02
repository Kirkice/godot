/**************************************************************************/
/*  rendering_device_frame.h                                              */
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

#include "core/string/ustring.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"
#include "core/templates/rid.h"

// A device recording epoch spans all viewports and all renderers on this RD.
// Store command offsets, not renderer callbacks or pointers to scene data.
class RenderingDeviceFrame {
public:
	struct Range {
		uint32_t mip = 0, mips = 0, layer = 0, layers = 0;
		uint32_t offset = 0, bytes = 0;
		uint8_t aspects = 0; // 1 = color, 2 = depth, 4 = stencil.

		// Only normalized ranges enter either compiler.
		friend bool overlaps(const Range &a, const Range &b) {
			if (a.bytes) {
				return a.offset < b.offset + b.bytes && b.offset < a.offset + a.bytes;
			}
			return (a.aspects & b.aspects) && a.mip < b.mip + b.mips && b.mip < a.mip + a.mips &&
					a.layer < b.layer + b.layers && b.layer < a.layer + a.layers;
		}
	};
	struct Pass {
		uint64_t graph;
		uint32_t local;
		uint32_t begin, end; // Half-open interval in the device command stream.
		uint32_t access_begin, dependency_begin;
		bool opaque;
	};
	struct Lifetime {
		uint32_t first = UINT32_MAX, last = 0;
		uint32_t head = UINT32_MAX;
	};
	struct Edge {
		uint32_t from, to;
	};

private:
	struct Access {
		RID rid;
		Range range;
		uint32_t owner, previous;
		bool write;
	};
	LocalVector<Pass> passes;
	LocalVector<Access> accesses;
	LocalVector<uint32_t> dependencies;
	LocalVector<Edge> edges;
	LocalVector<String> names;
	HashMap<RID, Lifetime> lifetimes;
	bool dump = false;
#ifdef DEBUG_ENABLED
	void (*observer)(const RenderingDeviceFrame &) = nullptr;
#endif

public:
	void clear();
	uint32_t add_pass(uint64_t p_graph, uint32_t p_local, uint32_t p_begin, uint32_t p_end, bool p_opaque);
	void depends_on(uint32_t p_pass) { dependencies.push_back(p_pass); }
	void access(RID p_rid, const Range &p_range, bool p_write);
	void compile(uint32_t p_commands);
	void name_pass(const String &p_name) {
		dump = true;
		names.resize(passes.size());
		names[passes.size() - 1] = p_name;
	}
#ifdef DEBUG_ENABLED
	void set_observer(void (*p_observer)(const RenderingDeviceFrame &)) { observer = p_observer; }
#endif
	const LocalVector<Pass> &get_passes() const { return passes; }
	const LocalVector<Edge> &get_edges() const { return edges; }
	const Lifetime *get_lifetime(RID p_rid) const { return lifetimes.getptr(p_rid); }

	// Lower the pass DAG into the same adjacency lists as native RD commands.
	// Opaque callbacks may also touch undeclared resources: preserve both
	// boundaries, including native commands between renderer segments.
	template <typename Emit>
	void emit_commands(uint32_t p_count, Emit p_emit) const {
		uint32_t boundary = UINT32_MAX;
		auto fence = [&](uint32_t p_at) {
			if (boundary == p_at) {
				return;
			}
			for (uint32_t i = boundary == UINT32_MAX ? 0 : boundary; i < p_at; ++i) {
				if (boundary != UINT32_MAX && i != boundary) {
					p_emit(boundary, i);
				}
				if (p_at < p_count) {
					p_emit(i, p_at);
				}
			}
			boundary = p_at;
		};
		uint32_t edge = 0;
		for (uint32_t i = 0; i < passes.size(); ++i) {
			const Pass &pass = passes[i];
			if (pass.opaque || pass.begin == pass.end) {
				fence(pass.begin);
				fence(pass.end);
			}
			while (edge < edges.size() && edges[edge].to == i) {
				const Pass &from = passes[edges[edge++].from];
				if (boundary != UINT32_MAX && from.end <= boundary) {
					continue; // Already ordered by the fence.
				}
				for (uint32_t src = from.begin; src < from.end; ++src) {
					for (uint32_t dst = pass.begin; dst < pass.end; ++dst) {
						p_emit(src, dst);
					}
				}
			}
		}
		if (boundary != UINT32_MAX) {
			fence(p_count);
		}
	}
};
