/**************************************************************************/
/*  render_graph.h                                                        */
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

#include "servers/rendering/rendering_device.h"

#include <utility>

namespace RendererRD::RG {

constexpr uint32_t INVALID = UINT32_MAX;
enum class Kind { TEXTURE,
	BUFFER,
	ACCELERATION_STRUCTURE };
enum class LoadOp { CLEAR,
	DONT_CARE,
	LOAD };
enum class PassType { RASTER,
	COMPUTE,
	COPY,
	MIXED };
enum class Use { SAMPLE,
	IMAGE,
	COLOR,
	DEPTH,
	STORAGE,
	UNIFORM,
	INDIRECT,
	COPY_SRC,
	COPY_DST,
	RESOLVE_SRC,
	RESOLVE_DST };
enum class Mode { READ,
	WRITE,
	READ_WRITE };

using Range = RenderingDeviceFrame::Range;

template <Kind K>
struct Handle {
	uint64_t graph = 0;
	uint32_t version = INVALID;
	Range range;
	bool is_valid() const { return version != INVALID; }
	Handle mip(uint32_t p_mip) const {
		static_assert(K == Kind::TEXTURE);
		Handle h = *this;
		h.range.mip = p_mip;
		h.range.mips = 1;
		return h;
	}
	Handle layer(uint32_t p_layer) const {
		static_assert(K == Kind::TEXTURE);
		Handle h = *this;
		h.range.layer = p_layer;
		h.range.layers = 1;
		return h;
	}
	Handle face(uint32_t p_face) const { return layer(p_face); }
	Handle slice(uint32_t p_offset, uint32_t p_bytes) const {
		static_assert(K == Kind::BUFFER);
		Handle h = *this;
		h.range.offset = p_offset;
		h.range.bytes = p_bytes;
		return h;
	}
};
using TextureHandle = Handle<Kind::TEXTURE>;
using BufferHandle = Handle<Kind::BUFFER>;
using AccelerationStructureHandle = Handle<Kind::ACCELERATION_STRUCTURE>;
using PassID = uint32_t;
struct Binding {
	uint32_t set, binding;
};
struct BufferDesc {
	uint32_t size = 0;
	bool uniform = false;
	BitField<RD::StorageBufferUsage> usage = {};
	uint32_t alignment = 1;
};
struct Resource {
	String name;
	Kind kind = Kind::TEXTURE;
	RD::TextureFormat texture;
	BufferDesc buffer;
	RID external;
	bool initialized = false;
};
struct Version {
	uint32_t resource = INVALID, parent = INVALID, producer = INVALID, slot = INVALID;
	Range range;
};
struct Access {
	uint32_t version = INVALID; // Written version for writes, including read-write.
	Range range; // Normalized absolute range.
	Use use = Use::SAMPLE;
	Mode mode = Mode::READ;
	bool scene_resource = false; // Bound by the scene recorder.
	bool imported_binding = false; // Already present in an imported descriptor set.
	Binding binding = { INVALID, INVALID }; // For colors, binding.binding is the MRT index.
	RID sampler;
	LoadOp load = LoadOp::DONT_CARE;
	Color clear;
	float clear_depth = 0;
	uint32_t clear_stencil = 0;
};
struct Slot {
	Resource desc;
	uint32_t first = INVALID, last = 0;
};
struct Transfer {
	uint32_t src = INVALID, dst = INVALID; // Slot indices, resolved at compile.
	Range from, to;
	bool resolve = false;
};
class RenderGraph;
class ResourcePool;
class ComputeContext;
class RasterContext;

// LocalVector relocates records bytewise. Keep non-trivial captures at stable
// addresses, in graph-owned pages, instead of putting std::function in Pass.
class CallbackArena {
	struct Page {
		Page *previous;
		size_t used;
		size_t capacity;
	};
	struct Entry {
		Entry *previous;
		void (*destroy)(Entry *);
	};
	template <typename T>
	struct Stored : Entry {
		T value;
	};
	Page *page = nullptr;
	Entry *last = nullptr;
	void *allocate(size_t p_size, size_t p_alignment);

public:
	CallbackArena() = default;
	CallbackArena(const CallbackArena &) = delete;
	CallbackArena &operator=(const CallbackArena &) = delete;
	~CallbackArena();

