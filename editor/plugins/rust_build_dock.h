/**************************************************************************/
/*  rust_build_dock.h                                                     */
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
/* permit persons to do so, subject to the following conditions:          */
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
#pragma once

#include "editor/docks/editor_dock.h"

class CheckButton;
class ItemList;
class Label;
class TextEdit;

class RustBuildDock : public EditorDock {
	GDCLASS(RustBuildDock, EditorDock);

	Button *build = nullptr;
	Button *check = nullptr;
	Button *test = nullptr;
	Button *cancel = nullptr;
	CheckButton *reload = nullptr;
	Label *status = nullptr;
	Label *game = nullptr;
	ItemList *issues = nullptr;
	TextEdit *log = nullptr;

	void _go_to_issue(int p_index);
	void _game_changed();

public:
	RustBuildDock(const Callable &p_action, const Callable &p_toggle);
	void set_busy(bool p_busy, bool p_trusted);
	void set_status(const String &p_status);
	void show_result(const Dictionary &p_result, const String &p_error);
	bool reload_on_save() const;
};
