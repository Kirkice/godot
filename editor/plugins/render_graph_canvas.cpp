/**************************************************************************/
/*  render_graph_canvas.cpp                                               */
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
/* included in all copies or substantial portions of the Software.         */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "render_graph_canvas.h"

#include "core/object/callable_mp.h"
#include "editor/editor_string_names.h"
#include "editor/themes/editor_scale.h"
#include "scene/gui/label.h"

RenderGraphCanvas::RenderGraphCanvas() {
	set_show_arrange_button(false);
	set_show_zoom_label(true);
	set_snapping_enabled(false);
	set_connection_lines_thickness(2.0f);
}

bool RenderGraphCanvas::_same_graph(const Array &p_passes) const {
	if (passes.size() != p_passes.size()) {
		return false;
	}
	for (int i = 0; i < passes.size(); i++) {
		const Dictionary a = passes[i];
		const Dictionary b = p_passes[i];
		if (a["name"] != b["name"] || a["type"] != b["type"] || a["after"] != b["after"] || (int(a["position"]) < 0) != (int(b["position"]) < 0)) {
			return false;
		}
		// Physical allocation and subresource ranges can vary without changing the ports.
		const Array old_accesses = a["accesses"];
		const Array new_accesses = b["accesses"];
		if (old_accesses.size() != new_accesses.size()) {
			return false;
		}
		for (int j = 0; j < old_accesses.size(); j++) {
			const Dictionary x = old_accesses[j];
			const Dictionary y = new_accesses[j];
			if (x["name"] != y["name"] || x["mode"] != y["mode"] || x["version"] != y["version"] || x["parent"] != y["parent"]) {
				return false;
			}
		}
	}
	return true;
}

void RenderGraphCanvas::set_snapshot(const Dictionary &p_snapshot) {
	const Array next = p_snapshot.is_empty() ? Array() : Array(p_snapshot["passes"]);
	const bool rebuild = !_same_graph(next);
	if (rebuild) {
		selected = -1;
		clear_connections();
		for (PassView &view : views) {
			remove_child(view.node);
			view.node->queue_free();
		}
		views.clear();
		passes = next;
		_build_graph();
	}
	for (int i = 0; i < next.size(); i++) {
		const Dictionary pass = next[i];
		if (!rebuild) {
			const Dictionary old = passes[i];
			if (old["gpu_ms"] == pass["gpu_ms"] && old["position"] == pass["position"]) {
				continue;
			}
		}
		const int position = pass["position"];
		const double ms = pass["gpu_ms"];
		String status = position < 0 ? TTR("Culled") : "#" + itos(position);
		status += "   " + String(pass["type"]);
		if (ms >= 0) {
			status += vformat("   %.3f ms", ms);
		}
		views[i].status->set_text(status);
	}
	if (rebuild) {
		// The inspector becomes visible on first capture. Fit after the split
		// container assigns the canvas its share of the dock.
		callable_mp(this, &RenderGraphCanvas::layout_passes).call_deferred();
		if (!query.is_empty()) {
			_highlight(false);
		}
	} else {
		passes = next;
	}
}

