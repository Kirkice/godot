/**************************************************************************/
/*  render_graph_plan.cpp                                                 */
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

#include "render_graph.h"

#include <algorithm>
#include <functional>

namespace RendererRD::RG {

namespace {
// Split off both outside strips on one axis, keeping the intersection in r_inside.
void clip(Range &r_inside, uint32_t Range::*p_start, uint32_t Range::*p_size, const Range &p_cut, LocalVector<Range> &r_outside) {
	const uint32_t start = r_inside.*p_start;
	const uint32_t end = start + r_inside.*p_size;
	const uint32_t lo = MAX(start, p_cut.*p_start);
	const uint32_t hi = MIN(end, p_cut.*p_start + p_cut.*p_size);
	if (lo > start) {
		Range left = r_inside;
		left.*p_size = lo - start;
		r_outside.push_back(left);
	}
	if (hi < end) {
		Range right = r_inside;
		right.*p_start = hi;
		right.*p_size = end - hi;
		r_outside.push_back(right);
	}
	r_inside.*p_start = lo;
	r_inside.*p_size = hi - lo;
}

Range subtract(Range p_range, const Range &p_cut, LocalVector<Range> &r_outside) {
	if (p_range.bytes) {
		clip(p_range, &Range::offset, &Range::bytes, p_cut, r_outside);
	} else {
		if (p_range.aspects & ~p_cut.aspects) {
			Range other = p_range;
			other.aspects &= ~p_cut.aspects;
			r_outside.push_back(other);
			p_range.aspects &= p_cut.aspects;
		}
		clip(p_range, &Range::mip, &Range::mips, p_cut, r_outside);
		clip(p_range, &Range::layer, &Range::layers, p_cut, r_outside);
	}
	return p_range;
}

uint32_t usage(Use p_use) {
	switch (p_use) {
		case Use::SAMPLE:
			return RD::TEXTURE_USAGE_SAMPLING_BIT;
		case Use::IMAGE:
			return RD::TEXTURE_USAGE_STORAGE_BIT;
		case Use::DEPTH:
			return RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
		case Use::COLOR:
			return RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT;
		case Use::COPY_SRC:
		case Use::RESOLVE_SRC:
			return RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
		case Use::COPY_DST:
		case Use::RESOLVE_DST:
			return RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
		default:
			return 0;
	}
}

bool same_extent(const RD::TextureFormat &a, uint32_t p_mip_a, const RD::TextureFormat &b, uint32_t p_mip_b) {
	return MAX(a.width >> p_mip_a, 1u) == MAX(b.width >> p_mip_b, 1u) &&
			MAX(a.height >> p_mip_a, 1u) == MAX(b.height >> p_mip_b, 1u) &&
			MAX(a.depth >> p_mip_a, 1u) == MAX(b.depth >> p_mip_b, 1u);
}

bool attachment(Use p_use) {
	return p_use == Use::COLOR || p_use == Use::DEPTH;
}

struct Input {
	uint32_t from; // The actual producer of this piece, not necessarily the latest write.
	uint32_t to; // Version the consumer binds, or the result of a preserving write.
	Range range;
};
struct Node {
	LocalVector<Input> inputs;
	LocalVector<PassID> successors;
	uint32_t pending = 0;
	bool live = false;
};
struct Lifetime {
	uint32_t base = INVALID; // Nearest non-culled version.
	uint32_t last = 0;
	LocalVector<Range> preserve;
};
} // namespace

class Compiler {
	RenderGraph &graph;
	LocalVector<Pass> &passes;
	LocalVector<Version> &versions;
	LocalVector<Node> nodes;
	LocalVector<Lifetime> lifetimes;
	LocalVector<Range> pending;
	LocalVector<uint32_t> external_slots;

	const Resource &desc(uint32_t p_version) const {
		return graph.resources[versions[p_version].resource];
	}

	Error invalid(PassID p_id, const Access &p_access, const String &p_reason) {
		return graph.fail(vformat("%s: %s v%d: %s", passes[p_id].name, desc(p_access.version).name, p_access.version, p_reason));
	}

	void depend(PassID p_after, PassID p_before) {
		if (p_before != INVALID && !passes[p_after].after.has(p_before)) {
			passes[p_after].after.push_back(p_before);
		}
	}