	template <typename T>
	T *store(T &&p_callback) {
		using Item = Stored<T>;
		auto destroy = [](Entry *p_entry) { static_cast<Item *>(p_entry)->~Item(); };
		Item *item = ::new (allocate(sizeof(Item), alignof(Item))) Item{ { last, destroy }, std::move(p_callback) };
		last = item;
		return &item->value;
	}
};

template <typename... Context>
struct Callback {
	void *data = nullptr;
	void (*invoke)(void *, Context &...) = nullptr;

	template <typename T>
	void set(CallbackArena &p_arena, T p_callback) {
		data = p_arena.store(std::move(p_callback));
		invoke = [](void *p_data, Context &...p_context) { (*static_cast<T *>(p_data))(p_context...); };
	}
	explicit operator bool() const { return invoke != nullptr; }
	void operator()(Context &...p_context) const { invoke(data, p_context...); }
};

// Only the legacy scene list recorder owns per-surface pipelines and sets.
// Its attachments remain declared, allocated and cleared by the graph.
struct SceneDrawList {
	RD::DrawListID list;
	RD::FramebufferFormatID format;
};

struct Pass {
	String name;
	PassType type = PassType::COPY;
	RID pipeline;
	LocalVector<Access> accesses;
	LocalVector<RID> imported_sets; // Indexed by shader set, null for graph-managed bindings.
	LocalVector<PassID> after;
	LocalVector<Transfer> transfers; // Includes preservation copies before raster/compute.
	bool side_effect = false;
	uint32_t scene_color_slots = 0; // Fixed MRT layout, including trailing unused locations.
	Callback<ComputeContext> compute;
	Callback<RasterContext> raster;
	Callback<SceneDrawList> scene;
	Callback<> effect;

