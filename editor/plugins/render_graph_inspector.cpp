/**************************************************************************/
/*  render_graph_inspector.cpp                                            */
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

#include "render_graph_inspector.h"

#include "core/io/image.h"
#include "core/object/callable_mp.h"
#include "core/string/translation_server.h"
#include "editor/editor_string_names.h"
#include "editor/themes/editor_scale.h"
#include "scene/gui/label.h"
#include "scene/gui/tab_container.h"
#include "scene/gui/texture_rect.h"
#include "scene/gui/tree.h"
#include "scene/resources/image_texture.h"
#include "servers/rendering/rendering_server.h"

void RenderGraphInspector::set_snapshot(const Dictionary &p_snapshot, int p_pass) {
	const Array passes = p_snapshot.get("passes", Array());
	const Array slots = p_snapshot.get("slots", Array());
	const int64_t viewport = p_snapshot.get("viewport", 0);
	if (preview->get_texture().is_valid() && int64_t(p_snapshot.get("frame", -1)) != preview_frame) {
		_reset_preview();
	}
	preview_frame = p_snapshot.get("frame", -1);
	if (viewport_id != viewport) {
		viewport_id = viewport;
		lifetimes->clear();
		accesses->clear();
		_reset_preview();
	}
	if (pass_id != p_pass) {
		pass_id = p_pass;
		accesses->clear();
		if (pass_id >= 0) {
			tabs->set_current_tab(0);
		}
	}

	const int previous_count = position_count;
	const int previous_position = pass_position;
	position_count = 0;
	for (const Dictionary pass : passes) {
		position_count = MAX(position_count, int(pass["position"]) + 1);
	}
	Array rows;
	pass_position = -1;
	if (p_pass >= 0 && p_pass < passes.size()) {
		const Dictionary pass = passes[p_pass];
		pass_position = pass["position"];
		const double ms = pass["gpu_ms"];
		const String order = pass_position < 0 ? TTR("Culled") : vformat(TTR("Position %d"), pass_position);
		const String gpu = ms < 0 ? TTR("GPU: N/A") : vformat(TTR("GPU: %.3f ms"), ms);
		pass_info->set_text(vformat("#%d  %s\n%s  |  %s  |  %s", pass_id, pass["name"], pass["type"], order, gpu));
		rows = pass["accesses"];
	} else {
		pass_info->set_text(TTR("Select a pass in the graph."));
	}
	pass_info->set_tooltip_text(pass_info->get_text());
	// Timing-only updates don't change resource descriptions.
	const bool slots_changed = slots != cached_slots;
	if (!accesses->get_root() || slots_changed || rows != cached_accesses) {
		_update_rows(accesses, rows, slots);
		cached_accesses = rows;
	}
	if (!lifetimes->get_root() || slots_changed) {
		_update_rows(lifetimes, slots, slots);
		cached_slots = slots;
	} else if (previous_count != position_count || previous_position != pass_position) {
		lifetimes->queue_redraw();
	}
}