	Error trace(PassID p_id, const Access &p_access) {
		uint32_t cursor = p_access.mode == Mode::READ ? p_access.version : versions[p_access.version].parent;
		pending.push_back(p_access.range);
		while (!pending.is_empty()) {
			const Version &v = versions[cursor];
			if (v.producer == INVALID && !desc(cursor).initialized) {
				return invalid(p_id, p_access, "read of uninitialized contents");
			}
			for (uint32_t i = pending.size(); i > 0; --i) {
				Range piece = pending[i - 1];
				if (v.producer != INVALID && !overlaps(piece, v.range)) {
					continue;
				}
				pending.remove_at_unordered(i - 1);
				if (v.producer != INVALID) {
					piece = subtract(piece, v.range, pending);
					depend(p_id, v.producer);
				}
				nodes[p_id].inputs.push_back({ cursor, p_access.version, piece });
			}
			cursor = v.parent;
		}
		return OK;
	}

	Error validate_copy(PassID p_id) {
		const Access &src = passes[p_id].accesses[0];
		const Access &dst = passes[p_id].accesses[1];
		const Resource &from = desc(src.version);
		const Resource &to = desc(dst.version);
		if (&from == &to) {
			return invalid(p_id, dst, "use distinct copy resources");
		}
		if (from.kind == Kind::BUFFER) {
			return src.range.bytes == dst.range.bytes ? OK : invalid(p_id, dst, "copy byte counts differ");
		}
		const auto &a = from.texture;
		const auto &b = to.texture;
		if (a.format != b.format || src.range.aspects != dst.range.aspects || src.range.mips != dst.range.mips || src.range.layers != dst.range.layers || !same_extent(a, src.range.mip, b, dst.range.mip)) {
			return invalid(p_id, dst, "incompatible copy format, extent or range");
		}
		if (src.use == Use::RESOLVE_SRC) {
			if (a.texture_type != RD::TEXTURE_TYPE_2D || b.texture_type != RD::TEXTURE_TYPE_2D || b.mipmaps != 1 || a.samples == RD::TEXTURE_SAMPLES_1 || b.samples != RD::TEXTURE_SAMPLES_1 || src.range.aspects != 1) {
				return invalid(p_id, dst, "resolve requires multisampled 2D color to single-sample 2D color");
			}
		} else if (a.samples != b.samples) {
			return invalid(p_id, dst, "copy sample counts differ; use a resolve");
		}
		return OK;
	}