void RenderGraphCanvas::_build_graph() {
	struct Ports {
		LocalVector<int> inputs;
		LocalVector<int> outputs;
	};
	LocalVector<Ports> ports;
	ports.resize(passes.size());
	views.resize(passes.size());
	const Color neutral = get_theme_color(SNAME("font_disabled_color"), EditorStringName(Editor));
	for (int i = 0; i < passes.size(); i++) {
		const Dictionary pass = passes[i];
		const String type = pass["type"];
		const StringName color_name = type == "Raster" ? SNAME("accent_color") : (type == "Compute" ? SNAME("success_color") : SNAME("warning_color"));
		const Color color = int(pass["position"]) < 0 ? neutral : get_theme_color(color_name, EditorStringName(Editor));
		PassView &view = views[i];
		GraphNode *node = memnew(GraphNode);
		view.node = node;
		node->set_name("Pass_" + itos(i));
		node->set_auto_translate_mode(AUTO_TRANSLATE_MODE_DISABLED);
		node->set_title(pass["name"]);
		node->set_custom_minimum_size(Size2(236, 0) * EDSCALE);
		node->connect(SNAME("node_selected"), callable_mp(this, &RenderGraphCanvas::_pass_selected).bind(i));
		node->connect(SNAME("node_deselected"), callable_mp(this, &RenderGraphCanvas::_pass_deselected).bind(i));
		view.status = memnew(Label);
		view.status->set_horizontal_alignment(HORIZONTAL_ALIGNMENT_CENTER);
		view.status->add_theme_color_override(SNAME("font_color"), color);
		node->add_child(view.status);
		// Port zero is for pass ordering, including opaque fences and write hazards.
		node->set_slot(0, true, 0, neutral, true, 0, neutral);
		const Array accesses = pass["accesses"];
		for (int j = 0; j < accesses.size(); j++) {
			const Dictionary access = accesses[j];
			const String mode = access["mode"];
			const bool reads = mode != "write";
			const bool writes = mode != "read";
			if (reads) {
				ports[i].inputs.push_back(writes ? access["parent"] : access["version"]);
			}
			if (writes) {
				ports[i].outputs.push_back(access["version"]);
			}
			Label *resource = memnew(Label(access["name"]));
			resource->set_horizontal_alignment(!reads ? HORIZONTAL_ALIGNMENT_RIGHT : (writes ? HORIZONTAL_ALIGNMENT_CENTER : HORIZONTAL_ALIGNMENT_LEFT));
			node->add_child(resource);
			view.resources.push_back(resource);
			node->set_slot(j + 1, reads, 0, color, writes, 0, color);
		}
		add_child(node);
	}

	for (int i = 0; i < passes.size(); i++) {
		const Dictionary pass = passes[i];
		const PackedInt32Array after = pass["after"];
		for (int pred : after) {
			ERR_CONTINUE(pred < 0 || pred >= passes.size());
			const StringName from = views[pred].node->get_name();
			const StringName to = views[i].node->get_name();
			bool matched = false;
			for (uint32_t input = 0; input < ports[i].inputs.size(); input++) {
				const int output = ports[pred].outputs.find(ports[i].inputs[input]);
				if (output >= 0) {
					connect_node(from, output + 1, to, input + 1);
					matched = true;
				}
			}
			if (!matched) {
				connect_node(from, 0, to, 0);
			}
		}
	}
}

PackedVector2Array RenderGraphCanvas::get_connection_line(const Vector2 &p_from, const Vector2 &p_to) const {
	const real_t scale = get_zoom() * EDSCALE;
	if (p_to.x - p_from.x < 236 * scale) {
		return GraphEdit::get_connection_line(p_from, p_to);
	}

	// Route fan-out around intermediate nodes. Separate lanes by source row,
	// with the upper ports on the outside of the bundle.
	real_t bottom = 0;
	for (const PassView &view : views) {
		const Rect2 rect(view.node->get_position_offset() * get_zoom(), view.node->get_size() * get_zoom());
		if (rect.position.x > p_from.x && rect.get_end().x < p_to.x && rect.position.y < MAX(p_from.y, p_to.y) && rect.get_end().y > MIN(p_from.y, p_to.y)) {
			bottom = MAX(bottom, rect.get_end().y);
		}
	}
	if (bottom == 0) {
		return GraphEdit::get_connection_line(p_from, p_to);
	}
	const real_t lane = CLAMP((bottom - p_from.y) * 0.30f, 0.0f, 50 * scale);
	const real_t y = MAX(bottom, MAX(p_from.y, p_to.y)) + 20 * scale + lane;
	const real_t a = p_from.x + 12 * scale + lane;
	const real_t b = p_to.x - 12 * scale - lane;
	const real_t r = 7 * scale;
	return { p_from, Vector2(a - r, p_from.y), Vector2(a, p_from.y + r), Vector2(a, y - r), Vector2(a + r, y),
		Vector2(b - r, y), Vector2(b, y - r), Vector2(b, p_to.y + r), Vector2(b + r, p_to.y), p_to };
}

