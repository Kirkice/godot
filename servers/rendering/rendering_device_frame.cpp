/**************************************************************************/
/*  rendering_device_frame.cpp                                            */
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

#include "rendering_device_frame.h"

#include "core/string/print_string.h"
#include "core/variant/variant.h"

void RenderingDeviceFrame::clear() {
	passes.clear();
	accesses.clear();
	dependencies.clear();
	edges.clear();
	names.clear();
	lifetimes.clear();
	dump = false;
#ifdef DEBUG_ENABLED
	observer = nullptr;
#endif
}

uint32_t RenderingDeviceFrame::add_pass(uint64_t p_graph, uint32_t p_local, uint32_t p_begin, uint32_t p_end, bool p_opaque) {
	DEV_ASSERT(p_begin <= p_end && (passes.is_empty() || passes[passes.size() - 1].end <= p_begin));
	passes.push_back({ p_graph, p_local, p_begin, p_end, accesses.size(), dependencies.size(), p_opaque });
	return passes.size() - 1;
}

void RenderingDeviceFrame::access(RID p_rid, const Range &p_range, bool p_write) {
	DEV_ASSERT(!passes.is_empty() && p_rid.is_valid());
	accesses.push_back({ p_rid, p_range, passes.size() - 1, UINT32_MAX, p_write });
}

void RenderingDeviceFrame::compile(uint32_t p_commands) {
	// Lowering has already removed dead local passes. Physical IDs join
	// imports across views and capture reuse of the same pool allocation.
	uint32_t segments = 0;
	uint32_t cross = 0;
	for (uint32_t i = 0; i < passes.size(); ++i) {
		const Pass &pass = passes[i];
		DEV_ASSERT(pass.end <= p_commands);
		segments += i == 0 || passes[i - 1].graph != pass.graph;
		const uint32_t start = edges.size();
		auto link = [&](uint32_t p_from) {
			DEV_ASSERT(p_from < i);
			for (uint32_t j = start; j < edges.size(); ++j) {
				if (edges[j].from == p_from) {
					return;
				}
			}
			edges.push_back({ p_from, i });
			cross += passes[p_from].graph != pass.graph;
		};
		const Pass *next = i + 1 < passes.size() ? &passes[i + 1] : nullptr;
		const uint32_t dep_end = next ? next->dependency_begin : dependencies.size();
		for (uint32_t j = pass.dependency_begin; j < dep_end; ++j) {
			link(dependencies[j]);
		}
		const uint32_t end = next ? next->access_begin : accesses.size();
		for (uint32_t j = pass.access_begin; j < end; ++j) {
			Access &use = accesses[j];
			Lifetime &life = lifetimes[use.rid];
			life.first = MIN(life.first, i);
			life.last = i;
			use.previous = life.head;
			life.head = j;
			for (uint32_t k = use.previous; k != UINT32_MAX; k = accesses[k].previous) {
				const Access &prior = accesses[k];
				if (prior.owner == i || !(use.write || prior.write) || !overlaps(use.range, prior.range)) {
					continue;
				}
				link(prior.owner);
				// A covering write supersedes only the portion it defined. Keep
				// looking for other producers of disjoint mips, layers or bytes.
				const Range &a = prior.range;
				const Range &b = use.range;
				if (prior.write && (a.bytes ? a.offset <= b.offset && a.offset + a.bytes >= b.offset + b.bytes :
						(a.aspects & b.aspects) == b.aspects && a.mip <= b.mip && a.mip + a.mips >= b.mip + b.mips &&
						a.layer <= b.layer && a.layer + a.layers >= b.layer + b.layers)) {
					break;
				}
			}
		}
	}
	if (dump) {
		print_line(vformat("RenderGraph frame: %d segments, %d passes, %d physical resources, %d dependencies (%d cross-segment), %d device commands.", segments, passes.size(), lifetimes.size(), edges.size(), cross, p_commands));
		uint32_t edge = 0;
		for (uint32_t i = 0; i < passes.size(); ++i) {
			const Pass &pass = passes[i];
			String line = vformat("  Frame #%d %s commands=[%d,%d) depends_on:", i, i < names.size() ? names[i] : String(), pass.begin, pass.end);
			while (edge < edges.size() && edges[edge].to == i) {
				line += vformat(" #%d", edges[edge++].from);
			}
			print_line(line);
		}
	}
#ifdef DEBUG_ENABLED
	if (observer) {
		observer(*this);
	}
#endif
}