	Error validate(PassID p_id) {
		const Pass &pass = passes[p_id];
		for (PassID other : pass.after) {
			if (other >= passes.size()) {
				return graph.fail(pass.name + ": dependency does not exist.");
			}
		}
		if (pass.effect && pass.type == PassType::COPY) {
			return graph.fail(pass.name + ": use a transfer pass for copies.");
		}
		const Access *first = nullptr;
		uint32_t colors = 0;
		bool depth = false;
		for (uint32_t i = 0; i < pass.accesses.size(); ++i) {
			const Access &a = pass.accesses[i];
			const Resource &resource = desc(a.version);
			const auto &fmt = resource.texture;
			if (pass.effect || a.scene_resource || a.imported_binding) {
				if (a.scene_resource && !pass.scene) {
					return invalid(p_id, a, "material reads require a scene draw list");
				}
				if (resource.external.is_null()) {
					return invalid(p_id, a, "externally bound resources must be imported");
				}
				if (a.use == Use::DEPTH && (pass.type != PassType::RASTER || a.range.aspects != 2 || a.range.mips != 1 || a.range.layers != 1)) {
					return invalid(p_id, a, "expected a single depth plane for a raster atlas update");
				}
				if (a.use == Use::COLOR && (pass.type != PassType::RASTER || a.range.aspects != 1 || a.range.mips != 1 || a.range.layers != 1)) {
					return invalid(p_id, a, "expected a single color plane for a raster output");
				}
			} else if (attachment(a.use)) {
				if (a.range.mips != 1 || a.range.layers != 1 || (a.use == Use::COLOR) != (a.range.aspects == 1)) {
					return invalid(p_id, a, "invalid attachment view or aspect");
				}
				if (first) {
					const auto &other = desc(first->version).texture;
					if (!same_extent(fmt, a.range.mip, other, first->range.mip) || fmt.samples != other.samples) {
						return invalid(p_id, a, "attachment size or sample count mismatch");
					}
				} else {
					first = &a;
				}
				if (a.use == Use::COLOR) {
					if (a.binding.binding >= 8 || (colors & (1u << a.binding.binding))) {
						return invalid(p_id, a, "invalid color index");
					}
					colors |= 1u << a.binding.binding;
				} else if (depth) {
					return invalid(p_id, a, "duplicate depth attachment");
				} else {
					depth = true;
				}
			} else if (pass.scene) {
				return invalid(p_id, a, "scene draw lists only accept attachments and material reads");
			} else if (pass.type != PassType::COPY && a.use != Use::INDIRECT && (a.binding.set == INVALID || a.binding.binding == INVALID)) {
				return invalid(p_id, a, "invalid shader binding");
			}
			const bool imported = a.binding.set < pass.imported_sets.size() && pass.imported_sets[a.binding.set].is_valid();
			if (imported != a.imported_binding) {
				return invalid(p_id, a, imported ? "shader binding conflicts with imported uniform set" : "missing imported uniform set");
			}
			if ((a.use == Use::STORAGE && resource.buffer.uniform) || (a.use == Use::UNIFORM && !resource.buffer.uniform) ||
					(a.use == Use::INDIRECT && (!resource.buffer.usage.has_flag(RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT) || a.range.offset % 4 || a.range.bytes < 12))) {
				return invalid(p_id, a, "incompatible buffer usage or indirect range");
			}
			for (uint32_t j = 0; j < i; ++j) {
				const Access &b = pass.accesses[j];
				if (a.binding.set != INVALID && a.binding.set == b.binding.set && a.binding.binding == b.binding.binding) {
					return invalid(p_id, a, "duplicate shader binding");
				}
				if (versions[a.version].resource == versions[b.version].resource && overlaps(a.range, b.range) &&
						(a.mode != Mode::READ || b.mode != Mode::READ || attachment(a.use) || attachment(b.use))) {
					return invalid(p_id, a, "overlapping bindings; use a single read-write binding or a separate resource");
				}
			}
			if (a.mode != Mode::WRITE && trace(p_id, a) != OK) {
				return ERR_INVALID_DATA;
			}
		}
		if ((pass.scene || pass.effect) && (pass.pipeline.is_valid() || !pass.imported_sets.is_empty())) {
			return graph.fail(pass.name + ": scenes and effects own their pipelines and descriptor sets.");
		}
		if (pass.scene_color_slots && (pass.scene_color_slots > 8 || (colors >> pass.scene_color_slots))) {
			return graph.fail(pass.name + ": invalid fixed scene color layout.");
		}
		if (!pass.effect && pass.type == PassType::RASTER && (!first || (!pass.scene && (colors & (colors + 1))))) {
			return graph.fail(pass.name + ": missing or non-contiguous attachments.");
		}
		return pass.type == PassType::COPY ? validate_copy(p_id) : OK;
	}

	void mark_live() {
		LocalVector<PassID> work;
		for (PassID i = 0; i < passes.size(); ++i) {
			if (passes[i].side_effect || passes[i].is_opaque()) {
				nodes[i].live = true;
				work.push_back(i);
			}
		}
		for (uint32_t i = 0; i < work.size(); ++i) {
			for (PassID pred : passes[work[i]].after) {
				if (!nodes[pred].live) {
					nodes[pred].live = true;
					work.push_back(pred);
				}
			}
		}
		// A version whose writer was culled can still name inherited subresources.
		for (uint32_t i = 0; i < versions.size(); ++i) {
			const Version &v = versions[i];
			lifetimes[i].base = v.producer == INVALID || nodes[v.producer].live ? i : lifetimes[v.parent].base;
		}
	}

	// Fence only live passes. An opaque pass cannot observe an otherwise dead
	// graph-private resource, but may read or write any external resource.
	void constrain_opaque_passes() {
		PassID boundary = INVALID;
		for (PassID id = 0; id < passes.size(); ++id) {
			if (!nodes[id].live) {
				continue;
			}
			depend(id, boundary);
			if (passes[id].is_opaque()) {
				for (PassID prior = boundary == INVALID ? 0 : boundary + 1; prior < id; ++prior) {
					if (nodes[prior].live) {
						depend(id, prior);
					}
				}
				boundary = id;
			}
		}
	}