void RenderGraphCanvas::layout_passes() {
	// Declaration order need not be topological. Give each pass a column after all its predecessors.
	struct Layout {
		LocalVector<int> successors;
		int pending = 0;
		int depth = 0;
	};
	LocalVector<Layout> layout;
	layout.resize(passes.size());
	LocalVector<int> ready;
	for (int i = 0; i < passes.size(); i++) {
		const Dictionary pass = passes[i];
		const PackedInt32Array after = pass["after"];
		for (int pred : after) {
			ERR_CONTINUE(pred < 0 || pred >= passes.size());
			layout[pred].successors.push_back(i);
			layout[i].pending++;
		}
		if (!layout[i].pending) {
			ready.push_back(i);
		}
	}
	LocalVector<Vector2> columns;
	columns.resize(passes.size());
	for (uint32_t i = 0; i < ready.size(); i++) {
		const Layout &source = layout[ready[i]];
		for (int id : source.successors) {
			Layout &dest = layout[id];
			dest.depth = MAX(dest.depth, source.depth + 1);
			if (--dest.pending == 0) {
				ready.push_back(id);
			}
		}
	}
	for (int i = 0; i < passes.size(); i++) {
		GraphNode *node = views[i].node;
		node->reset_size();
		Vector2 &column = columns[layout[i].depth];
		column.x = MAX(column.x, node->get_size().x);
	}
	real_t x = 32 * EDSCALE;
	for (Vector2 &column : columns) {
		const real_t width = column.x;
		if (width > 0) {
			column = Vector2(x, 84 * EDSCALE);
			x += width + 80 * EDSCALE;
		}
	}
	for (int i = 0; i < passes.size(); i++) {
		GraphNode *node = views[i].node;
		Vector2 &column = columns[layout[i].depth];
		node->set_position_offset(column);
		column.y += node->get_size().y + 32 * EDSCALE;
	}
	// Keep long pipelines legible and let GraphEdit pan rather than shrinking to a thumbnail.
	if (!passes.is_empty() && get_size().x > 0) {
		real_t height = 0;
		for (const Vector2 &column : columns) {
			height = MAX(height, column.y);
		}
		set_zoom(CLAMP(MIN(get_size().x / (x - 48 * EDSCALE), get_size().y / (height + 48 * EDSCALE)), 0.55f, 1.0f));
	}
	set_scroll_offset(Vector2());
}

void RenderGraphCanvas::_pass_selected(int p_id) {
	if (selected != p_id) {
		selected = p_id;
		if (pass_selected.is_valid()) {
			pass_selected.call(selected);
		}
	}
}

void RenderGraphCanvas::_pass_deselected(int p_id) {
	if (selected == p_id) {
		selected = -1;
		if (pass_selected.is_valid()) {
			pass_selected.call(selected);
		}
	}
}

void RenderGraphCanvas::select_pass(int p_id) {
	selected = p_id >= 0 && p_id < passes.size() ? p_id : -1;
	GraphNode *node = selected < 0 ? nullptr : views[selected].node;
	set_selected(node);
	if (node) {
		const Vector2 center = (node->get_position_offset() + node->get_size() * 0.5f) * get_zoom();
		set_scroll_offset(center - get_size() * 0.5f);
	}
}

void RenderGraphCanvas::_highlight(bool p_focus) {
	const Color accent = get_theme_color(SNAME("accent_color"), EditorStringName(Editor));
	int first = -1;
	for (int i = 0; i < passes.size(); i++) {
		PassView &view = views[i];
		bool match = query.is_empty() || view.node->get_title().findn(query) >= 0;
		for (Label *resource : view.resources) {
			if (!query.is_empty() && resource->get_text().findn(query) >= 0) {
				resource->add_theme_color_override(SNAME("font_color"), accent);
				match = true;
			} else if (resource->has_theme_color_override(SNAME("font_color"))) {
				resource->remove_theme_color_override(SNAME("font_color"));
			}
		}
		view.node->set_modulate(Color(1, 1, 1, match ? 1.0f : 0.32f));
		if (match && first < 0) {
			first = i;
		}
	}
	if (p_focus && first >= 0 && !query.is_empty()) {
		select_pass(first);
		if (pass_selected.is_valid()) {
			pass_selected.call(first);
		}
	}
}

void RenderGraphCanvas::search(const String &p_text) {
	query = p_text.strip_edges();
	_highlight(true);
}
