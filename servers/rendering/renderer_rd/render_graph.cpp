/**************************************************************************/
/*  render_graph.cpp                                                      */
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

#include "core/templates/safe_refcount.h"

namespace RendererRD::RG {

namespace {
struct Formats : RenderingDeviceCommons {
	using RenderingDeviceCommons::get_image_required_mipmaps;
	static uint8_t aspects(DataFormat p_format) {
		uint8_t bits = (format_has_depth(p_format) ? 2 : 0) | (format_has_stencil(p_format) ? 4 : 0);
		return bits ? bits : 1;
	}
};

bool valid_texture(const RD::TextureFormat &p_desc) {
	const auto type = p_desc.texture_type;
	const bool cube = type == RD::TEXTURE_TYPE_CUBE || type == RD::TEXTURE_TYPE_CUBE_ARRAY;
	const bool array = type == RD::TEXTURE_TYPE_1D_ARRAY || type == RD::TEXTURE_TYPE_2D_ARRAY;
	return p_desc.width && p_desc.height && p_desc.depth && p_desc.array_layers && p_desc.mipmaps &&
			uint32_t(p_desc.format) < RD::DATA_FORMAT_MAX && uint32_t(type) < RD::TEXTURE_TYPE_MAX &&
			uint32_t(p_desc.samples) < RD::TEXTURE_SAMPLES_MAX &&
			(p_desc.samples == RD::TEXTURE_SAMPLES_1 || (p_desc.mipmaps == 1 && (type == RD::TEXTURE_TYPE_2D || type == RD::TEXTURE_TYPE_2D_ARRAY))) &&
			(type == RD::TEXTURE_TYPE_3D || p_desc.depth == 1) &&
			((type != RD::TEXTURE_TYPE_1D && type != RD::TEXTURE_TYPE_1D_ARRAY) || p_desc.height == 1) &&
			(cube || array || p_desc.array_layers == 1) && (!cube || (p_desc.array_layers % 6 == 0 && p_desc.width == p_desc.height)) &&
			(type != RD::TEXTURE_TYPE_CUBE || p_desc.array_layers == 6) &&
			p_desc.mipmaps <= Formats::get_image_required_mipmaps(p_desc.width, p_desc.height, p_desc.depth);
}

bool normalize(uint32_t p_start, uint32_t &r_count, uint32_t p_limit) {
	if (p_start >= p_limit) {
		return false;
	}
	if (!r_count) {
		r_count = p_limit - p_start;
	}
	return r_count <= p_limit - p_start;
}

bool normalize(Range &r_range, const Resource &p_desc) {
	if (p_desc.kind == Kind::BUFFER) {
		return !r_range.mip && !r_range.mips && !r_range.layer && !r_range.layers && !r_range.aspects && normalize(r_range.offset, r_range.bytes, p_desc.buffer.size);
	}
	uint8_t aspects = Formats::aspects(p_desc.texture.format);
	if (!r_range.aspects) {
		r_range.aspects = aspects;
	}
	return !r_range.offset && !r_range.bytes && !(r_range.aspects & ~aspects) &&
			normalize(r_range.mip, r_range.mips, p_desc.texture.mipmaps) && normalize(r_range.layer, r_range.layers, p_desc.texture.array_layers);
}

Access binding(Use p_use, Mode p_mode, Binding p_location = { INVALID, INVALID }) {
	Access a;
	a.use = p_use;
	a.mode = p_mode;
	a.binding = p_location;
	return a;
}
} // namespace

void *CallbackArena::allocate(size_t p_size, size_t p_alignment) {
	// Align the absolute address, including over-aligned pass data.
	const size_t mask = p_alignment - 1;
	if (!page || page->capacity - page->used < p_size + mask) {
		const size_t capacity = MAX(size_t(4096), sizeof(Page) + p_size + mask);
		Page *next = static_cast<Page *>(memalloc(capacity));
		*next = { page, sizeof(Page), capacity };
		page = next;
	}
	const uintptr_t base = reinterpret_cast<uintptr_t>(page);
	const uintptr_t address = (base + page->used + mask) & ~uintptr_t(mask);
	page->used = address - base + p_size;
	return reinterpret_cast<void *>(address);
}

CallbackArena::~CallbackArena() {
	while (last) {
		Entry *entry = last;
		last = last->previous;
		entry->destroy(entry);
	}
	while (page) {
		Page *previous = page->previous;
		memfree(page);
		page = previous;
	}
}

RenderGraph::RenderGraph() {
	static SafeNumeric<uint64_t> next_id;
	identity = next_id.increment();
}

Error RenderGraph::fail(const String &p_error) {
	if (diagnostic.is_empty()) {
		diagnostic = p_error;
	}
	return ERR_INVALID_DATA;
}

uint32_t RenderGraph::add_resource(Resource p_desc) {
	if (frozen) {
		fail("Cannot declare resources after compilation.");
		return INVALID;
	}
	if (p_desc.kind == Kind::TEXTURE ? !valid_texture(p_desc.texture) : (!p_desc.buffer.size || !p_desc.buffer.alignment || (p_desc.buffer.alignment & (p_desc.buffer.alignment - 1)) || p_desc.buffer.size % p_desc.buffer.alignment)) {
		fail(p_desc.name + ": invalid resource description.");
		return INVALID;
	}
	if (p_desc.external.is_valid()) {
		for (uint32_t i = 0; i < versions.size(); ++i) {
			const Version &v = versions[i];
			const Resource &prev = resources[v.resource];
			if (prev.external != p_desc.external) {
				continue;
			}
			if (prev.kind != p_desc.kind || prev.initialized != p_desc.initialized || prev.buffer.size != p_desc.buffer.size || prev.buffer.uniform != p_desc.buffer.uniform || prev.buffer.usage != p_desc.buffer.usage || prev.buffer.alignment != p_desc.buffer.alignment) {
				fail(p_desc.name + ": inconsistent repeated import of " + prev.name);
				return INVALID;
			}
			return i;
		}
	}
	Version v;
	v.resource = resources.size();
	resources.push_back(std::move(p_desc));
	versions.push_back(v);
	return versions.size() - 1;
}

TextureHandle RenderGraph::create_texture(const String &p_name, const RD::TextureFormat &p_desc) {
	Resource resource;
	resource.name = p_name;
	resource.texture = p_desc;
	return { identity, add_resource(std::move(resource)), {} };
}

BufferHandle RenderGraph::create_buffer(const String &p_name, const BufferDesc &p_desc) {
	Resource resource;
	resource.name = p_name;
	resource.kind = Kind::BUFFER;
	resource.buffer = p_desc;
	return { identity, add_resource(std::move(resource)), {} };
}

PassID RenderGraph::add_pass(const String &p_name, PassType p_type) {
	if (frozen) {
		fail("Cannot add pass after compilation: " + p_name);
		return INVALID;
	}
	Pass pass;
	pass.name = p_name;
	pass.type = p_type;
	passes.push_back(std::move(pass));
	return passes.size() - 1;
}

void RenderGraph::depends_on(PassID p_pass, PassID p_predecessor) {
	if (frozen || p_pass >= passes.size()) {
		fail("Invalid pass dependency.");
		return;
	}
	passes[p_pass].after.push_back(p_predecessor);
	passes[p_pass].explicit_order = true;
}

uint32_t RenderGraph::access(PassID p_pass, uint64_t p_graph, Kind p_kind, Access p_access) {
	if (p_pass == INVALID) {
		return INVALID;
	}
	Pass &pass = passes[p_pass];
	if (frozen || p_graph != identity || p_access.version >= versions.size() || resources[versions[p_access.version].resource].kind != p_kind) {
		fail(pass.name + ": invalid or foreign resource handle.");
		return INVALID;
	}
	const uint32_t resource = versions[p_access.version].resource;
	if (!normalize(p_access.range, resources[resource])) {
		fail(vformat("%s: invalid range for %s v%d.", pass.name, resources[resource].name, p_access.version));
		return INVALID;
	}
	if (p_access.mode != Mode::READ) {
		Version v;
		v.resource = resource;
		v.producer = p_pass;
		v.parent = p_access.version;
		v.range = p_access.range;
		p_access.version = versions.size();
		versions.push_back(v);
		if (resources[resource].external.is_valid()) {
			pass.side_effect = true;
		}
	}
	pass.accesses.push_back(p_access);
	return p_access.version;
}

TextureHandle PassBuilder::texture(TextureHandle p_handle, Access p_access) {
	p_access.version = p_handle.version;
	p_access.range = p_handle.range;
	return { graph.identity, graph.access(id, p_handle.graph, Kind::TEXTURE, p_access), {} };
}

BufferHandle PassBuilder::buffer(BufferHandle p_handle, Access p_access) {
	p_access.version = p_handle.version;
	p_access.range = p_handle.range;
	return { graph.identity, graph.access(id, p_handle.graph, Kind::BUFFER, p_access), {} };
}

void PassBuilder::depends_on(PassID p_other) {
	graph.depends_on(id, p_other);
}

void PassBuilder::side_effect() {
	graph.passes[id].side_effect = true;
}

void PassBuilder::set_pipeline(RID p_pipeline) {
	graph.passes[id].pipeline = p_pipeline;
}

void PassBuilder::import_uniform_set(uint32_t p_set, RID p_uniform_set) {
	Pass &pass = graph.passes[id];
	if (!graph.rd || p_uniform_set.is_null() || p_set >= graph.rd->limit_get(RD::LIMIT_MAX_BOUND_UNIFORM_SETS)) {
		graph.fail(vformat("%s: invalid imported uniform set %d or missing device.", pass.name, p_set));
		return;
	}
	if (p_set >= pass.imported_sets.size()) {
		pass.imported_sets.resize(p_set + 1);
	} else if (pass.imported_sets[p_set].is_valid()) {
		graph.fail(vformat("%s: duplicate imported uniform set %d.", pass.name, p_set));
		return;
	}
	pass.imported_sets[p_set] = p_uniform_set;
}

void PassBuilder::sampled_texture(Binding p_at, TextureHandle p_texture, RID p_sampler) {
	Access a = binding(Use::SAMPLE, Mode::READ, p_at);
	a.sampler = p_sampler;
	texture(p_texture, a);
}

void PassBuilder::read_storage_texture(Binding p_at, TextureHandle p_texture) {
	texture(p_texture, binding(Use::IMAGE, Mode::READ, p_at));
}

TextureHandle PassBuilder::write_storage_texture(Binding p_at, TextureHandle p_texture) {
	return texture(p_texture, binding(Use::IMAGE, Mode::WRITE, p_at));
}

TextureHandle PassBuilder::read_write_storage_texture(Binding p_at, TextureHandle p_texture) {
	return texture(p_texture, binding(Use::IMAGE, Mode::READ_WRITE, p_at));
}

void PassBuilder::uniform_buffer(Binding p_at, BufferHandle p_buffer) {
	buffer(p_buffer, binding(Use::UNIFORM, Mode::READ, p_at));
}

void PassBuilder::read_buffer(Binding p_at, BufferHandle p_buffer) {
	buffer(p_buffer, binding(Use::STORAGE, Mode::READ, p_at));
}

BufferHandle PassBuilder::write_buffer(Binding p_at, BufferHandle p_buffer) {
	return buffer(p_buffer, binding(Use::STORAGE, Mode::WRITE, p_at));
}

BufferHandle PassBuilder::read_write_buffer(Binding p_at, BufferHandle p_buffer) {
	return buffer(p_buffer, binding(Use::STORAGE, Mode::READ_WRITE, p_at));
}

void PassBuilder::read_indirect(BufferHandle p_buffer) {
	buffer(p_buffer, binding(Use::INDIRECT, Mode::READ));
}

TextureHandle RasterPassBuilder::write_color(uint32_t p_index, TextureHandle p_texture, LoadOp p_load, Color p_clear) {
	Access a = binding(Use::COLOR, p_load == LoadOp::LOAD ? Mode::READ_WRITE : Mode::WRITE, { INVALID, p_index });
	a.load = p_load;
	a.clear = p_clear;
	return texture(p_texture, a);
}

TextureHandle RasterPassBuilder::read_write_color(uint32_t p_index, TextureHandle p_texture) {
	return write_color(p_index, p_texture, LoadOp::LOAD);
}

TextureHandle RasterPassBuilder::write_depth(TextureHandle p_depth, LoadOp p_load, float p_clear, uint32_t p_stencil) {
	Access a = binding(Use::DEPTH, p_load == LoadOp::LOAD ? Mode::READ_WRITE : Mode::WRITE);
	a.load = p_load;
	a.clear_depth = p_clear;
	a.clear_stencil = p_stencil;
	return texture(p_depth, a);
}

TextureHandle RasterPassBuilder::read_write_depth(TextureHandle p_depth) {
	return write_depth(p_depth, LoadOp::LOAD);
}

void RasterPassBuilder::read_depth(TextureHandle p_depth) {
	Access a = binding(Use::DEPTH, Mode::READ);
	a.load = LoadOp::LOAD;
	texture(p_depth, a);
}

TextureHandle RenderGraph::transfer(TextureHandle p_src, TextureHandle p_dst, bool p_resolve) {
	PassID id = add_pass(p_resolve ? "ResolveTexture" : "CopyTexture", PassType::COPY);
	PassBuilder b(*this, id);
	b.texture(p_src, binding(p_resolve ? Use::RESOLVE_SRC : Use::COPY_SRC, Mode::READ));
	return b.texture(p_dst, binding(p_resolve ? Use::RESOLVE_DST : Use::COPY_DST, Mode::WRITE));
}

TextureHandle RenderGraph::copy_texture(TextureHandle p_src, TextureHandle p_dst) {
	return transfer(p_src, p_dst, false);
}

TextureHandle RenderGraph::resolve_texture(TextureHandle p_src, TextureHandle p_dst) {
	return transfer(p_src, p_dst, true);
}

BufferHandle RenderGraph::copy_buffer(BufferHandle p_src, BufferHandle p_dst) {
	PassBuilder b(*this, add_pass("CopyBuffer", PassType::COPY));
	b.buffer(p_src, binding(Use::COPY_SRC, Mode::READ));
	return b.buffer(p_dst, binding(Use::COPY_DST, Mode::WRITE));
}

bool RenderGraph::can_export(uint64_t p_graph, uint32_t p_version) {
	if (p_graph != identity || p_version >= versions.size() || resources[versions[p_version].resource].external.is_null()) {
		fail("Export requires an imported target.");
		return false;
	}
	return true;
}

void RenderGraph::export_texture(TextureHandle p_src, TextureHandle p_dst) {
	if (can_export(p_dst.graph, p_dst.version)) {
		copy_texture(p_src, p_dst);
	}
}

void RenderGraph::export_buffer(BufferHandle p_src, BufferHandle p_dst) {
	if (can_export(p_dst.graph, p_dst.version)) {
		copy_buffer(p_src, p_dst);
	}
}

Error RenderGraph::compile() {
	if (frozen) {
		return ERR_ALREADY_IN_USE;
	}
	frozen = true;
	Error error = diagnostic.is_empty() ? plan() : ERR_INVALID_DATA;
	if (error == OK && rd) {
		error = validate_rd();
	}
	compiled = error == OK;
	return error;
}

} // namespace RendererRD::RG