	// Imported resources cannot change RID. Keep overlapping external writes in
	// declaration order, and place old readers before destructive writes.
	void constrain_imports() {
		LocalVector<LocalVector<uint32_t>> writers;
		writers.resize(graph.resources.size());
		for (uint32_t i = 0; i < versions.size(); ++i) {
			const Version &v = versions[i];
			if (v.producer == INVALID || desc(i).external.is_null()) {
				continue;
			}
			for (uint32_t prior : writers[v.resource]) {
				if (overlaps(v.range, versions[prior].range)) {
					depend(v.producer, versions[prior].producer);
				}
			}
			writers[v.resource].push_back(i);
		}
		for (PassID id = 0; id < passes.size(); ++id) {
			if (!nodes[id].live) {
				continue;
			}
			for (const Input &input : nodes[id].inputs) {
				for (uint32_t w : writers[versions[input.from].resource]) {
					if (w > input.from && versions[w].producer != id && overlaps(input.range, versions[w].range)) {
						depend(versions[w].producer, id);
					}
				}
			}
		}
	}

	// Propagate only the surviving portions needed by readers. If a branch
	// forces a rename, these are exactly the regions that need a copy.
	void constrain_transients() {
		for (PassID id = 0; id < passes.size(); ++id) {
			if (!nodes[id].live) {
				continue;
			}
			for (const Input &input : nodes[id].inputs) {
				if (desc(input.from).external.is_valid()) {
					continue;
				}
				uint32_t v = lifetimes[input.to].base;
				if (versions[v].producer != id) {
					depend(id, versions[v].producer);
				}
				while (v != input.from) {
					const uint32_t parent = lifetimes[versions[v].parent].base;
					if (versions[v].producer != versions[parent].producer) {
						depend(versions[v].producer, versions[parent].producer);
					}
					auto &keep = lifetimes[v].preserve;
					pending.push_back(input.range);
					for (const Range &existing : keep) {
						for (uint32_t i = pending.size(); i > 0; --i) {
							Range piece = pending[i - 1];
							if (overlaps(piece, existing)) {
								pending.remove_at_unordered(i - 1);
								subtract(piece, existing, pending);
							}
						}
					}
					if (pending.is_empty()) {
						break; // This entire path to the same producer is already retained.
					}
					for (const Range &piece : pending) {
						keep.push_back(piece);
					}
					pending.clear();
					v = parent;
				}
			}
		}
	}

	Error cycle(PassID p_id) {
		LocalVector<PassID> path;
		while (!path.has(p_id)) {
			path.push_back(p_id);
			for (PassID pred : passes[p_id].after) {
				if (nodes[pred].pending) {
					p_id = pred;
					break;
				}
			}
		}
		String message = "Render graph dependency cycle: ";
		for (uint32_t i = path.find(p_id); i < path.size(); ++i) {
			message += passes[path[i]].name + " <- ";
		}
		return graph.fail(message + passes[p_id].name);
	}

	Error schedule() {
		LocalVector<PassID> ready;
		for (PassID id = 0; id < passes.size(); ++id) {
			if (!nodes[id].live) {
				continue;
			}
			for (PassID pred : passes[id].after) {
				nodes[pred].successors.push_back(id);
				nodes[id].pending++;
			}
			if (!nodes[id].pending) {
				ready.push_back(id); // Already in min-heap order.
			}
		}
		while (!ready.is_empty()) {
			PassID id = ready[0];
			std::pop_heap(ready.ptr(), ready.ptr() + ready.size(), std::greater<PassID>());
			ready.resize(ready.size() - 1);
			graph.order.push_back(id);
			for (PassID next : nodes[id].successors) {
				if (--nodes[next].pending == 0) {
					ready.push_back(next);
					std::push_heap(ready.ptr(), ready.ptr() + ready.size(), std::greater<PassID>());
				}
			}
		}
		for (PassID id = 0; id < passes.size(); ++id) {
			if (nodes[id].pending) {
				return cycle(id);
			}
		}
		return OK;
	}

