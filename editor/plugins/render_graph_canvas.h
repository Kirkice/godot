/**************************************************************************/
/*  render_graph_canvas.h                                                 */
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

#include "core/templates/local_vector.h"
#include "scene/gui/graph_edit.h"

class RenderGraphCanvas : public GraphEdit {
	GDCLASS(RenderGraphCanvas, GraphEdit);

	struct PassView {
		GraphNode *node = nullptr;
		Label *status = nullptr;
		LocalVector<Label *> resources;
	};

	Array passes;
	LocalVector<PassView> views;
	int selected = -1;
	String query;

	bool _same_graph(const Array &p_passes) const;
	void _build_graph();
	void _pass_selected(int p_id);
	void _pass_deselected(int p_id);
	void _highlight(bool p_focus);

protected:
	bool is_in_input_hotzone(GraphNode *, int, const Vector2 &, const Vector2i &) override { return false; }
	bool is_in_output_hotzone(GraphNode *, int, const Vector2 &, const Vector2i &) override { return false; }

public:
	Callable pass_selected;

	void set_snapshot(const Dictionary &p_snapshot);
	void select_pass(int p_id);
	int selected_pass() const { return selected; }
	void search(const String &p_text);
	void layout_passes();
	PackedVector2Array get_connection_line(const Vector2 &p_from, const Vector2 &p_to) const override;

	RenderGraphCanvas();
};