void RenderGraphInspector::_update_rows(Tree *p_tree, const Array &p_rows, const Array &p_slots) {
	const bool timeline = p_tree == lifetimes;
	TreeItem *root = p_tree->get_root();
	if (!root) {
		root = p_tree->create_item();
	}
	// Keep the rows alive across captures so scrolling and keyboard focus survive.
	TreeItem *item = root->get_first_child();
	TreeItem *selected = p_tree->get_selected();
	const String selected_name = selected ? selected->get_text(0) : String();
	TreeItem *match = nullptr;
	bool found_preview = false;
	for (int i = 0; i < p_rows.size(); i++) {
		if (!item) {
			item = root->create_child();
			if (timeline) {
				item->set_cell_mode(1, TreeItem::CELL_MODE_CUSTOM);
				item->set_custom_draw_callback(1, callable_mp(this, &RenderGraphInspector::_draw_lifetime));
			}
		}
		const Dictionary row = p_rows[i];
		const String name = row["name"];
		const int index = timeline ? i : int(row["slot"]);
		const Dictionary slot = index >= 0 && index < p_slots.size() ? Dictionary(p_slots[index]) : Dictionary();
		item->set_text(0, name);
		item->set_metadata(0, slot);
		if (selected && name == selected_name && (!match || item == selected)) {
			match = item;
		}

		String details;
		if (!timeline) {
			const int parent = row["parent"];
			const String version = parent < 0 || String(row["mode"]) == "read" ? vformat("v%d", row["version"]) : vformat("v%d -> v%d", parent, row["version"]);
			item->set_text(1, vformat("%s  %s", row["mode"], version));
			details = vformat("%s  |  %s\n%s", item->get_text(1), row["use"], row["range"]);
		}
		if (!slot.is_empty()) {
			const String size = String::humanize_size(slot["bytes"]);
			if (timeline) {
				item->set_text(2, size);
				details = vformat(TTR("Positions %d to %d"), slot["first"], slot["last"]);
			}
			details += "\n" + vformat(TTR("Slot %d"), index) + "  |  " + size;
			if (int(slot["width"]) > 0) {
				details += vformat("  |  %dx%d", slot["width"], slot["height"]);
			}
			details += "  |  " + String(slot["format"]);
			details += "\n" + (bool(slot["imported"]) ? TTR("Imported") : TTR("Transient")) + vformat("  |  RID %d", slot["rid"]);
		}
		item->set_metadata(1, details);
		const String tooltip = name + "\n" + details;
		for (int col = 0; col < p_tree->get_columns(); col++) {
			item->set_tooltip_text(col, tooltip);
		}
		if (!slot.is_empty() && bool(slot["preview"])) {
			if (!item->get_button_count(0)) {
				item->add_button(0, get_editor_theme_icon(SNAME("GuiVisibilityVisible")), 0, false, TTR("Preview texture"));
			}
			if (timeline && !preview_slot.is_empty() && preview_slot["name"] == slot["name"] && preview_slot["format"] == slot["format"] && preview_slot["width"] == slot["width"] && preview_slot["height"] == slot["height"]) {
				found_preview = true;
			}
		} else if (item->get_button_count(0)) {
			item->erase_button(0, 0);
		}
		item = item->get_next();
	}
	while (item) {
		TreeItem *next = item->get_next();
		memdelete(item);
		item = next;
	}
	if (timeline && !preview_slot.is_empty() && !found_preview) {
		_reset_preview();
		preview_status->set_text(TTR("The selected texture is no longer available."));
	}
	if (!match) {
		match = root->get_first_child();
	}
	if (match && match != p_tree->get_selected()) {
		match->select(0);
	}
	_show_details(p_tree);
	p_tree->queue_redraw();
}

void RenderGraphInspector::_show_details(Tree *p_tree) {
	Label *label = p_tree == lifetimes ? slot_details : access_details;
	TreeItem *item = p_tree->get_selected();
	label->set_text(item ? String(item->get_metadata(1)) : String());
	label->set_tooltip_text(item ? item->get_tooltip_text(0) : String());
	label->set_visible(item != nullptr);
}

void RenderGraphInspector::_draw_lifetime(TreeItem *p_item, const Rect2 &p_rect) {
	if (!position_count || p_rect.size.x <= 0) {
		return;
	}
	const Dictionary slot = p_item->get_metadata(0);
	const int first = slot["first"];
	const int last = slot["last"];
	const real_t step = p_rect.size.x / position_count;
	const RID canvas = lifetimes->get_custom_drawing_canvas_item();
	const Color color = get_theme_color(bool(slot["imported"]) ? SNAME("success_color") : SNAME("accent_color"), EditorStringName(Editor));
	Rect2 bar(p_rect.position.x, p_rect.position.y + p_rect.size.y * 0.25, p_rect.size.x, p_rect.size.y * 0.5);
	RS::get_singleton()->canvas_item_add_rect(canvas, bar, Color(color, 0.15));
	bar.position.x += step * first;
	bar.size.x = step * (last - first + 1);
	RS::get_singleton()->canvas_item_add_rect(canvas, bar, color);
	if (pass_position >= 0) {
		Rect2 marker = p_rect;
		marker.position.x += step * (pass_position + 0.5);
		marker.size.x = EDSCALE;
		RS::get_singleton()->canvas_item_add_rect(canvas, marker, get_theme_color(SNAME("font_color"), SNAME("Tree")));
	}
}

void RenderGraphInspector::_reset_preview() {
	preview_slot = Dictionary();
	preview_name->set_text(String());
	preview_name->set_tooltip_text(String());
	preview->set_texture(Ref<Texture2D>());
	preview_status->set_text(TTR("Click the eye beside a texture to preview it."));
	preview_status->show();
}