	uint32_t allocate(uint32_t p_version, uint32_t p_position) {
		Slot slot;
		slot.desc = desc(p_version);
		slot.first = slot.last = p_position;
		graph.slots.push_back(std::move(slot));
		return graph.slots.size() - 1;
	}

	void assign(Pass &r_pass, const Access &p_access, uint32_t p_position) {
		Version &v = versions[p_access.version];
		const Lifetime &life = lifetimes[p_access.version];
		if (desc(p_access.version).external.is_valid()) {
			uint32_t &slot = external_slots[v.resource];
			if (slot == INVALID) {
				slot = allocate(p_access.version, p_position);
			}
			v.slot = slot;
		} else if (p_access.mode == Mode::READ) {
			v.slot = versions[life.base].slot;
		} else if (life.preserve.is_empty()) {
			v.slot = allocate(p_access.version, p_position);
		} else {
			const uint32_t parent = lifetimes[v.parent].base;
			const uint32_t prior = versions[parent].slot;
			if (lifetimes[parent].last <= p_position) {
				v.slot = prior;
			} else {
				v.slot = allocate(p_access.version, p_position);
				if (desc(p_access.version).kind == Kind::TEXTURE) {
					graph.slots[prior].desc.texture.usage_bits |= RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
					graph.slots[v.slot].desc.texture.usage_bits |= RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
				}
				for (const Range &range : life.preserve) {
					r_pass.transfers.push_back({ prior, v.slot, range, range, false });
				}
			}
			graph.slots[prior].last = p_position;
		}
		graph.slots[v.slot].last = p_position;
	}

	Error map_resources() {
		external_slots.resize(graph.resources.size());
		for (uint32_t &slot : external_slots) {
			slot = INVALID;
		}
		for (uint32_t pos = 0; pos < graph.order.size(); ++pos) {
			for (const Access &a : passes[graph.order[pos]].accesses) {
				const uint32_t v = lifetimes[a.version].base;
				lifetimes[v].last = pos;
				if (a.mode != Mode::READ && !lifetimes[v].preserve.is_empty()) {
					lifetimes[lifetimes[versions[v].parent].base].last = pos;
				}
			}
		}
		uint32_t last_boundary = INVALID;
		for (uint32_t pos = 0; pos < graph.order.size(); ++pos) {
			PassID id = graph.order[pos];
			Pass &pass = passes[id];
			if (pass.is_opaque()) {
				last_boundary = pos;
			}
			for (const Access &a : pass.accesses) {
				assign(pass, a, pos);
				Resource &resource = graph.slots[versions[a.version].slot].desc;
				if (resource.kind == Kind::TEXTURE) {
					const uint32_t bits = usage(a.use);
					if (resource.external.is_valid() && !(resource.texture.usage_bits & bits)) {
						return invalid(id, a, "imported texture lacks required usage");
					}
					resource.texture.usage_bits |= bits;
				}
			}
			if (pass.type == PassType::COPY) {
				const Access &from = pass.accesses[0];
				const Access &to = pass.accesses[1];
				pass.transfers.push_back({ versions[from.version].slot, versions[to.version].slot, from.range, to.range, from.use == Use::RESOLVE_SRC });
			}
		}
		// A declared transient may remain live through a boundary, but never
		// recycle its allocation for a different slot on the other side.
		if (last_boundary != INVALID) {
			for (Slot &slot : graph.slots) {
				if (slot.first <= last_boundary && slot.desc.external.is_null()) {
					slot.last = graph.order.size() - 1;
				}
			}
		}
		return OK;
	}

public:
	explicit Compiler(RenderGraph &p_graph) :
			graph(p_graph), passes(p_graph.passes), versions(p_graph.versions) {}

	Error run() {
		nodes.resize(passes.size());
		lifetimes.resize(versions.size());
		for (PassID i = 0; i < passes.size(); ++i) {
			if (validate(i) != OK) {
				return ERR_INVALID_DATA;
			}
		}
		mark_live();
		constrain_opaque_passes();
		constrain_imports();
		constrain_transients();
		if (schedule() != OK) {
			return ERR_INVALID_DATA;
		}
		return map_resources();
	}
};

Error RenderGraph::plan() {
	return Compiler(*this).run();
}

} // namespace RendererRD::RG
