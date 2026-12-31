/**************************************************************************/
/*  test_render_graph.cpp                                                 */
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

#include "tests/test_macros.h"

TEST_FORCE_LINK(test_render_graph)

#ifdef RD_ENABLED

#include "servers/rendering/renderer_rd/render_graph.h"

namespace TestRenderGraph {

using namespace RendererRD::RG;

static RD::TextureFormat color_format() {
	RD::TextureFormat format;
	format.width = 32;
	format.height = 16;
	format.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
	return format;
}

template <typename Setup>
static PassID compute(RenderGraph &p_graph, const String &p_name, Setup p_setup) {
	return p_graph.add_compute_pass<PassID>(p_name, [&](ComputePassBuilder &p_builder, PassID &r_id) {
		r_id = p_builder.get_id();
		p_setup(p_builder); }, [](ComputeContext &, PassID) { FAIL("Compile executed a compute pass"); });
}

static void check_invalid(RenderGraph &p_graph, const String &p_pass, const String &p_resource) {
	CHECK_EQ(p_graph.compile(), ERR_INVALID_DATA);
	CHECK(p_graph.get_error().contains(p_pass));
	CHECK(p_graph.get_error().contains(p_resource));
}

TEST_CASE("[RenderGraph] Complete overwrites cull the entire obsolete producer chain") {
	RenderGraph graph;
	TextureHandle input = graph.create_texture("Input", color_format());
	TextureHandle color = graph.create_texture("Color", color_format());
	compute(graph, "Prepare", [&](ComputePassBuilder &b) {
		input = b.write_storage_texture({ 0, 0 }, input);
	});
	compute(graph, "Obsolete", [&](ComputePassBuilder &b) {
		b.sampled_texture({ 0, 0 }, input);
		color = b.write_storage_texture({ 0, 1 }, color);
	});
	const PassID replace = compute(graph, "Replace", [&](ComputePassBuilder &b) {
		color = b.write_storage_texture({ 0, 0 }, color);
	});
	const PassID consume = compute(graph, "Consume", [&](ComputePassBuilder &b) {
		b.sampled_texture({ 0, 0 }, color);
		b.side_effect();
	});
	REQUIRE_EQ(graph.compile(), OK);
	REQUIRE_EQ(graph.get_order().size(), 2u);
	CHECK_EQ(graph.get_order()[0], replace);
	CHECK_EQ(graph.get_order()[1], consume);
	REQUIRE_EQ(graph.get_slots().size(), 1u);
	CHECK_EQ(graph.get_slots()[0].first, 0u);
	CHECK_EQ(graph.get_slots()[0].last, 1u);
}

TEST_CASE("[RenderGraph] A late reader keeps the original version alive across a preserving update") {
	RenderGraph graph;
	TextureHandle original = graph.create_texture("Lighting", color_format());
	compute(graph, "Light", [&](ComputePassBuilder &b) {
		original = b.write_storage_texture({ 0, 0 }, original);
	});
	TextureHandle updated;
	compute(graph, "Composite", [&](ComputePassBuilder &b) {
		updated = b.read_write_storage_texture({ 0, 0 }, original);
	});
	compute(graph, "Compare", [&](ComputePassBuilder &b) {
		b.sampled_texture({ 0, 0 }, original);
		b.sampled_texture({ 0, 1 }, updated);
		b.side_effect();
	});
	REQUIRE_EQ(graph.compile(), OK);
	REQUIRE_EQ(graph.get_order().size(), 3u);
	const uint32_t before = graph.get_slot(original.version);
	const uint32_t after = graph.get_slot(updated.version);
	REQUIRE_LT(before, graph.get_slots().size());
	REQUIRE_LT(after, graph.get_slots().size());
	CHECK_NE(before, after);
	CHECK_EQ(graph.get_slots()[before].first, 0u);
	CHECK_EQ(graph.get_slots()[before].last, 2u);
	CHECK_EQ(graph.get_slots()[after].first, 1u);
	CHECK_EQ(graph.get_slots()[after].last, 2u);
}

TEST_CASE("[RenderGraph] Preserving writes require initialized contents") {
	RenderGraph graph;
	TextureHandle color = graph.create_texture("Accumulation", color_format());
	compute(graph, "Blend", [&](ComputePassBuilder &b) {
		b.read_write_storage_texture({ 0, 0 }, color);
		b.side_effect();
	});
	check_invalid(graph, "Blend", "Accumulation");
}

TEST_CASE("[RenderGraph] Mip and layer coverage is tracked jointly across versions") {
	RenderGraph graph;
	RD::TextureFormat format = color_format();
	format.texture_type = RD::TEXTURE_TYPE_2D_ARRAY;
	format.array_layers = 2;
	format.mipmaps = 2;
	TextureHandle pyramid = graph.create_texture("Pyramid", format);
	compute(graph, "Base", [&](ComputePassBuilder &b) {
		pyramid = b.write_storage_texture({ 0, 0 }, pyramid.mip(0));
	});
	compute(graph, "Downsample", [&](ComputePassBuilder &b) {
		b.sampled_texture({ 0, 0 }, pyramid.mip(0).layer(0));
		pyramid = b.write_storage_texture({ 0, 1 }, pyramid.mip(1).layer(0));
	});
	SUBCASE("Missing one cell invalidates a whole texture read") {
		compute(graph, "Inspect", [&](ComputePassBuilder &b) {
			b.sampled_texture({ 0, 0 }, pyramid);
			b.side_effect();
		});
		check_invalid(graph, "Inspect", "Pyramid");
	}
	SUBCASE("Filling the last cell preserves all earlier writes") {
		compute(graph, "Finish", [&](ComputePassBuilder &b) {
			pyramid = b.write_storage_texture({ 0, 0 }, pyramid.mip(1).layer(1));
		});
		compute(graph, "Inspect", [&](ComputePassBuilder &b) {
			b.sampled_texture({ 0, 0 }, pyramid);
			b.side_effect();
		});
		REQUIRE_EQ(graph.compile(), OK);
		CHECK_EQ(graph.get_order().size(), 4u);
	}
}

TEST_CASE("[RenderGraph] Buffer reads require continuous coverage of the requested bytes") {
	RenderGraph graph;
	BufferDesc desc;
	desc.size = 64;
	BufferHandle data = graph.create_buffer("Records", desc);
	compute(graph, "Prefix", [&](ComputePassBuilder &b) {
		data = b.write_buffer({ 0, 0 }, data.slice(0, 16));
	});
	compute(graph, "Suffix", [&](ComputePassBuilder &b) {
		data = b.write_buffer({ 0, 0 }, data.slice(32, 32));
	});
	SUBCASE("A read crossing an unwritten interior interval fails") {
		compute(graph, "Scan", [&](ComputePassBuilder &b) {
			b.read_buffer({ 0, 0 }, data.slice(8, 32));
			b.side_effect();
		});
		check_invalid(graph, "Scan", "Records");
	}
	SUBCASE("A read of the inherited prefix is valid") {
		compute(graph, "Scan", [&](ComputePassBuilder &b) {
			b.read_buffer({ 0, 0 }, data.slice(0, 16));
			b.side_effect();
		});
		CHECK_EQ(graph.compile(), OK);
	}
}

TEST_CASE("[RenderGraph] Late dependencies retain predecessors and order independent passes stably") {
	RenderGraph graph;
	const PassID end = compute(graph, "Present", [](ComputePassBuilder &b) { b.side_effect(); });
	const PassID first = compute(graph, "First", [](ComputePassBuilder &b) { b.side_effect(); });
	const PassID second = compute(graph, "Second", [](ComputePassBuilder &b) { b.side_effect(); });
	const PassID start = compute(graph, "Prepare", [](ComputePassBuilder &) {});
	graph.depends_on(end, start);
	SUBCASE("A predecessor declared last still runs before its dependent") {
		REQUIRE_EQ(graph.compile(), OK);
		REQUIRE_EQ(graph.get_order().size(), 4u);
		CHECK_EQ(graph.get_order()[0], first);
		CHECK_EQ(graph.get_order()[1], second);
		CHECK_EQ(graph.get_order()[2], start);
		CHECK_EQ(graph.get_order()[3], end);
	}
	SUBCASE("A cycle identifies both ends of the dependency") {
		graph.depends_on(start, end);
		CHECK_EQ(graph.compile(), ERR_INVALID_DATA);
		CHECK(graph.get_error().contains("Prepare"));
		CHECK(graph.get_error().contains("Present"));
	}
}

TEST_CASE("[RenderGraph] Handles cannot cross frames even when version indices match") {
	TextureHandle stale;
	{
		RenderGraph previous;
		stale = previous.create_texture("Previous", color_format());
		compute(previous, "Initialize", [&](ComputePassBuilder &b) {
			stale = b.write_storage_texture({ 0, 0 }, stale);
			b.side_effect();
		});
		REQUIRE_EQ(previous.compile(), OK);
	}
	RenderGraph current;
	TextureHandle fresh = current.create_texture("Current", color_format());
	compute(current, "Initialize", [&](ComputePassBuilder &b) {
		fresh = b.write_storage_texture({ 0, 0 }, fresh);
	});
	REQUIRE_EQ(stale.version, fresh.version);
	compute(current, "Preview", [&](ComputePassBuilder &b) {
		b.sampled_texture({ 0, 0 }, stale);
		b.side_effect();
	});
	CHECK_EQ(current.compile(), ERR_INVALID_DATA);
	CHECK(current.get_error().contains("Preview"));
}

TEST_CASE("[RenderGraph] Raster attachments must agree in size and sample count") {
	RenderGraph graph;
	RD::TextureFormat format = color_format();
	TextureHandle first = graph.create_texture("Albedo", format);
	SUBCASE("Width mismatch") {
		format.width *= 2;
	}
	SUBCASE("Sample mismatch") {
		format.samples = RD::TEXTURE_SAMPLES_4;
	}
	TextureHandle second = graph.create_texture("Normal", format);
	graph.add_raster_pass<PassID>("Geometry", [&](RasterPassBuilder &b, PassID &) {
		b.write_color(0, first, LoadOp::DONT_CARE);
		b.write_color(1, second, LoadOp::DONT_CARE);
		b.side_effect(); }, [](RasterContext &, PassID) { FAIL("Compile executed a raster pass"); });
	CHECK_EQ(graph.compile(), ERR_INVALID_DATA);
	CHECK(graph.get_error().contains("Geometry"));
}

TEST_CASE("[RenderGraph] A loaded attachment cannot simultaneously be sampled") {
	RenderGraph graph;
	TextureHandle color = graph.create_texture("SceneColor", color_format());
	compute(graph, "Initialize", [&](ComputePassBuilder &b) {
		color = b.write_storage_texture({ 0, 0 }, color);
	});
	graph.add_raster_pass<TextureHandle>("Feedback", [&](RasterPassBuilder &b, TextureHandle &r_output) {
		b.sampled_texture({ 0, 0 }, color);
		r_output = b.read_write_color(0, color);
		b.side_effect(); }, [](RasterContext &, TextureHandle) { FAIL("Compile executed a raster pass"); });
	check_invalid(graph, "Feedback", "SceneColor");
}

TEST_CASE("[RenderGraph] Scene draw lists preserve sparse attachments and fence external work") {
	RenderGraph graph;
	const TextureHandle color = graph.create_texture("HDR", color_format());
	const TextureHandle material = graph.create_texture("Surface", color_format());
	const PassID prepare = compute(graph, "External upload", [](ComputePassBuilder &b) { b.side_effect(); });
	const TextureHandle surface = graph.add_scene_pass<TextureHandle>("Base", [&](RasterPassBuilder &b, TextureHandle &out) {
		b.write_color(0, color, LoadOp::CLEAR);
		out = b.write_color(5, material, LoadOp::CLEAR, Color(0, 0, 0, 0)); }, [](SceneDrawList &) { FAIL("Compile recorded scene geometry"); });
	const PassID lighting = compute(graph, "Lighting", [&](ComputePassBuilder &b) {
		b.sampled_texture({ 3, 2 }, surface);
		b.side_effect();
	});
	SUBCASE("Geometry and shading keep the material alive across the boundary") {
		REQUIRE_EQ(graph.compile(), OK);
		REQUIRE_EQ(graph.get_order().size(), 3u);
		CHECK_EQ(graph.get_order()[0], prepare);
		CHECK_EQ(graph.get_order()[2], lighting);
		const Slot &slot = graph.get_slots()[graph.get_slot(surface.version)];
		CHECK_EQ(slot.first, 1u);
		CHECK_EQ(slot.last, 2u);
		CHECK_EQ(slot.desc.texture.usage_bits, uint32_t(RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT));
	}
	SUBCASE("External work cannot be reordered across a scene boundary") {
		graph.depends_on(prepare, lighting);
		CHECK_EQ(graph.compile(), ERR_INVALID_DATA);
		CHECK(graph.get_error().contains("External upload"));
	}
}

TEST_CASE("[RenderGraph] Scene draw lists reject a second owner of their bindings") {
	RenderGraph graph;
	const TextureHandle color = graph.create_texture("Color", color_format());
	graph.add_scene_pass<TextureHandle>("Geometry", [&](RasterPassBuilder &b, TextureHandle &out) {
		out = b.write_color(0, color, LoadOp::CLEAR);
		b.set_pipeline(RID::from_uint64(42)); }, [](SceneDrawList &) { FAIL("Invalid scene recorded"); });
	CHECK_EQ(graph.compile(), ERR_INVALID_DATA);
	CHECK(graph.get_error().contains("Geometry"));
}

} // namespace TestRenderGraph

#endif // RD_ENABLED