	bool is_opaque() const { return effect || scene || !imported_sets.is_empty(); }
};

class PassBuilder {
protected:
	friend class RenderGraph;
	RenderGraph &graph;
	PassID id;
	PassBuilder(RenderGraph &p_graph, PassID p_id) :
			graph(p_graph), id(p_id) {}
	TextureHandle texture(TextureHandle p_handle, Access p_access);
	BufferHandle buffer(BufferHandle p_handle, Access p_access);

public:
	PassID get_id() const { return id; }
	void depends_on(PassID p_other);
	void side_effect();
	void set_pipeline(RID p_pipeline);
	// Borrow a set until execution. Declare graph-visible inputs without rebinding them.
	void import_uniform_set(uint32_t p_set, RID p_uniform_set);
	void read_imported(Binding p_at, TextureHandle p_texture);
	void read_imported(Binding p_at, BufferHandle p_buffer);
	void sampled_texture(Binding p_at, TextureHandle p_texture, RID p_sampler = RID());
	TextureHandle write_storage_texture(Binding p_at, TextureHandle p_texture);
	TextureHandle read_write_storage_texture(Binding p_at, TextureHandle p_texture);
	void read_storage_texture(Binding p_at, TextureHandle p_texture);
	void uniform_buffer(Binding p_at, BufferHandle p_buffer);
	void read_buffer(Binding p_at, BufferHandle p_buffer);
	BufferHandle write_buffer(Binding p_at, BufferHandle p_buffer);
	BufferHandle read_write_buffer(Binding p_at, BufferHandle p_buffer);
	void read_indirect(BufferHandle p_buffer);
};
class ComputePassBuilder : public PassBuilder {
	friend class RenderGraph;
	using PassBuilder::PassBuilder;
};
// Effects own their RD lists, pipelines and sets. Only imported resources
// crossing the boundary are visible to the graph.
class EffectPassBuilder : private PassBuilder {
	friend class RenderGraph;
	using PassBuilder::PassBuilder;

public:
	void read(TextureHandle p_texture) { sampled_texture({ INVALID, INVALID }, p_texture); }
	void read_image(TextureHandle p_texture) { read_storage_texture({ INVALID, INVALID }, p_texture); }
	TextureHandle update_image(TextureHandle p_texture) { return read_write_storage_texture({ INVALID, INVALID }, p_texture); }
	TextureHandle write(TextureHandle p_texture) { return write_storage_texture({ INVALID, INVALID }, p_texture); }
	BufferHandle write(BufferHandle p_buffer) { return write_buffer({ INVALID, INVALID }, p_buffer); }
	TextureHandle update_depth(TextureHandle p_texture);
	TextureHandle write_color(TextureHandle p_texture);
};
class RasterPassBuilder : public PassBuilder {
	friend class RenderGraph;
	using PassBuilder::PassBuilder;

public:
	TextureHandle write_color(uint32_t p_index, TextureHandle p_texture, LoadOp p_load, Color p_clear = Color());
	TextureHandle read_write_color(uint32_t p_index, TextureHandle p_texture);
	TextureHandle write_depth(TextureHandle p_depth, LoadOp p_load, float p_clear = 0, uint32_t p_stencil = 0);
	TextureHandle read_write_depth(TextureHandle p_depth);
	void read_depth(TextureHandle p_depth);
	void read_scene_texture(TextureHandle p_texture) {
		Access a;
		a.scene_resource = true;
		texture(p_texture, a);
	}
	void read_scene_buffer(BufferHandle p_buffer) {
		Access a;
		a.scene_resource = true;
		a.use = Use::STORAGE;
		buffer(p_buffer, a);
	}
};

class ComputeContext {
	friend class RenderGraph;
	RD *rd = nullptr;
	RD::ComputeListID list = 0;
	RenderGraph *graph = nullptr;
	const RD::ShaderReflection *reflection = nullptr;
	bool pushed = false;
	const Pass *pass = nullptr;
	const LocalVector<RID> *physical = nullptr;

public:
	void dispatch_threads(TextureHandle p_output);
	void dispatch_threads(uint32_t p_x, uint32_t p_y = 1, uint32_t p_z = 1);
	void dispatch_indirect(BufferHandle p_buffer);
	void push_constant(const void *p_data, uint32_t p_bytes);
};
class RasterContext {
	friend class RenderGraph;
	RD *rd = nullptr;
	RD::DrawListID list = 0;
	uint32_t primitive_minimum = 0, primitive_divisor = 1;
	RenderGraph *graph = nullptr;
	const Pass *pass = nullptr;
	const RD::ShaderReflection *reflection = nullptr;
	bool pushed = false;

public:
	void draw(uint32_t p_vertices, uint32_t p_instances = 1);
	void push_constant(const void *p_data, uint32_t p_bytes);
};

class RenderGraph {
	friend class PassBuilder;
	friend class Compiler;
	friend class ComputeContext;
	friend class RasterContext;
	uint64_t identity;
	RD *rd = nullptr;
	ResourcePool *pool = nullptr;
	LocalVector<Resource> resources;
	LocalVector<Version> versions;
	LocalVector<Pass> passes;
	CallbackArena callbacks;
	LocalVector<PassID> order;
	LocalVector<Slot> slots;
	String diagnostic;
	bool frozen = false, compiled = false, executed = false;
	bool debug_dump = false, debug_profile = false;
#ifdef DEBUG_ENABLED
	RID capture_target;
	Size2i capture_size;
	void capture_snapshot(const LocalVector<RID> &p_physical) const;
#endif
	void dump_plan(const LocalVector<RID> &p_physical) const;
	PassID add_pass(const String &p_name, PassType p_type);
	uint32_t add_resource(Resource p_desc);
	uint32_t access(PassID p_pass, uint64_t p_graph, Kind p_kind, Access p_access);
	Error fail(const String &p_error);
	TextureHandle transfer(TextureHandle p_src, TextureHandle p_dst, bool p_resolve);
	bool can_export(uint64_t p_graph, uint32_t p_version);
	Error validate_rd();
	Error plan();

public:
	RenderGraph(); // CPU-only compilation.
	explicit RenderGraph(ResourcePool &p_pool);
	RenderGraph(const RenderGraph &) = delete;
	RenderGraph &operator=(const RenderGraph &) = delete;
	TextureHandle create_texture(const String &p_name, const RD::TextureFormat &p_desc);
	BufferHandle create_buffer(const String &p_name, const BufferDesc &p_desc);
	TextureHandle import_texture(const String &p_name, RID p_rid, bool p_initialized = true);
	BufferHandle import_buffer(const String &p_name, RID p_rid, const BufferDesc &p_desc, bool p_initialized = true);
	TextureHandle copy_texture(TextureHandle p_src, TextureHandle p_dst);
	TextureHandle resolve_texture(TextureHandle p_src, TextureHandle p_dst);
	BufferHandle copy_buffer(BufferHandle p_src, BufferHandle p_dst);
	void export_texture(TextureHandle p_src, TextureHandle p_dst);
	void export_buffer(BufferHandle p_src, BufferHandle p_dst);
	void depends_on(PassID p_pass, PassID p_predecessor);
	void set_debug(bool p_dump, bool p_profile);
#ifdef DEBUG_ENABLED
	void watch_view(RID p_target, Size2i p_size);
#endif
	Error compile();
	Error execute();
	const String &get_error() const { return diagnostic; }
	const LocalVector<PassID> &get_order() const { return order; }
	const LocalVector<Slot> &get_slots() const { return slots; }
	uint32_t get_slot(uint32_t p_version) const { return versions[p_version].slot; }