void RenderGraphInspector::_request_preview(TreeItem *p_item, int p_column, int p_id, MouseButton p_button) {
	if (p_button != MouseButton::LEFT || !preview_requested.is_valid()) {
		return;
	}
	p_item->select(0);
	_reset_preview();
	preview_slot = p_item->get_metadata(0);
	const String name = preview_slot["name"];
	preview_name->set_text(name);
	preview_name->set_tooltip_text(name);
	preview_status->set_text(TTR("Capturing texture..."));
	tabs->set_current_tab(2);
	preview_requested.call(name);
}

void RenderGraphInspector::show_preview(const String &p_name, const PackedByteArray &p_png, const String &p_error) {
	if (preview_slot.is_empty() || String(preview_slot["name"]) != p_name) {
		return;
	}
	preview->set_texture(Ref<Texture2D>());
	if (!p_error.is_empty()) {
		preview_status->set_text(p_error);
		preview_status->show();
		return;
	}
	Ref<Image> image;
	image.instantiate();
	if (p_png.is_empty() || image->load_png_from_buffer(p_png) != OK) {
		preview_status->set_text(TTR("Could not decode the texture preview."));
		preview_status->show();
		return;
	}
	preview_status->hide();
	preview->set_texture(ImageTexture::create_from_image(image));
}

RenderGraphInspector::RenderGraphInspector() {
	tabs = memnew(TabContainer);
	tabs->set_v_size_flags(SIZE_EXPAND_FILL);
	tabs->set_clip_tabs(true);
	add_child(tabs);

	auto make_label = [](VBoxContainer *p_box) {
		Label *label = memnew(Label);
		label->set_clip_text(true);
		label->set_text_overrun_behavior(TextServer::OVERRUN_TRIM_ELLIPSIS);
		p_box->add_child(label);
		return label;
	};
	for (int i = 0; i < 2; i++) {
		const bool timeline = i == 1;
		VBoxContainer *page = memnew(VBoxContainer);
		page->set_name(timeline ? TTRC("Lifetimes") : TTRC("Pass"));
		tabs->add_child(page);
		if (!timeline) {
			pass_info = make_label(page);
			pass_info->set_text(TTR("Select a pass in the graph."));
		}
		Tree *tree = memnew(Tree);
		tree->set_v_size_flags(SIZE_EXPAND_FILL);
		tree->set_hide_root(true);
		tree->set_hide_folding(true);
		tree->set_select_mode(Tree::SELECT_ROW);
		tree->set_columns(timeline ? 3 : 2);
		tree->set_column_titles_visible(true);
		tree->set_column_title(0, TTR("Resource"));
		tree->set_column_title(1, timeline ? TTR("Lifetime") : TTR("Access"));
		for (int col = 0; col < tree->get_columns(); col++) {
			tree->set_column_clip_content(col, true);
		}
		page->add_child(tree);
		if (timeline) {
			lifetimes = tree;
			slot_details = make_label(page);
			tree->set_column_title_tooltip_text(1, TTR("Execution positions from left to right. The line marks the selected pass."));
			tree->set_column_title(2, TTR("Size"));
			tree->set_column_expand(2, false);
			tree->set_column_custom_minimum_width(2, 96 * EDSCALE);
			tree->set_column_expand_ratio(0, 3);
			tree->set_column_expand_ratio(1, 2);
		} else {
			accesses = tree;
			access_details = make_label(page);
		}
		tree->connect("item_selected", callable_mp(this, &RenderGraphInspector::_show_details).bind(tree));
		tree->connect("button_clicked", callable_mp(this, &RenderGraphInspector::_request_preview));
	}

	VBoxContainer *page = memnew(VBoxContainer);
	page->set_name(TTRC("Preview"));
	tabs->add_child(page);
	preview_name = make_label(page);
	preview_status = memnew(Label);
	preview_status->set_autowrap_mode(TextServer::AUTOWRAP_WORD_SMART);
	page->add_child(preview_status);
	preview = memnew(TextureRect);
	preview->set_expand_mode(TextureRect::EXPAND_IGNORE_SIZE);
	preview->set_stretch_mode(TextureRect::STRETCH_KEEP_ASPECT_CENTERED);
	preview->set_v_size_flags(SIZE_EXPAND_FILL);
	page->add_child(preview);
	_reset_preview();
}
