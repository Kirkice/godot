/**************************************************************************/
/*  render_graph_inspector.h                                              */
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

#pragma once

#include "scene/gui/box_container.h"

class Label;
class TabContainer;
class TextureRect;
class Tree;
class TreeItem;

class RenderGraphInspector : public VBoxContainer {
	GDCLASS(RenderGraphInspector, VBoxContainer);

	TabContainer *tabs = nullptr;
	Label *pass_info = nullptr;
	Tree *accesses = nullptr;
	Label *access_details = nullptr;
	Tree *lifetimes = nullptr;
	Label *slot_details = nullptr;
	Label *preview_name = nullptr;
	Label *preview_status = nullptr;
	TextureRect *preview = nullptr;

	int64_t viewport_id = 0;
	int64_t preview_frame = -1;
	int pass_id = -1;
	int position_count = 0;
	int pass_position = -1;
	Array cached_accesses;
	Array cached_slots;
	Dictionary preview_slot;

	void _update_rows(Tree *p_tree, const Array &p_rows, const Array &p_slots);
	void _draw_lifetime(TreeItem *p_item, const Rect2 &p_rect);
	void _show_details(Tree *p_tree);
	void _request_preview(TreeItem *p_item, int p_column, int p_id, MouseButton p_button);
	void _reset_preview();

public:
	Callable preview_requested;

	void set_snapshot(const Dictionary &p_snapshot, int p_pass);
	void show_preview(const String &p_name, const PackedByteArray &p_png, const String &p_error);

	RenderGraphInspector();
};