	template <typename T, typename Setup, typename Execute>
	T add_compute_pass(const String &p_name, Setup p_setup, Execute p_execute) {
		T data{};
		PassID id = add_pass(p_name, PassType::COMPUTE);
		if (id != INVALID) {
			ComputePassBuilder builder(*this, id);
			p_setup(builder, data);
			passes[id].compute.set(callbacks, [data, execute = std::move(p_execute)](ComputeContext &ctx) { execute(ctx, data); });
		}
		return data;
	}
	template <typename Setup, typename Execute>
	PassID add_effect_pass(const String &p_name, Setup p_setup, Execute p_execute, PassType p_type = PassType::COMPUTE) {
		PassID id = add_pass(p_name, p_type);
		if (id != INVALID) {
			EffectPassBuilder builder(*this, id);
			p_setup(builder);
			passes[id].effect.set(callbacks, std::move(p_execute));
		}
		return id;
	}
	template <typename T, typename Setup, typename Execute>
	T add_scene_pass(const String &p_name, Setup p_setup, Execute p_execute, uint32_t p_color_slots = 0) {
		T data{};
		PassID id = add_pass(p_name, PassType::RASTER);
		if (id != INVALID) {
			RasterPassBuilder builder(*this, id);
			p_setup(builder, data);
			passes[id].scene_color_slots = p_color_slots;
			passes[id].scene.set(callbacks, std::move(p_execute));
		}
		return data;
	}

	template <typename T, typename Setup, typename Execute>
	T add_raster_pass(const String &p_name, Setup p_setup, Execute p_execute) {
		T data{};
		PassID id = add_pass(p_name, PassType::RASTER);
		if (id != INVALID) {
			RasterPassBuilder builder(*this, id);
			p_setup(builder, data);
			passes[id].raster.set(callbacks, [data, execute = std::move(p_execute)](RasterContext &ctx) { execute(ctx, data); });
		}
		return data;
	}
};

} // namespace RendererRD::RG
