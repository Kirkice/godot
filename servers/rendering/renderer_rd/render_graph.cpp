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

#ifdef DEBUG_ENABLED
#include "render_graph_capture.h"
#include "render_graph_preview.h"
#include "core/object/callable_mp.h"
#endif

#include "core/string/print_string.h"
#include "core/templates/hash_set.h"
#include "core/templates/safe_refcount.h"

namespace RendererRD::RG {

namespace {
struct Formats : RenderingDeviceCommons {
	using RenderingDeviceCommons::FORMAT_NAMES;
	using RenderingDeviceCommons::get_image_required_mipmaps;

	static uint64_t estimate_bytes(const RD::TextureFormat &p_texture) {
		// Size a single block through RD, then accumulate in 64 bits even for large volumes.
		uint32_t bw, bh;
		get_compressed_image_format_block_dimensions(p_texture.format, bw, bh);
		const uint64_t block_bytes = get_image_format_required_size(p_texture.format, bw, bh, 1, 1);
		uint64_t bytes = 0;
		for (uint32_t mip = 0; mip < p_texture.mipmaps; ++mip) {
			const uint32_t width = MAX(1u, p_texture.width >> mip);
			const uint32_t height = MAX(1u, p_texture.height >> mip);
			bytes += block_bytes * ((width + bw - 1) / bw) * ((height + bh - 1) / bh) * MAX(1u, p_texture.depth >> mip);
		}
		return bytes * p_texture.array_layers * TEXTURE_SAMPLES_COUNT[p_texture.samples];
	}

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

void PassBuilder::read_imported(Binding p_at, TextureHandle p_texture) {
	Access a = binding(Use::SAMPLE, Mode::READ, p_at);
	a.imported_binding = true;
	texture(p_texture, a);
}

void PassBuilder::read_imported(Binding p_at, BufferHandle p_buffer) {
	Access a = binding(Use::STORAGE, Mode::READ, p_at);
	a.imported_binding = true;
	buffer(p_buffer, a);
}

TextureHandle EffectPassBuilder::write_color(TextureHandle p_texture) {
	return texture(p_texture, binding(Use::COLOR, Mode::WRITE, { INVALID, 0 }));
}

TextureHandle EffectPassBuilder::update_depth(TextureHandle p_texture) {
	// Atlas updates only overwrite the scheduled tiles. Preserve cached tiles.
	Access a = binding(Use::DEPTH, Mode::READ_WRITE);
	a.load = LoadOp::LOAD;
	return texture(p_texture, a);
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

void RenderGraph::set_debug(bool p_dump, bool p_profile) {
	if (frozen) {
		fail("Cannot change render graph diagnostics after compilation.");
		return;
	}
	debug_dump = p_dump;
	debug_profile = p_profile;
}

static constexpr const char *types[] = { "Raster", "Compute", "Copy", "Mixed" };
static constexpr const char *modes[] = { "read", "write", "read-write" };
static constexpr const char *uses[] = { "sample", "image", "color", "depth", "storage", "uniform", "indirect", "copy-src", "copy-dst", "resolve-src", "resolve-dst" };

#ifdef DEBUG_ENABLED
void RenderGraph::watch_view(RID p_target, Size2i p_size) {
	if (GraphCapture::current()) {
		capture_target = p_target;
		capture_size = p_size;
		debug_profile = true;
	}
}

void RenderGraph::capture_snapshot(const LocalVector<RID> &p_physical) const {
	GraphCapture &capture = *GraphCapture::current();
	Array nodes;
	for (PassID id = 0; id < passes.size(); ++id) {
		const Pass &pass = passes[id];
		PackedInt32Array edges;
		for (PassID pred : pass.after) {
			edges.push_back(pred);
		}
		Array accesses;
		for (const Access &access : pass.accesses) {
			const Version &v = versions[access.version];
			const Range &r = access.range;
			const String range = r.bytes ? vformat("offset %d, %d bytes", r.offset, r.bytes) : vformat("mip %d+%d, layer %d+%d, aspects %d", r.mip, r.mips, r.layer, r.layers, r.aspects);
			accesses.push_back(Dictionary{
					{ "name", resources[v.resource].name }, { "version", access.version },
					{ "slot", int(v.slot) }, { "parent", int(v.parent) }, { "mode", modes[int(access.mode)] },
					{ "use", uses[int(access.use)] }, { "range", range } });
		}
		nodes.push_back(Dictionary{
				{ "id", id }, { "name", pass.name }, { "type", types[int(pass.type)] },
				{ "position", -1 }, { "after", edges }, { "accesses", accesses }, { "gpu_ms", -1.0 } });
	}
	for (uint32_t i = 0; i < order.size(); ++i) {
		Dictionary node = nodes[order[i]];
		node["position"] = i;
	}

	// Only the last logical occupant of a physical texture is still readable here.
	HashMap<RID, uint32_t> last_slot;
	for (uint32_t i = 0; i < slots.size(); ++i) {
		uint32_t *prior = last_slot.getptr(p_physical[i]);
		if (!prior || slots[*prior].last < slots[i].last) {
			last_slot[p_physical[i]] = i;
		}
	}
	Array physical;
	uint64_t bytes = 0;
	RID preview;
	RID surface;
	for (uint32_t i = 0; i < slots.size(); ++i) {
		const Slot &slot = slots[i];
		const Resource &desc = slot.desc;
		const RID rid = p_physical[i];
		const bool texture = desc.kind == Kind::TEXTURE;
		const uint64_t size = texture ? Formats::estimate_bytes(desc.texture) : desc.buffer.size;
		const bool last = last_slot[rid] == i;
		if (last && desc.external.is_null()) {
			bytes += size;
		}
		const bool readable = last && texture && GraphPreview::supports(desc.name, desc.texture);
		if (readable && !capture.preview_graph && capture.preview_view == capture_target.get_id() && capture.preview_name == desc.name) {
			// These targets can change again after temporal resolution, DOF or NR.
			// Scratch textures must instead be sampled before their next reuse.
			if (desc.name == "SceneColor" || desc.name == "UpscaledColor" || desc.name == "Velocity" || desc.name == "DisplayColor") {
				capture.final_texture = rid;
				capture.final_graph = identity;
			} else {
				preview = rid;
			}
		}
		if (last && desc.name == "SurfaceModel") {
			surface = rid;
		}
		physical.push_back(Dictionary{
				{ "name", desc.name }, { "first", slot.first }, { "last", slot.last }, { "rid", rid.get_id() },
				{ "bytes", size }, { "imported", desc.external.is_valid() }, { "preview", readable },
				{ "format", texture ? Formats::FORMAT_NAMES[desc.texture.format] : "Buffer" },
				{ "width", texture ? desc.texture.width : 0 }, { "height", texture ? desc.texture.height : 0 } });
	}
	capture.views.push_back(Dictionary{
			{ "frame", rd->get_frames_drawn() }, { "viewport", capture_target.get_id() },
			{ "width", capture_size.x }, { "height", capture_size.y }, { "bytes", bytes },
			{ "passes", nodes }, { "slots", physical }, { "live", order.size() },
			{ "graph", identity }, { "versions", versions.size() },
			{ "marker", vformat("RG End @%d", identity) } });
	capture.outstanding++;
	if (preview.is_valid()) {
		capture.preview_graph = identity;
		capture.preview_error = GraphPreview::capture(rd, preview, capture.preview_name, surface, callable_mp_static(&GraphCapture::preview_ready).bind(identity));
		if (!capture.preview_error.is_empty()) {
			capture.preview_graph = 0;
		}
	}
}
#endif

void RenderGraph::dump_plan(const LocalVector<RID> &p_physical) const {

	print_line(vformat("RenderGraph: %d live, %d culled (first/last are inclusive execution positions)", order.size(), passes.size() - order.size()));
	LocalVector<uint32_t> positions;
	positions.resize(passes.size());
	for (uint32_t &position : positions) {
		position = INVALID;
	}
	for (uint32_t i = 0; i < order.size(); ++i) {
		positions[order[i]] = i;
	}
	for (PassID id = 0; id < passes.size(); ++id) {
		const Pass &pass = passes[id];
		const bool live = positions[id] != INVALID;
		String line = vformat("  #%d %s %s ", id, types[int(pass.type)], pass.name);
		line += live ? vformat("position=%d", positions[id]) : "culled: no path to an export, side effect or opaque pass";
		line += " depends_on:";
		for (PassID pred : pass.after) {
			line += vformat(" #%d", pred);
		}
		print_line(line);
		const bool preview = live && pass.name.containsn("preview");
		for (const Access &a : pass.accesses) {
			const Version &v = versions[a.version];
			String access = vformat("    %s %s %s v%d", modes[int(a.mode)], uses[int(a.use)], resources[v.resource].name, a.version);
			if (a.mode != Mode::READ) {
				access += vformat(" (parent v%d)", v.parent);
			}
			const Range &r = a.range;
			access += r.bytes ? vformat(" offset=%d bytes=%d", r.offset, r.bytes) : vformat(" mip=%d+%d layer=%d+%d aspects=%d", r.mip, r.mips, r.layer, r.layers, r.aspects);
			if (live) {
				access += vformat(" slot=%d", v.slot);
				if (preview && a.mode != Mode::WRITE) {
					access += slots[v.slot].last == positions[id] ? " [preview read at last use; may extend lifetime]" : " [preview read]";
				}
			}
			print_line(access);
		}
		for (const Transfer &copy : pass.transfers) {
			print_line(vformat("    %s slot=%d -> slot=%d", copy.resolve ? "resolve" : "copy", copy.src, copy.dst));
		}
	}

	// All physical allocations are acquired before recording. Count aliased slots only once.
	HashSet<RID> allocations;
	uint64_t bytes = 0;
	for (uint32_t i = 0; i < slots.size(); ++i) {
		const Slot &slot = slots[i];
		const Resource &desc = slot.desc;
		const RID rid = p_physical[i];
		String line = vformat("  slot=%d %s first=%d last=%d RID=%d", i, desc.name, slot.first, slot.last, rid.get_id());
		if (desc.external.is_valid()) {
			line += " imported";
		} else if (allocations.has(rid)) {
			line += " reused";
		} else {
			allocations.insert(rid);
			const uint64_t size = desc.kind == Kind::BUFFER ? desc.buffer.size : Formats::estimate_bytes(desc.texture);
			bytes += size;
			line += vformat(" transient bytes=%d", size);
		}
		print_line(line);
	}
	print_line(vformat("RenderGraph: transient peak estimate=%d bytes (%d unique allocations, not device VRAM)", bytes, allocations.size()));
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
